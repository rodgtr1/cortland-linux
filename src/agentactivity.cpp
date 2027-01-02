#include "agentactivity.h"

#include "grokpayload.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>
#include <QTimeZone>
#include <algorithm>

namespace agentactivity {

namespace {

constexpr int kMaxId = 128;
constexpr int kMaxOpen = 64;

QString str(const QJsonObject& o, const char* k) { return o.value(QLatin1String(k)).toString(); }

bool in(const QString& word, std::initializer_list<const char*> list) {
    return std::any_of(list.begin(), list.end(), [&](const char* one) { return word == QLatin1String(one); });
}

// A shell command line as its simple commands, each as its words, quotes
// taken off. What it can't follow (a here-document's text) is left out.
QList<QStringList> simpleCommands(const QString& line) {
    QList<QStringList> out;
    QStringList words;
    QString word;
    bool inWord = false;
    auto endWord = [&] {
        if (inWord) words << word;
        word.clear();
        inWord = false;
    };
    auto endCommand = [&] {
        endWord();
        if (!words.isEmpty()) out << words;
        words.clear();
    };
    const qsizetype n = line.size();
    bool hereDoc = false;
    for (qsizetype i = 0; i < n; ++i) {
        const QChar c = line[i];
        if (c == u'\\') {
            if (i + 1 < n && line[i + 1] != u'\n') {
                word += line[i + 1];
                inWord = true;
            }
            ++i;
        } else if (c == u'\'') {
            inWord = true;
            for (++i; i < n && line[i] != u'\''; ++i) word += line[i];
        } else if (c == u'"') {
            inWord = true;
            for (++i; i < n && line[i] != u'"'; ++i) {
                if (line[i] == u'\\' && i + 1 < n) ++i;
                word += line[i];
            }
        } else if (c == u'#' && !inWord) {
            while (i + 1 < n && line[i + 1] != u'\n') ++i;
        } else if (c == u'\n') {
            endCommand();
            if (hereDoc) break;
        } else if (c == u'<' && i + 1 < n && line[i + 1] == u'<') {
            endWord();
            hereDoc = true;
            ++i;
        } else if (c == u'&' && ((i > 0 && line[i - 1] == u'>') || (i + 1 < n && line[i + 1] == u'>'))) {
            word += c;  // 2>&1, &>file
            inWord = true;
        } else if (c == u';' || c == u'&' || c == u'|' || c == u'(' || c == u')') {
            endCommand();
        } else if (c.isSpace()) {
            endWord();
        } else {
            word += c;
            inWord = true;
        }
    }
    endCommand();
    // Redirections aren't arguments.
    static const QRegularExpression redirect(QStringLiteral("^(\\d*|&)[<>]"));
    static const QRegularExpression bare(QStringLiteral("^(\\d*|&)(<|>|>>)$"));
    for (QStringList& c : out)
        for (qsizetype i = 0; i < c.size();) {
            if (!redirect.match(c[i]).hasMatch()) {
                ++i;
                continue;
            }
            const bool target = bare.match(c[i]).hasMatch();
            c.removeAt(i);
            if (target && i < c.size()) c.removeAt(i);
        }
    return out;
}

QString baseName(const QString& path) { return path.section(u'/', -1); }

// Takes off what only runs another command: FOO=bar, env, timeout 10m, npx…
void unwrap(QStringList& w) {
    static const QRegularExpression assign(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*="));
    static const QRegularExpression duration(QStringLiteral("^\\d+(\\.\\d+)?[smhd]?$"));
    auto options = [&w](std::initializer_list<const char*> withValue) {
        while (!w.isEmpty() && w.first().startsWith(u'-')) {
            const QString o = w.takeFirst();
            if (o == QLatin1String("--")) break;
            if (in(o, withValue) && !w.isEmpty()) w.removeFirst();
        }
    };
    while (!w.isEmpty()) {
        const QString first = w.first();
        const QString name = baseName(first);
        const QString second = w.value(1);
        if (assign.match(first).hasMatch() || in(first, {"!", "{", "then", "do", "else", "if", "while", "time", "exec", "command", "nohup", "setsid"})) {
            w.removeFirst();
            options({});
        } else if (name == QLatin1String("env")) {
            w.removeFirst();
            options({"-u", "--unset", "-C", "--chdir"});
        } else if (name == QLatin1String("timeout")) {
            w.removeFirst();
            options({"-k", "-s", "--kill-after", "--signal"});
            if (!w.isEmpty() && duration.match(w.first()).hasMatch()) w.removeFirst();
        } else if (in(name, {"nice", "ionice", "stdbuf", "xvfb-run"})) {
            w.removeFirst();
            options({"-n", "-c", "-o", "-e", "-i", "-s"});
        } else if (in(name, {"npx", "bunx", "pnpx"})) {
            w.removeFirst();
            options({"-p", "--package"});
        } else if ((in(name, {"uv", "poetry", "pipenv", "pdm", "hatch"}) && second == QLatin1String("run")) ||
                   (in(name, {"bundle", "pnpm", "npm", "yarn", "mise"}) && second == QLatin1String("exec"))) {
            w.remove(0, 2);
            options({});
        } else {
            return;
        }
    }
}

// Its arguments that aren't options, nor the value of one of `withValue`.
QStringList plainArgs(const QStringList& w, std::initializer_list<const char*> withValue = {}) {
    QStringList out;
    for (qsizetype i = 1; i < w.size(); ++i) {
        if (in(w[i], withValue)) ++i;
        else if (!w[i].startsWith(u'-') && !w[i].startsWith(u'+')) out << w[i];
    }
    return out;
}

Kind lineKind(const QString& line, const QStringList& checks, int depth);

Kind simpleKind(const QStringList& w, int depth) {
    static const QRegularExpression testTask(QStringLiteral("^(test|tests|check|unittest|e2e)([-_:.].*)?$"));
    static const QRegularExpression buildTask(QStringLiteral("^(all|build|compile)([-_:.].*)?$"));
    // A script or a program named for being tests: run-tests.sh, queue_tests.
    static const QRegularExpression testFile(QStringLiteral("^(run[-_]?tests?|tests?|.+[-_]tests)(\\.(sh|bash|py|js|rb))?$"));
    if (w.isEmpty()) return Kind::Command;
    const QString name = baseName(w.first());
    const QString sub = plainArgs(w).value(0);
    const auto any = [](const QStringList& list, const QRegularExpression& re) {
        return std::any_of(list.begin(), list.end(), [&](const QString& a) { return re.match(a).hasMatch(); });
    };
    const auto task = [&](const QStringList& names, bool bareBuilds) {
        if (any(names, testTask)) return Kind::Tests;
        return any(names, buildTask) || (bareBuilds && names.isEmpty()) ? Kind::Build : Kind::Command;
    };

    if (in(name, {"bash", "sh", "zsh", "dash"})) {
        for (qsizetype i = 1; i < w.size(); ++i) {
            static const QRegularExpression dashC(QStringLiteral("^-[a-z]*c$"));
            if (dashC.match(w[i]).hasMatch()) return depth < 2 ? lineKind(w.value(i + 1), {}, depth + 1) : Kind::Command;
            if (!w[i].startsWith(u'-')) return simpleKind(w.mid(i), depth);
        }
        return Kind::Command;
    }
    if (name == QLatin1String("cortland-ctl")) return sub == QLatin1String("verify") ? Kind::Tests : Kind::Command;
    if (in(name, {"pytest", "py.test", "tox", "nox", "jest", "vitest", "mocha", "ava", "rspec", "phpunit", "ctest", "bats",
                  "nextest", "qmltestrunner"}))
        return Kind::Tests;
    if (in(name, {"playwright", "cypress", "karma", "ng"})) {
        if (sub == QLatin1String("test") || (name != QLatin1String("ng") && in(sub, {"run", "start"}))) return Kind::Tests;
        return sub == QLatin1String("build") ? Kind::Build : Kind::Command;
    }
    static const QRegularExpression python(QStringLiteral("^python[0-9.]*$"));
    if (python.match(name).hasMatch()) {
        if (const qsizetype m = w.indexOf(QStringLiteral("-m")); m > 0)
            return in(w.value(m + 1), {"pytest", "unittest", "tox", "nox"}) ? Kind::Tests : Kind::Command;
        if (baseName(sub) == QLatin1String("manage.py")) return plainArgs(w).value(1) == QLatin1String("test") ? Kind::Tests : Kind::Command;
        return testFile.match(baseName(sub)).hasMatch() ? Kind::Tests : Kind::Command;
    }
    if (name == QLatin1String("node")) return w.contains(QStringLiteral("--test")) ? Kind::Tests : Kind::Command;
    if (in(name, {"make", "gmake", "ninja"})) {
        QStringList targets = plainArgs(w, {"-C", "-f", "-j", "-I", "-l", "-k", "--directory", "--file"});
        targets.removeIf([](const QString& t) { return t.contains(u'='); });
        return task(targets, true);
    }
    if (in(name, {"just", "task", "rake"})) return task(plainArgs(w, {"-f", "-d"}).mid(0, 1), false);
    if (in(name, {"npm", "pnpm", "yarn", "bun"})) {
        QStringList args = plainArgs(w, {"--prefix", "-C", "--dir", "--filter", "-F", "--cwd", "-w", "--workspace"});
        if (in(args.value(0), {"run", "run-script"})) args.removeFirst();
        else if (args.value(0) == QLatin1String("t")) return Kind::Tests;
        return task(args.mid(0, 1), false);
    }
    if (name == QLatin1String("mise")) return sub == QLatin1String("run") ? task(plainArgs(w).mid(1, 1), false) : Kind::Command;
    if (in(name, {"cargo", "go", "dotnet", "swift", "zig", "mix", "deno", "dart", "flutter", "bazel", "bazelisk", "meson", "composer",
                  "rails", "sbt", "xcodebuild"})) {
        if (name == QLatin1String("cargo") && in(sub, {"t", "nextest"})) return Kind::Tests;
        if (name == QLatin1String("cargo") && in(sub, {"b", "check", "clippy"})) return Kind::Build;
        if (name == QLatin1String("zig") && sub == QLatin1String("build"))
            return plainArgs(w).value(1) == QLatin1String("test") ? Kind::Tests : Kind::Build;
        if (name == QLatin1String("xcodebuild")) return plainArgs(w).contains(QStringLiteral("test")) ? Kind::Tests : Kind::Build;
        if (sub == QLatin1String("test")) return Kind::Tests;
        return in(sub, {"build", "compile"}) ? Kind::Build : Kind::Command;
    }
    if (in(name, {"mvn", "mvnw", "gradle", "gradlew"})) {
        const QStringList goals = plainArgs(w);
        static const QRegularExpression tests(QStringLiteral("^(.*:)?(test|check|verify|connectedAndroidTest)$"));
        static const QRegularExpression builds(QStringLiteral("^(.*:)?(build|compile|package|assemble.*)$"));
        return any(goals, tests) ? Kind::Tests : any(goals, builds) ? Kind::Build : Kind::Command;
    }
    if (name == QLatin1String("cmake")) return w.contains(QStringLiteral("--build")) ? Kind::Build : Kind::Command;
    if (name == QLatin1String("docker"))
        return sub == QLatin1String("build") || (in(sub, {"buildx", "compose"}) && plainArgs(w).value(1) == QLatin1String("build"))
                   ? Kind::Build : Kind::Command;
    if (in(name, {"tsc", "gcc", "g++", "clang", "clang++", "rustc", "javac"})) return Kind::Build;
    // A path: the repository's own script. A bare `test` is the shell's.
    if (w.first().contains(u'/')) {
        if (testFile.match(name).hasMatch()) return Kind::Tests;
        static const QRegularExpression buildFile(QStringLiteral("^build(\\.(sh|bash|py|js))?$"));
        if (buildFile.match(name).hasMatch()) return Kind::Build;
    }
    return Kind::Command;
}

QList<QStringList> unwrapped(const QString& line) {
    QList<QStringList> all = simpleCommands(line);
    for (QStringList& w : all) unwrap(w);
    all.removeIf([](const QStringList& w) { return w.isEmpty(); });
    return all;
}

Kind lineKind(const QString& line, const QStringList& checks, int depth) {
    const QList<QStringList> all = unwrapped(line);
    Kind kind = Kind::Command;
    for (const QStringList& w : all) {
        const Kind one = simpleKind(w, depth);
        if (one == Kind::Tests) return one;
        if (one == Kind::Build) kind = one;
    }
    for (const QString& check : checks) {
        const QList<QStringList> part = unwrapped(check);
        if (part.isEmpty() || std::search(all.begin(), all.end(), part.begin(), part.end()) == all.end()) continue;
        // A check that only builds is a build all the same.
        if (kind == Kind::Command) return Kind::Tests;
    }
    return kind;
}

QByteArray readSome(const QString& path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.read(256 * 1024) : QByteArray();
}

std::optional<Kind> toolKind(const QString& tool, const QString& command, const QString& dir, const QString& home) {
    // Its subagents' own tools say what goes on.
    if (in(tool, {"Task", "Agent", "spawn_agent", "invoke_subagent", "spawn_subagent"})) return std::nullopt;
    if (in(tool, {"Bash", "PowerShell", "run_command", "shell", "exec_command", "run_terminal_command", "run_terminal_cmd", "Shell"})) {
        const Kind known = commandKind(command);
        return known == Kind::Command ? commandKind(command, configuredChecks(dir, home)) : known;
    }
    if (in(tool, {"Read", "Grep", "Glob", "LS", "NotebookRead", "LSP", "read_file", "view_file", "grep_search", "list_dir",
                  "find_by_name", "grep", "hashline_read", "hashline_grep"}))
        return Kind::Read;
    if (in(tool, {"Edit", "Write", "MultiEdit", "NotebookEdit", "apply_patch", "edit_file", "write_file", "write_to_file",
                  "replace_file_content", "search_replace", "write", "hashline_edit", "StrReplace", "EditNotebook", "Delete"}))
        return Kind::Edit;
    return Kind::Tool;
}

}  // namespace

QString kindName(Kind k) {
    switch (k) {
    case Kind::Tests: return QStringLiteral("tests");
    case Kind::Build: return QStringLiteral("build");
    case Kind::Read: return QStringLiteral("read");
    case Kind::Edit: return QStringLiteral("edit");
    case Kind::Command: return QStringLiteral("command");
    case Kind::Tool: return QStringLiteral("tool");
    case Kind::Thinking: return QStringLiteral("thinking");
    }
    return {};
}

std::optional<Kind> kindFromName(const QString& name) {
    for (const Kind k : {Kind::Tests, Kind::Build, Kind::Read, Kind::Edit, Kind::Command, Kind::Tool, Kind::Thinking})
        if (kindName(k) == name) return k;
    return std::nullopt;
}

QString phrase(Kind k) {
    switch (k) {
    case Kind::Tests: return QStringLiteral("Running tests");
    case Kind::Build: return QStringLiteral("Building");
    case Kind::Read: return QStringLiteral("Reading the code");
    case Kind::Edit: return QStringLiteral("Editing files");
    case Kind::Command: return QStringLiteral("Running a command");
    case Kind::Tool: return QStringLiteral("Using a tool");
    case Kind::Thinking: return QStringLiteral("Thinking");
    }
    return {};
}

Kind commandKind(const QString& command, const QStringList& checks) { return lineKind(command, checks, 0); }

QStringList checkStrings(const QByteArray& toml, bool tableOnly) {
    static const QRegularExpression table(QStringLiteral("^\\s*\\[\\[?\\s*([A-Za-z0-9_.\\-]+)\\s*\\]\\]?\\s*(#.*)?$"));
    QStringList out;
    bool wanted = !tableOnly;
    const QStringList lines = QString::fromUtf8(toml).split(u'\n');
    for (const QString& line : lines) {
        if (const auto m = table.match(line); m.hasMatch()) {
            const QString name = m.captured(1);
            wanted = name == QLatin1String("verify") || name.startsWith(QLatin1String("verify.")) ||
                     (!tableOnly && (name == QLatin1String("commands") || name == QLatin1String("narrow")));
            continue;
        }
        if (!wanted) continue;
        for (qsizetype i = 0; i < line.size(); ++i) {
            const QChar q = line[i];
            if (q == u'#') break;
            if (q != u'"' && q != u'\'') continue;
            QString s;
            for (++i; i < line.size() && line[i] != q; ++i) {
                if (q == u'"' && line[i] == u'\\' && i + 1 < line.size()) ++i;
                s += line[i];
            }
            if (!s.trimmed().isEmpty()) out << s;
        }
    }
    return out;
}

QStringList configuredChecks(const QString& dir, const QString& home) {
    const QString file = QStringLiteral("/.cortland/verify.toml");
    QStringList out;
    QString at = QDir::cleanPath(dir);
    for (int up = 0; dir.startsWith(u'/') && up < 40; ++up) {
        const QFileInfo git(at + QStringLiteral("/.git"));
        if (QFileInfo::exists(at + file)) {
            out = checkStrings(readSome(at + file));
            break;
        }
        if (git.isFile()) {  // a worktree: the main checkout's
            const QString to = QString::fromUtf8(readSome(git.filePath())).section(QStringLiteral("gitdir:"), 1).trimmed();
            if (const qsizetype cut = to.indexOf(QStringLiteral("/.git/worktrees/")); cut > 0)
                out = checkStrings(readSome(to.left(cut) + file));
            break;
        }
        if (git.exists() || at == QLatin1String("/")) break;
        at = QFileInfo(at).path();
    }
    if (!home.isEmpty()) out << checkStrings(readSome(home + QStringLiteral("/.config/cortland/config.toml")), true);
    return out;
}

QJsonObject fromPayload(const QJsonObject& payload, bool busy, const QString& home) {
    const QJsonObject call = payload.value(QStringLiteral("toolCall")).toObject();
    // Grok also sends Claude Code's names, so it's read as Claude Code is but
    // where noted.
    const bool grok = grokpayload::is(payload);
    const bool agy = !grok && payload.contains(QStringLiteral("hookEventName"));
    if (!agy && payload.contains(QStringLiteral("turn_id"))) return {};  // Codex
    const QString event = agy ? str(payload, "hookEventName") : str(payload, "hook_event_name");
    const QString dir = str(payload, "cwd");
    QJsonObject out;
    auto put = [&out](const char* key, const QString& v) {
        if (!v.isEmpty()) out[QLatin1String(key)] = v.left(kMaxId);
    };
    QString stream = str(payload, "agent_id");
    if (agy)
        if (const QString root = str(payload, "rootConversationId"); !root.isEmpty() && root != str(payload, "conversationId"))
            stream = str(payload, "conversationId");
    // A tool of its subagent's names only the subagent's type; its session is its own.
    if (grok && grokpayload::fromSubagent(payload)) stream = str(payload, "session_id");
    put("agent", stream);

    if (event == QLatin1String("UserPromptSubmit") || event == QLatin1String("PreInvocation")) {
        out[QStringLiteral("event")] = QStringLiteral("turn");
        // Claude Code wakes by itself when a background command ends, through
        // the same hook as a prompt someone submitted.
        if (!agy && str(payload, "prompt").trimmed().startsWith(QLatin1String("<task-notification>")))
            out[QStringLiteral("wake")] = true;
        return out;
    }
    if (event == QLatin1String("Stop")) {
        if (!busy) return {};
        out[QStringLiteral("event")] = QStringLiteral("wait");
        // Claude Code and Grok list what still runs; agy doesn't.
        std::optional<Kind> kind;
        for (const QJsonValue& v : payload.value(grok ? QStringLiteral("backgroundTasks") : QStringLiteral("background_tasks")).toArray()) {
            const QJsonObject t = v.toObject();
            if (str(t, "type") != QLatin1String("shell") || str(t, "status") != QLatin1String("running")) continue;
            const Kind one = toolKind(QStringLiteral("Bash"), str(t, "command"), dir, home).value_or(Kind::Command);
            if (!kind || one < *kind) kind = one;
        }
        if (kind) out[QStringLiteral("kind")] = kindName(*kind);
        return out;
    }
    const bool start = event == QLatin1String("PreToolUse");
    if (!start && event != QLatin1String("PostToolUse") && event != QLatin1String("PostToolUseFailure")) return {};
    const QString tool = agy ? str(call, "name") : str(payload, "tool_name");
    if (tool.isEmpty()) return {};
    const QJsonObject args = agy ? call.value(QStringLiteral("args")).toObject() : payload.value(QStringLiteral("tool_input")).toObject();
    const auto kind = toolKind(tool, str(args, agy ? "CommandLine" : "command"), dir, home);
    if (!kind) return {};
    out[QStringLiteral("event")] = start ? QStringLiteral("start") : QStringLiteral("end");
    out[QStringLiteral("kind")] = kindName(*kind);
    put("id", agy ? str(call, "id") : str(payload, "tool_use_id"));
    if (start) return out;
    // Went to the background: it ended for the agent, not for the command.
    if (args.value(QStringLiteral("run_in_background")).toBool() || args.value(QStringLiteral("IsDaemon")).toBool() ||
        !str(payload.value(QStringLiteral("tool_response")).toObject(), "backgroundTaskId").isEmpty() ||
        // Grok's isBackgrounded stays false for one it started there itself.
        payload.value(QStringLiteral("isBackgrounded")).toBool() ||
        str(payload.value(QStringLiteral("tool_response")).toObject(), "type") == QLatin1String("BackgroundTaskStarted"))
        out[QStringLiteral("background")] = true;
    // agy moves a command that takes longer than this there.
    if (const QJsonValue v = args.value(QStringLiteral("WaitMsBeforeAsync")); v.isDouble()) out[QStringLiteral("async_ms")] = v;
    // Claude Code's own count, without the wait for a permission.
    if (const QJsonValue v = payload.value(QStringLiteral("duration_ms")); v.isDouble()) out[QStringLiteral("ms")] = v;
    return out;
}

bool forRows(const QJsonObject& doing) {
    const QString text = str(doing, "text");
    return text == phrase(Kind::Tests) || text == phrase(Kind::Build);
}

// ---- Tracker ----

void Tracker::show(std::optional<Kind> kind, qint64 since, const QString& id) {
    m_kind = kind;
    m_since = since;
    m_id = id;
}

// Tools left open: their end was missed. All of them, or one stream's.
QList<Tracker::TestRun> Tracker::flush(const QString* stream) {
    QList<TestRun> out;
    for (qsizetype i = 0; i < m_open.size();) {
        if (stream && m_open[i].stream != *stream) {
            ++i;
            continue;
        }
        const Open o = m_open.takeAt(i);
        if (o.kind == Kind::Tests) out << TestRun{o.since, 0};
    }
    if (stream) m_streamsEnded.removeAll(*stream);
    else m_streamsEnded.clear();
    return out;
}

QList<Tracker::TestRun> Tracker::take(const QJsonObject& a, qint64 nowMs) {
    const QString event = str(a, "event"), id = str(a, "id").left(kMaxId), stream = str(a, "agent").left(kMaxId);
    const auto kind = kindFromName(str(a, "kind"));

    if (event == QLatin1String("turn")) {
        if (!stream.isEmpty()) return flush(&stream);  // a subagent's: the agent's own goes on
        const QList<TestRun> out = flush(nullptr);
        if (m_kind != Kind::Thinking) show(Kind::Thinking, nowMs);
        return out;
    }
    if (event == QLatin1String("wait")) {
        const QList<TestRun> out = flush(nullptr);
        show(kind, nowMs);
        return out;
    }
    if (!kind) return {};
    if (event == QLatin1String("start")) {
        // One of this stream's tools ended, and here is the next: any that is
        // still open most likely ended too, unheard.
        if (m_streamsEnded.removeAll(stream) > 0)
            for (Open& o : m_open)
                if (o.stream == stream) o.stale = true;
        QList<TestRun> out;
        if (m_open.size() >= kMaxOpen)
            if (const Open o = m_open.takeFirst(); o.kind == Kind::Tests) out << TestRun{o.since, 0};
        m_open << Open{id, stream, *kind, nowMs};
        show(*kind, nowMs, id);
        return out;
    }
    if (event != QLatin1String("end")) return {};

    if (!m_streamsEnded.contains(stream)) m_streamsEnded << stream;
    qsizetype at = -1;
    for (qsizetype i = m_open.size() - 1; i >= 0 && at < 0; --i)
        if (m_open[i].stream == stream && (id.isEmpty() ? m_open[i].kind == *kind : m_open[i].id == id)) at = i;
    std::optional<Open> was;
    if (at >= 0) was = m_open.takeAt(at);
    // Another that is still open and newer goes on being shown.
    const bool other = m_kind && m_kind != Kind::Thinking && was && m_id != was->id;
    if (!other) {
        // With one still open that isn't known to run, there's nothing to say.
        const bool unclear = std::any_of(m_open.cbegin(), m_open.cend(), [](const Open& o) { return !o.stale; });
        if (unclear) show(std::nullopt, 0);
        else if (m_kind != Kind::Thinking) show(Kind::Thinking, nowMs);
    }

    if (*kind != Kind::Tests) return {};
    const qint64 from = was ? was->since : nowMs;
    const bool background = a.value(QStringLiteral("background")).toBool();
    if (background) return {TestRun{from, 0}};
    if (const QJsonValue ms = a.value(QStringLiteral("ms")); ms.isDouble() && ms.toDouble() >= 0)
        return {TestRun{nowMs - qint64(ms.toDouble()), nowMs}};
    if (!was || was->asked) return {TestRun{from, 0}};
    if (const QJsonValue v = a.value(QStringLiteral("async_ms")); v.isDouble() && double(nowMs - from) >= v.toDouble())
        return {TestRun{from, 0}};
    return {TestRun{from, nowMs}};
}

void Tracker::asked() {
    for (Open& o : m_open) o.stale = o.asked = true;
    show(std::nullopt, 0);
}

QList<Tracker::TestRun> Tracker::ended() {
    show(std::nullopt, 0);
    return flush(nullptr);
}

QJsonObject Tracker::doing() const {
    if (!m_kind) return {};
    return {{QStringLiteral("text"), phrase(*m_kind)},
            {QStringLiteral("since"),
             QDateTime::fromMSecsSinceEpoch(m_since, QTimeZone::UTC).toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'"))}};
}

}  // namespace agentactivity
