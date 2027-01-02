// cortland-ctl: drive Cortland from scripts and agents over its control
// socket. Same commands, arguments, output, and exit codes as the macOS
// helper (docs/protocol.md).

#include "../src/buildid.h"
#include "../src/pathutil.h"
#include "../src/proof.h"
#include "../src/proofask.h"
#include "../src/queuenext.h"
#include "../src/queueexplain.h"
#include "barstatus.h"
#include "ipcclient.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStringDecoder>
#include <QStringList>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <sys/stat.h>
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

// `proof`: the file in a checkout its JSON came from, if it did; said with the
// reply, so the agent deletes it.
QString& proofFile() {
    static QString file;
    return file;
}

// The regular file stdin was redirected from, when it's in a repository and not
// in the pane's proof folder; empty for a pipe, or a shell's here-document
// (deleted before it's read).
QString checkoutFileOnStdin() {
    struct stat st {};
    if (::fstat(STDIN_FILENO, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink == 0) return {};
    const QString file = QFileInfo(QStringLiteral("/proc/self/fd/0")).canonicalFilePath();
    if (file.isEmpty()) return {};
    // Whatever $CORTLAND_PROOF_DIR says: Cortland's folders are never in a repository.
    for (QString dir = QFileInfo(file).path();; dir = QFileInfo(dir).path()) {
        if (QFileInfo::exists(QDir(dir).filePath(QStringLiteral(".git")))) return file;
        if (dir == QLatin1String("/")) return {};
    }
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

[[noreturn]] void usage(int code = 1);

bool isHelp(const QString& arg) { return arg == "--help" || arg == "-h"; }

// The text of a command that sends or saves it. Only --help or -h is someone
// asking how the command works: prints the help and exits, sending nothing.
QString messageText(const QStringList& words) {
    if (words.size() == 1 && isHelp(words.first())) usage(0);
    return words.join(' ');
}

// That text, or stdin's when it's a single "-" (for long or multi-line text
// that's awkward to quote), which is taken as it is, whatever it says.
QString textArg(const QStringList& words) {
    if (words.size() == 1 && words.first() == "-") {
        QFile in;
        if (!in.open(stdin, QIODevice::ReadOnly)) throw CliError{"Couldn't read stdin"};
        return QString::fromUtf8(in.readAll());
    }
    return messageText(words);
}

// For a command that refuses options it doesn't know: --help is its text when
// it's all there is, and an unknown option among other words.
void refuseHelpAmongWords(const QStringList& words, const QString& command) {
    if (words.size() > 1 && words.contains("--help")) throw CliError{"Unknown " + command + " option: --help"};
}

// `--claims <file | ->` out of a report's or verdict's words, into the
// request: the list is sent as it is, and cortlandd says what's wrong with it.
// One that can't be read is left out and said so here: the text still goes.
void takeClaims(QStringList& words, QJsonObject& r) {
    const qsizetype at = words.indexOf(QStringLiteral("--claims"));
    if (at < 0) return;
    const QString path = words.value(at + 1);
    words.remove(at, std::min<qsizetype>(2, words.size() - at));
    constexpr qint64 kMost = 64 * 1024;
    QString why;
    QFile in(path == "-" ? QString() : expandTilde(path));
    if (path.isEmpty()) why = QStringLiteral("--claims needs a file, or - for stdin");
    else if (path == "-" && words == QStringList{"-"}) why = QStringLiteral("the text and the list can't both come from stdin");
    else if (path == "-" ? !in.open(stdin, QIODevice::ReadOnly) : !in.open(QIODevice::ReadOnly))
        why = QStringLiteral("couldn't read %1: %2").arg(path, in.errorString());
    const QByteArray json = why.isEmpty() ? in.read(kMost + 1) : QByteArray();
    if (json.size() > kMost) why = QStringLiteral("it's over 64 KiB");
    if (why.isEmpty()) r["claims"] = QString::fromUtf8(json);
    else warn(QStringLiteral("The --claims list isn't sent: %1").arg(why));
}

// What cortlandd made of that list, after the text went.
void sayClaims(const QJsonObject& request, const QJsonObject& result) {
    if (!request.contains("claims")) return;
    if (!result.contains("claims")) warn("The --claims list wasn't taken: the running Cortland doesn't know it");
    else if (result.contains("claims_note")) warn(result.value("claims_note").toString());
}

QJsonObject taskRequest(const QStringList& args) {
    const QString sub = args.value(0);
    // Asked before the id, too.
    if ((sub == "note" || sub == "accept") && args.size() == 2 && isHelp(args[1])) usage(0);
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
        return {{"action", "task_accept"}, {"pane_id", args[1]}, {"text", messageText(args.mid(2))}};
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
    // Asked before the id, too.
    static const QStringList kTakesText{"send-back", "verdict", "answer", "escalate", "draft", "overrule"};
    if (kTakesText.contains(sub) && args.size() == 2 && isHelp(args[1])) usage(0);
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
            } else if (a == "--paths") {
                QJsonArray paths = r.value("paths").toArray();
                for (const QString& p : value().split(',', Qt::SkipEmptyParts)) paths << p.trimmed();
                r["paths"] = paths;
            } else if (a == "--worker") {
                r["worker"] = value();
            } else if (a == "--done-when") {
                r["done_when"] = value();
            } else if (a == "--fix-of") {
                r["fix_of"] = value();
            } else if (a == "--test") {
                // One, or several with commas, as --paths; given again, more.
                QJsonArray tests = r.value("tests").toArray();
                for (const QString& t : value().split(',', Qt::SkipEmptyParts)) tests << t.trimmed();
                r["tests"] = tests;
            } else if (a == "--distinct" || a == "--uncertain") {
                r[a.mid(2)] = value();
            } else if (a == "--check") {
                r["check"] = true;
            } else if (a == "--ready") {
                r["ready"] = true;
            } else if (a.startsWith("--") && a != "--help") {
                throw CliError{"Unknown queue add option: " + a};
            } else {
                words << a;
            }
        }
        refuseHelpAmongWords(words, "queue add");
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
            } else if (a.startsWith("--") && a != "--help") {
                throw CliError{"Unknown queue propose option: " + a + " (the plan's fields go in its front matter)"};
            } else {
                words << a;
            }
        }
        refuseHelpAmongWords(words, "queue propose");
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
        if (verb == "change" && args.size() == 3 && isHelp(args[2])) usage(0);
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
        // Every repository with open work, whichever this folder is in.
        if (args.contains("--all")) {
            for (const QString& a : args.mid(1))
                if (a != "--all" && a != "--json") throw CliError{"queue list --all supports only --json"};
            if (r.contains("repo")) throw CliError{"queue list takes --repo or --all, not both"};
            return {{"action", "queue_overview"}};
        }
        r["action"] = "queue_list";
        for (int i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") continue;
            if (args[i] == "--refresh") {
                r["refresh"] = true;
            } else if ((args[i] == "--state" || args[i] == "--stack") && i + 1 < args.size()) {
                const QString key = args[i].mid(2);
                r[key] = args[++i];
            } else {
                throw CliError{"queue list supports only --state S, --stack s…, --refresh, --json and --all"};
            }
        }
        return r;
    }
    // The next step for each stack's (or loose item's) accepted work, from
    // its integration view (docs/queue.md, "The next step"): text, or with
    // --json the views, each with its `next`. A stack id or an item id (its
    // stack's or loose item's) narrows it to that one.
    if (sub == "integration") {
        r["action"] = "queue_list";
        for (int i = 1; i < args.size(); ++i) {
            const QString a = args[i];
            if (a == "--json") continue;
            if (a == "--refresh") {
                r["refresh"] = true;
            } else if (!a.startsWith("--") && !r.contains("id") && !r.contains("stack")) {
                if (a.startsWith('q')) {
                    r["action"] = "queue_show";
                    r["id"] = a;
                } else {
                    r["stack"] = a;
                }
            } else {
                throw CliError{"queue integration supports only [stack or item id], --refresh and --json"};
            }
        }
        return r;
    }
    // Whether every accepted revision reached origin's default branch
    // (docs/queue.md, "Landed work"). Reads only.
    if (sub == "audit") {
        r["action"] = "queue_audit";
        for (int i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") continue;
            if (args[i].startsWith("--") || r.contains("id")) throw CliError{"queue audit supports only [stack or item id] and --json"};
            r["id"] = args[i];
        }
        return r;
    }
    // The accepted work's checks combined with its target as it is now
    // (docs/queue.md, "Merge readiness"). Publishes and merges nothing.
    if (sub == "check-merge") {
        r["action"] = "queue_merge_check";
        needId("a stack or item id");
        for (int i = 2; i < args.size(); ++i) {
            if (args[i] == "--wait") r["wait"] = true;
            else if (args[i] == "--cancel") r["cancel"] = true;
            else throw CliError{"queue check-merge supports only --wait and --cancel"};
        }
        if (r.contains("wait") && r.contains("cancel")) throw CliError{"queue check-merge takes --wait or --cancel, not both"};
        return r;
    }
    // What else in the queue touches the same files (docs/queue.md,
    // "Overlapping work"): every open item's, or one's.
    if (sub == "overlap") {
        r["action"] = "queue_list";
        for (int i = 1; i < args.size(); ++i) {
            if (args[i] == "--json") continue;
            if (args[i].startsWith("--") || r.contains("id")) throw CliError{"queue overlap supports only [item id] and --json"};
            r["action"] = "queue_show";
            r["id"] = args[i];
        }
        return r;
    }
    if (sub == "show") {
        r["action"] = "queue_show";
        needId("an item id");
        for (int i = 2; i < args.size(); ++i) {
            if (args[i] == "--refresh") r["refresh"] = true;
            else throw CliError{"queue show supports only --refresh"};
        }
        return r;
    }
    // Why its checks came to what they did, and what to do next: the same
    // checks_explain the queue panel shows (queueexplain.h), as text, or
    // with --json the object itself.
    if (sub == "why") {
        r["action"] = "queue_show";
        needId("an item id");
        for (int i = 2; i < args.size(); ++i)
            if (args[i] != "--json") throw CliError{"queue why supports only --json"};
        return r;
    }
    if (sub == "recheck") {
        r["action"] = "queue_recheck";
        needId("an item id");
        if (args.size() > 2) throw CliError{"queue recheck takes one id"};
        return r;
    }
    // Update onto its base branch and recheck: only what `queue why` offers,
    // with the commits it showed (--expect-head, --expect-onto); without
    // them, those it shows now, read first.
    if (sub == "update") {
        r["action"] = "queue_update_base";
        needId("an item id");
        for (int i = 2; i < args.size(); ++i) {
            if ((args[i] == "--expect-head" || args[i] == "--expect-onto") && i + 1 < args.size()) {
                const QString key = args[i] == "--expect-head" ? QStringLiteral("expect_head") : QStringLiteral("expect_onto");
                r[key] = args[i + 1];
                ++i;
            } else
                throw CliError{"queue update supports only --expect-head <commit> and --expect-onto <commit>"};
        }
        if (!r.contains("expect_head") || !r.contains("expect_onto")) {
            QJsonObject show{{"action", "queue_show"}, {"id", r.value("id")}, {"cwd", r.value("cwd")}};
            if (r.contains("repo")) show["repo"] = r.value("repo");
            const auto res = ipc::send(show);
            if (!res || !res->value("ok").toBool())
                throw CliError{res ? res->value("error").toString() : QStringLiteral("Cortland is not responding")};
            const QJsonObject e =
                res->value("result").toObject().value("item").toObject().value("checks_explain").toObject();
            const QJsonObject u = e.value("update").toObject();
            if (!u.value("offered").toBool())
                throw CliError{QStringLiteral("No update is offered for %1: %2 (cortland-ctl queue why %1)")
                                   .arg(r.value("id").toString(), e.value("headline").toString())};
            if (!u.value("enabled").toBool())
                throw CliError{QStringLiteral("%1 can't be updated now: %2").arg(r.value("id").toString(), u.value("why_not").toString())};
            if (!r.contains("expect_head")) r["expect_head"] = u.value("expect_head");
            if (!r.contains("expect_onto")) r["expect_onto"] = u.value("expect_onto");
        }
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
    // --for <key>: the item's lead's, on a verdict it was sent, as that
    // message gives it; without it accept and send-back are the person's.
    auto verdictKey = [&](const char* what) {
        if (args.value(2) != "--for") return;
        if (args.size() < 5) throw CliError{QStringLiteral("queue %1 --for takes the verdict's key, then %2").arg(sub, QLatin1String(what))};
        r["for"] = args[3];
        args.remove(2, 2);
    };
    if (sub == "accept" && args.value(2) == "--for") {
        r["action"] = "queue_accept";
        needId("an item id");
        verdictKey("why it's done");
        r["text"] = textArg(args.mid(2));
        return r;
    }
    if (sub == "ready" || sub == "accept" || sub == "decide" || sub == "resume" || sub == "unready") {
        r["action"] = "queue_" + sub;
        needId(sub == "ready" ? "an item or stack id" : "an item id");
        if (args.size() > 2) throw CliError{"queue " + sub + " takes one id"};
        return r;
    }
    if (sub == "send-back") {
        r["action"] = "queue_send_back";
        needId("an item id and your feedback");
        verdictKey("your feedback");
        if (args.size() < 3) throw CliError{"queue send-back requires your feedback (or - to read it from stdin)"};
        r["text"] = textArg(args.mid(2));
        return r;
    }
    if (sub == "verdict") {
        // The item's reviewer's, from its pane: accept | follow_ups | send_back | needs_you.
        r["action"] = "queue_verdict";
        needId("an item id, a verdict and its text");
        if (args.size() == 3 && isHelp(args[2])) usage(0);
        if (args.size() < 4)
            throw CliError{"queue verdict requires the verdict (accept | follow_ups | send_back | needs_you) and its "
                           "text (or - to read it from stdin)"};
        r["verdict"] = args[2];
        QStringList words = args.mid(3);
        takeClaims(words, r);
        if (words.isEmpty()) throw CliError{"queue verdict requires its text, besides --claims"};
        r["text"] = textArg(words);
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
        // --for <key>: the question it replies to, as the lead was given it.
        if (args.value(2) == "--for") {
            if (args.size() < 5) throw CliError{"queue " + sub + " --for takes the question's key, then the text"};
            r["for"] = args[3];
            args.remove(2, 2);
        }
        if (sub == "answer") {
            r["text"] = textArg(args.mid(2));
            return r;
        }
        // --reply: what the lead proposes the person sends, apart from why.
        QStringList why;
        for (int i = 2; i < args.size(); ++i) {
            if (args[i] != "--reply") {
                why << args[i];
                continue;
            }
            if (i + 1 >= args.size() || r.contains("reply"))
                throw CliError{"queue escalate takes one --reply <text>, the reply you propose the person sends"};
            r["reply"] = args[++i];
        }
        if (why.isEmpty()) throw CliError{"queue escalate requires why it's the person's to decide, besides --reply"};
        r["text"] = textArg(why);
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
            } else if (args[i].startsWith("--") && args[i] != "--help") {
                throw CliError{"queue draft supports only --why <text> and --yours <text>"};
            } else {
                answer << args[i];
            }
        }
        refuseHelpAmongWords(answer, "queue draft");
        if (!answer.isEmpty()) r["text"] = textArg(answer);
        else if (isHelp(r.value("yours").toString())) usage(0);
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
    throw CliError{"queue requires a subcommand: add | propose | proposal | list | show | why | recheck | update | ready | accept | send-back | decide | retry | "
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
        QJsonObject r{{"action", "task_" + cmd}};
        QStringList words = args.mid(1);
        if (cmd == "report") takeClaims(words, r);
        if (words.isEmpty()) throw CliError{"report requires the text, besides --claims"};
        r["text"] = textArg(words);
        return r;
    }
    if (cmd == "proof") {
        if (args.size() > 2 || (args.size() == 2 && args[1] != "-"))
            throw CliError{"proof takes no arguments. " + proof::inputNote()};
        if (isatty(STDIN_FILENO))
            throw CliError{"proof reads its JSON on stdin, e.g. echo '{\"summary\": \"…\", \"parts\": [ … ]}' | "
                           "cortland-ctl proof (see cortland-ctl --help). " + proof::inputNote()};
        proofFile() = checkoutFileOnStdin();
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
        // Its own text too, for the person to read as it was written: with its
        // byte order mark, if it has one, which QString::fromUtf8 would drop.
        QStringDecoder decode(QStringDecoder::Utf8, QStringDecoder::Flag::ConvertInitialBom);
        const QString sent = decode(json);
        return {{"action", "task_proof"}, {"proof", body}, {"sent", sent}};
    }
    if (cmd == "send") {
        if (args.size() == 2 && isHelp(args[1])) usage(0);
        if (args.size() < 3) throw CliError{"send requires a pane and a message"};
        return {{"action", "pane_message"}, {"pane_id", args[1]}, {"text", messageText(args.mid(2))}};
    }
    if (cmd == "verify") {
        QJsonObject r{{"action", "verify_run"}, {"wait", false}};
        for (int i = 1; i < args.size(); ++i) {
            if (args[i] == "--wait") {
                r["wait"] = true;
            } else if (args[i] == "--full") {
                r["full"] = true;
            } else if (args[i] == "--pane") {
                if (++i >= args.size()) throw CliError{"--pane requires a pane"};
                r["pane_id"] = args[i];
            } else {
                throw CliError{"verify supports only --pane <pane>, --full and --wait"};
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

[[noreturn]] void usage(int code) {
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
                      its exit is typed into this pane as <cortland from="name">…</cortland>,
                      or returned by wait children when this pane is waiting
  send <pane> <message>                            type a message into an agent's pane, labeled
                                                   <cortland from="this pane">…</cortland>, then Enter
                                                   (prints why, when it has to wait to be typed)
  wait children [--timeout ms] [--pane pane]       block until a worker started with run exits,
                                                   messages this pane, finishes a turn, or needs input;
                                                   prints what it said, which isn't typed here as well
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
  queue add <spec | -> | --file spec.md [--title t] [--after q…[,q…]] [--after-mode accept|checks|merged]
            [--paths file[,folder…]] [--worker command] [--done-when text] [--ready]
            [--fix-of q… [--test name[,name…]] [--distinct why | --uncertain why] [--check]]
                      add an item (experimental, [queue] enabled) to this repository's queue as a
                      draft (--ready: ready to start; never from an agent's pane); a --file with
                      stack: true and one "## " section per phase adds a stack;
                      --after-mode: start once what it's after is accepted (the default), has passed
                      its checks, or is merged: the default branch has its accepted commit;
                      --paths: what it plans to change, from the repository's top folder (queue overlap);
                      --fix-of: a fix for that item, first compared with the queue's items and the default
                      branch by its failing tests (--test; else those its spec names). One an agent adds that
                      may be known already isn't added: it prints what has it, and what to do. --distinct:
                      why it's another problem; --uncertain: why you can't tell; each names the items found,
                      and is kept in the draft. --check: compare only, as JSON; adds nothing
  queue propose <plan | -> | --file plan.md
                      propose a plan (one item, or stack: true) for the person to preview in the queue
                      panel: they choose workers, reviewers and how hands-off, then Add it; prints its id
                      (p…). Nothing is added until they do; a newer proposal from this pane replaces it
  queue proposal add <p…> [--mode check|signoff|overnight] [--worker cmd] [--review-by cmd]
                     [--review mode] [--after-mode accept|checks|merged] [--unsandboxed] [--ready]
  queue proposal change <p…> [what to change] | queue proposal discard <p…>
                      yours, as the panel's Add, Change and Discard
  queue list [--state S] [--stack s…] [--refresh] [--json] | queue show <id> [--refresh]
                      items as JSON, with each stack's integration (what's on its PR or merged);
                      --refresh asks origin and GitHub first
  queue list --all [--json]
                      every repository with open work: its runner, what needs you, and each open
                      item's step, phase and PR as last known. Not from a sandboxed pane or a
                      queue worker's
  queue integration [stack|id] [--refresh] [--json]
                      what each stack's (or loose item's) accepted work still needs: its PR,
                      what remains, why, and the one next step (text; --json: the views
                      with their `next`)
  queue audit [stack|id] [--json]
                      whether every accepted revision (dismissed and past work too) reached origin's
                      default branch, at the commit it's at now; what hasn't or can't be verified, why,
                      and what to do. Asks origin and GitHub; fetches, pushes and merges nothing.
                      Exit 1 unless all clear: everything accepted landed and nothing is unresolved
  queue check-merge <stack|id> [--wait] | queue check-merge <stack|id> --cancel
                      yours: run the checks on its accepted commit combined with its target (main) as
                      both are now, in a checkout of their own; only a pass makes it ready to merge, and
                      only until either moves. Moves no branch, pushes and merges nothing. --wait: until
                      they end, saying each step as it starts; exit 1 unless it's ready. Conflicts: queue integration names the files
  queue overlap [id] [--json]
                      which open items plan or make changes to the same files with no order
                      between them, and what to do about it. Advice: it never holds an item back
  queue why <id> [--json] why its checks came to what they did (wait and run time, each failure's class,
                      the attempt) and what to do next: what the queue panel says
  queue recheck <id>      in review: run its checks again as its worktree is (clean only)
  queue update <id> [--expect-head <commit> --expect-onto <commit>]
                      when queue why offers it: update its branch onto its base branch (rebase, nothing
                      uncommitted, stopped with nothing changed on a conflict or if either moved), then recheck
  queue ready <id|stack> | accept <id> | send-back <id> <feedback> | retry <id> [--unsandboxed]
  queue unready <id>      yours: Move to draft. A ready item that hasn't started (no worker, worktree or
                          launch under way) goes back to draft and waits; the runner and the rest go
                          on. queue ready <id> lets it run again. Refused, with why, once it's starting
  queue decide <id>       while the agent reviews it: stop the reviewer, and the item is yours
  queue resume <id>       yours: an item in review or blocked whose worker's session is gone: its
                          worker again, in its own conversation, worktree and sandbox; it runs again
  queue allow <id> <path> after "sandbox denied": let this item's sandbox write <path>, and run it again
  queue verdict <id> accept|follow_ups|send_back|needs_you <text | -> [--claims <file | ->]
                          from the item's reviewer only: its one verdict, with a sign-off or feedback;
                          --claims: what it ran, as report takes it
  queue answer <id> [--for <key>] <answer | ->
  queue escalate <id> [--for <key>] <why | -> [--reply <text>]
                          from the item's lead only (the pane that added it): answer its worker's
                          question, or hand it to the person (scope changes, product choices);
                          --reply: the reply you propose, which they edit and send themselves;
                          --for: the question it's for, as the question's message gives it
  queue send-back <id> --for <key> <feedback | ->   queue accept <id> --for <key> <why | ->
                          from the item's lead only: decide a verdict it was sent (or queue escalate it,
                          --reply the feedback you propose); accept only if the person let an agent accept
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
  ask <question | ->   report <report | -> [--claims <file | ->]
                                                   from a worker: to its lead, logged in the task file;
                      --claims (a queue item's worker): what it ran or looked at, as JSON, at most 5
                      claims and 3 gaps, a line each (120 characters); file: in the evidence folder.
                      What's wrong in it is said and left out; the report goes in all the same:
                      {"claims": [{"what": "bin/test daemon", "result": "674 passed", "file": "daemon.txt"}],
                       "not_shown": ["the new failure message was never seen failing"]}
  … | proof                                        show the work works, as JSON on stdin
                      (if you need a file, put it in $CORTLAND_PROOF_DIR, never in the checkout):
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
  verify [--pane pane] [--full] [--wait]           run this repository's checks ([verify] commands, or its
                                                   allowed .cortland/verify.toml) as after an agent's turn;
                                                   --wait prints the results as JSON and exits 1 if any failed;
                                                   --full runs every check where a queue item's change would
                                                   run only its verify.toml `narrow` one
  approval list [--pane pane]                      pending edit approvals as JSON
  approval accept <id> [--remember file|folder|session]
  approval reject <id>                             accept or reject a pending edit approval
  events [--follow] [--pane pane] [--type agent_state|command|diff]
                      stream events as JSONL; replays current pane state on connect
  extension validate <folder> | install <url> | update <id>
  --help or -h as all the text of a command that sends or saves it prints this, and sends nothing;
  where the text can be -, that sends what's on stdin, whatever it says)");
    exit(code);
}

// `events` answers {"ok":false,"error":…} in place of the stream when it
// refuses (too many subscribers, no such pane): that's no event.
void failIfRefused(const QJsonObject& line) {
    if (!line.contains("ok") || line.value("ok").toBool()) return;
    const QString error = line.value("error").toString();
    fail(error.isEmpty() ? QStringLiteral("Cortland rejected the request") : error);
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
            failIfRefused(QJsonDocument::fromJson(line).object());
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
        // An event wakes us to refresh at once. A refusal ({"ok":false}, say
        // too many subscribers) or a dropped connection would come back at
        // once too, so wait before trying again rather than spin.
        bool refused = false;
        const auto outcome =
            ipc::waitForLine({{"action", "events"}, {"backlog", false}}, 3000, [&refused](const QByteArray& line) {
                const QJsonObject e = QJsonDocument::fromJson(line).object();
                if (e.contains("ok") && !e.value("ok").toBool()) refused = true;
                return !e.isEmpty() && e.value("type").toString() != "hello";
            });
        if (refused || outcome == ipc::WaitOutcome::Disconnected) ::sleep(3);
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
    const auto match = [&](const QByteArray& line) {
        const QJsonObject e = QJsonDocument::fromJson(line).object();
        failIfRefused(e);
        if (e.isEmpty() || e.value("type").toString() == "hello") return false;
        matched = line;
        return true;
    };
    auto outcome = ipc::waitForLine(r, timeout, match);
    if (outcome == ipc::WaitOutcome::Disconnected) {
        for (int attempt = 0; attempt < 20; ++attempt) {
            ::usleep(100000);
            outcome = ipc::waitForLine(r, timeout, match);
            if (outcome != ipc::WaitOutcome::Disconnected) break;
        }
    }
    if (outcome == ipc::WaitOutcome::TimedOut) return 1;
    if (outcome == ipc::WaitOutcome::Disconnected) fail("Cortland is not responding");
    fwrite(matched.constData(), 1, size_t(matched.size()), stdout);
    return 0;
}

// queue check-merge --wait: answered once the checks end. Meanwhile each
// step is said as it starts, as cortlandd's queue_merge_output says it
// (asked a few times a second; a step shorter than that may go unsaid).
// What the steps print isn't streamed here: the drawer's Show output has it.
std::optional<QJsonObject> sendSayingSteps(const QJsonObject& request) {
    std::optional<QJsonObject> response;
    std::atomic<bool> done{false};
    std::thread waiting([&] {
        response = ipc::send(request);
        done = true;
    });
    QJsonObject ask{{"action", "queue_merge_output"}, {"id", request.value("id")}, {"cwd", request.value("cwd")}};
    if (request.contains("repo")) ask["repo"] = request.value("repo");
    QString said;
    while (!done) {
        for (int i = 0; i < 3 && !done; ++i) ::usleep(100000);
        if (done) break;
        const auto r = ipc::send(ask);
        if (!r || !r->value("ok").toBool()) continue;
        const QJsonObject o = r->value("result").toObject();
        if (!o.value("running").toBool() || done) continue;
        const QString key = o.value("head").toString() + QLatin1Char(':') + QString::number(o.value("step_index").toInt());
        if (key == said) continue;
        said = key;
        const QString name = o.value("step").toString();
        printLine(QStringLiteral("Step %1 of %2: %3")
                      .arg(o.value("step_index").toInt())
                      .arg(o.value("steps").toInt())
                      .arg(name.isEmpty() ? QStringLiteral("check %1").arg(o.value("step_index").toInt()) : name));
        fflush(stdout);
    }
    waiting.join();
    return response;
}

} // namespace

// The proof folder Cortland gave the pane this runs in, for Codex's wrapper and
// shims: they let Codex write there, so it's Cortland's answer rather than the
// environment's, and nothing when the folder is gone or has been replaced by a
// link. Bounded, as Codex's start waits for it.
int runProofDir() {
    QJsonObject reply;
    ipc::waitForLine({{"action", "pane_proof_dir"}}, 2000, [&](const QByteArray& line) {
        reply = QJsonDocument::fromJson(line).object();
        return true;
    });
    if (!reply.value("ok").toBool()) fail(reply.value("error").toString(QStringLiteral("Cortland is not responding")));
    const QString dir = reply.value("result").toObject().value("path").toString();
    const QFileInfo info(dir);
    if (dir.isEmpty() || !info.isDir() || info.canonicalFilePath() != dir || info.ownerId() != ::getuid())
        fail(QStringLiteral("The pane's proof folder is gone or has been replaced: ") + dir);
    printLine(dir);
    return 0;
}

int main(int argc, char** argv) {
    QStringList args;
    for (int i = 1; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
    if (args.isEmpty() || args[0] == "--help" || args[0] == "-h" || args[0] == "help") usage();
    if (args[0] == "events") return runEvents(args.mid(1));
    if (args[0] == "status") return runStatus(args.mid(1));
    if (args[0] == "proof-dir" && args.size() == 1) return runProofDir();
    if (args.size() >= 2 && args[0] == "wait" && args[1] == "event") return runWaitEvent(args.mid(2));

    QJsonObject request;
    try {
        request = makeRequest(args);
    } catch (const CliError& e) {
        fail(e.message);
    }
    const QString action = request.value("action").toString();
    auto response = action == "queue_merge_check" && request.value("wait").toBool() ? sendSayingSteps(request)
                                                                                     : ipc::send(request);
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
        QString error = response->value("error").toString();
        // An action this cortland-ctl knows and the running Cortland doesn't:
        // it's older (cortland-ctl was installed over it, still running).
        if (error.startsWith(QLatin1String("Unknown command: "))) {
            const auto pong = ipc::send({{"action", "ping"}});
            const QString running =
                pong ? pong->value("result").toObject().value("build_id").toString() : QString();
            const QString own = cortlandd::compiledBuildId();
            if (const QString stale = ipc::staleServerError(error, running, own); !stale.isEmpty()) error = stale;
        }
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
    } else if (a0 == "send") {
        // Not typed yet: said, so nobody takes it for lost and sends it twice.
        if (result.value("held").toBool())
            printLine(QStringLiteral("Waiting: %1. Don't send it again.").arg(result.value("why").toString()));
        else if (const QString note = result.value("note").toString(); !note.isEmpty())
            printLine(note);
    } else if (a0 == "worktree" && a1 == "list") {
        printJson(result.value("worktrees").isArray() ? result.value("worktrees") : QJsonValue(QJsonArray()));
    } else if (a0 == "worktree" && a1 == "prune") {
        const QString text = result.value("text").toString();
        if (!text.isEmpty()) printLine(text);
    } else if (a0 == "queue") {
        if (a1 == "integration") {
            QJsonArray views = result.contains("item")
                                   ? (result.value("item").toObject().contains("integration")
                                          ? QJsonArray{result.value("item").toObject().value("integration")}
                                          : QJsonArray())
                                   : result.value("integration").toArray();
            // Whether cortlandd has gh: without it, Open PR and Push to PR can't run.
            QJsonObject st{{"action", "queue_status"}, {"cwd", request.value("cwd")}};
            if (request.contains("repo")) st["repo"] = request.value("repo");
            const auto status = ipc::send(st);
            const bool gh = !status || status->value("result").toObject().value("gh").toBool(true);
            if (args.contains("--json")) {
                for (qsizetype i = 0; i < views.size(); ++i) {
                    QJsonObject v = views[i].toObject();
                    v["next"] = queue::nextStep(v, gh);
                    views[i] = v;
                }
                printJson(views);
            } else if (views.isEmpty()) {
                printLine(QStringLiteral("Nothing accepted to publish yet."));
            } else {
                QString text;
                for (const QJsonValue& v : views) text += (text.isEmpty() ? QString() : QStringLiteral("\n")) +
                                                          queue::integrationText(v.toObject(), gh);
                fputs(text.toUtf8().constData(), stdout);
            }
        } else if (a1 == "audit") {
            if (args.contains("--json")) printJson(result);
            else fputs(queue::auditText(result).toUtf8().constData(), stdout);
            if (!result.value("all_clear").toBool()) return 1;
        } else if (a1 == "overlap") {
            const QJsonArray items = result.contains("item") ? QJsonArray{result.value("item")} : result.value("items").toArray();
            QJsonArray out;
            QString text;
            for (const QJsonValue& v : items) {
                const QJsonObject it = v.toObject(), o = it.value("overlap").toObject();
                if (o.isEmpty()) continue;
                QJsonObject one = o;
                one["id"] = it.value("id");
                out << one;
                text += QStringLiteral("%1 (%2, %3)\n")
                            .arg(it.value("id").toString(), it.value("title").toString(), it.value("state").toString());
                for (const QJsonValue& w : o.value("with").toArray())
                    text += QStringLiteral("  %1\n    %2\n").arg(w["text"].toString(), w["advice"].toString());
                if (o.contains("summary")) text += QStringLiteral("  %1\n").arg(o.value("summary").toString());
            }
            if (args.contains("--json")) printJson(out);
            else if (out.isEmpty()) printLine(QStringLiteral("No other open item to compare with."));
            else fputs(text.toUtf8().constData(), stdout);
        } else if (a1 == "list" && args.contains("--all")) {
            if (args.contains("--json")) printJson(result);
            else fputs(queue::overviewText(result, QDateTime::currentMSecsSinceEpoch()).toUtf8().constData(), stdout);
        } else if (a1 == "list") printJson(result.value("items").isArray() ? result.value("items") : QJsonValue(QJsonArray()));
        else if (a1 == "new") printLine(result.value("file").toString());
        else if (a1 == "show") printJson(result.value("item"));
        else if (a1 == "why") {
            const QJsonObject item = result.value("item").toObject();
            const QJsonObject e = item.value("checks_explain").toObject();
            if (args.contains("--json")) printJson(e);
            else if (e.isEmpty())
                printLine(QStringLiteral("%1 · Not checked yet").arg(item.value("id").toString()));
            else
                fputs(queue::checksExplainText(item.value("id").toString(), e).toUtf8().constData(), stdout);
        } else if (a1 == "update" && result.contains("head_after")) {
            printLine(QStringLiteral("%1 updated onto %2: its branch is at %3 (was %4); its checks run again (cortland-ctl "
                                     "queue why %1).")
                          .arg(result.value("id").toString(), result.value("base_commit").toString().left(12),
                               result.value("head_after").toString().left(12), result.value("head_before").toString().left(12)));
        } else if (a1 == "check-merge") {
            const QString unit = result.value("unit").toString();
            if (result.value("cancelled").toBool()) {
                printLine(QStringLiteral("%1's merge check was stopped; nothing it found is kept.").arg(unit));
            } else if (result.value("started").toBool()) {
                printLine(QStringLiteral("%1's accepted work is being checked with %2 (cortland-ctl queue integration %1).")
                              .arg(unit, result.value("candidate").toObject().value("target_branch").toString()));
            } else {
                // Ended, or nothing to run: where it stands now, as the panel says it.
                const bool loose = unit.startsWith('q');
                QJsonObject look{{"action", loose ? "queue_show" : "queue_list"}, {loose ? "id" : "stack", unit}, {"cwd", request.value("cwd")},
                                 {"refresh", true}};
                if (request.contains("repo")) look["repo"] = request.value("repo");
                const auto now = ipc::send(look);
                if (!now || !now->value("ok").toBool()) fail("The check ended, but the queue couldn't be read again: cortland-ctl queue integration " + unit);
                const QJsonObject res = now->value("result").toObject();
                const QJsonObject view = loose ? res.value("item").toObject().value("integration").toObject()
                                               : res.value("integration").toArray().at(0).toObject();
                fputs(queue::integrationText(view).toUtf8().constData(), stdout);
                const QJsonObject merge = view.value("candidate").toObject();
                const QString state = merge.value("state").toString();
                if (args.contains("--wait") ? !merge.value("ready").toBool() : state == "conflict") return 1;
            }
        } else if (a1 == "recheck") {
            printLine(QStringLiteral("%1's checks run again (cortland-ctl queue why %1).").arg(result.value("id").toString()));
        }
        else printJson(result);
        if (result.contains("errors"))
            for (const QJsonValue& e : result.value("errors").toArray()) warn(e.toString());
        if (result.contains("note")) warn(result.value("note").toString());
        if (a1 == "verdict") sayClaims(request, result);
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
        if (!proofFile().isEmpty())
            printLine(QStringLiteral("The JSON came from a file in the checkout: delete %1 now. Next time: %2")
                          .arg(proofFile(), proof::inputNote()));
    } else if (a0 == "ask" || a0 == "report") {
        sayClaims(request, result);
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
