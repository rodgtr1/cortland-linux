// cortland-ctl: drive Cortland from scripts and agents over its control
// socket. Same commands, arguments, output, and exit codes as the macOS
// helper (docs/protocol.md).

#include "ipcclient.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>
#include <cstdio>
#include <cstdlib>

namespace {

[[noreturn]] void fail(const QString& message) {
    fprintf(stderr, "%s\n", message.toLocal8Bit().constData());
    exit(1);
}

void warn(const QString& message) { fprintf(stderr, "%s\n", message.toLocal8Bit().constData()); }

void printLine(const QString& s) {
    fputs(s.toUtf8().constData(), stdout);
    fputc('\n', stdout);
}

void printJson(const QJsonValue& v) {
    // QJsonDocument writes object keys sorted, like the Swift helper.
    QByteArray out;
    if (v.isObject()) out = QJsonDocument(v.toObject()).toJson(QJsonDocument::Indented);
    else if (v.isArray()) out = QJsonDocument(v.toArray()).toJson(QJsonDocument::Indented);
    else return;
    fwrite(out.constData(), 1, size_t(out.size()), stdout);
}

// A leading ~ expanded before server-side validation, which only accepts
// absolute paths.
QString expandTilde(const QString& path) {
    if (path == "~") return QDir::homePath();
    if (path.startsWith("~/")) return QDir::homePath() + path.mid(1);
    return path;
}

struct CliError {
    QString message;
};

bool toInt(const QString& s, int& out) {
    bool ok = false;
    out = s.toInt(&ok);
    return ok;
}

QJsonObject paneRequest(const QStringList& args) {
    if (args.isEmpty()) throw CliError{"pane requires a subcommand"};
    const QString sub = args[0];
    if (sub == "list") return {{"action", "pane_list"}};
    if (sub == "current") {
        QJsonObject r{{"action", "pane_current"}};
        // "current" means the pane this shell runs in, when there is one.
        if (qEnvironmentVariableIsSet("CORTLAND_PANE_ID")) r["pane_id"] = qEnvironmentVariable("CORTLAND_PANE_ID");
        return r;
    }
    if (sub == "split") {
        if (args.size() < 2) throw CliError{"pane split requires a pane ID"};
        QJsonObject r{{"action", "pane_split"}, {"pane_id", args[1]}, {"direction", "right"}, {"focus", true}};
        for (int i = 2; i < args.size(); ++i) {
            const QString a = args[i];
            if (a == "--direction") {
                if (++i >= args.size()) throw CliError{"--direction requires right or down"};
                r["direction"] = args[i];
            } else if (a == "--cwd") {
                if (++i >= args.size()) throw CliError{"--cwd requires a directory"};
                r["cwd"] = expandTilde(args[i]);
            } else if (a == "--worktree") {
                if (++i >= args.size()) throw CliError{"--worktree requires a branch name"};
                r["worktree"] = args[i];
            } else if (a == "--name") {
                if (++i >= args.size()) throw CliError{"--name requires a name"};
                r["name"] = args[i];
            } else if (a == "--no-focus") {
                r["focus"] = false;
            } else if (a == "--exec") {
                const QStringList command = args.mid(i + 1);
                if (command.isEmpty()) throw CliError{"--exec requires a command"};
                r["command"] = QJsonArray::fromStringList(command);
                break;
            } else {
                throw CliError{"Unknown pane split option: " + a};
            }
        }
        return r;
    }
    if (sub == "rename") {
        if (args.size() < 2) throw CliError{"pane rename requires a pane and a name (empty clears it)"};
        return {{"action", "pane_rename"}, {"pane_id", args[1]}, {"name", args.mid(2).join(' ')}};
    }
    if (sub == "focus" || sub == "close") {
        if (args.size() != 2) throw CliError{"pane " + sub + " requires a pane ID"};
        return {{"action", "pane_" + sub}, {"pane_id", args[1]}};
    }
    if (sub == "send-text") {
        if (args.size() < 3) throw CliError{"pane send-text requires a pane ID and text"};
        return {{"action", "pane_send_text"}, {"pane_id", args[1]}, {"text", args.mid(2).join(' ')}};
    }
    if (sub == "send-key") {
        if (args.size() != 3) throw CliError{"pane send-key requires a pane ID and key"};
        return {{"action", "pane_send_key"}, {"pane_id", args[1]}, {"key", args[2]}};
    }
    if (sub == "run") {
        if (args.size() < 3) throw CliError{"pane run requires a pane ID and command text"};
        return {{"action", "pane_run"}, {"pane_id", args[1]}, {"text", args.mid(2).join(' ')}};
    }
    if (sub == "read") {
        if (args.size() < 2) throw CliError{"pane read requires a pane ID"};
        QJsonObject r{{"action", "pane_read"}, {"pane_id", args[1]}, {"source", "visible"}};
        for (int i = 2; i < args.size(); ++i) {
            const QString a = args[i];
            if (a == "--source") {
                if (++i >= args.size()) throw CliError{"--source requires visible or recent"};
                r["source"] = args[i];
            } else if (a == "--lines") {
                int n = 0;
                if (++i >= args.size() || !toInt(args[i], n)) throw CliError{"--lines requires an integer"};
                r["lines"] = n;
            } else if (a == "--since") {
                if (++i >= args.size()) throw CliError{"--since requires a cursor"};
                r["since"] = args[i];
            } else if (a == "--json") {
                r["format"] = "json";
            } else {
                throw CliError{"Unknown pane read option: " + a};
            }
        }
        return r;
    }
    throw CliError{"Unknown pane subcommand: " + sub};
}

QJsonObject waitRequest(const QStringList& args) {
    if (args.size() < 3) throw CliError{"wait requires agent-status/output, a pane ID, and a value"};
    QJsonObject r{{"pane_id", args[1]}, {"timeout_ms", 30000}};
    if (args[0] == "agent-status") {
        r["action"] = "wait_agent_status";
        r["status"] = args[2];
    } else if (args[0] == "output") {
        r["action"] = "wait_output";
        r["match"] = args[2];
    } else {
        throw CliError{"Unknown wait target: " + args[0]};
    }
    for (int i = 3; i < args.size(); i += 2) {
        int t = 0;
        if (args[i] != "--timeout" || i + 1 >= args.size() || !toInt(args[i + 1], t))
            throw CliError{"wait supports only --timeout <milliseconds>"};
        r["timeout_ms"] = t;
    }
    return r;
}

QJsonObject worktreeRequest(const QStringList& args) {
    if (args.isEmpty()) throw CliError{"worktree requires a subcommand: list | remove <branch> | prune"};
    const QString sub = args[0];
    QJsonObject r;
    int i = 1;
    if (sub == "list") {
        r["action"] = "worktree_list";
    } else if (sub == "remove") {
        if (args.size() < 2) throw CliError{"worktree remove requires a branch name"};
        r = {{"action", "worktree_remove"}, {"worktree", args[1]}};
        i = 2;
    } else if (sub == "prune") {
        r["action"] = "worktree_prune";
    } else {
        throw CliError{"Unknown worktree subcommand: " + sub};
    }
    for (; i < args.size(); ++i) {
        if (args[i] == "--cwd") {
            if (++i >= args.size()) throw CliError{"--cwd requires a directory"};
            r["cwd"] = expandTilde(args[i]);
        } else if (args[i] == "--force" && sub == "remove") {
            r["force"] = true;
        } else {
            throw CliError{QStringLiteral("Unknown worktree %1 option: %2").arg(sub, args[i])};
        }
    }
    return r;
}

QJsonObject extensionRequest(const QStringList& args) {
    const QString sub = args.value(0);
    if (sub == "validate") {
        if (args.size() != 2) throw CliError{"extension validate requires exactly one folder"};
        return {{"action", "extension_validate"},
                {"path", QDir::cleanPath(QFileInfo(expandTilde(args[1])).absoluteFilePath())}};
    }
    if (sub == "install") {
        if (args.size() != 2) throw CliError{"extension install requires exactly one repository URL"};
        return {{"action", "extension_install"}, {"url", args[1]}};
    }
    if (sub == "update") {
        if (args.size() != 2) throw CliError{"extension update requires exactly one extension id"};
        return {{"action", "extension_update"}, {"id", args[1]}};
    }
    throw CliError{"extension requires a subcommand: validate <folder> | install <url> | update <id>"};
}

QJsonObject makeRequest(const QStringList& args) {
    const QString cmd = args[0];
    if (cmd == "ping") return {{"action", "ping"}};
    if (cmd == "new-tab")
        return {{"action", "new_tab"}, {"cwd", args.size() > 1 ? expandTilde(args[1]) : QDir::currentPath()}};
    if (cmd == "open-diff") {
        if (args.size() != 2) throw CliError{"open-diff requires a file path"};
        return {{"action", "show_diff"}, {"path", expandTilde(args[1])}, {"old", ""}, {"new", ""}};
    }
    if (cmd == "agent-list") return {{"action", "agent_list"}};
    if (cmd == "agent-ready") return {{"action", "agent_ready"}};
    if (cmd == "agent-busy") return {{"action", "agent_busy"}};
    if (cmd == "agent-done") return {{"action", "agent_done"}};
    if (cmd == "agent-idle") return {{"action", "agent_idle"}};
    if (cmd == "pane") return paneRequest(args.mid(1));
    if (cmd == "wait") return waitRequest(args.mid(1));
    if (cmd == "worktree") return worktreeRequest(args.mid(1));
    if (cmd == "extension") return extensionRequest(args.mid(1));
    throw CliError{"Unknown command: " + cmd};
}

[[noreturn]] void usage() {
    puts(R"(Usage: cortland-ctl <command>
  ping | new-tab [cwd] | open-diff <file>
  agent-ready | agent-busy | agent-done | agent-idle
  agent-list                                       fleet status for every agent pane as JSON
  <pane> is a pane id, a pane's name, or the title of a tab with one pane
  pane list | current
  pane split <pane> [--direction right|down] [--name name] [--cwd dir] [--worktree branch] [--no-focus] [--exec command args...]
  pane rename <pane> [name]                        name a pane; no name clears it
  pane focus|close <pane>
  pane send-text <pane> <text> | send-key <pane> <key> | run <pane> <command>
  pane read <pane> [--source visible|recent] [--lines count] [--since cursor] [--json]
                      wait first, then read once; never poll in a loop.
                      --source visible (default) is the screen: use it to check
                      progress. --source recent is the scrollback transcript
                      --since returns only recent output after a prior read's
                      cursor (printed to stderr); re-reads in full on a stale one
                      On a pane running a full-screen program (an agent CLI,
                      vim), recent returns the scrollback from before it started
                      plus the current screen, and --since returns that screen
                      when anything has been written since the cursor; a
                      repaint overwrites cells, so there is no line-by-line delta
  wait agent-status <pane> <idle|working|ready|done> [--timeout ms]
  wait output <pane> <text> [--timeout ms]
  wait event [--pane pane] [--type agent_state|command|diff|telemetry] [--timeout ms]
                      block until the next matching event and print it as JSON;
                      exits 1 on timeout. Current state is not replayed.
  worktree list [--cwd dir]                        list worktrees as JSON (branch, path, head)
  worktree remove <branch> [--cwd dir] [--force]   tear down a --worktree split
  worktree prune [--cwd dir]                       drop stale worktree entries
  events [--follow] [--pane pane] [--type agent_state|command|diff]
                      stream events as JSONL; replays current pane state on connect
  extension validate <folder> | install <url> | update <id>)");
    exit(1);
}

int runEvents(const QStringList& args) {
    QJsonObject r{{"action", "events"}};
    for (int i = 0; i < args.size(); ++i) {
        if (args[i] == "--follow") continue;  // streaming is implicit
        if (args[i] == "--pane") {
            if (++i >= args.size()) fail("--pane requires a pane id");
            r["pane_id"] = args[i];
        } else if (args[i] == "--type") {
            if (++i >= args.size()) fail("--type requires an event type");
            r["type"] = args[i];
        } else {
            fail("Unknown events option: " + args[i]);
        }
    }
    const bool connected = ipc::stream(r, [](const QByteArray& line) {
        fwrite(line.constData(), 1, size_t(line.size()), stdout);
        fflush(stdout);
    });
    if (!connected) fail("Cortland is not responding");
    return 0;
}

int runWaitEvent(const QStringList& args) {
    QJsonObject r{{"action", "events"}, {"backlog", false}};
    int timeout = 30000;
    for (int i = 0; i < args.size(); ++i) {
        if (args[i] == "--pane") {
            if (++i >= args.size()) fail("--pane requires a pane id");
            r["pane_id"] = args[i];
        } else if (args[i] == "--type") {
            if (++i >= args.size()) fail("--type requires an event type");
            r["type"] = args[i];
        } else if (args[i] == "--timeout") {
            if (++i >= args.size() || !toInt(args[i], timeout)) fail("--timeout requires milliseconds");
        } else {
            fail("Unknown wait event option: " + args[i]);
        }
    }
    QByteArray matched;
    const auto outcome = ipc::waitForLine(r, timeout, [&](const QByteArray& line) {
        const QJsonObject e = QJsonDocument::fromJson(line).object();
        if (e.isEmpty() || e.value("type").toString() == "hello") return false;
        matched = line;
        return true;
    });
    if (outcome == ipc::WaitOutcome::TimedOut) return 1;
    if (outcome == ipc::WaitOutcome::Disconnected) fail("Cortland is not responding");
    fwrite(matched.constData(), 1, size_t(matched.size()), stdout);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    QStringList args;
    for (int i = 1; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
    if (args.isEmpty()) usage();
    if (args[0] == "events") return runEvents(args.mid(1));
    if (args.size() >= 2 && args[0] == "wait" && args[1] == "event") return runWaitEvent(args.mid(2));

    QJsonObject request;
    try {
        request = makeRequest(args);
    } catch (const CliError& e) {
        fail(e.message);
    }
    const auto response = ipc::send(request);
    if (!response) fail("Cortland is not responding");
    if (!response->value("ok").toBool()) {
        const QString error = response->value("error").toString();
        fail(error.isEmpty() ? QStringLiteral("Cortland rejected the request") : error);
    }
    const QJsonObject result = response->value("result").toObject();
    const QString a0 = args[0], a1 = args.value(1);

    if (a0 == "ping") {
        printLine("Cortland is running");
    } else if (a0 == "pane" && a1 == "read") {
        if (result.contains("commands")) {
            printJson(result.value("commands"));
        } else if (result.contains("text")) {
            printLine(result.value("text").toString());
            // stdout stays the pane text; the cursor and any re-sync go to stderr.
            if (result.value("truncated").toBool()) warn("truncated: cursor was stale or evicted; text is a full re-read");
            if (result.contains("cursor")) warn("cursor: " + result.value("cursor").toString());
        }
    } else if (a0 == "pane" && QStringList{"list", "current", "split", "focus", "rename"}.contains(a1)) {
        printJson(*response);
    } else if (a0 == "wait" && (a1 == "agent-status" || a1 == "output")) {
        if (!result.value("matched").toBool()) return 1;
    } else if (a0 == "agent-list") {
        printJson(result.value("agents").isArray() ? result.value("agents") : QJsonValue(QJsonArray()));
    } else if (a0 == "worktree" && a1 == "list") {
        printJson(result.value("worktrees").isArray() ? result.value("worktrees") : QJsonValue(QJsonArray()));
    } else if (a0 == "worktree" && a1 == "prune") {
        const QString text = result.value("text").toString();
        if (!text.isEmpty()) printLine(text);
    } else if (a0 == "extension" && a1 == "validate") {
        const QJsonObject v = result.value("validation").toObject();
        if (v.isEmpty()) fail("Cortland returned no validation result");
        printJson(v);
        if (!v.value("valid").toBool()) return 1;
    } else if (a0 == "extension" && a1 == "install") {
        if (!result.contains("installation")) fail("Cortland returned no install result");
        printJson(result.value("installation"));
    } else if (a0 == "extension" && a1 == "update") {
        if (!result.contains("update")) fail("Cortland returned no update result");
        printJson(result.value("update"));
    }
    return 0;
}
