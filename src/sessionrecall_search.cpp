// Querying the records, the opt-in deep search over transcript bodies, and the
// transcript the read-only preview shows.

#include "sessionrecall.h"
#include "sessionrecall_p.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <limits>

namespace sessionrecall {

namespace {

// What an agy step adds to search and the preview, by role: the typed prompt
// (USER_EXPLICIT input only), the model's reply, and each tool call as its
// name and command (or agy's one-line summary of it), never tool output.
struct AgyStepText {
    QString user, assistant;
    QStringList tools;
};

AgyStepText agyStepText(const QJsonObject& step) {
    AgyStepText out;
    const QString type = step.value(QLatin1String("type")).toString();
    if (type == QLatin1String("USER_INPUT")) {
        if (step.value(QLatin1String("source")).toString() == QLatin1String("USER_EXPLICIT"))
            out.user = detail::agyUserText(step.value(QLatin1String("content")).toString()).trimmed();
    } else if (type == QLatin1String("PLANNER_RESPONSE")) {
        out.assistant = step.value(QLatin1String("content")).toString();
        for (const QJsonValue& v : step.value(QLatin1String("tool_calls")).toArray()) {
            const QJsonObject call = v.toObject();
            const QJsonObject args = call.value(QLatin1String("args")).toObject();
            QStringList pieces{call.value(QLatin1String("name")).toString()};
            if (const QJsonValue c = args.value(QLatin1String("CommandLine")); c.isString()) pieces << c.toString();
            else if (const QJsonValue t = args.value(QLatin1String("toolSummary")); t.isString()) pieces << t.toString();
            out.tools << pieces.join(QLatin1Char(' ')).trimmed();
        }
    }
    return out;
}

// agy may write a step again as its status moves on; each step_index counts
// once. False for a repeat.
bool firstSighting(const QJsonObject& step, QSet<qint64>& seen) {
    const QJsonValue index = step.value(QLatin1String("step_index"));
    if (!index.isDouble()) return true;
    const qint64 i = qint64(index.toDouble());
    if (seen.contains(i)) return false;
    seen.insert(i);
    return true;
}

// The message in a line of a Pi log, if the person or the agent wrote it: the
// other roles (toolResult, bashExecution, system) are output and setup.
std::optional<QJsonObject> piMessage(const QJsonObject& object) {
    if (object.value(QLatin1String("type")).toString() != QLatin1String("message")) return std::nullopt;
    const QJsonObject message = object.value(QLatin1String("message")).toObject();
    const QString role = message.value(QLatin1String("role")).toString();
    if (role != QLatin1String("user") && role != QLatin1String("assistant")) return std::nullopt;
    return message;
}

} // namespace

// MARK: - Query

namespace query {

QList<Record> run(const QList<Record>& records, std::optional<Agent> agent, const QString& repo,
                  const QString& search, int limit) {
    QList<Record> results;
    for (const Record& r : records) {
        if (agent && r.agent != *agent) continue;
        if (!repo.isEmpty() && !r.repo.contains(repo, Qt::CaseInsensitive) &&
            !r.cwd.contains(repo, Qt::CaseInsensitive))
            continue;
        if (!search.isEmpty() && !r.title.contains(search, Qt::CaseInsensitive) &&
            !r.aiTitle.contains(search, Qt::CaseInsensitive) &&
            !r.lastPrompt.contains(search, Qt::CaseInsensitive) && !r.cwd.contains(search, Qt::CaseInsensitive))
            continue;
        results.append(r);
    }
    // Most recently active first; sessions with no time at all sink to the bottom.
    std::stable_sort(results.begin(), results.end(), [](const Record& a, const Record& b) {
        const QDateTime x = a.activity(), y = b.activity();
        if (x.isValid() != y.isValid()) return x.isValid();
        return x.isValid() && x > y;
    });
    if (limit >= 0 && results.size() > limit) results.resize(limit);
    return results;
}

QList<Record> dedupeSessions(const QList<Record>& records) {
    QHash<QString, QList<qsizetype>> groups;
    QStringList order;
    for (qsizetype i = 0; i < records.size(); ++i) {
        const QString key = agentName(records[i].agent) + QChar(1) + records[i].sessionId;
        auto it = groups.find(key);
        if (it == groups.end()) {
            order << key;
            it = groups.insert(key, {});
        }
        it->append(i);
    }
    QList<Record> out;
    out.reserve(order.size());
    for (const QString& key : order) {
        const QList<qsizetype>& group = groups[key];
        // A Grok subagent's whose parent's session is gone is nobody's to list.
        if (records[group.first()].agent == Agent::Grok &&
            std::none_of(group.begin(), group.end(), [&](qsizetype i) { return records[i].isRootThread; }))
            continue;
        if (group.size() == 1) {
            out.append(records[group.first()]);
            continue;
        }
        const auto root = std::find_if(group.begin(), group.end(), [&](qsizetype i) { return records[i].isRootThread; });
        qsizetype newest = group.first();
        for (qsizetype i : group) {
            const QDateTime b = records[newest].activity();
            const QDateTime c = records[i].activity();
            if (c.isValid() && (!b.isValid() || c > b)) newest = i;
        }
        // No root among them: the newest wins, the first of equals. Either way
        // the row is as recent as the session's latest activity.
        Record kept = records[root != group.end() ? *root : newest];
        kept.lastActivity = records[newest].activity();
        out.append(std::move(kept));
    }
    return out;
}

} // namespace query

// MARK: - Body text

namespace body {
namespace {

void add(const QString& text, QStringList& lines) {
    // Lowercased once here, so a search is a plain substring test.
    const QString collapsed = detail::collapse(text);
    if (!collapsed.isEmpty()) lines << collapsed.toLower();
}

// The command a tool call ran and its description, never its output.
void addToolInput(const QJsonObject& input, QStringList& lines) {
    const QJsonValue command = input.value(QLatin1String("command"));
    if (command.isString()) {
        add(command.toString(), lines);
    } else if (command.isArray()) {
        QStringList argv;
        for (const QJsonValue& v : command.toArray())
            if (v.isString()) argv << v.toString();
        add(argv.join(QLatin1Char(' ')), lines);
    }
    if (const QJsonValue d = input.value(QLatin1String("description")); d.isString()) add(d.toString(), lines);
}

// Prose parts and tool-call inputs; tool results, images and thinking are
// skipped so command output never bloats the index.
void collectContent(const QJsonValue& content, QStringList& lines) {
    if (content.isString()) {
        add(content.toString(), lines);
        return;
    }
    for (const QJsonValue& v : content.toArray()) {
        const QJsonObject part = v.toObject();
        const QString type = part.value(QLatin1String("type")).toString();
        if (type == QLatin1String("text") || type == QLatin1String("input_text") ||
            type == QLatin1String("output_text")) {
            if (const QJsonValue t = part.value(QLatin1String("text")); t.isString()) add(t.toString(), lines);
        } else if (type == QLatin1String("tool_use")) {
            if (const QJsonValue in = part.value(QLatin1String("input")); in.isObject())
                addToolInput(in.toObject(), lines);
        } else if (type == QLatin1String("toolCall")) {  // Pi
            if (const QJsonValue in = part.value(QLatin1String("arguments")); in.isObject())
                addToolInput(in.toObject(), lines);
        }
    }
}

void appendText(const QJsonObject& object, QStringList& lines) {
    if (detail::isAgyStep(object)) {
        const AgyStepText t = agyStepText(object);
        add(t.user, lines);
        add(t.assistant, lines);
        for (const QString& tool : t.tools) add(tool, lines);
        return;
    }
    const QString type = object.value(QLatin1String("type")).toString();
    // Claude: user and assistant turns carry a `message` with `content`.
    if (type == QLatin1String("user") || type == QLatin1String("assistant")) {
        if (const QJsonValue m = object.value(QLatin1String("message")); m.isObject()) {
            collectContent(m.toObject().value(QLatin1String("content")), lines);
            return;
        }
    }
    if (const auto message = piMessage(object)) {
        collectContent(message->value(QLatin1String("content")), lines);
        return;
    }
    // Codex: everything hangs off a `payload` keyed by its own type.
    const QJsonValue pv = object.value(QLatin1String("payload"));
    if (!pv.isObject()) return;
    const QJsonObject payload = pv.toObject();
    const QString ptype = payload.value(QLatin1String("type")).toString();
    if (ptype == QLatin1String("user_message") || ptype == QLatin1String("agent_message")) {
        if (const QJsonValue m = payload.value(QLatin1String("message")); m.isString()) add(m.toString(), lines);
    } else if (ptype == QLatin1String("message")) {
        collectContent(payload.value(QLatin1String("content")), lines);
    } else if (ptype == QLatin1String("function_call")) {
        // The command lives in the call's arguments; its output is a separate
        // function_call_output record, which is skipped.
        if (const QJsonValue n = payload.value(QLatin1String("name")); n.isString()) add(n.toString(), lines);
        if (const QJsonValue a = payload.value(QLatin1String("arguments")); a.isString()) add(a.toString(), lines);
    }
}

} // namespace

Extraction extract(const QString& path, qint64 byteBudget) {
    Extraction ex;
    QSet<qint64> agySteps;
    detail::GrokTurns grok;
    // The budget doubles as the per-line ceiling, so a log written as one giant
    // record is dropped past the budget instead of assembled and then parsed.
    const bool opened = forEachLine(path, std::max<qint64>(byteBudget, 1),
                                    [&](const QByteArray& line, qint64 consumed, bool cut) {
        ex.bytesRead += consumed;
        if (cut) {
            ex.truncated = true;
        } else if (const auto object = detail::jsonObject(line)) {
            if (detail::isGrokLine(*object)) grok.add(*object);
            else if (!detail::isAgyStep(*object) || firstSighting(*object, agySteps)) appendText(*object, ex.lines);
        }
        if (ex.bytesRead >= byteBudget || cut) {
            ex.truncated = true;
            return false;
        }
        return true;
    });
    if (!opened) return {};
    grok.finish();
    for (const transcript::Turn& t : grok.turns) add(t.text, ex.lines);
    for (const QString& l : ex.lines) ex.characters += l.size();
    return ex;
}

} // namespace body

// MARK: - Deep search

namespace deep {
namespace {

// The longest prefix of `lines` that fits `budget`, and whether that was all
// of them. A line that only partly fits is cut on a character boundary.
std::pair<QStringList, bool> fitting(const QStringList& lines, qint64 budget) {
    if (budget <= 0) return {{}, lines.isEmpty()};
    QStringList kept;
    qint64 remaining = budget;
    for (const QString& line : lines) {
        if (line.size() > remaining) {
            const QString part = detail::leftGraphemes(line, remaining);
            if (!part.isEmpty()) kept << part;
            return {kept, false};
        }
        kept << line;
        remaining -= line.size();
    }
    return {kept, true};
}

// About `window` characters centred on the match, with ellipses where the line
// goes on.
QString snippet(const QString& line, qsizetype matchStart, qsizetype matchLength, qsizetype window = 80) {
    const qsizetype total = line.size();
    if (total <= window) return line;
    qsizetype start = std::max<qsizetype>(0, matchStart - (window - std::min(matchLength, window)) / 2);
    qsizetype end = std::min(total, start + window);
    start = std::max<qsizetype>(0, end - window);
    end = std::min(total, start + window);
    // Never start or end between the halves of a surrogate pair.
    if (start > 0 && line[start].isLowSurrogate()) ++start;
    if (end < total && line[end].isLowSurrogate()) --end;
    QString out = line.mid(start, end - start);
    if (start > 0) out.prepend(QChar(0x2026));
    if (end < total) out.append(QChar(0x2026));
    return out;
}

QString count(int value, const char* singular, const char* plural) {
    return QStringLiteral("%1 %2").arg(value).arg(QLatin1String(value == 1 ? singular : plural));
}

} // namespace

Index buildIndex(const QList<Record>& records, qint64 characterBudget) {
    Index index;
    qint64 spent = 0;
    for (const Record& r : records) {
        if (index.linesByPath.contains(r.logPath)) continue;
        if (spent >= characterBudget) {
            ++index.skippedSessions;
            continue;
        }
        const body::Extraction ex = body::extract(r.logPath);
        // Trim to the budget before storing, so the budget bounds the index
        // itself; trimming afterwards would let the first transcript overshoot
        // it by its whole length.
        auto [lines, keptAll] = fitting(ex.lines, characterBudget - spent);
        for (const QString& l : lines) spent += l.size();
        if (ex.truncated || !keptAll) index.truncatedPaths.insert(r.logPath);
        index.linesByPath.insert(r.logPath, std::move(lines));
    }
    return index;
}

Results search(const QString& phrase, const QList<Record>& records, const Index& index, int limit,
               int sessionLimit) {
    const QString needle = detail::collapse(phrase).toLower();
    Results results;
    if (needle.isEmpty()) return results;
    for (const Record& r : records) {
        if (results.scanned >= sessionLimit) {
            results.capped = true;
            break;
        }
        ++results.scanned;
        const auto it = index.linesByPath.constFind(r.logPath);
        if (it != index.linesByPath.constEnd()) {
            for (const QString& line : *it) {
                const qsizetype at = line.indexOf(needle);
                if (at < 0) continue;
                results.matches.append({r, snippet(line, at, needle.size())});
                break;  // the first hit is enough for a row
            }
        }
        if (limit >= 0 && results.matches.size() >= limit) {
            // Capped only if something was left unexamined.
            results.capped = results.scanned < records.size();
            break;
        }
    }
    return results;
}

QString indexNote(const Index& index) {
    if (!index.isPartial()) return {};
    QStringList parts;
    if (index.skippedSessions > 0) parts << count(index.skippedSessions, "session", "sessions") + " not indexed";
    if (!index.truncatedPaths.isEmpty())
        parts << count(int(index.truncatedPaths.size()), "transcript", "transcripts") + " truncated";
    return QStringLiteral("searched all but ") + parts.join(QStringLiteral(" and "));
}

QString footer(int shown, int total, bool capped, const Index& index) {
    // A capped search knows only a floor, so "50 of 51+"; and "no matches"
    // means less when some sessions were never read, so the note says so.
    QStringList parts;
    if (capped)
        parts << QStringLiteral("%1 of %2+ · keep typing to narrow").arg(shown).arg(total);
    else if (shown < total)
        parts << QStringLiteral("%1 of %2 · keep typing to narrow").arg(shown).arg(total);
    else if (total == 0)
        parts << QStringLiteral("no matches");
    if (const QString note = indexNote(index); !note.isEmpty()) parts << note;
    return parts.join(QStringLiteral(" · "));
}

} // namespace deep

// MARK: - Transcript

namespace transcript {
namespace {

// Messages that start like a wrapper but are part of what was said: a worker's
// question or a reviewer's verdict, and what the person pasted.
bool isMessage(const QString& collapsed) {
    static const QRegularExpression re(QStringLiteral("^<(cortland|\\\\?pasted_content)\\b"));
    return re.match(collapsed).hasMatch();
}

// `whole`: the turns a new lead reads (discussion()), not the preview's.
void addProse(const QString& raw, Role role, QList<Turn>& turns, bool whole) {
    // An injected wrapper or resumed-session banner is dropped so the preview
    // opens on the real conversation.
    if (const QString start = detail::collapse(raw);
        role == Role::User && detail::isWrapper(start) && !(whole && isMessage(start)))
        return;
    const QString text = raw.trimmed();
    if (!text.isEmpty()) turns.append({role, text});
}

void addTool(const QString& raw, QList<Turn>& turns) {
    const QString text = raw.trimmed();
    if (!text.isEmpty()) turns.append({Role::Tool, text});
}

void addToolUse(const QJsonObject& input, QList<Turn>& turns) {
    QStringList pieces;
    const QJsonValue command = input.value(QLatin1String("command"));
    if (command.isString()) {
        pieces << command.toString();
    } else if (command.isArray()) {
        QStringList argv;
        for (const QJsonValue& v : command.toArray())
            if (v.isString()) argv << v.toString();
        pieces << argv.join(QLatin1Char(' '));
    }
    if (const QJsonValue d = input.value(QLatin1String("description")); d.isString()) pieces << d.toString();
    addTool(pieces.join(QLatin1Char('\n')), turns);
}

// Only `text`/`input_text` prose and tool-call inputs. Codex's assistant
// `output_text` is left out because the same reply arrives as agent_message.
void collectContent(const QJsonValue& content, Role role, QList<Turn>& turns, bool whole) {
    if (content.isString()) {
        addProse(content.toString(), role, turns, whole);
        return;
    }
    for (const QJsonValue& v : content.toArray()) {
        const QJsonObject part = v.toObject();
        const QString type = part.value(QLatin1String("type")).toString();
        if (type == QLatin1String("text") || type == QLatin1String("input_text")) {
            if (const QJsonValue t = part.value(QLatin1String("text")); t.isString())
                addProse(t.toString(), role, turns, whole);
        } else if (type == QLatin1String("tool_use")) {
            if (const QJsonValue in = part.value(QLatin1String("input")); in.isObject())
                addToolUse(in.toObject(), turns);
        } else if (type == QLatin1String("toolCall")) {  // Pi
            if (const QJsonValue in = part.value(QLatin1String("arguments")); in.isObject())
                addToolUse(in.toObject(), turns);
        }
    }
}

void appendTurns(const QJsonObject& object, QList<Turn>& turns, bool whole = false) {
    if (detail::isAgyStep(object)) {
        const AgyStepText t = agyStepText(object);
        addProse(t.user, Role::User, turns, whole);
        addProse(t.assistant, Role::Assistant, turns, whole);
        for (const QString& tool : t.tools) addTool(tool, turns);
        return;
    }
    const QString type = object.value(QLatin1String("type")).toString();
    if (type == QLatin1String("user") || type == QLatin1String("assistant")) {
        if (const QJsonValue m = object.value(QLatin1String("message")); m.isObject()) {
            collectContent(m.toObject().value(QLatin1String("content")),
                           type == QLatin1String("user") ? Role::User : Role::Assistant, turns, whole);
            return;
        }
    }
    if (const auto message = piMessage(object)) {
        const bool user = message->value(QLatin1String("role")).toString() == QLatin1String("user");
        collectContent(message->value(QLatin1String("content")), user ? Role::User : Role::Assistant, turns, whole);
        return;
    }
    const QJsonValue pv = object.value(QLatin1String("payload"));
    if (!pv.isObject()) return;
    const QJsonObject payload = pv.toObject();
    const QString ptype = payload.value(QLatin1String("type")).toString();
    if (ptype == QLatin1String("user_message") || ptype == QLatin1String("agent_message")) {
        if (const QJsonValue m = payload.value(QLatin1String("message")); m.isString())
            addProse(m.toString(), ptype == QLatin1String("user_message") ? Role::User : Role::Assistant, turns, whole);
    } else if (ptype == QLatin1String("message")) {
        const bool assistant = payload.value(QLatin1String("role")).toString() == QLatin1String("assistant");
        collectContent(payload.value(QLatin1String("content")), assistant ? Role::Assistant : Role::User, turns, whole);
    } else if (ptype == QLatin1String("function_call")) {
        QStringList pieces;
        if (const QJsonValue n = payload.value(QLatin1String("name")); n.isString()) pieces << n.toString();
        if (const QJsonValue a = payload.value(QLatin1String("arguments")); a.isString()) pieces << a.toString();
        addTool(pieces.join(QLatin1Char(' ')), turns);
    }
}

} // namespace

QList<Turn> turns(const QString& logPath) {
    QList<Turn> out;
    QSet<qint64> agySteps;
    detail::GrokTurns grok;
    // No caps: the preview exists to read the whole session.
    forEachLine(logPath, std::numeric_limits<qint64>::max(), [&](const QByteArray& line, qint64, bool) {
        auto object = detail::jsonObject(line);
        // Invalid UTF-8 fails a strict parse; decoding lossily first (bad bytes
        // become U+FFFD) keeps the rest of the turn readable.
        if (!object) object = detail::jsonObject(QString::fromUtf8(line).toUtf8());
        if (!object) return true;
        if (detail::isGrokLine(*object)) grok.add(*object);
        else if (!detail::isAgyStep(*object) || firstSighting(*object, agySteps)) appendTurns(*object, out);
        return true;
    });
    grok.finish();
    for (const Turn& t : grok.turns) {
        if (t.role == Role::Tool) addTool(t.text, out);
        else addProse(t.text, t.role, out, false);
    }
    return out;
}

QList<Turn> discussion(const QString& logPath) {
    QList<Turn> out;
    QSet<qint64> agySteps;
    detail::GrokTurns grok;
    forEachLine(logPath, std::numeric_limits<qint64>::max(), [&](const QByteArray& line, qint64, bool) {
        auto object = detail::jsonObject(line);
        if (!object) object = detail::jsonObject(QString::fromUtf8(line).toUtf8());
        if (object && detail::isGrokLine(*object)) {
            grok.add(*object);
            return true;
        }
        if (!object || (detail::isAgyStep(*object) && !firstSighting(*object, agySteps))) return true;
        // Claude's own marks: a subagent's lines, text it put in itself, and
        // its summary of what's all here.
        for (const char* flag : {"isSidechain", "isMeta", "isCompactSummary"})
            if (object->value(QLatin1String(flag)).toBool()) return true;
        QList<Turn> found;
        const QJsonObject attachment = object->value(QLatin1String("attachment")).toObject();
        const QJsonObject payload = object->value(QLatin1String("payload")).toObject();
        if (object->value(QLatin1String("type")).toString() == QLatin1String("attachment")) {
            // Sent while Claude was working: logged as this alone.
            if (attachment.value(QLatin1String("type")).toString() == QLatin1String("queued_command") &&
                !attachment.value(QLatin1String("isMeta")).toBool())
                collectContent(attachment.value(QLatin1String("prompt")), Role::User, found, true);
        } else if (payload.value(QLatin1String("role")).toString() != QLatin1String("developer")) {
            appendTurns(*object, found, true);
        }
        for (Turn& t : found) {
            if (t.role == Role::Tool) continue;
            // Codex logs each prompt twice over, on two channels.
            if (!payload.isEmpty() && t.role == Role::User && !out.isEmpty() && out.last().role == t.role && out.last().text == t.text)
                continue;
            t.when = detail::lineTime(*object);
            out.append(t);
        }
        return true;
    });
    grok.finish();
    for (const Turn& t : grok.turns) {
        if (t.role == Role::Tool) continue;
        const qsizetype before = out.size();
        addProse(t.text, t.role, out, true);
        if (out.size() > before) out.last().when = t.when;
    }
    return out;
}

QString discussionText(const QList<Turn>& turns, Agent agent) {
    QString out;
    for (const Turn& t : turns) {
        const QString who = t.role == Role::Assistant                             ? agentLabel(agent)
                            : t.text.startsWith(QLatin1String("<cortland"))       ? QStringLiteral("Cortland")
                                                                                  : QStringLiteral("The person");
        out += QStringLiteral("## %1%2\n\n%3\n\n")
                   .arg(who, t.when.isValid() ? t.when.toUTC().toString(QStringLiteral(" · yyyy-MM-dd HH:mm 'UTC'")) : QString(), t.text);
    }
    return out;
}

QString cutMiddle(const QString& text, qsizetype first, qsizetype last) {
    if (text.size() <= first + last) return text;
    // Never between the halves of a surrogate pair.
    qsizetype head = first, tail = text.size() - last;
    if (text[head].isLowSurrogate()) --head;
    if (text[tail].isLowSurrogate()) ++tail;
    return text.left(head) + QStringLiteral("\n\n[… %1 characters left out here …]\n\n").arg(tail - head) + text.mid(tail);
}

QList<Turn> tail(const QString& logPath, Agent agent, int exchanges, qsizetype maxChars) {
    auto capped = [maxChars](const QString& text) {
        const QString cut = detail::leftGraphemes(text, maxChars);
        return cut.size() < text.size() ? cut.trimmed() + QChar(0x2026) : text;
    };
    QList<Turn> newestFirst;
    QSet<qint64> agySteps;
    int prompts = 0;
    if (agent == Agent::Grok) {
        detail::forEachGrokMessageFromEnd(logPath, kMaxTailBytes, [&](const Turn& t) {
            if (t.role == Role::User) {
                const QString prompt = detail::askedFor(t.text);
                if (prompt.isEmpty()) return true;
                newestFirst.append({Role::User, capped(prompt), t.when});
                return ++prompts < exchanges;
            }
            // As below: the last thing said before the next prompt.
            if (newestFirst.isEmpty() || newestFirst.last().role == Role::User)
                newestFirst.append({Role::Assistant, capped(t.text), t.when});
            return true;
        });
        std::reverse(newestFirst.begin(), newestFirst.end());
        return newestFirst;
    }
    forEachLineFromEnd(logPath, scanner::kMaxBytesPerLine, kMaxTailBytes, [&](const QByteArray& line) {
        // Tool output is most of a log, and none of it is shown.
        if (line.contains("\"tool_result\"") || line.contains("\"function_call_output\"") ||
            line.contains("\"role\":\"toolResult\""))
            return true;
        auto object = detail::jsonObject(line);
        if (!object) object = detail::jsonObject(QString::fromUtf8(line).toUtf8());
        if (!object || (detail::isAgyStep(*object) && !firstSighting(*object, agySteps))) return true;

        if (const QString prompt = detail::typedPrompt(*object, agent); !prompt.isEmpty()) {
            const QString text = capped(prompt);
            // Codex logs each prompt twice over, on two channels.
            if (!newestFirst.isEmpty() && newestFirst.last().role == Role::User && newestFirst.last().text == text &&
                agent == Agent::Codex)
                return true;
            newestFirst.append({Role::User, text, detail::lineTime(*object)});
            return ++prompts < exchanges;
        }
        // Between one prompt and the next an agent says many things on its way
        // to an answer; the last is the one to show.
        if (!newestFirst.isEmpty() && newestFirst.last().role == Role::Assistant) return true;
        if (object->value(QLatin1String("isSidechain")).toBool()) return true;
        QList<Turn> found;
        appendTurns(*object, found);
        QStringList said;
        for (const Turn& t : found)
            if (t.role == Role::Assistant) said << t.text;
        if (!said.isEmpty())
            newestFirst.append({Role::Assistant, capped(said.join(QStringLiteral("\n\n"))), detail::lineTime(*object)});
        return true;
    });
    std::reverse(newestFirst.begin(), newestFirst.end());
    return newestFirst;
}

QString roleLabel(Role role, Agent agent) {
    switch (role) {
    case Role::User: return QStringLiteral("You");
    case Role::Assistant: return agentLabel(agent);
    case Role::Tool: return QStringLiteral("› tool");
    }
    return {};
}

} // namespace transcript

} // namespace sessionrecall
