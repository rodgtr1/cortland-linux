// cortland-ctl: drive Cortland from scripts and agents over its control
// socket. Same commands, arguments, output, and exit codes as the macOS
// helper (docs/protocol.md).

#include "../src/pathutil.h"
#include "../src/proof.h"
#include "barstatus.h"
#include "ipcclient.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>

namespace {

[[noreturn]] void fail(const QString& message) {
    fprintf(stderr, "%s\n", message.toLocal8Bit().constData());
    exit(1);
}

void warn(const QString& message) { fprintf(stderr, "%s\n", message.toLocal8Bit().constData()); }

// `proof`: the parts that can't be verified as sent (proof::hints), said
// after "Proof saved.".
QStringList& proofHints() {
    static QStringList hints;
    return hints;
}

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
QString expandTilde(const QString& path) { return pathutil::expandHome(path); }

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
    if (sub == "sandbox-info") {
        QJsonObject r{{"action", "pane_sandbox_info"}};
        if (args.size() >= 2) r["pane_id"] = args[1];
        else if (qEnvironmentVariableIsSet("CORTLAND_PANE_ID")) r["pane_id"] = qEnvironmentVariable("CORTLAND_PANE_ID");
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
            } else if (a == "--sandbox") {
                r["sandbox"] = true;
            } else if (a == "--no-network") {
                r["sandbox"] = true;
                r["sandbox_network"] = false;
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

// run [--bg] [--name n] [--direction right|down] [--cwd dir] [--worktree b] [--focus] [--] command args...
// A worker beside the calling pane that reports back to it.
QJsonObject runRequest(const QStringList& args) {
    if (!qEnvironmentVariableIsSet("CORTLAND_PANE_ID"))
        throw CliError{"run starts a worker beside the pane it's called from; run it inside a Cortland pane"};
    QJsonObject r{{"action", "pane_split"}, {"pane_id", qEnvironmentVariable("CORTLAND_PANE_ID")},
                  {"direction", "right"}, {"focus", false}, {"report", true}};
    int i = 0;
    for (; i < args.size(); ++i) {
        const QString a = args[i];
        if (a == "--") {
            ++i;
            break;
        }
        if (!a.startsWith("--")) break;
        if (a == "--bg") continue;  // always in the background; accepted for familiarity
        if (a == "--focus") {
            r["focus"] = true;
            continue;
        }
        if (++i >= args.size()) throw CliError{a + " requires a value"};
        if (a == "--name") r["name"] = args[i];
        else if (a == "--direction") r["direction"] = args[i];
        else if (a == "--cwd") r["cwd"] = expandTilde(args[i]);
        else if (a == "--worktree") r["worktree"] = args[i];
        else throw CliError{"Unknown run option: " + a};
    }
    const QStringList command = args.mid(i);
    if (command.isEmpty()) throw CliError{"run requires a command, e.g. run --name tests -- bun test"};
    r["command"] = QJsonArray::fromStringList(command);
    return r;
}

// Message text from the arguments, or from stdin when it's a single "-"
// (for long or multi-line text that's awkward to quote).
QString textArg(const QStringList& words) {
    if (words.size() == 1 && words.first() == "-") {
        QFile in;
        if (!in.open(stdin, QIODevice::ReadOnly)) throw CliError{"Couldn't read stdin"};
        return QString::fromUtf8(in.readAll());
    }
    return words.join(' ');
}

QJsonObject taskRequest(const QStringList& args) {
    const QString sub = args.value(0);
    if (sub == "new") {
        QJsonObject r{{"action", "task_new"}};
        QStringList words;
        for (int i = 1; i < args.size(); ++i) {
            if (args[i] == "--title" && i + 1 < args.size()) r["name"] = args[++i];
            else words << args[i];
        }
        if (words.isEmpty()) throw CliError{"task new requires the person's request, word for word (or - to read it from stdin)"};
        r["text"] = textArg(words);
        return r;
    }
    if (sub == "spawn") {
        if (args.size() < 2) throw CliError{"task spawn requires a task id"};
        QJsonObject r{{"action", "task_spawn"}, {"task", args[1]}};
        int i = 2;
        for (; i < args.size(); ++i) {
            const QString a = args[i];
            if (a == "--") {
                ++i;
                break;
            }
            if (!a.startsWith("--")) break;
            if (a == "--brief") {
                r["brief"] = true;
                continue;
            }
            if (a == "--no-brief") {
                r["brief"] = false;
                continue;
            }
            if (a == "--headless" || a == "--pane") {
                r["headless"] = a == "--headless";
                continue;
            }
            if (++i >= args.size()) throw CliError{a + " requires a value"};
            if (a == "--role") r["role"] = args[i];
            else if (a == "--part") r["text"] = args[i];
            else if (a == "--done-when") r["done_when"] = args[i];
            else if (a == "--name") r["name"] = args[i];
            else if (a == "--direction") r["direction"] = args[i];
            else if (a == "--cwd") r["cwd"] = expandTilde(args[i]);
            else if (a == "--worktree") r["worktree"] = args[i];
            else throw CliError{"Unknown task spawn option: " + a};
        }
        const QStringList command = args.mid(i);
        if (command.isEmpty()) throw CliError{"task spawn requires a command, e.g. -- codex"};
        r["command"] = QJsonArray::fromStringList(command);
        return r;
    }
    if (sub == "status") {
        QJsonObject r{{"action", "task_status"}};
        if (args.size() > 1) r["task"] = args[1];
        return r;
    }
    if (sub == "note") {
        if (args.size() < 3) throw CliError{"task note requires a task id and the note"};
        return {{"action", "task_note"}, {"task", args[1]}, {"text", textArg(args.mid(2))}};
    }
    if (sub == "accept") {
        if (args.size() < 2) throw CliError{"task accept requires a worker id"};
        return {{"action", "task_accept"}, {"pane_id", args[1]}, {"text", args.mid(2).join(' ')}};
    }
    if (sub == "close") {
        if (args.size() < 2) throw CliError{"task close requires a worker id"};
        return {{"action", "task_close"}, {"pane_id", args[1]}, {"force", args.mid(2).contains("--force")}};
    }
    if (sub == "done") {
        if (args.size() < 2) throw CliError{"task done requires a task id"};
        QJsonObject r{{"action", "task_done"}, {"task", args[1]}, {"force", false}};
        for (int i = 2; i < args.size(); ++i) {
            if (args[i] == "--force") r["force"] = true;
            else if (args[i] == "--summary" && i + 1 < args.size()) r["text"] = args[++i];
            else throw CliError{"task done supports only --summary <text> and --force"};
        }
        return r;
    }
    throw CliError{"task requires a subcommand: new | spawn | status | note | accept | close | done"};
}

// cortland-ctl queue … (docs/queue.md, "Which queue"): every request names the
// repository by this shell's directory, or by --repo <path> (anywhere after
// queue). A sandboxed pane's is always its own: cortlandd refuses another.
QJsonObject queueRequest(QStringList args) {
    QJsonObject r{{"cwd", QDir::currentPath()}};
    for (int i = 0; i < args.size(); ++i) {
        if (args[i] != "--repo") continue;
        if (i + 1 >= args.size() || args[i + 1].isEmpty()) throw CliError{"--repo requires the repository's folder"};
        r["repo"] = QDir::cleanPath(QDir::current().absoluteFilePath(expandTilde(args[i + 1])));
        args.remove(i, 2);
        break;
    }
    const QString sub = args.value(0);
    auto needId = [&](const QString& what) {
        if (args.size() < 2 || args[1].startsWith("--")) throw CliError{"queue " + sub + " requires " + what};
        r["id"] = args[1];
    };
    if (sub == "add") {
        r["action"] = "queue_add";
        QStringList words;
        QJsonArray after;
        for (int i = 1; i < args.size(); ++i) {
            const QString a = args[i];
            auto value = [&]() -> QString {
                if (++i >= args.size()) throw CliError{a + " requires a value"};
                return args[i];
            };
            if (a == "--file") {
                const QString path = expandTilde(value());
                QFile f(path == "-" ? QString() : path);
                if (path == "-") {
                    if (!f.open(stdin, QIODevice::ReadOnly)) throw CliError{"Couldn't read stdin"};
                } else if (!f.open(QIODevice::ReadOnly)) {
                    throw CliError{"Couldn't read " + path};
                }
                r["text"] = QString::fromUtf8(f.readAll());
            } else if (a == "--title") {
                r["title"] = value();
            } else if (a == "--after") {
                for (const QString& id : value().split(',', Qt::SkipEmptyParts)) after << id.trimmed();
            } else if (a == "--after-mode") {
                r["after_mode"] = value();
            } else if (a == "--worker") {
                r["worker"] = value();
            } else if (a == "--done-when") {
                r["done_when"] = value();
            } else if (a == "--fix-of") {
                r["fix_of"] = value();
            } else if (a == "--ready") {
                r["ready"] = true;
            } else if (a.startsWith("--")) {
                throw CliError{"Unknown queue add option: " + a};
            } else {
                words << a;
            }
        }
        if (!after.isEmpty()) r["after"] = after;
        if (!words.isEmpty()) {
            if (r.contains("text")) throw CliError{"queue add takes a spec or --file, not both"};
            r["text"] = textArg(words);
        }
        if (!r.contains("text")) throw CliError{"queue add requires the spec (or - to read it from stdin), or --file"};
        return r;
    }
    if (sub == "propose") {
        // A plan for the person to preview in the queue panel and add (docs/queue.md, "Proposed plans").
        r["action"] = "queue_propose";
        QStringList words;
        for (int i = 1; i < args.size(); ++i) {
            const QString a = args[i];
            if (a == "--file") {
                if (++i >= args.size()) throw CliError{"--file requires a value"};
                const QString path = expandTilde(args[i]);
                QFile f(path == "-" ? QString() : path);
                if (path == "-") {
                    if (!f.open(stdin, QIODevice::ReadOnly)) throw CliError{"Couldn't read stdin"};
                } else if (!f.open(QIODevice::ReadOnly)) {
                    throw CliError{"Couldn't read " + path};
                }
                r["text"] = QString::fromUtf8(f.readAll());
            } else if (a.startsWith("--")) {
                throw CliError{"Unknown queue propose option: " + a + " (the plan's fields go in its front matter)"};
            } else {
                words << a;
            }
        }
        if (!words.isEmpty()) {
            if (r.contains("text")) throw CliError{"queue propose takes a plan or --file, not both"};
            r["text"] = textArg(words);
        }
        if (!r.contains("text")) throw CliError{"queue propose requires the plan: --file plan.md, or - to read it from stdin"};
        return r;
    }
    if (sub == "proposal") {
        // Yours, as the panel's Add, Change and Discard.
        const QString verb = args.value(1);
        if (verb != "add" && verb != "change" && verb != "discard")
            throw CliError{"queue proposal requires add, change or discard and the proposal id (p…)"};
        if (args.size() < 3 || args[2].startsWith("--")) throw CliError{"queue proposal " + verb + " requires the proposal id (p…)"};
        r["action"] = "queue_proposal_" + verb;
        r["id"] = args[2];
        if (verb == "discard") {
            if (args.size() > 3) throw CliError{"queue proposal discard takes one id"};
        } else if (verb == "change") {
            if (args.size() > 3) r["text"] = textArg(args.mid(3));
        } else {
            for (int i = 3; i < args.size(); ++i) {
                const QString a = args[i];
                auto value = [&]() -> QString {
                    if (++i >= args.size()) throw CliError{a + " requires a value"};
                    return args[i];
                };
                if (a == "--mode") r["mode"] = value();
                else if (a == "--worker") r["worker"] = value();
                else if (a == "--review-by") r["review_by"] = value();
                else if (a == "--review") r["review"] = value();
                else if (a == "--after-mode") r["after_mode"] = value();
                else if (a == "--unsandboxed") r["sandbox"] = false;
                else if (a == "--ready") r["ready"] = true;
                else throw CliError{"Unknown queue proposal add option: " + a};
            }
        }
        return r;
    }
    if (sub == "list") {
        r["action"] = "queue_list";
        for (int i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") continue;
            if ((args[i] == "--state" || args[i] == "--stack") && i + 1 < args.size()) {
                const QString key = args[i].mid(2);
                r[key] = args[++i];
            } else {
                throw CliError{"queue list supports only --state S, --stack s… and --json"};
            }
        }
        return r;
    }
    if (sub == "show") {
        r["action"] = "queue_show";
        needId("an item id");
        return r;
    }
    if (sub == "retry") {
        r["action"] = "queue_retry";
        needId("an item id");
        for (int i = 2; i < args.size(); ++i) {
            if (args[i] == "--unsandboxed") r["unsandboxed"] = true;
            else throw CliError{"queue retry supports only --unsandboxed"};
        }
        return r;
    }
    if (sub == "allow") {
        r["action"] = "queue_allow";
        needId("an item id and a path");
        if (args.size() != 3) throw CliError{"queue allow takes an item id and one path"};
        r["path"] = QFileInfo(args[2]).absoluteFilePath();
        return r;
    }
    if (sub == "ready" || sub == "accept" || sub == "decide" || sub == "resume") {
        r["action"] = "queue_" + sub;
        needId(sub == "ready" ? "an item or stack id" : "an item id");
        if (args.size() > 2) throw CliError{"queue " + sub + " takes one id"};
        return r;
    }
    if (sub == "send-back") {
        r["action"] = "queue_send_back";
        needId("an item id and your feedback");
        if (args.size() < 3) throw CliError{"queue send-back requires your feedback (or - to read it from stdin)"};
        r["text"] = textArg(args.mid(2));
        return r;
    }
    if (sub == "verdict") {
        // The item's reviewer's, from its pane: accept | follow_ups | send_back | needs_you.
        r["action"] = "queue_verdict";
        needId("an item id, a verdict and its text");
        if (args.size() < 4)
            throw CliError{"queue verdict requires the verdict (accept | follow_ups | send_back | needs_you) and its "
                           "text (or - to read it from stdin)"};
        r["verdict"] = args[2];
        r["text"] = textArg(args.mid(3));
        return r;
    }
    if (sub == "answer" || sub == "escalate") {
        // The item's lead's, from its pane: the answer goes to the worker, an
        // escalation hands the question to the person.
        r["action"] = "queue_" + sub;
        needId(sub == "answer" ? "an item id and the answer" : "an item id and why it's the person's");
        if (args.size() < 3)
            throw CliError{sub == "answer" ? "queue answer requires the answer (or - to read it from stdin)"
                                           : "queue escalate requires why it's the person's to decide (or - to read it "
                                             "from stdin)"};
        r["text"] = textArg(args.mid(2));
        return r;
    }
    if (sub == "draft") {
        // From the pane Cortland asked (Ask an agent): a draft of the person's
        // answer, into their answer box; never to the worker.
        r["action"] = "queue_draft";
        needId("an item id and the answer");
        QStringList answer;
        for (int i = 2; i < args.size(); ++i) {
            if ((args[i] == "--why" || args[i] == "--yours") && i + 1 < args.size()) {
                const QString key = args[i].mid(2);
                r[key] = args[++i];
            } else if (args[i].startsWith("--")) {
                throw CliError{"queue draft supports only --why <text> and --yours <text>"};
            } else {
                answer << args[i];
            }
        }
        if (!answer.isEmpty()) r["text"] = textArg(answer);
        if (!r.contains("text") && !r.contains("yours"))
            throw CliError{"queue draft requires the answer with --why \"<what settles it>\", or --yours \"<why it's the "
                           "person's, and the trade-off>\""};
        return r;
    }
    if (sub == "overrule") {
        r["action"] = "queue_overrule";
        needId("an item id and your correction");
        if (args.size() < 3) throw CliError{"queue overrule requires your correction (or - to read it from stdin)"};
        r["text"] = textArg(args.mid(2));
        return r;
    }
    if (sub == "set-lead") {
        // Yours: hand the stack (and its unfinished items) to another agent's pane, or none.
        r["action"] = "queue_set_lead";
        needId("an item or stack id and a pane (or none)");
        if (args.size() != 3) throw CliError{"queue set-lead takes an item or stack id and one pane (or none)"};
        r["pane"] = args[2];
        return r;
    }
    if (sub == "drop") {
        r["action"] = "queue_drop";
        needId("an item or stack id");
        for (int i = 2; i < args.size(); ++i) {
            if (args[i] == "--remove-worktree") r["remove_worktree"] = true;
            else throw CliError{"queue drop supports only --remove-worktree"};
        }
        return r;
    }
    if (sub == "new") {
        if (args.size() > 1) throw CliError{"queue new takes no arguments"};
        r["action"] = "queue_template";
        return r;
    }
    if (sub == "order") {
        r["action"] = "queue_order";
        QJsonArray ids;
        for (const QString& a : args.mid(1))
            for (const QString& id : a.split(',', Qt::SkipEmptyParts)) ids << id.trimmed();
        if (ids.isEmpty()) throw CliError{"queue order requires item ids in their new order"};
        r["ids"] = ids;
        return r;
    }
    if (sub == "start" || sub == "stop" || sub == "status") {
        if (args.size() > 1) throw CliError{"queue " + sub + " takes no arguments"};
        r["action"] = "queue_" + sub;
        return r;
    }
    throw CliError{"queue requires a subcommand: add | propose | proposal | list | show | ready | accept | send-back | decide | retry | "
                   "resume | drop | order | new | start | stop | status | verdict | answer | escalate | overrule | draft | "
                   "set-lead"};
}

QJsonObject waitRequest(const QStringList& args) {
    if (args.value(0) == "children") {
        QJsonObject r{{"action", "wait_children"}, {"timeout_ms", 30000}};
        for (int i = 1; i < args.size(); ++i) {
            int t = 0;
            if (args[i] == "--timeout" && i + 1 < args.size() && toInt(args[i + 1], t)) {
                r["timeout_ms"] = t;
                ++i;
            } else if (args[i] == "--pane" && i + 1 < args.size()) {
                r["pane_id"] = args[++i];
            } else if (args[i] != "any") {  // "any" reads naturally: wait children any
                throw CliError{"wait children supports only --timeout <milliseconds> and --pane <pane>"};
            }
        }
        return r;
    }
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

QJsonObject approvalRequest(const QStringList& args) {
    if (args.isEmpty())
        throw CliError{"approval requires a subcommand: list [--pane <pane>] | accept <id> [--remember file|folder|session] | reject <id>"};
    const QString sub = args[0];
    if (sub == "list") {
        QJsonObject r{{"action", "approval_list"}};
        for (int i = 1; i < args.size(); ++i) {
            if (args[i] == "--pane") {
                if (++i >= args.size()) throw CliError{"--pane requires a pane id"};
                r["pane_id"] = args[i];
            } else {
                throw CliError{"Unknown approval list option: " + args[i]};
            }
        }
        return r;
    }
    if (sub == "accept") {
        int id = 0;
        if (args.size() < 2 || !toInt(args[1], id))
            throw CliError{"approval accept requires a numeric approval id"};
        QJsonObject r{{"action", "approval_resolve"}, {"id", id}, {"accepted", true}};
        for (int i = 2; i < args.size(); ++i) {
            if (args[i] == "--remember") {
                if (++i >= args.size()) throw CliError{"--remember requires file, folder, or session"};
                r["remember"] = args[i];
            } else {
                throw CliError{"Unknown approval accept option: " + args[i]};
            }
        }
        return r;
    }
    if (sub == "reject") {
        int id = 0;
        if (args.size() < 2 || !toInt(args[1], id))
            throw CliError{"approval reject requires a numeric approval id"};
        if (args.size() > 2) throw CliError{"Unknown approval reject option: " + args[2]};
        return {{"action", "approval_resolve"}, {"id", id}, {"accepted", false}};
    }
    throw CliError{"Unknown approval subcommand: " + sub};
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
    if (cmd == "agent-summary") {
        if (args.size() > 2) throw CliError{"agent-summary takes at most one pane"};
        QJsonObject r{{"action", "agent_summary"}};
        if (args.size() == 2) r["pane_id"] = args[1];
        return r;
    }
    if (cmd == "attention") return {{"action", "focus_attention"}};
    if (cmd == "agent-ready") return {{"action", "agent_ready"}};
    if (cmd == "agent-busy") return {{"action", "agent_busy"}};
    if (cmd == "agent-done") return {{"action", "agent_done"}};
    if (cmd == "agent-idle") return {{"action", "agent_idle"}};
    if (cmd == "pane") return paneRequest(args.mid(1));
    if (cmd == "run") return runRequest(args.mid(1));
    if (cmd == "task") return taskRequest(args.mid(1));
    if (cmd == "queue") return queueRequest(args.mid(1));
    if (cmd == "ask" || cmd == "report") {
        if (args.size() < 2) throw CliError{cmd + " requires the text (or - to read it from stdin)"};
        return {{"action", "task_" + cmd}, {"text", textArg(args.mid(1))}};
    }
    if (cmd == "proof") {
        if (args.size() > 2 || (args.size() == 2 && args[1] != "-"))
            throw CliError{"proof reads its JSON on stdin: cortland-ctl proof < proof.json"};
        if (isatty(STDIN_FILENO))
            throw CliError{"proof reads its JSON on stdin, e.g. echo '{\"summary\": \"…\", \"parts\": [ … ]}' | "
                           "cortland-ctl proof (see cortland-ctl --help)"};
        QFile in;
        if (!in.open(stdin, QIODevice::ReadOnly)) throw CliError{"Couldn't read stdin"};
        const QByteArray json = in.read(1024 * 1024);
        proof::Proof p;
        QString error;
        if (!proof::parse(json, &p, &error)) throw CliError{"proof: " + error};
        // What can't be verified as sent: said once it's saved (it's still sent).
        proofHints() = proof::hints(p);
        QJsonObject body = proof::toJson(p);
        body.remove("atMs");
        return {{"action", "task_proof"}, {"proof", body}};
    }
    if (cmd == "send") {
        if (args.size() < 3) throw CliError{"send requires a pane and a message"};
        return {{"action", "pane_message"}, {"pane_id", args[1]}, {"text", args.mid(2).join(' ')}};
    }
    if (cmd == "verify") {
        QJsonObject r{{"action", "verify_run"}, {"wait", false}};
        for (int i = 1; i < args.size(); ++i) {
            if (args[i] == "--wait") {
                r["wait"] = true;
            } else if (args[i] == "--pane") {
                if (++i >= args.size()) throw CliError{"--pane requires a pane"};
                r["pane_id"] = args[i];
            } else {
                throw CliError{"verify supports only --pane <pane> and --wait"};
            }
        }
        // The pane this shell runs in, unless one is named.
        if (!r.contains("pane_id") && qEnvironmentVariableIsSet("CORTLAND_PANE_ID"))
            r["pane_id"] = qEnvironmentVariable("CORTLAND_PANE_ID");
        return r;
    }
    if (cmd == "wait") return waitRequest(args.mid(1));
    if (cmd == "worktree") return worktreeRequest(args.mid(1));
    if (cmd == "approval") return approvalRequest(args.mid(1));
    if (cmd == "extension") return extensionRequest(args.mid(1));
    throw CliError{"Unknown command: " + cmd};
}

[[noreturn]] void usage() {
    puts(R"(Usage: cortland-ctl <command>
  ping | new-tab [cwd] | open-diff <file>
  agent-ready | agent-busy | agent-done | agent-idle
  agent-list                                       fleet status for every agent pane as JSON
  agent-summary [pane]                             detailed status (title, repo, last message, question) as JSON
  status [--follow]                                agents working and needing you, as Waybar-style JSON
                                                   (one line; --follow prints a line per change)
  attention                                        raise Cortland on the next agent needing you
  <pane> is a pane id, a pane's name, or the title of a tab with one pane
  run [--name name] [--direction right|down] [--cwd dir] [--worktree branch] [--focus] -- command args...
                      start a worker beside this pane that reports back to it:
                      its exit is typed into this pane as <cortland from="name">…</cortland>
  send <pane> <message>                            type a message into an agent's pane, labeled
                                                   <cortland from="this pane">…</cortland>, then Enter
  wait children [--timeout ms] [--pane pane]       block until a worker started with run exits,
                                                   messages this pane, finishes a turn, or needs input
  task new <request, verbatim | -> [--title t]     start a task led by this pane; writes .cortland/tasks/<id>.md
  task spawn <task> [--role r] [--part text] [--done-when text] [--name n] [--direction d]
             [--cwd dir] [--worktree branch] [--brief | --no-brief] [--headless | --pane]
             -- command args...
                      start worker <task>.<n>; an agent (claude, codex, pi, …) gets Cortland's brief
                      as its prompt: the request verbatim, its part, and how to ask and report;
                      --headless starts it with no pane (listed in the Agents inbox; read, send,
                      ask, report and wait work the same), --pane overrides [tasks] headless_workers
  task status [task] | task note <task> <text> | task accept <worker> [message]
  task close <worker> [--force] | task done <task> [--summary text] [--force]
  queue add <spec | -> | --file spec.md [--title t] [--after q…[,q…]] [--after-mode accept|checks]
            [--worker command] [--done-when text] [--ready] [--fix-of q…]
                      add an item (experimental, [queue] enabled) to this repository's queue as a
                      draft (--ready: ready to start; never from an agent's pane); a --file with
                      stack: true and one "## " section per phase adds a stack
  queue propose <plan | -> | --file plan.md
                      propose a plan (one item, or stack: true) for the person to preview in the queue
                      panel: they choose workers, reviewers and how hands-off, then Add it; prints its id
                      (p…). Nothing is added until they do; a newer proposal from this pane replaces it
  queue proposal add <p…> [--mode check|signoff|overnight] [--worker cmd] [--review-by cmd]
                     [--review mode] [--after-mode accept|checks] [--unsandboxed] [--ready]
  queue proposal change <p…> [what to change] | queue proposal discard <p…>
                      yours, as the panel's Add, Change and Discard
  queue list [--state S] [--stack s…] [--json] | queue show <id>     items as JSON
  queue ready <id|stack> | accept <id> | send-back <id> <feedback> | retry <id> [--unsandboxed]
  queue decide <id>       while the agent reviews it: stop the reviewer, and the item is yours
  queue resume <id>       yours: an item in review or blocked whose worker's session is gone: its
                          worker again, in its own conversation, worktree and sandbox; it runs again
  queue allow <id> <path> after "sandbox denied": let this item's sandbox write <path>, and run it again
  queue verdict <id> accept|follow_ups|send_back|needs_you <text | ->
                          from the item's reviewer only: its one verdict, with a sign-off or feedback
  queue answer <id> <answer | ->   queue escalate <id> <why | ->
                          from the item's lead only (the pane that added it): answer its worker's
                          question, or hand it to the person (scope changes, product choices)
  queue draft <id> <answer | -> --why <text>   queue draft <id> --yours <why>
                          from the pane Cortland asked to draft (Ask an agent): your draft goes to the
                          person's answer box, not the worker; --yours: it's theirs to decide, and why
  queue overrule <id> <correction | ->
                          yours: correct the lead's answer; the worker gets it as a correction
  queue set-lead <id|stack> <pane | none>
                          yours: the stack's lead (its unfinished items too) is now that agent's pane
                          (not a task's worker or reviewer); none: its questions are yours
  queue drop <id|stack> [--remove-worktree] | queue start | stop | status
  queue order <id> <id>…  the panel order (what starts first), as drag to reorder writes it
  queue new               write a new spec from the template into the queue folder and print its
                          path; saved with changes, it becomes a draft
  queue … --repo <path>   any queue command, for that repository's queue instead of this folder's
                          (a worktree's is its main checkout's; a sandboxed pane only ever gets its own)
  ask <question | ->   report <report | ->           from a worker: to its lead, logged in the task file
  proof < proof.json                               show the work works, as JSON on stdin:
                      {"summary": "<one sentence: what was done>",
                       "parts": [{"asked": "<a part of the request, in the person's words>",
                                  "proof": "<how it is shown to work; "" if not proved>",
                                  "kind": "test|command|note|screenshot",
                                  "run": "<shell command>",       (run: only with kind command)
                                  "expect": {"exit": 0, "contains": ["<text>"], "lacks": ["<text>"]},
                                                                  (expect: only with run)
                                  "steps": [{"open": "/settings"}, {"type": "Ada", "into": "#name"},
                                            {"click": "text=Save"}, {"wait": "text=Saved"},
                                            {"reload": true}, {"expect": "#name", "value": "Ada"},
                                            {"expect": "#status", "text": "Saved"}, {"gone": ".error"},
                                            {"shot": "Settings saved"}]}],  (steps: only with kind screenshot)
                       "want": "card"}                 (want is optional: ask for a full card)
                      list every part of the request, including ones you couldn't prove.
                      Cortland runs each "run" itself in your checkout (as the checks run, and
                      in your sandbox if you have one), puts its real output on the card and
                      checks "expect" against it; for "steps", Cortland starts the site
                      ([proof] serve and url in .cortland/verify.toml), runs them in a headless
                      Chrome/Chromium/Brave/Edge, checks each expect/gone (a selector is CSS or
                      text=…; wait also takes milliseconds) and puts the screenshots on the card.
                      Each part is judged: verified (an expected result Cortland checked held),
                      seen but not checked (ran, nothing to check it against), the agent's word,
                      not proved, failed, or couldn't run. Only verified parts count: the card
                      says Works only when every part is, the checks passed and nothing in the
                      request's checklist is left out.
                      kept with the task's worker (or the pane), and Cortland decides how
                      loudly to show it: nothing, an inbox line, or a card
  pane list | current
  pane split <pane> [--direction right|down] [--name name] [--cwd dir] [--worktree branch] [--no-focus]
             [--sandbox] [--no-network] [--exec command args...]
                      --sandbox runs the new pane in a bwrap sandbox (Linux): read-write only in its
                      repository or worktree, with no access to the rest of your home;
                      --no-network also cuts it off from the network (implies --sandbox)
  pane sandbox-info [pane]                         whether a pane is sandboxed, and what's mounted in it
                                                   (read-write, read-only); this pane when none is named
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
  verify [--pane pane] [--wait]                    run this repository's checks ([verify] commands, or its
                                                   allowed .cortland/verify.toml) as after an agent's turn;
                                                   --wait prints the results as JSON and exits 1 if any failed
  approval list [--pane pane]                      pending edit approvals as JSON
  approval accept <id> [--remember file|folder|session]
  approval reject <id>                             accept or reject a pending edit approval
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
    auto runStream = [&] {
        return ipc::stream(r, [](const QByteArray& line) {
            fwrite(line.constData(), 1, size_t(line.size()), stdout);
            fflush(stdout);
        });
    };
    bool connected = runStream();
    // If cortlandd disconnected during a live takeover, retry once against the
    // new daemon after giving it a moment to rebind the control socket.
    if (connected) {
        for (int attempt = 0; attempt < 20; ++attempt) {
            ::usleep(100000);
            if (runStream()) break;
        }
    }
    if (!connected) fail("Cortland is not responding");
    return 0;
}

// One status line now; with --follow, another whenever it changes (woken by
// Cortland's events, and every few seconds for edits waiting for review).
// While Cortland isn't running it says so and keeps trying, so a bar's
// long-running module never has to be restarted.
int runStatus(const QStringList& args) {
    bool follow = false;
    for (const QString& a : args) {
        if (a == "--follow") follow = true;
        else fail("Unknown status option: " + a);
    }
    QByteArray last;
    const auto report = [&last] {
        const auto r = ipc::send({{"action", "status_summary"}});
        const bool running = r && r->value("ok").toBool();
        const QJsonObject line = barstatus::render(running ? r->value("result").toObject() : QJsonObject{}, running);
        const QByteArray out = QJsonDocument(line).toJson(QJsonDocument::Compact) + "\n";
        if (out != last) {
            fwrite(out.constData(), 1, size_t(out.size()), stdout);
            fflush(stdout);
            last = out;
        }
        return running;
    };
    if (!follow) {
        report();
        return 0;
    }
    while (true) {
        if (!report()) {
            ::sleep(3);
            continue;
        }
        ipc::waitForLine({{"action", "events"}, {"backlog", false}}, 3000, [](const QByteArray& line) {
            const QJsonObject e = QJsonDocument::fromJson(line).object();
            return !e.isEmpty() && e.value("type").toString() != "hello";
        });
    }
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
    auto outcome = ipc::waitForLine(r, timeout, [&](const QByteArray& line) {
        const QJsonObject e = QJsonDocument::fromJson(line).object();
        if (e.isEmpty() || e.value("type").toString() == "hello") return false;
        matched = line;
        return true;
    });
    if (outcome == ipc::WaitOutcome::Disconnected) {
        for (int attempt = 0; attempt < 20; ++attempt) {
            ::usleep(100000);
            outcome = ipc::waitForLine(r, timeout, [&](const QByteArray& line) {
                const QJsonObject e = QJsonDocument::fromJson(line).object();
                if (e.isEmpty() || e.value("type").toString() == "hello") return false;
                matched = line;
                return true;
            });
            if (outcome != ipc::WaitOutcome::Disconnected) break;
        }
    }
    if (outcome == ipc::WaitOutcome::TimedOut) return 1;
    if (outcome == ipc::WaitOutcome::Disconnected) fail("Cortland is not responding");
    fwrite(matched.constData(), 1, size_t(matched.size()), stdout);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    QStringList args;
    for (int i = 1; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
    if (args.isEmpty() || args[0] == "--help" || args[0] == "-h" || args[0] == "help") usage();
    if (args[0] == "events") return runEvents(args.mid(1));
    if (args[0] == "status") return runStatus(args.mid(1));
    if (args.size() >= 2 && args[0] == "wait" && args[1] == "event") return runWaitEvent(args.mid(2));

    QJsonObject request;
    try {
        request = makeRequest(args);
    } catch (const CliError& e) {
        fail(e.message);
    }
    auto response = ipc::send(request);
    const QString action = request.value("action").toString();
    const bool isWait = (action == "wait_children" || action == "wait_output" || action == "wait_agent_status");
    if (isWait && response && !response->value("ok").toBool() &&
        response->value("error").toString() == QLatin1String("cortlandd upgrading")) {
        // Retry once against the new daemon after live takeover rebinds cortland.sock.
        for (int attempt = 0; attempt < 25; ++attempt) {
            ::usleep(100000);
            response = ipc::send(request);
            if (response) break;
        }
    }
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
    } else if (a0 == "pane" && a1 == "sandbox-info") {
        printJson(result);
    } else if (a0 == "pane" && QStringList{"list", "current", "split", "focus", "rename"}.contains(a1)) {
        printJson(*response);
    } else if (a0 == "run") {
        const QJsonObject p = result.value("pane").toObject();
        QJsonObject out{{"pane_id", p.value("pane_id")}, {"short_id", p.value("short_id")}, {"state", "running"}};
        if (p.contains("name")) out["name"] = p.value("name");
        printLine(QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact)));
    } else if (a0 == "task" && a1 == "spawn") {
        const QJsonObject p = result.value("pane").toObject();
        QJsonObject out{{"worker", p.value("worker")}, {"pane_id", p.value("pane_id")}, {"short_id", p.value("short_id")}};
        if (p.contains("name")) out["name"] = p.value("name");
        if (p.value("headless").toBool()) out["headless"] = true;
        printLine(QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact)));
    } else if (a0 == "task" && (a1 == "new" || a1 == "status" || a1 == "accept" || a1 == "done")) {
        printJson(result);
    } else if (a0 == "wait" && a1 == "children") {
        printJson(result.value("events").isArray() ? result.value("events") : QJsonValue(QJsonArray()));
        if (!result.value("matched").toBool()) return 1;
    } else if (a0 == "wait" && (a1 == "agent-status" || a1 == "output")) {
        if (!result.value("matched").toBool()) return 1;
    } else if (a0 == "agent-list" || a0 == "agent-summary") {
        printJson(result.value("agents").isArray() ? result.value("agents") : QJsonValue(QJsonArray()));
    } else if (a0 == "worktree" && a1 == "list") {
        printJson(result.value("worktrees").isArray() ? result.value("worktrees") : QJsonValue(QJsonArray()));
    } else if (a0 == "worktree" && a1 == "prune") {
        const QString text = result.value("text").toString();
        if (!text.isEmpty()) printLine(text);
    } else if (a0 == "queue") {
        if (a1 == "list") printJson(result.value("items").isArray() ? result.value("items") : QJsonValue(QJsonArray()));
        else if (a1 == "new") printLine(result.value("file").toString());
        else if (a1 == "show") printJson(result.value("item"));
        else printJson(result);
        if (result.contains("errors"))
            for (const QJsonValue& e : result.value("errors").toArray()) warn(e.toString());
        if (result.contains("note")) warn(result.value("note").toString());
    } else if (a0 == "proof") {
        printLine(result.contains("task") ? QStringLiteral("Proof saved with task %1.").arg(result.value("task").toString())
                                          : QStringLiteral("Proof saved."));
        if (const int n = result.value("commands").toInt(); n > 0)
            printLine(n == 1 ? QStringLiteral("Cortland is running its command; the output goes on the card.")
                             : QStringLiteral("Cortland is running its %1 commands; the output goes on the card.").arg(n));
        if (const int n = result.value("screenshots").toInt(); n > 0)
            printLine(n == 1 ? QStringLiteral("Cortland is taking its screenshots; they go on the card.")
                             : QStringLiteral("Cortland is taking the screenshots for its %1 parts; they go on the card.").arg(n));
        if (const QString why = result.value("screenshotsNote").toString(); !why.isEmpty())
            warn(QStringLiteral("No screenshots: %1").arg(why));
        if (const int skipped = result.value("skipped").toInt(); skipped > 0)
            warn(QStringLiteral("%1 command(s) over the limit of %2 won't run, and their parts count as unproven")
                     .arg(skipped)
                     .arg(result.value("maxCommands").toInt()));
        if (!proofHints().isEmpty()) {
            printLine(QStringLiteral("Not verifiable as sent (shown on the card, but not counted as verified):"));
            for (const QString& h : proofHints()) printLine(QStringLiteral("  - ") + h);
        }
    } else if (a0 == "ask" || a0 == "report") {
        // Say it went, so a worker doesn't send its report again.
        const bool delivered = result.value("delivered").toBool();
        const bool queued = result.value("queued").toBool();
        if (delivered || queued) {
            printLine(a0 == "ask" ? QStringLiteral("Sent to the lead. The answer arrives in your input.")
                                  : QStringLiteral("Sent to the lead."));
            // The queued note, or the queue runner's ("Cortland's queue has your report…").
            if (queued || result.contains("note")) warn(result.value("note").toString());
        } else {
            printLine(QStringLiteral("Saved in the task file."));
            warn(QStringLiteral("The lead's pane is gone: the message is only in the task file"));
        }
    } else if (a0 == "verify") {
        printJson(result);
        if (result.value("failed").toInt() > 0) return 1;
    } else if (a0 == "approval" && a1 == "list") {
        printJson(result.value("approvals").isArray() ? result.value("approvals") : QJsonValue(QJsonArray()));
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
