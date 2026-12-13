#include "proof.h"

#include <QCoreApplication>
#include <QDir>
#include <QUrl>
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
        const QJsonValue steps = po.value(QStringLiteral("steps"));
        if (!steps.isUndefined() && !steps.isNull()) {
            if (part.kind != QLatin1String("screenshot"))
                return fail(error, where + QStringLiteral("\"steps\" go only with \"kind\": \"screenshot\""));
            QString why;
            if (!parseSteps(steps, &part.steps, &why)) return fail(error, where + why);
        }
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

QJsonObject ranToJson(const Ran& r) {
    QJsonObject ran{{QStringLiteral("state"), r.state}};
    if (r.exitCode >= 0) ran[QStringLiteral("exitCode")] = r.exitCode;
    if (r.durationMs > 0) ran[QStringLiteral("durationMs")] = r.durationMs;
    if (r.timeoutSeconds > 0) ran[QStringLiteral("timeoutSeconds")] = r.timeoutSeconds;
    if (!r.output.isEmpty()) ran[QStringLiteral("output")] = r.output;
    if (!r.note.isEmpty()) ran[QStringLiteral("note")] = r.note;
    if (!r.shots.isEmpty()) {
        QJsonArray shots;
        for (const Shot& shot : r.shots) {
            QJsonObject so{{QStringLiteral("label"), shot.label}, {QStringLiteral("path"), shot.path}};
            if (shot.failure) so[QStringLiteral("failure")] = true;
            shots.append(so);
        }
        ran[QStringLiteral("shots")] = shots;
    }
    if (r.failedStep >= 0) ran[QStringLiteral("failedStep")] = r.failedStep;
    return ran;
}

Ran ranFromJson(const QJsonObject& ran) {
    Ran r;
    r.state = ran.value(QStringLiteral("state")).toString();
    r.exitCode = ran.value(QStringLiteral("exitCode")).toInt(-1);
    r.durationMs = qint64(ran.value(QStringLiteral("durationMs")).toInteger(0));
    r.timeoutSeconds = ran.value(QStringLiteral("timeoutSeconds")).toInt(0);
    r.output = ran.value(QStringLiteral("output")).toString();
    r.note = ran.value(QStringLiteral("note")).toString();
    for (const QJsonValue& sv : ran.value(QStringLiteral("shots")).toArray()) {
        const QJsonObject so = sv.toObject();
        r.shots << Shot{so.value(QStringLiteral("label")).toString(), so.value(QStringLiteral("path")).toString(),
                        so.value(QStringLiteral("failure")).toBool()};
    }
    r.failedStep = ran.value(QStringLiteral("failedStep")).toInt(-1);
    return r;
}

QJsonObject toJson(const Proof& p) {
    QJsonArray parts;
    for (const Part& part : p.parts) {
        QJsonObject po{{QStringLiteral("asked"), part.asked},
                       {QStringLiteral("proof"), part.proof},
                       {QStringLiteral("kind"), part.kind}};
        if (runs(part) || shoots(part)) {
            if (runs(part)) po[QStringLiteral("run")] = part.run;
            else po[QStringLiteral("steps")] = stepsToJson(part.steps);
            po[QStringLiteral("result")] = ranToJson(part.ran);
        }
        parts.append(po);
    }
    QJsonObject o{{QStringLiteral("summary"), p.summary}, {QStringLiteral("parts"), parts}};
    if (p.wantCard) o[QStringLiteral("want")] = QStringLiteral("card");
    if (p.at.isValid()) o[QStringLiteral("atMs")] = p.at.toMSecsSinceEpoch();
    if (!p.site.isEmpty()) o[QStringLiteral("site")] = p.site;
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
        if (part.kind == QLatin1String("screenshot")) parseSteps(po.value(QStringLiteral("steps")), &part.steps, nullptr);
        if (runs(part) || shoots(part)) {
            part.ran = ranFromJson(po.value(QStringLiteral("result")).toObject());
        }
        p.parts << part;
    }
    p.wantCard = o.value(QStringLiteral("want")).toString() == QLatin1String("card");
    const qint64 ms = qint64(o.value(QStringLiteral("atMs")).toInteger(0));
    if (ms > 0) p.at = QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::utc());
    p.site = o.value(QStringLiteral("site")).toString();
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
    number("serve_timeout", 1, 600, &c.serveTimeout);
    auto text = [&](const char* key) {
        const QVariant v = table.value(QLatin1String(key));
        return v.typeId() == QMetaType::QString ? v.toString().trimmed() : QString();
    };
    c.serve = text("serve");
    const QUrl url(text("url"));
    if (url.isValid() && (url.scheme() == QLatin1String("http") || url.scheme() == QLatin1String("https")) &&
        !url.host().isEmpty())
        c.url = url.toString();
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
    if (runs(part) || shoots(part)) return part.ran.state == QLatin1String("passed");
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
    if (shoots(part)) {
        int taken = 0;
        for (const Shot& shot : r.shots)
            if (!shot.failure) ++taken;
        if (r.state == QLatin1String("passed")) return taken == 1 ? tr("1 screenshot") : tr("%1 screenshots").arg(taken);
        if (r.state == QLatin1String("failed"))
            return r.failedStep >= 0 && r.failedStep < part.steps.size()
                       ? tr("step %1 failed (%2): %3").arg(r.failedStep + 1).arg(stepText(part.steps[r.failedStep]), r.note)
                       : tr("failed: %1").arg(r.note);
        if (r.state == QLatin1String("skipped") || r.state == QLatin1String("error"))
            return tr("no screenshots: %1").arg(r.note);
        if (r.state == QLatin1String("running")) return tr("taking screenshots");
        return tr("not run yet");
    }
    if (r.state == QLatin1String("passed")) return tr("exit 0");
    if (r.state == QLatin1String("failed"))
        return r.exitCode >= 0 ? tr("exit %1").arg(r.exitCode) : tr("failed: %1").arg(r.note.isEmpty() ? tr("killed") : r.note);
    if (r.state == QLatin1String("timedOut")) return tr("timed out after %n s", nullptr, r.timeoutSeconds);
    if (r.state == QLatin1String("skipped") || r.state == QLatin1String("error"))
        return tr("not run: %1").arg(r.note);
    if (r.state == QLatin1String("waiting")) return tr("waiting for the checks");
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

bool pending(const Part& part) {
    return (runs(part) || shoots(part)) &&
           (part.ran.state == QLatin1String("running") || part.ran.state == QLatin1String("waiting"));
}

bool setWaiting(Proof* p, bool waiting) {
    const QLatin1String from = waiting ? QLatin1String("running") : QLatin1String("waiting");
    bool changed = false;
    for (Part& part : p->parts) {
        if (!runs(part) || part.ran.state != from) continue;
        part.ran.state = waiting ? QStringLiteral("waiting") : QStringLiteral("running");
        changed = true;
    }
    return changed;
}

QString restartedText() { return tr("Cortland restarted before it finished"); }

QString windowGoneText() { return tr("the window running it closed before it finished"); }

bool abandonRuns(Proof* p, const QString& why) {
    bool changed = false;
    for (Part& part : p->parts) {
        if (!pending(part)) continue;
        part.ran.state = QStringLiteral("error");
        part.ran.note = why.isEmpty() ? restartedText() : why;
        changed = true;
    }
    return changed;
}

void applyRan(Proof* p, const QList<Ran>& results) {
    qsizetype next = 0;
    for (Part& part : p->parts) {
        if (!runs(part) || !pending(part)) continue;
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

QList<QList<Step>> prepareShots(Proof* p, const Config& config) {
    QList<QList<Step>> out;
    p->site = !config.serve.isEmpty() && !config.url.isEmpty() ? config.url : QString();
    const QString missing = config.serve.isEmpty()
                                ? tr("no [proof] serve in .cortland/verify.toml, so Cortland can't start the site")
                            : config.url.isEmpty()
                                ? tr("no [proof] url in .cortland/verify.toml, so Cortland doesn't know where the site answers")
                                : QString();
    for (Part& part : p->parts) {
        if (!shoots(part)) continue;
        part.ran = Ran{};
        if (!missing.isEmpty()) {
            part.ran.state = QStringLiteral("error");
            part.ran.note = missing;
        } else if (out.size() < kMaxShotParts) {
            part.ran.state = QStringLiteral("running");
            out << part.steps;
        } else {
            part.ran.state = QStringLiteral("skipped");
            part.ran.note = tr("Cortland takes screenshots for at most %1 parts per proof").arg(kMaxShotParts);
        }
    }
    return out;
}

void refuseShots(Proof* p, const QString& why) {
    p->site.clear();
    for (Part& part : p->parts)
        if (shoots(part) && part.ran.state == QLatin1String("running")) {
            part.ran.state = QStringLiteral("error");
            part.ran.note = why;
        }
}

QString siteNotAllowedText() {
    return QCoreApplication::translate("proof", "Approve this repository's checks to let Cortland start its site");
}

void applyShots(Proof* p, const QList<Ran>& results) {
    qsizetype next = 0;
    for (Part& part : p->parts) {
        if (!shoots(part) || part.ran.state != QLatin1String("running")) continue;
        if (next >= results.size()) break;
        part.ran = results[next++];
        if (part.ran.state == QLatin1String("error") && part.ran.note == siteNotAllowedText()) p->site.clear();
    }
}

QString shotLog(const Proof& p) {
    QStringList lines;
    for (const Part& part : p.parts)
        if (shoots(part))
            lines << QStringLiteral("%1 %2 → %3")
                         .arg(proved(part) ? QStringLiteral("✓") : QStringLiteral("✗"), part.asked.simplified(),
                              ranText(part));
    if (lines.isEmpty()) return {};
    return tr("Took the proof's screenshots:") + QLatin1Char('\n') + lines.join(QLatin1Char('\n'));
}

QString shotsDirectory() {
    QString cache = qEnvironmentVariable("XDG_CACHE_HOME");
    if (cache.isEmpty() || !QDir::isAbsolutePath(cache)) cache = QDir::homePath() + QStringLiteral("/.cache");
    return QDir::cleanPath(cache + QStringLiteral("/cortland/proof-shots"));
}

namespace {
const QStringList kActions = {QStringLiteral("open"), QStringLiteral("click"), QStringLiteral("type"),
                              QStringLiteral("wait"), QStringLiteral("shot")};
}  // namespace

bool parseSteps(const QJsonValue& value, QList<Step>* out, QString* error) {
    if (!value.isArray())
        return fail(error, QStringLiteral("\"steps\" must be a list such as [{\"open\": \"/\"}, {\"shot\": \"Home\"}]"));
    const QJsonArray list = value.toArray();
    if (list.isEmpty()) return fail(error, QStringLiteral("\"steps\" is empty"));
    if (list.size() > kMaxSteps) return fail(error, QStringLiteral("Too many steps: at most %1").arg(kMaxSteps));
    QList<Step> steps;
    for (int i = 0; i < list.size(); ++i) {
        const QString where = QStringLiteral("steps[%1]: ").arg(i);
        if (!list[i].isObject())
            return fail(error, where + QStringLiteral("must be an object, such as {\"click\": \"text=Save\"}"));
        const QJsonObject o = list[i].toObject();
        Step step;
        for (auto it = o.begin(); it != o.end(); ++it) {
            if (it.key() == QLatin1String("into")) continue;
            if (!kActions.contains(it.key()))
                return fail(error, where + QStringLiteral("\"%1\" isn't a step; use one of %2")
                                               .arg(it.key(), kActions.join(QStringLiteral(", "))));
            if (!step.action.isEmpty())
                return fail(error, where + QStringLiteral("one step per object (\"%1\" and \"%2\")").arg(step.action, it.key()));
            step.action = it.key();
        }
        if (step.action.isEmpty())
            return fail(error, where + QStringLiteral("names no step; use one of %1").arg(kActions.join(QStringLiteral(", "))));
        if (o.contains(QStringLiteral("into")) && step.action != QLatin1String("type"))
            return fail(error, where + QStringLiteral("\"into\" goes only with \"type\""));
        const QJsonValue v = o.value(step.action);
        if (step.action == QLatin1String("wait") && v.isDouble()) {
            const double ms = v.toDouble();
            if (ms < 0 || ms > kMaxWaitMs)
                return fail(error, where + QStringLiteral("\"wait\" in milliseconds is 0 to %1").arg(kMaxWaitMs));
            step.ms = int(ms);
        } else {
            if (!v.isString())
                return fail(error, where + QStringLiteral("\"%1\" must be a string").arg(step.action));
            step.value = v.toString().trimmed();
            if (step.value.size() > kMaxStepText)
                return fail(error, where + QStringLiteral("\"%1\" is too long: keep it under %2 characters")
                                               .arg(step.action).arg(kMaxStepText));
            if (step.value.isEmpty() && step.action != QLatin1String("shot") && step.action != QLatin1String("open"))
                return fail(error, where + QStringLiteral("\"%1\" is empty").arg(step.action));
        }
        if (step.action == QLatin1String("open")) {
            // A path on the site: never another site, nor a file.
            const QUrl u(step.value.isEmpty() ? QStringLiteral("/") : step.value);
            if (!u.isValid() || !u.scheme().isEmpty() || !u.host().isEmpty() || step.value.startsWith(QStringLiteral("//")) ||
                step.value.contains(QLatin1Char('\\')))
                return fail(error, where + QStringLiteral("\"open\" takes a path on the site, such as \"/settings\", "
                                                          "not \"%1\"").arg(step.value));
        }
        if (step.action == QLatin1String("type")) {
            const QJsonValue into = o.value(QStringLiteral("into"));
            if (!into.isUndefined() && !into.isNull()) {
                if (!into.isString()) return fail(error, where + QStringLiteral("\"into\" must be a selector"));
                step.into = into.toString().trimmed();
                if (step.into.size() > kMaxStepText)
                    return fail(error, where + QStringLiteral("\"into\" is too long"));
            }
        }
        steps << step;
    }
    if (out) *out = steps;
    return true;
}

QJsonArray stepsToJson(const QList<Step>& steps) {
    QJsonArray out;
    for (const Step& s : steps) {
        QJsonObject o;
        if (s.action == QLatin1String("wait") && s.ms >= 0) o[s.action] = s.ms;
        else o[s.action] = s.value;
        if (!s.into.isEmpty()) o[QStringLiteral("into")] = s.into;
        out.append(o);
    }
    return out;
}

QString stepText(const Step& s) {
    if (s.action == QLatin1String("wait") && s.ms >= 0) return tr("wait %1 ms").arg(s.ms);
    if (s.action == QLatin1String("type"))
        return s.into.isEmpty() ? QStringLiteral("type \"%1\"").arg(s.value)
                                : QStringLiteral("type \"%1\" into %2").arg(s.value, s.into);
    if (s.action == QLatin1String("shot")) return s.value.isEmpty() ? QStringLiteral("shot") : QStringLiteral("shot \"%1\"").arg(s.value);
    if (s.action == QLatin1String("open") && s.value.isEmpty()) return QStringLiteral("open /");
    return s.action + QLatin1Char(' ') + s.value;
}

QString cardText(const Proof& p) {
    QStringList lines{p.summary.simplified()};
    for (const Part& part : p.parts) {
        const QString asked = part.asked.simplified();
        if (shoots(part)) {
            lines << QStringLiteral("%1 %2: %3 → %4")
                         .arg(proved(part) ? QStringLiteral("✓") : QStringLiteral("✗"), asked,
                              part.steps.size() == 1 ? tr("1 step in a browser") : tr("%1 steps in a browser").arg(part.steps.size()), ranText(part));
        } else if (runs(part)) {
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
        "in your checkout and shows its real output. For a screenshot of a website, add \"steps\": [{\"open\": \"/\"}, "
        "{\"click\": \"text=Save\"}, {\"wait\": \"text=Saved\"}, {\"shot\": \"Saved\"}] and Cortland starts the site "
        "and takes them. List every part of the request, including ones you couldn't prove. "
        "This is the only time Cortland asks.");
}

QString queueRefusalText() {
    return QStringLiteral(
        "proof isn't for queue items: the queue runs the repository's checks when you report, and its reviewer and "
        "the person review the result. Save evidence in the item's evidence folder and cite it in cortland-ctl report.");
}

}  // namespace proof
