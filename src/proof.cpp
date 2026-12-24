#include "proof.h"

#include <QCoreApplication>
#include <QDir>
#include <QUrl>
#include <algorithm>
#include <QHash>
#include <QSet>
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
        const QJsonValue expect = po.value(QStringLiteral("expect"));
        if (!expect.isUndefined() && !expect.isNull()) {
            if (part.run.isEmpty())
                return fail(error, where + QStringLiteral("\"expect\" goes only with \"run\": it's what Cortland "
                                                          "checks in the command's output"));
            QString why;
            if (!parseExpect(expect, &part.expect, &why)) return fail(error, where + why);
        }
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
    if (r.cut) ran[QStringLiteral("cut")] = true;
    if (r.cut && !r.kept.isEmpty()) ran[QStringLiteral("kept")] = QJsonArray::fromStringList(r.kept);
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
    r.cut = ran.value(QStringLiteral("cut")).toBool();
    if (r.cut)
        for (const QJsonValue& v : ran.value(QStringLiteral("kept")).toArray())
            if (v.isString()) r.kept << v.toString();
    return r;
}

QJsonObject toJson(const Proof& p) {
    QJsonArray parts;
    for (const Part& part : p.parts) {
        QJsonObject po{{QStringLiteral("asked"), part.asked},
                       {QStringLiteral("proof"), part.proof},
                       {QStringLiteral("kind"), part.kind}};
        if (runs(part) || shoots(part)) {
            if (runs(part)) {
                po[QStringLiteral("run")] = part.run;
                if (part.expect.set) po[QStringLiteral("expect")] = expectToJson(part.expect);
            } else {
                po[QStringLiteral("steps")] = stepsToJson(part.steps);
            }
            po[QStringLiteral("result")] = ranToJson(part.ran);
        }
        parts.append(po);
    }
    QJsonObject o{{QStringLiteral("summary"), p.summary}, {QStringLiteral("parts"), parts}};
    if (p.wantCard) o[QStringLiteral("want")] = QStringLiteral("card");
    if (p.at.isValid()) o[QStringLiteral("atMs")] = p.at.toMSecsSinceEpoch();
    if (!p.site.isEmpty()) o[QStringLiteral("site")] = p.site;
    if (!p.asked.isEmpty()) o[QStringLiteral("asked")] = QJsonArray::fromStringList(p.asked);
    if (!p.askedFrom.isEmpty()) o[QStringLiteral("askedFrom")] = p.askedFrom;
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
        if (runs(part) && po.contains(QStringLiteral("expect")))
            parseExpect(po.value(QStringLiteral("expect")), &part.expect, nullptr);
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
    for (const QJsonValue& v : o.value(QStringLiteral("asked")).toArray())
        if (v.isString()) p.asked << v.toString();
    p.askedFrom = o.value(QStringLiteral("askedFrom")).toString();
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
        QStringLiteral("*.astro"),    QStringLiteral("*.mdx"),      QStringLiteral("*.sass"),
        QStringLiteral("*.less"),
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
    Config c{.always = strings(table.value(QStringLiteral("always"))), .never = strings(table.value(QStringLiteral("never")))};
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

bool missingSite(const Proof& p, const QStringList& changed, const Config& config) {
    if (!config.serve.isEmpty() && !config.url.isEmpty()) return false;
    for (const Part& part : p.parts)
        if (!part.ran.shots.isEmpty()) return false;
    for (const QString& f : cardFiles(changed, config))
        if (matchesAny(interfaceGlobs(), f)) return true;
    return false;
}

bool cardsOff(const QStringList& changed, const Config& config) {
    if (config.never.isEmpty() || changed.isEmpty()) return false;
    for (const QString& f : changed)
        if (matchesAny(config.always, f) || !matchesAny(config.never, f)) return false;
    return true;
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

bool checks(const Step& step) {
    return step.action == QLatin1String("expect") || step.action == QLatin1String("gone");
}

QString evidenceName(Evidence e) {
    switch (e) {
    case Evidence::Verified: return QStringLiteral("verified");
    case Evidence::Observed: return QStringLiteral("observed");
    case Evidence::Reported: return QStringLiteral("reported");
    case Evidence::Unverified: return QStringLiteral("unverified");
    case Evidence::Failed: return QStringLiteral("failed");
    case Evidence::Blocked: return QStringLiteral("blocked");
    case Evidence::Pending: return QStringLiteral("pending");
    }
    return {};
}

QString evidenceText(Evidence e) {
    switch (e) {
    case Evidence::Verified: return tr("verified");
    case Evidence::Observed: return tr("seen, not checked");
    case Evidence::Reported: return tr("the agent's word");
    case Evidence::Unverified: return tr("not proved");
    case Evidence::Failed: return tr("failed");
    case Evidence::Blocked: return tr("couldn't run");
    case Evidence::Pending: return tr("still running");
    }
    return {};
}

namespace {
QString quoted(const QString& s) { return QLatin1Char('"') + s + QLatin1Char('"'); }

bool isPending(const QString& state) {
    return state.isEmpty() || state == QLatin1String("running") || state == QLatin1String("waiting");
}
bool isBlocked(const QString& state) {
    return state == QLatin1String("error") || state == QLatin1String("skipped");
}

// What a screenshot step expects, for a line.
QString expectText(const Step& s) {
    if (s.action == QLatin1String("gone")) return tr("%1 is gone").arg(s.value);
    if (s.field) return tr("%1 has the value %2").arg(s.value, quoted(*s.field));
    if (s.text) return tr("%1 shows %2").arg(s.value, quoted(*s.text));
    return tr("%1 is visible").arg(s.value);
}

// Where an "open" goes, for telling whether it loads a fresh document: the
// site-relative URL it names.
QUrl openTarget(const QString& path) {
    return QUrl(QStringLiteral("http://site/")).resolved(QUrl(path.isEmpty() ? QStringLiteral("/") : path));
}

// Why a step's check only repeats what the steps typed: something was typed
// earlier and no fresh document has loaded since (the page still holds it,
// saved or not). A fresh document is a "reload", or an "open" of another
// page; an "open" that only changes the #fragment of the page that's open
// keeps it. It repeats the typing when it reads the field typed into (its
// value or its text, any part of it), or expects text that is part of what
// was typed, or holds it (whitespace and case aside).
QString echoOfTyping(const QList<Step>& steps, int at) {
    const Step& s = steps[at];
    if (s.action != QLatin1String("expect") || (!s.field && !s.text)) return {};
    const QString want = (s.field ? *s.field : *s.text).simplified().toLower();
    // The document each step runs in: a part starts on its first "open",
    // else at the site's root.
    QUrl page = openTarget(QStringLiteral("/"));
    int fresh = -1;  // the last step that loaded a fresh document before `at`
    for (int i = 0; i < at; ++i) {
        const Step& step = steps[i];
        if (step.action == QLatin1String("reload")) {
            fresh = i;
        } else if (step.action == QLatin1String("open")) {
            const QUrl to = openTarget(step.value);
            const bool sameDocument = to.hasFragment() && i > 0 &&
                                      to.adjusted(QUrl::RemoveFragment) == page.adjusted(QUrl::RemoveFragment);
            if (!sameDocument) fresh = i;
            page = to;
        }
    }
    for (int i = at - 1; i > fresh; --i) {
        const Step& before = steps[i];
        if (before.action != QLatin1String("type") || before.value.isEmpty()) continue;
        const QString typed = before.value.simplified().toLower();
        const bool sameField = before.into.isEmpty() || before.into == s.value;
        const bool partOfIt = !want.isEmpty() && typed.contains(want);
        const bool holdsIt = typed.size() >= 3 && want.contains(typed);
        if (sameField || partOfIt || holdsIt)
            return tr("it reads back what step %1 typed, with no reload or new page between: it shows the page, "
                      "not that anything was kept")
                .arg(i + 1);
    }
    return {};
}
}  // namespace

QList<Assertion> assertions(const Part& part) {
    QList<Assertion> out;
    const Ran& r = part.ran;
    if (shoots(part)) {
        QList<int> at;  // each assertion's step
        for (int i = 0; i < part.steps.size(); ++i) {
            const Step& step = part.steps[i];
            if (!checks(step)) continue;
            Assertion a{expectText(step), {}, true, {}};
            if (isPending(r.state)) a.state = QStringLiteral("pending");
            else if (r.state == QLatin1String("passed")) a.state = QStringLiteral("held");
            else if (r.state == QLatin1String("failed") && r.failedStep >= 0) {
                a.state = i < r.failedStep    ? QStringLiteral("held")
                          : i == r.failedStep ? QStringLiteral("failed")
                                              : QStringLiteral("notRun");
                if (i == r.failedStep) a.why = r.note;
            } else a.state = QStringLiteral("notRun");
            if (const QString echo = echoOfTyping(part.steps, i); !echo.isEmpty()) {
                a.counts = false;
                if (a.why.isEmpty()) a.why = echo;
            }
            out << a;
            at << i;
        }
        // A "gone" passes on any wrong page (an error page, a login, a blank
        // load): it counts only beside a positive check that held and counts
        // on the same page, with no open or reload between.
        QList<int> pageOf(part.steps.size());
        for (int i = 0, page = 0; i < part.steps.size(); ++i) {
            const QString& act = part.steps[i].action;
            if (act == QLatin1String("open") || act == QLatin1String("reload")) ++page;
            pageOf[i] = page;
        }
        for (int k = 0; k < out.size(); ++k) {
            if (part.steps[at[k]].action != QLatin1String("gone") || !out[k].counts) continue;
            bool anchored = false;
            for (int j = 0; j < out.size(); ++j)
                if (part.steps[at[j]].action == QLatin1String("expect") && pageOf[at[j]] == pageOf[at[k]] &&
                    out[j].counts && out[j].state == QLatin1String("held"))
                    anchored = true;
            if (!anchored) {
                out[k].counts = false;
                if (out[k].why.isEmpty())
                    out[k].why = tr("nothing seen on that page proves it's the right one (an error page has no such "
                                    "thing either): add an expect for something that should be there");
            }
        }
        return out;
    }
    if (!runs(part) || !part.expect.set) return out;
    const Expect& e = part.expect;
    const bool ran = r.state == QLatin1String("passed") || r.state == QLatin1String("failed");
    const bool exited = ran && r.exitCode >= 0;
    auto state = [&](bool held) {
        if (isPending(r.state)) return QStringLiteral("pending");
        if (!exited) return r.state == QLatin1String("timedOut") || r.state == QLatin1String("failed")
                                ? QStringLiteral("failed")
                                : QStringLiteral("notRun");
        return held ? QStringLiteral("held") : QStringLiteral("failed");
    };
    Assertion exit{tr("exit %1").arg(e.exit), state(r.exitCode == e.exit), true, {}};
    if (exit.state == QLatin1String("failed"))
        exit.why = exited ? tr("it exited %1").arg(r.exitCode) : ranText(part);
    out << exit;
    // Only what the process printed: with nothing cut that's `output`; cut,
    // it's the head and tail kept, each on its own, never the mark between.
    auto printed = [&r](const QString& text) {
        if (!r.cut) return r.output.contains(text);
        for (const QString& piece : r.kept)
            if (piece.contains(text)) return true;
        return false;
    };
    for (const QString& text : e.contains) {
        Assertion a{tr("output has %1").arg(quoted(text)), {}, true, {}};
        const bool found = printed(text);
        if (!exited) a.state = state(false) == QLatin1String("pending") ? QStringLiteral("pending") : QStringLiteral("notRun");
        else if (found) a.state = QStringLiteral("held");
        else if (r.cut) {
            a.state = QStringLiteral("unknown");
            a.why = tr("not in the output Cortland kept; the middle was cut, so it may be there");
        } else {
            a.state = QStringLiteral("failed");
            a.why = tr("not in the output");
        }
        if (text.trimmed().isEmpty()) {
            // Stored before blank texts were refused: spaces prove nothing.
            a.counts = false;
            if (a.why.isEmpty()) a.why = tr("blank text is in almost any output, so it proves nothing");
        } else if (part.run.contains(text)) {
            a.counts = false;
            if (a.why.isEmpty()) a.why = tr("the command itself has this text, so its output proves nothing");
        }
        out << a;
    }
    for (const QString& text : e.lacks) {
        Assertion a{tr("output lacks %1").arg(quoted(text)), {}, true, {}};
        const bool found = printed(text);
        if (!exited) a.state = state(false) == QLatin1String("pending") ? QStringLiteral("pending") : QStringLiteral("notRun");
        else if (found) {
            a.state = QStringLiteral("failed");
            a.why = tr("it's in the output");
        } else if (r.cut) {
            a.state = QStringLiteral("unknown");
            a.why = tr("the middle of the output was cut, so it may be there");
        } else a.state = QStringLiteral("held");
        // Missing text proves little alone: a failing command, the wrong
        // program, an empty run all lack it. It counts only beside a
        // "contains" that held and counts.
        bool anchored = false;
        for (int j = 1; j <= e.contains.size() && j < out.size(); ++j)
            if (out[j].counts && out[j].state == QLatin1String("held")) anchored = true;
        if (!anchored) {
            a.counts = false;
            if (a.why.isEmpty())
                a.why = tr("any output without it passes, the wrong one too: add a \"contains\" for what it should print");
        }
        out << a;
    }
    return out;
}

Evidence evidence(const Part& part) {
    if (!runs(part) && !shoots(part))
        return part.proof.trimmed().isEmpty() ? Evidence::Unverified : Evidence::Reported;
    const QString& st = part.ran.state;
    if (isPending(st)) return Evidence::Pending;
    if (isBlocked(st)) return Evidence::Blocked;
    const QList<Assertion> list = assertions(part);
    bool anyFailed = false, anyUnknown = false, verifies = false;
    for (const Assertion& a : list) {
        if (a.state == QLatin1String("failed")) anyFailed = true;
        if (a.state == QLatin1String("unknown")) anyUnknown = true;
    }
    if (shoots(part)) {
        if (st != QLatin1String("passed") || anyFailed) return Evidence::Failed;
        for (const Assertion& a : list)
            if (a.counts && a.state == QLatin1String("held")) verifies = true;
        return verifies ? Evidence::Verified : Evidence::Observed;
    }
    // A command.
    if (st == QLatin1String("timedOut")) return Evidence::Failed;
    if (!part.expect.set) return st == QLatin1String("passed") ? Evidence::Observed : Evidence::Failed;
    if (anyFailed) return Evidence::Failed;
    if (anyUnknown) return Evidence::Observed;
    // The exit code alone shows only that something ran: the output has to
    // show what was asked.
    for (qsizetype i = 1; i <= part.expect.contains.size() && i < list.size(); ++i)
        if (list[i].counts && list[i].state == QLatin1String("held")) verifies = true;
    return verifies ? Evidence::Verified : Evidence::Observed;
}

bool proved(const Part& part) { return evidence(part) == Evidence::Verified; }

bool parseExpect(const QJsonValue& value, Expect* out, QString* error) {
    if (!value.isObject())
        return fail(error, QStringLiteral("\"expect\" must be an object such as {\"exit\": 0, \"contains\": [\"Saved\"]}"));
    const QJsonObject o = value.toObject();
    Expect e;
    e.set = true;
    for (auto it = o.begin(); it != o.end(); ++it)
        if (it.key() != QLatin1String("exit") && it.key() != QLatin1String("contains") && it.key() != QLatin1String("lacks"))
            return fail(error, QStringLiteral("\"expect\": \"%1\" isn't known; use exit, contains or lacks").arg(it.key()));
    if (o.isEmpty()) return fail(error, QStringLiteral("\"expect\" is empty: give exit, contains or lacks"));
    const QJsonValue exit = o.value(QStringLiteral("exit"));
    if (!exit.isUndefined() && !exit.isNull()) {
        const double n = exit.toDouble(-1);
        if (!exit.isDouble() || n < 0 || n > 255 || n != double(int(n)))
            return fail(error, QStringLiteral("\"expect\": \"exit\" is a number from 0 to 255"));
        e.exit = int(n);
    }
    auto texts = [&](const char* key, QStringList* list) {
        const QJsonValue v = o.value(QLatin1String(key));
        if (v.isUndefined() || v.isNull()) return true;
        QJsonArray a;
        if (v.isString()) a.append(v);
        else if (v.isArray()) a = v.toArray();
        else return fail(error, QStringLiteral("\"expect\": \"%1\" is text or a list of texts").arg(QLatin1String(key)));
        if (a.size() > kMaxExpectTexts)
            return fail(error, QStringLiteral("\"expect\": at most %1 texts in \"%2\"").arg(kMaxExpectTexts).arg(QLatin1String(key)));
        for (const QJsonValue& t : a) {
            if (!t.isString() || t.toString().isEmpty())
                return fail(error, QStringLiteral("\"expect\": \"%1\" has an empty or non-text entry").arg(QLatin1String(key)));
            // Spaces alone are in almost any output: they prove nothing.
            if (qstrcmp(key, "contains") == 0 && t.toString().trimmed().isEmpty())
                return fail(error, QStringLiteral("\"expect\": \"contains\" has a blank entry; expect text the "
                                                  "command prints"));
            if (t.toString().size() > kMaxStepText)
                return fail(error, QStringLiteral("\"expect\": an entry in \"%1\" is too long: keep it under %2 characters")
                                       .arg(QLatin1String(key)).arg(kMaxStepText));
            *list << t.toString();
        }
        return true;
    };
    if (!texts("contains", &e.contains) || !texts("lacks", &e.lacks)) return false;
    if (out) *out = e;
    return true;
}

QJsonObject expectToJson(const Expect& e) {
    QJsonObject o{{QStringLiteral("exit"), e.exit}};
    if (!e.contains.isEmpty()) o[QStringLiteral("contains")] = QJsonArray::fromStringList(e.contains);
    if (!e.lacks.isEmpty()) o[QStringLiteral("lacks")] = QJsonArray::fromStringList(e.lacks);
    return o;
}

namespace {
// Lower case, letters and digits, single spaces. "+" and "#" right after a
// letter, digit or another of them stay in the word, so "C", "C++" and "C#"
// are three different words. A word that starts with "-" or "--" is a flag:
// its dashes stay and its case is kept, so "-v" and "-V" differ.
QString plain(const QString& s) {
    QString out;
    out.reserve(s.size());
    bool space = false;
    bool flag = false;  // in a word that started with "-"
    for (qsizetype i = 0; i < s.size(); ++i) {
        const QChar c = s[i];
        // "don't" is one word: "dont".
        if (c == QLatin1Char('\'') || c == QChar(0x2019)) continue;
        const bool wordStart = out.isEmpty() || space;
        if (c == QLatin1Char('-') && wordStart) {
            qsizetype j = i;
            while (j < s.size() && s[j] == QLatin1Char('-')) ++j;
            if (j - i <= 2 && j < s.size() && s[j].isLetterOrNumber()) {
                if (!out.isEmpty()) out += QLatin1Char(' ');
                out += s.mid(i, j - i);
                space = false;
                flag = true;
                i = j - 1;
                continue;
            }
        }
        if (c.isLetterOrNumber()) {
            if (space && !out.isEmpty()) out += QLatin1Char(' ');
            if (space || out.isEmpty()) flag = false;
            space = false;
            out += flag ? c : c.toLower();
        } else if ((c == QLatin1Char('+') || c == QLatin1Char('#')) && !space && !out.isEmpty()) {
            out += c;
        } else if (flag && c == QLatin1Char('-') && !space && i + 1 < s.size() && s[i + 1].isLetterOrNumber()) {
            out += c;  // "--dry-run" is one flag
        } else {
            space = true;
        }
    }
    return out;
}
const QSet<QString>& stopWords() {
    static const QSet<QString> words = {
        QStringLiteral("the"),  QStringLiteral("and"),  QStringLiteral("for"),  QStringLiteral("with"),
        QStringLiteral("that"), QStringLiteral("this"), QStringLiteral("from"), QStringLiteral("into"),
        QStringLiteral("its"),  QStringLiteral("are"),  QStringLiteral("was"),
        QStringLiteral("but"),  QStringLiteral("all"),  QStringLiteral("any"),  QStringLiteral("can"),
        QStringLiteral("when"), QStringLiteral("then"), QStringLiteral("make"), QStringLiteral("should"),
        QStringLiteral("have"), QStringLiteral("has"),  QStringLiteral("they"), QStringLiteral("them"),
        QStringLiteral("you"),  QStringLiteral("your"), QStringLiteral("our"),  QStringLiteral("each"),
        // Short ones: every other word counts, however short ("C", "Go").
        QStringLiteral("a"),    QStringLiteral("an"),   QStringLiteral("to"),   QStringLiteral("of"),
        QStringLiteral("in"),   QStringLiteral("on"),   QStringLiteral("is"),   QStringLiteral("be"),
        QStringLiteral("it"),   QStringLiteral("as"),   QStringLiteral("or"),   QStringLiteral("at"),
        QStringLiteral("by"),   QStringLiteral("if"),   QStringLiteral("so"),   QStringLiteral("we")};
    return words;
}
QStringList words(const QString& plainText) {
    QStringList out;
    for (const QString& w : plainText.split(QLatin1Char(' '), Qt::SkipEmptyParts))
        if (!stopWords().contains(w) && !out.contains(w)) out << w;
    return out;
}
}  // namespace


namespace {
// The text's markdown lists (outside code fences), each the top-level
// items' text. An item keeps everything that belongs to it: its indented
// wrapped lines, and its nested items ("; " between), so "- Export CSV" over
// "  and PDF" is "Export CSV and PDF". A line that isn't indented straight
// after an item ("- CSV" then "Imports:") may go on the item or start
// something new: `unclear` is set, and the text has no reliable checklist.
QList<QStringList> listsIn(const QString& text, bool* unclear) {
    static const QRegularExpression item(
        QStringLiteral("^( *)(?:[-*+]|\\d{1,3}[.)])\\s+(?:\\[[ xX]\\]\\s+)?(\\S.*)$"));
    static const QRegularExpression fence(QStringLiteral("^\\s*(```|~~~)"));
    QList<QStringList> lists;
    bool inList = false, inFence = false;
    bool afterItem = false;  // the line before was the item's, not blank
    qsizetype top = 0;       // the indent of the list's items
    *unclear = false;
    auto add = [&](const QString& more, const QString& joint) {
        const QString what = more.simplified();
        if (!what.isEmpty() && !lists.last().isEmpty()) lists.last().last() += joint + what;
    };
    for (const QString& raw : text.split(QLatin1Char('\n'))) {
        const QString line = QString(raw).remove(QLatin1Char('\r')).replace(QLatin1Char('\t'), QStringLiteral("    "));
        if (fence.match(line).hasMatch()) {
            inFence = !inFence;
            inList = afterItem = false;
            continue;
        }
        if (inFence) continue;
        if (line.trimmed().isEmpty()) {
            afterItem = false;  // a blank line: the list may go on
            continue;
        }
        const QRegularExpressionMatch m = item.match(line);
        const qsizetype indent = line.size() - QString(line).remove(QRegularExpression(QStringLiteral("^ +"))).size();
        if (inList && indent > top) {
            // The item's own: a nested item, or a wrapped line.
            if (m.hasMatch()) add(m.captured(2), QStringLiteral("; "));
            else add(line, QStringLiteral(" "));
            afterItem = true;
            continue;
        }
        if (m.hasMatch() && indent <= 3) {
            if (!inList) {
                lists << QStringList();
                top = indent;
            }
            inList = afterItem = true;
            lists.last() << m.captured(2).simplified();
            continue;
        }
        if (inList && afterItem) *unclear = true;
        inList = afterItem = false;
    }
    for (QStringList& list : lists) list.removeAll(QString());
    return lists;
}
}  // namespace

QStringList requirementsIn(const QString& text) {
    bool unclear = false;
    const QList<QStringList> lists = listsIn(text, &unclear);
    if (unclear || lists.size() != 1 || lists.first().isEmpty() || lists.first().size() > kMaxParts) return {};
    return lists.first();
}

QStringList askedFor(const QString& request, const QString& part, bool soleWorker, QString* from) {
    QStringList out = soleWorker ? requirementsIn(request) : QStringList();
    // A sole worker's request with lists, but no one checklist (two lists,
    // or too long): what it asks for is unclear, and the part's list, a
    // piece of it, mustn't stand in for it. Coverage stays unknown.
    if (soleWorker && out.isEmpty()) {
        bool listed = false;
        for (const QStringList& list : listsIn(request, &listed))
            if (!list.isEmpty()) listed = true;
        if (listed) {
            if (from) from->clear();
            return {};
        }
    }
    const QStringList own = requirementsIn(part);
    const bool fromRequest = !out.isEmpty();
    bool added = false;
    // Only an item the request already has is left out; the part's own
    // items are all kept, even two that read the same (they're ambiguous
    // then, and cover nothing).
    const QStringList requested = out;
    for (const QString& item : own) {
        bool same = false;
        for (const QString& had : requested)
            if (plain(had) == plain(item)) same = true;
        if (!same) {
            out << item;
            added = true;
        }
    }
    if (from)
        *from = out.isEmpty()   ? QString()
                : !fromRequest  ? QStringLiteral("part")
                : added         ? QStringLiteral("both")
                                : QStringLiteral("request");
    return out;
}

namespace {
// Words that turn a requirement around: "Cancel must not save settings" isn't
// "Cancel must save settings".
bool negates(const QString& word) {
    static const QSet<QString> words = {
        QStringLiteral("not"),     QStringLiteral("no"),      QStringLiteral("never"),   QStringLiteral("without"),
        QStringLiteral("dont"),    QStringLiteral("doesnt"),  QStringLiteral("didnt"),   QStringLiteral("cant"),
        QStringLiteral("cannot"),  QStringLiteral("shouldnt"), QStringLiteral("mustnt"), QStringLiteral("wont"),
        QStringLiteral("isnt"),    QStringLiteral("arent"),   QStringLiteral("nor"),     QStringLiteral("none")};
    return words.contains(word);
}
QStringList negations(const QString& plainText) {
    QStringList out;
    for (const QString& w : plainText.split(QLatin1Char(' '), Qt::SkipEmptyParts))
        if (negates(w) && !out.contains(w)) out << w;
    std::sort(out.begin(), out.end());
    return out;
}

// How well an agent's `asked` matches a requirement: 2 when it is the
// requirement (equal, ignoring case and punctuation), 1 for a partial match
// (every one of the requirement's words but "the", "a", … is in it, and
// both say "not", "never", … alike), 0 for none. A part that only contains
// an item ("Cancel must not save settings" holds "save settings") or shares
// most of its words ("Export invoices as CSV" and "… as PDF") is no more
// than partial, or nothing.
int matchStrength(const QString& asked, const QString& requirement) {
    const QString a = plain(asked), r = plain(requirement);
    if (a.isEmpty() || r.isEmpty()) return 0;
    if (a == r) return 2;
    if (negations(a) != negations(r)) return 0;
    const QStringList need = words(r);
    if (need.isEmpty()) return 0;
    const QStringList have = words(a);
    for (const QString& w : need)
        if (!have.contains(w)) return 0;
    return 1;
}
}  // namespace

bool covers(const QString& asked, const QString& requirement) { return matchStrength(asked, requirement) > 0; }

QList<QList<int>> coverage(const QStringList& asked, const QList<Part>& parts) {
    QList<QList<int>> out(asked.size());
    for (int i = 0; i < parts.size(); ++i) {
        QList<int> exact, partial;
        for (int r = 0; r < asked.size(); ++r) {
            const int m = matchStrength(parts[i].asked, asked[r]);
            if (m == 2) exact << r;
            else if (m == 1) partial << r;
        }
        // A part that is an item covers only that item, never another
        // through shared words. A match that fits more than one item is
        // ambiguous and covers none: two items that read the same once case
        // and punctuation are gone, or a partial match of several.
        const QList<int> by = exact.size() == 1                         ? exact
                              : exact.isEmpty() && partial.size() == 1 ? partial
                                                                       : QList<int>();
        for (int r : by) out[r] << i;
    }
    return out;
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

namespace {
// What capOutput keeps: the head and tail at line ends, and the bytes cut.
struct Capped {
    bool whole = true;
    QByteArray head, tail;
    qint64 cut = 0;
};
Capped capped(const QByteArray& head, const QByteArray& tail, qint64 dropped, int cap) {
    const int half = cap / 2;
    Capped c;
    QByteArray h = head;
    QByteArray t = tail;
    c.cut = dropped;
    if (c.cut == 0 && h.size() + t.size() <= cap) {
        c.head = h + t;
        return c;
    }
    c.whole = false;
    // Too much: the first and last half of the cap, at line ends.
    if (h.size() > half) {
        c.cut += h.size() - half;
        h.truncate(half);
    }
    if (t.size() > half) {
        c.cut += t.size() - half;
        t = t.right(half);
    }
    c.head = wholeLines(h, true);
    c.tail = wholeLines(t, false);
    c.cut += (h.size() - c.head.size()) + (t.size() - c.tail.size());
    return c;
}
}  // namespace

QString capOutput(const QByteArray& head, const QByteArray& tail, qint64 dropped, int cap) {
    const Capped c = capped(head, tail, dropped, cap);
    if (c.whole) return QString::fromUtf8(c.head);
    QString out = QString::fromUtf8(c.head);
    if (!out.isEmpty() && !out.endsWith('\n')) out += '\n';
    out += tr("[… %1 cut …]").arg(humanBytes(c.cut));
    if (!c.tail.isEmpty()) out += '\n' + QString::fromUtf8(c.tail);
    return out;
}

QList<QByteArray> keptOutput(const QByteArray& head, const QByteArray& tail, qint64 dropped, int cap) {
    const Capped c = capped(head, tail, dropped, cap);
    if (c.whole) return {c.head};
    return {c.head, c.tail};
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

bool sameProof(const Proof& a, const Proof& b) {
    return a.at.isValid() && b.at.isValid() && a.at.toMSecsSinceEpoch() == b.at.toMSecsSinceEpoch() &&
           std::equal(a.parts.cbegin(), a.parts.cend(), b.parts.cbegin(), b.parts.cend(),
                      [](const Part& x, const Part& y) { return x.asked == y.asked && x.run == y.run && x.steps == y.steps; });
}

bool takeResults(Proof* p, const Proof& again) {
    if (!sameProof(*p, again)) return false;
    for (qsizetype i = 0; i < p->parts.size(); ++i) p->parts[i].ran = again.parts[i].ran;
    p->site = again.site;
    return true;
}

QString againLog(const Proof& p) {
    QStringList lines{tr("Run again from the proof card.")};
    for (const QString& log : {ranLog(p), shotLog(p)})
        if (!log.isEmpty()) lines << log;
    return lines.join(QLatin1Char('\n'));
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
            lines << QStringLiteral("%1 $ %2 → %3 (%4)")
                         .arg(markOf(evidence(part)), part.run.simplified(), ranText(part),
                              evidenceText(evidence(part)));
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
            lines << QStringLiteral("%1 %2 → %3 (%4)")
                         .arg(markOf(evidence(part)), part.asked.simplified(), ranText(part),
                              evidenceText(evidence(part)));
    if (lines.isEmpty()) return {};
    return tr("Took the proof's screenshots:") + QLatin1Char('\n') + lines.join(QLatin1Char('\n'));
}

QString shotsDirectory() {
    QString cache = qEnvironmentVariable("XDG_CACHE_HOME");
    if (cache.isEmpty() || !QDir::isAbsolutePath(cache)) cache = QDir::homePath() + QStringLiteral("/.cache");
    return QDir::cleanPath(cache + QStringLiteral("/cortland/proof-shots"));
}

namespace {
const QStringList kActions = {QStringLiteral("open"),   QStringLiteral("click"),  QStringLiteral("type"),
                              QStringLiteral("wait"),   QStringLiteral("shot"),   QStringLiteral("reload"),
                              QStringLiteral("expect"), QStringLiteral("gone")};
// Keys that go with a step rather than name one, and the step they go with.
const QHash<QString, QString> kExtras = {{QStringLiteral("into"), QStringLiteral("type")},
                                         {QStringLiteral("text"), QStringLiteral("expect")},
                                         {QStringLiteral("value"), QStringLiteral("expect")}};
}  // namespace

namespace {
// A "text=…" selector with no text once whitespace and quotes are gone: it
// would match anything, since every element's text includes "".
bool blankTextSelector(const QString& selector) {
    if (!selector.startsWith(QStringLiteral("text="))) return false;
    QString t = selector.mid(5).simplified();
    if (t.size() > 1 && ((t.startsWith('"') && t.endsWith('"')) || (t.startsWith('\'') && t.endsWith('\''))))
        t = t.mid(1, t.size() - 2).simplified();
    return t.isEmpty();
}

// The element a CSS selector names by tag, when every alternative names one
// that isn't a form field ("li", "div > p", "h1.title"): such a selector has
// no value to check. Empty when any alternative could be a field (an input,
// textarea or select, or no tag, as in "#name" or ".x", which only the page
// can tell). "text=" finds by shown text, so the page tells that too.
QString nonFieldTag(const QString& selector) {
    if (selector.startsWith(QStringLiteral("text="))) return {};
    // Brackets and parentheses hold attribute values and pseudo-class
    // arguments, which may hold anything, commas and spaces included.
    QString flat;
    int depth = 0;
    for (const QChar c : selector) {
        if (c == QLatin1Char('[') || c == QLatin1Char('(')) {
            if (!depth++) flat += c;
        } else if (c == QLatin1Char(']') || c == QLatin1Char(')')) {
            if (depth && !--depth) flat += c;
        } else if (!depth) {
            flat += c;
        }
    }
    static const QRegularExpression last(QStringLiteral("([^\\s>+~]*)\\s*$"));
    static const QRegularExpression tag(QStringLiteral("^(?:[\\w-]*\\|)?([A-Za-z][\\w-]*)"));
    QString named;
    for (const QString& alt : flat.split(QLatin1Char(','))) {
        const QString compound = last.match(alt).captured(1);
        const QString t = tag.match(compound).captured(1).toLower();
        if (t.isEmpty() || t == QLatin1String("input") || t == QLatin1String("textarea") || t == QLatin1String("select"))
            return {};
        if (named.isEmpty()) named = t;
    }
    return named;
}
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
            if (kExtras.contains(it.key())) continue;
            if (!kActions.contains(it.key()))
                return fail(error, where + QStringLiteral("\"%1\" isn't a step; use one of %2")
                                               .arg(it.key(), kActions.join(QStringLiteral(", "))));
            if (!step.action.isEmpty())
                return fail(error, where + QStringLiteral("one step per object (\"%1\" and \"%2\")").arg(step.action, it.key()));
            step.action = it.key();
        }
        if (step.action.isEmpty())
            return fail(error, where + QStringLiteral("names no step; use one of %1").arg(kActions.join(QStringLiteral(", "))));
        for (auto it = kExtras.cbegin(); it != kExtras.cend(); ++it)
            if (o.contains(it.key()) && step.action != it.value())
                return fail(error, where + QStringLiteral("\"%1\" goes only with \"%2\"").arg(it.key(), it.value()));
        const QJsonValue v = o.value(step.action);
        if (step.action == QLatin1String("reload")) {
            if (!(v.isBool() && v.toBool()) && !(v.isString() && v.toString().isEmpty()))
                return fail(error, where + QStringLiteral("\"reload\" takes true: {\"reload\": true}"));
        } else if (step.action == QLatin1String("wait") && v.isDouble()) {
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
            const bool selects = step.action != QLatin1String("shot") && step.action != QLatin1String("open") &&
                                 step.action != QLatin1String("type");
            if (selects && blankTextSelector(step.value))
                return fail(error, where + QStringLiteral("\"%1\": \"text=\" has no text to find").arg(step.action));
        }
        if (step.action == QLatin1String("open")) {
            // A path on the site: never another site, nor a file.
            const QUrl u(step.value.isEmpty() ? QStringLiteral("/") : step.value);
            if (!u.isValid() || !u.scheme().isEmpty() || !u.host().isEmpty() || step.value.startsWith(QStringLiteral("//")) ||
                step.value.contains(QLatin1Char('\\')))
                return fail(error, where + QStringLiteral("\"open\" takes a path on the site, such as \"/settings\", "
                                                          "not \"%1\"").arg(step.value));
        }
        if (step.action == QLatin1String("expect")) {
            if (o.contains(QStringLiteral("text")) && o.contains(QStringLiteral("value")))
                return fail(error, where + QStringLiteral("\"expect\" takes \"text\" or \"value\", not both"));
            for (const char* key : {"text", "value"}) {
                const QJsonValue want = o.value(QLatin1String(key));
                if (want.isUndefined() || want.isNull()) continue;
                if (!want.isString()) return fail(error, where + QStringLiteral("\"%1\" must be a string").arg(QLatin1String(key)));
                if (want.toString().size() > kMaxStepText)
                    return fail(error, where + QStringLiteral("\"%1\" is too long").arg(QLatin1String(key)));
                if (qstrcmp(key, "text") == 0) step.text = want.toString();
                else step.field = want.toString();
            }
            // Blank once its spaces are gone, as the page compares it: it
            // would be in any text. A "value" may be empty: an empty field.
            if (step.text && step.text->simplified().isEmpty())
                return fail(error, where + QStringLiteral("\"text\" is blank; leave it out to expect only that it's visible"));
            // Only a field has a value; "value" on anything else would
            // never hold, or would read something the person doesn't see.
            if (step.field) {
                const QString tag = nonFieldTag(step.value);
                if (!tag.isEmpty())
                    return fail(error, where + QStringLiteral("\"value\" is for a form field (input, textarea or select), "
                                                              "and %1 is a <%2>; use \"text\" for what it shows")
                                                   .arg(step.value, tag));
            }
        }
        if (step.action == QLatin1String("type")) {
            const QJsonValue into = o.value(QStringLiteral("into"));
            if (!into.isUndefined() && !into.isNull()) {
                if (!into.isString()) return fail(error, where + QStringLiteral("\"into\" must be a selector"));
                step.into = into.toString().trimmed();
                if (step.into.size() > kMaxStepText)
                    return fail(error, where + QStringLiteral("\"into\" is too long"));
                if (blankTextSelector(step.into))
                    return fail(error, where + QStringLiteral("\"into\": \"text=\" has no text to find"));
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
        else if (s.action == QLatin1String("reload")) o[s.action] = true;
        else o[s.action] = s.value;
        if (!s.into.isEmpty()) o[QStringLiteral("into")] = s.into;
        if (s.text) o[QStringLiteral("text")] = *s.text;
        if (s.field) o[QStringLiteral("value")] = *s.field;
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
    if (s.action == QLatin1String("reload")) return QStringLiteral("reload");
    if (s.action == QLatin1String("expect") && s.field)
        return QStringLiteral("expect %1 value \"%2\"").arg(s.value, *s.field);
    if (s.action == QLatin1String("expect") && s.text)
        return QStringLiteral("expect %1 text \"%2\"").arg(s.value, *s.text);
    return s.action + QLatin1Char(' ') + s.value;
}

QString markOf(Evidence e) {
    switch (e) {
    case Evidence::Verified: return QStringLiteral("✓");
    case Evidence::Observed:
    case Evidence::Reported: return QStringLiteral("~");
    case Evidence::Pending: return QStringLiteral("…");
    case Evidence::Unverified:
    case Evidence::Failed:
    case Evidence::Blocked: break;
    }
    return QStringLiteral("✗");
}

QString cardText(const Proof& p) {
    QStringList lines{p.summary.simplified()};
    for (const Part& part : p.parts) {
        const QString asked = part.asked.simplified();
        const Evidence e = evidence(part);
        const QString mark = markOf(e);
        QString detail;
        if (shoots(part)) {
            detail = (part.steps.size() == 1 ? tr("1 step in a browser") : tr("%1 steps in a browser").arg(part.steps.size())) +
                     QStringLiteral(" → ") + ranText(part);
        } else if (runs(part)) {
            detail = QStringLiteral("$ %1 → %2").arg(part.run.simplified(), ranText(part));
        } else if (e == Evidence::Unverified) {
            lines << QStringLiteral("%1 %2: %3").arg(mark, asked, tr("not proved"));
            continue;
        } else {
            detail = QStringLiteral("%1 (%2)").arg(part.proof.simplified(), part.kind);
        }
        lines << QStringLiteral("%1 %2: %3 — %4").arg(mark, asked, detail, evidenceText(e));
    }
    const QList<QList<int>> cover = coverage(p.asked, p.parts);
    for (qsizetype i = 0; i < cover.size(); ++i)
        if (cover[i].isEmpty()) lines << QStringLiteral("✗ %1: %2").arg(p.asked[i].simplified(), tr("asked for, no part shows it"));
    return lines.join(QLatin1Char('\n'));
}

QStringList hints(const Proof& p) {
    QStringList out;
    for (const Part& part : p.parts) {
        const QString asked = QLatin1Char('"') + part.asked.simplified() + QLatin1Char('"');
        if (runs(part)) {
            if (!part.expect.set || part.expect.contains.isEmpty()) {
                out << tr("%1: Cortland runs it but has nothing to check the output against; add \"expect\": "
                          "{\"contains\": [\"<text it must print>\"]} to make it verified")
                           .arg(asked);
                continue;
            }
            bool counts = false;
            for (const QString& text : part.expect.contains)
                if (!part.run.contains(text)) counts = true;
            if (!counts)
                out << tr("%1: every text in \"contains\" is in the command itself, so its output can't verify it")
                           .arg(asked);
        } else if (shoots(part)) {
            // As if every step worked: does any check count?
            Part as = part;
            as.ran = Ran{};
            as.ran.state = QStringLiteral("passed");
            bool counts = false;
            QString why;
            for (const Assertion& a : assertions(as)) {
                if (a.counts) counts = true;
                else if (why.isEmpty()) why = a.why;
            }
            if (!counts)
                out << (why.isEmpty() ? tr("%1: no \"expect\" or \"gone\" step, so the screenshots are shown, not "
                                           "checked")
                                            .arg(asked)
                                      : tr("%1: its expect doesn't count: %2").arg(asked, why));
        } else if (!part.proof.trimmed().isEmpty()) {
            out << tr("%1: a %2 part is your word only; give a command to run with \"expect\", or steps with "
                      "\"expect\", to make it verified")
                       .arg(asked, part.kind);
        }
    }
    return out;
}

QJsonObject results(const Proof& p) {
    QJsonObject counts{{QStringLiteral("parts"), int(p.parts.size())}};
    for (const char* k : {"verified", "observed", "reported", "unverified", "failed", "blocked", "pending"})
        counts[QLatin1String(k)] = 0;
    const QList<QList<int>> cover = coverage(p.asked, p.parts);
    QList<QJsonArray> coversOf(p.parts.size());
    QJsonArray asked;
    int missing = 0;
    for (qsizetype r = 0; r < p.asked.size(); ++r) {
        QString state = QStringLiteral("missing");
        QJsonArray by;
        for (int i : cover.value(r)) {
            by << i;
            coversOf[i] << int(r);
            if (proved(p.parts[i])) state = QStringLiteral("verified");
            else if (state == QLatin1String("missing")) state = QStringLiteral("weak");
        }
        if (by.isEmpty()) ++missing;
        asked << QJsonObject{{QStringLiteral("requirement"), p.asked[r]},
                             {QStringLiteral("state"), state},
                             {QStringLiteral("parts"), by}};
    }
    counts[QStringLiteral("missing")] = missing;

    QJsonArray parts;
    bool anyFailed = false, anyPending = false, allVerified = !p.parts.isEmpty();
    for (qsizetype i = 0; i < p.parts.size(); ++i) {
        const Part& part = p.parts[i];
        const Evidence e = evidence(part);
        const QString name = evidenceName(e);
        counts[name] = counts.value(name).toInt() + 1;
        anyFailed = anyFailed || e == Evidence::Failed;
        anyPending = anyPending || e == Evidence::Pending;
        allVerified = allVerified && e == Evidence::Verified;
        const bool cortland = runs(part) || shoots(part);
        QJsonObject o{{QStringLiteral("asked"), part.asked.trimmed()},
                      {QStringLiteral("kind"), part.kind.isEmpty() ? QStringLiteral("note") : part.kind},
                      {QStringLiteral("source"), cortland ? QStringLiteral("cortland") : QStringLiteral("agent")},
                      {QStringLiteral("claim"), part.proof.trimmed()},
                      {QStringLiteral("outcome"), name},
                      {QStringLiteral("covers"), coversOf[i]}};
        if (runs(part)) {
            o[QStringLiteral("run")] = part.run;
            if (part.expect.set) o[QStringLiteral("expect")] = expectToJson(part.expect);
        }
        if (shoots(part)) {
            QJsonArray steps;
            for (const Step& s : part.steps) steps << stepText(s);
            o[QStringLiteral("steps")] = steps;
        }
        if (cortland) {
            const Ran& ran = part.ran;
            o[QStringLiteral("state")] = ran.state;
            o[QStringLiteral("status")] = ranText(part);
            if (runs(part) && ran.exitCode >= 0) o[QStringLiteral("exit_code")] = ran.exitCode;
            if (ran.durationMs > 0) o[QStringLiteral("duration_ms")] = ran.durationMs;
            if (!ran.note.isEmpty()) o[QStringLiteral("error")] = ran.note;
            if (ran.failedStep >= 0) o[QStringLiteral("failed_step")] = ran.failedStep;
            if (!ran.output.isEmpty()) o[QStringLiteral("output")] = ran.output;
            if (ran.cut) o[QStringLiteral("cut")] = true;
            if (!ran.shots.isEmpty()) {
                QJsonArray shots;
                for (const Shot& s : ran.shots)
                    shots << QJsonObject{{QStringLiteral("label"), s.label},
                                         {QStringLiteral("path"), s.path},
                                         {QStringLiteral("failure"), s.failure}};
                o[QStringLiteral("shots")] = shots;
            }
        }
        QJsonArray checks;
        for (const Assertion& a : assertions(part))
            checks << QJsonObject{{QStringLiteral("what"), a.what},
                                  {QStringLiteral("state"), a.state},
                                  {QStringLiteral("counts"), a.counts},
                                  {QStringLiteral("why"), a.why}};
        o[QStringLiteral("assertions")] = checks;
        parts << o;
    }
    // With no checklist nothing says the parts are everything asked, so all
    // of them verified is still only "as far as shown": needs_a_look.
    const QString outcome = anyFailed                    ? QStringLiteral("failed")
                            : anyPending                 ? QStringLiteral("pending")
                            : allVerified && missing == 0 && !p.asked.isEmpty() ? QStringLiteral("verified")
                                                                                : QStringLiteral("needs_a_look");
    QJsonObject out{{QStringLiteral("summary"), p.summary},
                    {QStringLiteral("outcome"), outcome},
                    {QStringLiteral("counts"), counts},
                    {QStringLiteral("coverage"), p.asked.isEmpty() ? QStringLiteral("unknown") : QStringLiteral("known")},
                    {QStringLiteral("asked_from"), p.askedFrom},
                    {QStringLiteral("asked"), asked},
                    {QStringLiteral("parts"), parts}};
    if (p.at.isValid()) {
        out[QStringLiteral("at")] = p.at.toUTC().toString(Qt::ISODateWithMs);
        out[QStringLiteral("atMs")] = p.at.toMSecsSinceEpoch();
    }
    if (!p.site.isEmpty()) out[QStringLiteral("site")] = p.site;
    return out;
}

QJsonObject workerResults(const QJsonObject& o, const QString& request, const QString& part, bool soleWorker) {
    Proof p = stored(o);
    p.asked = askedFor(request, part, soleWorker, &p.askedFrom);
    return results(p);
}

QString rulesText() {
    return QStringLiteral(
        "Prove the outcome, not that you did the work: run what you changed and show what it does now. If people "
        "use it in a browser, use screenshot steps with an expect. If you changed a value, config or copy, show the "
        "new value and where it came from. Every claim in the summary needs a part that supports it. Searching the "
        "source (grep), git status or git diff --stat alone doesn't prove that anything works.");
}

QString askText() {
    return QStringLiteral(
        "You changed files and sent no proof. Run cortland-ctl proof once, with JSON on stdin: "
        "{\"summary\": \"<one sentence: what you did>\", \"parts\": [{\"asked\": \"<a part of the request, in the "
        "person's words>\", \"proof\": \"<how it's shown to work, empty if you couldn't>\", \"kind\": "
        "\"test|command|note|screenshot\"}]}. For a command, add \"run\": \"<shell command>\" and \"expect\": "
        "{\"exit\": 0, \"contains\": [\"<text the output must show>\"]}: Cortland runs it in your checkout and checks "
        "it. For a website, add \"steps\": [{\"open\": \"/\"}, {\"type\": \"Ada\", \"into\": \"#name\"}, "
        "{\"click\": \"text=Save\"}, {\"reload\": true}, {\"expect\": \"#name\", \"value\": \"Ada\"}, "
        "{\"shot\": \"Saved\"}] and Cortland starts the site, runs them and checks each expect. Only a part whose "
        "expected result Cortland checked counts as verified; a note, a command without expect or a screenshot "
        "without expect is shown, not trusted. List every part of the request, including ones you couldn't "
        "prove. ") +
        inputNote() + QLatin1Char(' ') + rulesText() + QStringLiteral(" This is the only time Cortland asks.");
}

QString queueRefusalText() {
    return QStringLiteral(
        "proof isn't for queue items: the queue runs the repository's checks when you report, and its reviewer and "
        "the person review the result. Save evidence in the item's evidence folder and cite it in cortland-ctl report.");
}

}  // namespace proof
