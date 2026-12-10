#include "proof.h"

#include <QCoreApplication>
#include <algorithm>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QTimeZone>

namespace proof {

namespace {

const QStringList kKinds = {QStringLiteral("test"), QStringLiteral("command"), QStringLiteral("note"),
                            QStringLiteral("screenshot")};

bool fail(QString* error, const QString& why) {
    if (error) *error = why;
    return false;
}

// A string field: absent is `fallback`, anything but a string is an error.
bool stringField(const QJsonObject& o, const QString& key, const QString& where, QString* out, QString* error,
                 int limit, const QString& fallback = {}) {
    const QJsonValue v = o.value(key);
    if (v.isUndefined() || v.isNull()) {
        *out = fallback;
        return true;
    }
    if (!v.isString()) return fail(error, QStringLiteral("%1\"%2\" must be a string").arg(where, key));
    *out = v.toString().trimmed();
    if (out->size() > limit)
        return fail(error, QStringLiteral("%1\"%2\" is too long: keep it under %3 characters").arg(where, key).arg(limit));
    return true;
}

QString tr(const char* text, const char* disambiguation = nullptr, int n = -1) {
    return QCoreApplication::translate("Proof", text, disambiguation, n);
}

}  // namespace

bool parse(const QByteArray& json, Proof* out, QString* error) {
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
    if (err.error != QJsonParseError::NoError)
        return fail(error, QStringLiteral("Not JSON: %1 (at offset %2)").arg(err.errorString()).arg(err.offset));
    if (!doc.isObject()) return fail(error, QStringLiteral("Send a JSON object: {\"summary\": …, \"parts\": [ … ]}"));
    return fromJson(doc.object(), out, error);
}

bool fromJson(const QJsonObject& o, Proof* out, QString* error) {
    Proof p;
    if (!stringField(o, QStringLiteral("summary"), QString(), &p.summary, error, kMaxSummary)) return false;
    if (p.summary.isEmpty()) return fail(error, QStringLiteral("\"summary\" is missing: one sentence, what was done"));
    const QJsonValue parts = o.value(QStringLiteral("parts"));
    if (!parts.isArray())
        return fail(error, QStringLiteral("\"parts\" must be a list of {\"asked\", \"proof\", \"kind\"}, one for "
                                          "every part of the request"));
    const QJsonArray list = parts.toArray();
    if (list.isEmpty())
        return fail(error, QStringLiteral("\"parts\" is empty: list every part of the request, with \"proof\": \"\" "
                                          "for one you couldn't prove"));
    if (list.size() > kMaxParts) return fail(error, QStringLiteral("Too many parts: at most %1").arg(kMaxParts));
    for (int i = 0; i < list.size(); ++i) {
        const QString where = QStringLiteral("parts[%1]: ").arg(i);
        if (!list[i].isObject()) return fail(error, where + QStringLiteral("must be an object"));
        const QJsonObject po = list[i].toObject();
        Part part;
        if (!stringField(po, QStringLiteral("asked"), where, &part.asked, error, kMaxField)) return false;
        if (part.asked.isEmpty())
            return fail(error, where + QStringLiteral("\"asked\" is missing: the part of the request, in the "
                                                      "person's words"));
        if (!stringField(po, QStringLiteral("proof"), where, &part.proof, error, kMaxField)) return false;
        if (!stringField(po, QStringLiteral("kind"), where, &part.kind, error, 40, QStringLiteral("note")))
            return false;
        if (part.kind.isEmpty()) part.kind = QStringLiteral("note");
        if (!kKinds.contains(part.kind))
            return fail(error, where + QStringLiteral("\"kind\" must be one of %1, not \"%2\"")
                                           .arg(kKinds.join(QStringLiteral(", ")), part.kind));
        // What Cortland runs; a `result` from the agent is never read.
        if (!stringField(po, QStringLiteral("run"), where, &part.run, error, kMaxField)) return false;
        if (!part.run.isEmpty() && part.kind != QLatin1String("command"))
            return fail(error, where + QStringLiteral("\"run\" goes only with \"kind\": \"command\""));
        p.parts << part;
    }
    const QJsonValue want = o.value(QStringLiteral("want"));
    if (!want.isUndefined() && !want.isNull()) {
        if (want.toString() != QLatin1String("card"))
            return fail(error, QStringLiteral("\"want\" can only be \"card\" (or left out)"));
        p.wantCard = true;
    }
    p.at = QDateTime::currentDateTimeUtc();
    if (out) *out = p;
    return true;
}

QJsonObject toJson(const Proof& p) {
    QJsonArray parts;
    for (const Part& part : p.parts) {
        QJsonObject po{{QStringLiteral("asked"), part.asked},
                       {QStringLiteral("proof"), part.proof},
                       {QStringLiteral("kind"), part.kind}};
        if (runs(part)) {
            po[QStringLiteral("run")] = part.run;
            QJsonObject ran{{QStringLiteral("state"), part.ran.state}};
            if (part.ran.exitCode >= 0) ran[QStringLiteral("exitCode")] = part.ran.exitCode;
            if (part.ran.durationMs > 0) ran[QStringLiteral("durationMs")] = part.ran.durationMs;
            if (part.ran.timeoutSeconds > 0) ran[QStringLiteral("timeoutSeconds")] = part.ran.timeoutSeconds;
            if (!part.ran.output.isEmpty()) ran[QStringLiteral("output")] = part.ran.output;
            if (!part.ran.note.isEmpty()) ran[QStringLiteral("note")] = part.ran.note;
            po[QStringLiteral("result")] = ran;
        }
        parts.append(po);
    }
    QJsonObject o{{QStringLiteral("summary"), p.summary}, {QStringLiteral("parts"), parts}};
    if (p.wantCard) o[QStringLiteral("want")] = QStringLiteral("card");
    if (p.at.isValid()) o[QStringLiteral("atMs")] = p.at.toMSecsSinceEpoch();
    return o;
}

Proof stored(const QJsonObject& o) {
    Proof p;
    if (o.isEmpty()) return p;
    p.summary = o.value(QStringLiteral("summary")).toString();
    for (const QJsonValue& v : o.value(QStringLiteral("parts")).toArray()) {
        const QJsonObject po = v.toObject();
        Part part;
        part.asked = po.value(QStringLiteral("asked")).toString();
        part.proof = po.value(QStringLiteral("proof")).toString();
        part.kind = po.value(QStringLiteral("kind")).toString();
        part.run = po.value(QStringLiteral("run")).toString();
        if (runs(part)) {
            const QJsonObject ran = po.value(QStringLiteral("result")).toObject();
            part.ran.state = ran.value(QStringLiteral("state")).toString();
            part.ran.exitCode = ran.value(QStringLiteral("exitCode")).toInt(-1);
            part.ran.durationMs = qint64(ran.value(QStringLiteral("durationMs")).toInteger(0));
            part.ran.timeoutSeconds = ran.value(QStringLiteral("timeoutSeconds")).toInt(0);
            part.ran.output = ran.value(QStringLiteral("output")).toString();
            part.ran.note = ran.value(QStringLiteral("note")).toString();
        }
        p.parts << part;
    }
    p.wantCard = o.value(QStringLiteral("want")).toString() == QLatin1String("card");
    const qint64 ms = qint64(o.value(QStringLiteral("atMs")).toInteger(0));
    if (ms > 0) p.at = QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::utc());
    return p;
}

QString levelName(Level level) {
    switch (level) {
    case Level::Nothing: return QStringLiteral("nothing");
    case Level::Line: return QStringLiteral("line");
    case Level::Card: return QStringLiteral("card");
    }
    return {};
}

const QStringList& interfaceGlobs() {
    // Pages, styles, components, and templates.
    static const QStringList globs = {
        QStringLiteral("*.html"),     QStringLiteral("*.htm"),      QStringLiteral("*.css"),
        QStringLiteral("*.scss"),     QStringLiteral("*.tsx"),      QStringLiteral("*.jsx"),
        QStringLiteral("*.vue"),      QStringLiteral("*.svelte"),   QStringLiteral("*.qml"),
        // templates
        QStringLiteral("**/templates/**"), QStringLiteral("*.erb"), QStringLiteral("*.hbs"),
        QStringLiteral("*.handlebars"), QStringLiteral("*.mustache"), QStringLiteral("*.ejs"),
        QStringLiteral("*.njk"),      QStringLiteral("*.jinja"),    QStringLiteral("*.jinja2"),
        QStringLiteral("*.j2"),       QStringLiteral("*.twig"),     QStringLiteral("*.liquid"),
        QStringLiteral("*.pug"),      QStringLiteral("*.haml"),     QStringLiteral("*.slim"),
        QStringLiteral("*.tmpl"),     QStringLiteral("*.tpl"),      QStringLiteral("*.gohtml"),
    };
    return globs;
}

bool matches(const QString& globIn, const QString& pathIn) {
    QString glob = globIn.trimmed();
    QString path = pathIn;
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (path.startsWith(QStringLiteral("./"))) path.remove(0, 2);
    while (glob.startsWith(QStringLiteral("./"))) glob.remove(0, 2);
    if (glob.startsWith(QLatin1Char('/'))) glob.remove(0, 1);
    if (glob.isEmpty() || path.isEmpty()) return false;
    thread_local QHash<QString, QRegularExpression> cache;
    static const int kCacheLimit = 512;
    auto it = cache.constFind(glob);
    if (it == cache.cend()) {
        QString re;
        for (int i = 0; i < glob.size(); ++i) {
            const QChar c = glob[i];
            if (c == QLatin1Char('*')) {
                if (i + 1 < glob.size() && glob[i + 1] == QLatin1Char('*')) {
                    ++i;
                    // "**/" is any folders, none included.
                    if (i + 1 < glob.size() && glob[i + 1] == QLatin1Char('/')) {
                        ++i;
                        re += QStringLiteral("(?:.*/)?");
                    } else {
                        re += QStringLiteral(".*");
                    }
                } else {
                    re += QStringLiteral("[^/]*");
                }
            } else if (c == QLatin1Char('?')) {
                re += QStringLiteral("[^/]");
            } else {
                re += QRegularExpression::escape(QString(c));
            }
        }
        if (cache.size() > kCacheLimit) cache.clear();
        it = cache.insert(glob, QRegularExpression(QRegularExpression::anchoredPattern(re)));
    }
    if (it->match(path).hasMatch()) return true;
    // Without a folder, it's a file's name anywhere.
    if (!glob.contains(QLatin1Char('/'))) return it->match(path.section(QLatin1Char('/'), -1)).hasMatch();
    return false;
}

bool matchesAny(const QStringList& globs, const QString& path) {
    for (const QString& g : globs)
        if (matches(g, path)) return true;
    return false;
}

Config configFrom(const QVariantMap& table) {
    auto strings = [](const QVariant& v) {
        QStringList out;
        // A lone string is a list of one.
        if (v.typeId() == QMetaType::QString) {
            if (!v.toString().trimmed().isEmpty()) out << v.toString().trimmed();
            return out;
        }
        for (const QVariant& x : v.toList())
            if (x.typeId() == QMetaType::QString && !x.toString().trimmed().isEmpty()) out << x.toString().trimmed();
        return out;
    };
    Config c{strings(table.value(QStringLiteral("always"))), strings(table.value(QStringLiteral("never")))};
    auto number = [&](const char* key, int lo, int hi, int* out) {
        const QVariant v = table.value(QLatin1String(key));
        bool ok = false;
        const int n = v.toInt(&ok);
        if (v.isValid() && ok && n >= lo && n <= hi && v.typeId() != QMetaType::QString) *out = n;
    };
    number("command_timeout", 1, 3600, &c.commandTimeout);
    number("max_commands", 0, 20, &c.maxCommands);
    return c;
}

QStringList cardFiles(const QStringList& changed, const Config& config) {
    QStringList out;
    for (const QString& f : changed)
        if (matchesAny(config.always, f) || (matchesAny(interfaceGlobs(), f) && !matchesAny(config.never, f)))
            out << f;
    return out;
}

bool cardsOff(const QStringList& changed, const Config& config) {
    if (config.never.isEmpty() || changed.isEmpty()) return false;
    for (const QString& f : changed)
        if (matchesAny(config.always, f) || !matchesAny(config.never, f)) return false;
    return true;
}

bool asksForProof(const QString& text) {
    static const QRegularExpression re(
        QStringLiteral("\\b(show me (that )?(it|this|they|that) (works?|passes|pass)|prove (it|that|to me|this)|"
                       "proof that|with proof|show (me )?(the )?proof|demonstrate (it|that))\\b"),
        QRegularExpression::CaseInsensitiveOption);
    return re.match(text).hasMatch();
}

Decision decide(const Signals& s) {
    Decision d;
    if (s.changed.isEmpty()) {
        // Nothing changed, nothing to show; but the agent may raise it.
        if (!s.hasProof) return d;
        d.level = Level::Line;
    } else {
        d.level = Level::Line;
        const QStringList ui = cardFiles(s.changed, s.config);
        if (!ui.isEmpty()) {
            const int more = int(ui.size()) - 3;
            d.why << tr("interface files changed: %1%2")
                         .arg(ui.mid(0, 3).join(QStringLiteral(", ")),
                              more > 0 ? tr(" and %1 more").arg(more) : QString());
        }
        if (s.risky && !cardsOff(s.changed, s.config)) d.why << tr("the risky change alarm flagged it");
    }
    if (s.requestAsks) d.why << tr("the request asked for proof");
    if (s.hasProof && s.agentWantsCard) d.why << tr("the agent asked for a card");
    if (!d.why.isEmpty()) d.level = Level::Card;
    return d;
}

QString line(const Proof& p, const QString& report, const QString& checks) {
    QString what = p.summary.simplified();
    if (what.isEmpty()) what = report.trimmed().section(QLatin1Char('\n'), 0, 0).simplified();
    if (what.size() > 160) what = what.left(159) + QStringLiteral("…");
    if (what.isEmpty()) what = tr("Finished");
    return checks.isEmpty() ? what : what + QStringLiteral(" · ") + checks;
}

bool startsTurn(const QString& previous, const QString& next, bool hookAuthoritative) {
    return hookAuthoritative && next == QLatin1String("working") &&
           (previous.isEmpty() || previous == QLatin1String("done") || previous == QLatin1String("idle"));
}

QString cardTitle(bool proofSent) { return proofSent ? tr("Proof ready") : tr("Proof ready — no proof sent"); }

bool proved(const Part& part) {
    if (runs(part)) return part.ran.state == QLatin1String("passed");
    return !part.proof.trimmed().isEmpty();
}

namespace {
// Cuts `bytes` back to a whole line: the head at its last line end, the
// tail after its first.
QByteArray wholeLines(const QByteArray& bytes, bool head) {
    if (head) {
        const qsizetype nl = bytes.lastIndexOf('\n');
        return nl > 0 ? bytes.left(nl) : bytes;
    }
    const qsizetype nl = bytes.indexOf('\n');
    return nl >= 0 && nl + 1 < bytes.size() ? bytes.mid(nl + 1) : bytes;
}
QString humanBytes(qint64 n) {
    if (n < 1024) return n == 1 ? tr("1 byte") : tr("%1 bytes").arg(n);
    if (n < 1024 * 1024) return QStringLiteral("%1 KB").arg((n + 512) / 1024);
    return QStringLiteral("%1 MB").arg(double(n) / (1024 * 1024), 0, 'f', 1);
}
}  // namespace

QString capOutput(const QByteArray& head, const QByteArray& tail, qint64 dropped, int cap) {
    const int half = cap / 2;
    QByteArray h = head;
    QByteArray t = tail;
    qint64 cut = dropped;
    if (cut == 0 && h.size() + t.size() <= cap) return QString::fromUtf8(h + t);
    // Too much: the first and last half of the cap, at line ends.
    if (h.size() > half) {
        cut += h.size() - half;
        h.truncate(half);
    }
    if (t.size() > half) {
        cut += t.size() - half;
        t = t.right(half);
    }
    const QByteArray hl = wholeLines(h, true);
    const QByteArray tl = wholeLines(t, false);
    cut += (h.size() - hl.size()) + (t.size() - tl.size());
    QString out = QString::fromUtf8(hl);
    if (!out.isEmpty() && !out.endsWith('\n')) out += '\n';
    out += tr("[… %1 cut …]").arg(humanBytes(cut));
    if (!tl.isEmpty()) out += '\n' + QString::fromUtf8(tl);
    return out;
}

QString ranText(const Part& part) {
    const Ran& r = part.ran;
    if (r.state == QLatin1String("passed")) return tr("exit 0");
    if (r.state == QLatin1String("failed"))
        return r.exitCode >= 0 ? tr("exit %1").arg(r.exitCode) : tr("failed: %1").arg(r.note.isEmpty() ? tr("killed") : r.note);
    if (r.state == QLatin1String("timedOut")) return tr("timed out after %n s", nullptr, r.timeoutSeconds);
    if (r.state == QLatin1String("skipped") || r.state == QLatin1String("error"))
        return tr("not run: %1").arg(r.note);
    if (r.state == QLatin1String("running")) return tr("running");
    return tr("not run yet");
}

QStringList prepareCommands(Proof* p, const Config& config) {
    QStringList out;
    for (Part& part : p->parts) {
        if (!runs(part)) continue;
        part.ran = Ran{};
        part.ran.timeoutSeconds = config.commandTimeout;
        if (out.size() < config.maxCommands) {
            part.ran.state = QStringLiteral("running");
            out << part.run;
        } else {
            part.ran.state = QStringLiteral("skipped");
            part.ran.note = config.maxCommands == 1
                                ? tr("Cortland runs at most 1 command per proof ([proof] max_commands)")
                                : tr("Cortland runs at most %1 commands per proof ([proof] max_commands)")
                                      .arg(config.maxCommands);
        }
    }
    return out;
}

int skippedCommands(const Proof& p) {
    return int(std::count_if(p.parts.cbegin(), p.parts.cend(), [](const Part& part) {
        return runs(part) && part.ran.state == QLatin1String("skipped");
    }));
}

void applyRan(Proof* p, const QList<Ran>& results) {
    qsizetype next = 0;
    for (Part& part : p->parts) {
        if (!runs(part) || part.ran.state != QLatin1String("running")) continue;
        if (next >= results.size()) break;
        part.ran = results[next++];
    }
}

QString ranLog(const Proof& p) {
    QStringList lines;
    for (const Part& part : p.parts)
        if (runs(part))
            lines << QStringLiteral("%1 $ %2 → %3")
                         .arg(proved(part) ? QStringLiteral("✓") : QStringLiteral("✗"), part.run.simplified(),
                              ranText(part));
    if (lines.isEmpty()) return {};
    return tr("Ran the proof's commands:") + QLatin1Char('\n') + lines.join(QLatin1Char('\n'));
}

QString cardText(const Proof& p) {
    QStringList lines{p.summary.simplified()};
    for (const Part& part : p.parts) {
        const QString asked = part.asked.simplified();
        if (runs(part)) {
            lines << QStringLiteral("%1 %2: $ %3 → %4")
                         .arg(proved(part) ? QStringLiteral("✓") : QStringLiteral("✗"), asked, part.run.simplified(),
                              ranText(part));
        } else if (part.proof.trimmed().isEmpty()) {
            lines << QStringLiteral("✗ %1: %2").arg(asked, tr("not proved"));
        } else {
            lines << QStringLiteral("✓ %1: %2 (%3)").arg(asked, part.proof.simplified(), part.kind);
        }
    }
    return lines.join(QLatin1Char('\n'));
}

QString askText() {
    return QStringLiteral(
        "You changed files and sent no proof. Run cortland-ctl proof once, with JSON on stdin: "
        "{\"summary\": \"<one sentence: what you did>\", \"parts\": [{\"asked\": \"<a part of the request, in the "
        "person's words>\", \"proof\": \"<how it's shown to work, empty if you couldn't>\", \"kind\": "
        "\"test|command|note|screenshot\"}]}. For a command, add \"run\": \"<shell command>\" and Cortland runs it "
        "in your checkout and shows its real output. List every part of the request, including ones you couldn't prove. "
        "This is the only time Cortland asks.");
}

}  // namespace proof
