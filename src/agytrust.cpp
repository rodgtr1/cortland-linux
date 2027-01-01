#include "agytrust.h"

#include "pathutil.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMutex>
#include <QRegularExpression>
#include <QSaveFile>

namespace agytrust {

namespace {

const QLatin1String kList("trustedWorkspaces");
const QLatin1String kPermissions("permissions");
const QLatin1String kAllow("allow");

bool samePath(const QString& a, const QString& b) {
    if (QDir::cleanPath(a) == QDir::cleanPath(b)) return true;
    // A relative path would resolve against cortlandd's own folder.
    if (!QDir::isAbsolutePath(a) || !QDir::isAbsolutePath(b)) return false;
    const QString ca = QFileInfo(a).canonicalFilePath(), cb = QFileInfo(b).canonicalFilePath();
    return !ca.isEmpty() && ca == cb;
}

// The list, if it's there and holds only strings.
bool listOf(const QJsonObject& settings, QJsonArray* out) {
    const QJsonValue v = settings.value(kList);
    if (!v.isArray()) return false;
    const QJsonArray a = v.toArray();
    for (const QJsonValue& e : a)
        if (!e.isString()) return false;
    *out = a;
    return true;
}

void note(QString* log, const QString& line) {
    if (!log) return;
    if (!log->isEmpty()) log->append(QLatin1Char('\n'));
    log->append(line);
}

// The file as text and its parsed object, or why not.
struct Loaded {
    QByteArray text;
    QJsonObject obj;
    QString error;
};
Loaded load(const QString& path) {
    Loaded l;
    QFile f(path);
    if (!f.exists()) {
        l.error = QStringLiteral("%1 doesn't exist").arg(path);
        return l;
    }
    if (!f.open(QIODevice::ReadOnly)) {
        l.error = QStringLiteral("can't read %1: %2").arg(path, f.errorString());
        return l;
    }
    l.text = f.readAll();
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(l.text, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        l.error = QStringLiteral("%1 isn't a JSON object (%2); left alone")
                      .arg(path, pe.error != QJsonParseError::NoError ? pe.errorString() : QStringLiteral("not an object"));
        return l;
    }
    l.obj = doc.object();
    return l;
}

// In the original's layout as far as it goes: one line if it was, else
// indented by its own first indent (Qt writes four spaces).
QByteArray render(const QJsonObject& obj, const QByteArray& original) {
    if (!original.trimmed().contains('\n')) {
        QByteArray out = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        if (original.endsWith('\n')) out += '\n';
        return out;
    }
    int indent = 2;
    static const QRegularExpression firstIndent(QStringLiteral("\\n( +)\\S"));
    if (const auto m = firstIndent.match(QString::fromUtf8(original)); m.hasMatch()) indent = int(m.capturedLength(1));
    const QByteArray four = QJsonDocument(obj).toJson(QJsonDocument::Indented);
    QByteArray out;
    for (const QByteArray& line : four.split('\n')) {
        int n = 0;
        while (n < line.size() && line.at(n) == ' ') ++n;
        if (!out.isEmpty()) out += '\n';
        out += QByteArray((n / 4) * indent, ' ') + line.mid(n);
    }
    // toJson ends with a newline; keep the original's choice.
    while (out.endsWith('\n')) out.chop(1);
    if (original.endsWith('\n')) out += '\n';
    return out;
}

bool save(const QString& path, const QByteArray& bytes, QString* error) {
    // A symlinked file (dotfiles) is written where it points, so the link
    // stays a link.
    const QFileInfo fi(path);
    const QString target = fi.isSymLink() ? fi.canonicalFilePath() : path;
    if (target.isEmpty()) {
        *error = QStringLiteral("can't write %1: it's a link to nothing").arg(path);
        return false;
    }
    QSaveFile f(target);  // a temp file beside it, renamed over it
    if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() || !f.commit()) {
        *error = QStringLiteral("can't write %1: %2").arg(path, f.errorString());
        return false;
    }
    return true;
}

// The ledger: {"entries": [{"path": …, "added": ms, "rule"?: …,
// "trusted"?: false}]}. `rule` is the allow rule added with it; `trusted` is
// false when only the rule was.
QJsonArray loadLedger() {
    QFile f(ledgerPath());
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("entries")).toArray();
}

bool saveLedger(const QJsonArray& entries, QString* error) {
    const QString path = ledgerPath();
    if (entries.isEmpty() && !QFileInfo::exists(path)) return true;
    QDir().mkpath(QFileInfo(path).absolutePath());
    return save(path, QJsonDocument(QJsonObject{{QStringLiteral("entries"), entries}}).toJson(), error);
}

QMutex& lock() {
    static QMutex m;
    return m;
}

QMutex& homeLock() {
    static QMutex m;
    return m;
}
QString& homeOverride() {
    static QString h;
    return h;
}

QString home() {
    const QString h = homeForTesting();
    return h.isEmpty() ? QDir::homePath() : h;
}

}  // namespace

Added addTrusted(QJsonObject& settings, const QString& mainCheckout, const QString& worktree) {
    if (mainCheckout.isEmpty() || worktree.isEmpty() || !QDir::isAbsolutePath(mainCheckout) ||
        !QDir::isAbsolutePath(worktree))
        return Added::BadPath;
    QJsonArray list;
    if (!listOf(settings, &list)) return Added::NoList;
    bool mainTrusted = false;
    for (const QJsonValue& e : list) {
        if (samePath(e.toString(), worktree)) return Added::AlreadyThere;
        if (samePath(e.toString(), mainCheckout)) mainTrusted = true;
    }
    if (!mainTrusted) return Added::MainNotTrusted;
    list.append(QDir::cleanPath(worktree));
    settings.insert(kList, list);
    return Added::Added;
}

int removeTrusted(QJsonObject& settings, const QStringList& paths) {
    QJsonArray list;
    if (!listOf(settings, &list) || paths.isEmpty()) return 0;
    QJsonArray kept;
    int removed = 0;
    for (const QJsonValue& e : list) {
        bool drop = false;
        for (const QString& p : paths)
            if (QDir::cleanPath(e.toString()) == QDir::cleanPath(p)) drop = true;
        if (drop) ++removed;
        else kept.append(e);
    }
    if (removed) settings.insert(kList, kept);
    return removed;
}

QString gitFileRule(const QString& worktree) {
    static const QRegularExpression special(QStringLiteral("[()*\\x00-\\x1f]"));
    if (!QDir::isAbsolutePath(worktree) || worktree.contains(special)) return {};
    return QStringLiteral("read_file(%1/.git)").arg(QDir::cleanPath(worktree));
}

bool addAllowRule(QJsonObject& settings, const QString& rule) {
    const QJsonValue perms = settings.value(kPermissions);
    if (rule.isEmpty() || (!perms.isUndefined() && !perms.isObject())) return false;
    QJsonObject p = perms.toObject();
    const QJsonValue allow = p.value(kAllow);
    if (!allow.isUndefined() && !allow.isArray()) return false;
    QJsonArray rules = allow.toArray();
    if (rules.contains(rule)) return false;
    rules.append(rule);
    p.insert(kAllow, rules);
    settings.insert(kPermissions, p);
    return true;
}

int removeAllowRules(QJsonObject& settings, const QStringList& rules) {
    QJsonObject p = settings.value(kPermissions).toObject();
    if (rules.isEmpty() || !p.value(kAllow).isArray()) return 0;
    QJsonArray kept;
    int removed = 0;
    for (const QJsonValue& r : p.value(kAllow).toArray()) {
        if (r.isString() && rules.contains(r.toString())) ++removed;
        else kept.append(r);
    }
    if (removed) {
        p.insert(kAllow, kept);
        settings.insert(kPermissions, p);
    }
    return removed;
}

bool isAgyCommand(const QStringList& argv) {
    if (argv.isEmpty()) return false;
    const QString name = QFileInfo(argv.first()).fileName();
    return name == QLatin1String("agy") || name == QLatin1String("antigravity");
}

QString settingsPath() { return home() + QStringLiteral("/.gemini/antigravity-cli/settings.json"); }

QString ledgerPath() { return pathutil::stateDir(home()) + QStringLiteral("/agy-trusted.json"); }

void setHomeForTesting(const QString& dir) {
    QMutexLocker locker(&homeLock());
    homeOverride() = dir;
}

QString homeForTesting() {
    QMutexLocker locker(&homeLock());
    return homeOverride();
}

bool trustWorktree(const QString& mainCheckout, const QString& worktree, QString* log) {
    if (mainCheckout.isEmpty() || worktree.isEmpty() || samePath(mainCheckout, worktree)) return false;
    QMutexLocker locker(&lock());
    const QString path = settingsPath();
    QJsonArray ledger = loadLedger();  // before the settings read, to keep it short
    Loaded l = load(path);
    if (!l.error.isEmpty()) {
        note(log, QStringLiteral("agy trust: %1").arg(l.error));
        return false;
    }
    const QString wt = QDir::cleanPath(worktree);
    bool trusted = false;
    switch (addTrusted(l.obj, mainCheckout, wt)) {
    case Added::AlreadyThere:
        break;
    case Added::NoList:
        note(log, QStringLiteral("agy trust: %1 has no trustedWorkspaces list; left alone").arg(path));
        return false;
    case Added::MainNotTrusted:
        note(log, QStringLiteral("agy trust: %1 isn't trusted, so its worktree %2 isn't either").arg(mainCheckout, wt));
        return false;
    case Added::BadPath:
        note(log, QStringLiteral("agy trust: %1 or %2 isn't an absolute path; left alone").arg(mainCheckout, wt));
        return false;
    case Added::Added:
        trusted = true;
        break;
    }
    const QString rule = gitFileRule(wt);
    const bool ruled = addAllowRule(l.obj, rule);
    if (!trusted && !ruled) return true;
    QString error;
    if (!save(path, render(l.obj, l.text), &error)) {
        note(log, QStringLiteral("agy trust: %1").arg(error));
        return !trusted;
    }
    // Recorded only once written: a recorded entry that was never written
    // could later take out the person's own entry for the same path.
    QJsonObject entry{{QStringLiteral("path"), wt}, {QStringLiteral("added"), QDateTime::currentMSecsSinceEpoch()}};
    if (!trusted) entry[QStringLiteral("trusted")] = false;  // the person's own, or recorded already
    if (ruled) entry[QStringLiteral("rule")] = rule;
    ledger.append(entry);
    const QString what = trusted ? QStringLiteral("trusted %1 (its main checkout is)").arg(wt)
                                 : QStringLiteral("allowed reading %1/.git").arg(wt);
    if (!saveLedger(ledger, &error)) {
        note(log, QStringLiteral("agy trust: %1 but couldn't record it as Cortland's (%2); it stays").arg(what, error));
        return true;
    }
    note(log, QStringLiteral("agy trust: %1").arg(what));
    return true;
}

void forgetGone(QString* log) {
    QMutexLocker locker(&lock());
    const QJsonArray ledger = loadLedger();
    if (ledger.isEmpty()) return;
    QJsonArray kept;
    QStringList gone, untrust, rules;
    for (const QJsonValue& v : ledger) {
        const QString p = v.toObject().value(QStringLiteral("path")).toString();
        if (p.isEmpty()) continue;
        if (QFileInfo::exists(p)) {
            kept.append(v);
            continue;
        }
        if (!gone.contains(p)) gone << p;
        if (v.toObject().value(QStringLiteral("trusted")).toBool(true)) untrust << p;
        if (const QString r = v.toObject().value(QStringLiteral("rule")).toString(); !r.isEmpty()) rules << r;
    }
    if (gone.isEmpty()) return;
    const QString path = settingsPath();
    Loaded l = load(path);
    QString error;
    if (l.error.isEmpty()) {
        const int removed = removeTrusted(l.obj, untrust) + removeAllowRules(l.obj, rules);
        if (removed > 0 && !save(path, render(l.obj, l.text), &error)) {
            note(log, QStringLiteral("agy trust: %1").arg(error));
            return;  // kept in the ledger, to try again
        }
    } else if (QFileInfo::exists(path)) {
        // Unreadable now: try again next time rather than lose track.
        note(log, QStringLiteral("agy trust: %1").arg(l.error));
        return;
    }
    if (!saveLedger(kept, &error)) {
        note(log, QStringLiteral("agy trust: %1").arg(error));
        return;
    }
    note(log, QStringLiteral("agy trust: untrusted %1 (removed)").arg(gone.join(QStringLiteral(", "))));
}

}  // namespace agytrust
