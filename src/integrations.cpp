#include "integrations.h"

#include <QCryptographicHash>

#include "editor/editortext.h"
#include "portableruntime.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <memory>


namespace {

bool isEntry(const QString& line) {
    const QString t = line.trimmed();
    return !t.isEmpty() && !t.startsWith('#');
}

QStringList entriesOf(const QStringList& lines) {
    QStringList out;
    for (const QString& l : lines)
        if (isEntry(l)) out << l.trimmed();
    return out;
}

int firstEntry(const QStringList& lines) {
    for (int i = 0; i < lines.size(); ++i)
        if (isEntry(lines[i])) return i;
    return -1;
}

// xdg-terminals.list as it is now, through a symlink.
struct ListFile {
    bool symlink = false;
    bool exists = false;  // the file the path leads to
    QString target;       // where a write lands
    QStringList lines;    // without the final newline's empty line
    QString error;        // there but unreadable
};

ListFile readList(const QString& path) {
    ListFile f;
    f.symlink = QFileInfo(path).isSymLink();
    f.target = editorfile::writeTarget(path);
    f.exists = QFileInfo::exists(f.target);
    if (!f.exists) return f;
    QFile in(f.target);
    if (!in.open(QIODevice::ReadOnly)) {
        f.error = in.errorString();
        return f;
    }
    const QString text = QString::fromUtf8(in.readAll());
    if (!text.isEmpty()) {
        f.lines = text.split('\n');
        if (f.lines.last().isEmpty()) f.lines.removeLast();
    }
    return f;
}

QByteArray serialize(const QStringList& lines) {
    return lines.isEmpty() ? QByteArray() : (lines.join('\n') + "\n").toUtf8();
}

// "foot.desktop, kitty.desktop and 3 more"
QString named(const QStringList& ids) {
    if (ids.size() <= 4) return ids.join(", ");
    return QCoreApplication::translate("Integrations", "%1 and %2 more").arg(ids.mid(0, 3).join(", ")).arg(ids.size() - 3);
}

QString shortName(const QString& id) {
    QString n = id;
    if (n.endsWith(".desktop")) n.chop(8);
    return n;
}

struct History {
    bool exists = false;
    bool ok = false;
    QJsonObject record;
};

History readHistory(const QString& path) {
    History h;
    QFile f(path);
    h.exists = f.exists();
    if (!h.exists || !f.open(QIODevice::ReadOnly)) return h;
    QJsonParseError e{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &e);
    h.record = doc.object();
    h.ok = e.error == QJsonParseError::NoError && doc.isObject() && h.record.value("version").toInt() == 1 &&
           h.record.value("target").isString() && h.record.value("entries").isArray();
    return h;
}

}  // namespace

Integrations::Integrations(const QString& home, const QString& ctlPath, QObject* parent)
    : QObject(parent), m_home(home.isEmpty() ? QDir::homePath() : home), m_ctl(ctlPath),
      m_runsCommands(home.isEmpty()) {
    // From the AppImage: the copy in ~/.local/bin (installed at startup), or
    // the stable runtime's, never the bundle's, which is gone once it quits.
    if (m_ctl.isEmpty() && portableruntime::active()) {
        for (const QString& c : {m_home + "/.local/bin/cortland-ctl", portableruntime::currentDirectory() + "/cortland-ctl"})
            if (QFileInfo(c).isExecutable()) {
                m_ctl = c;
                break;
            }
    }
    if (m_ctl.isEmpty()) {
        // Installed beside the app; in a development build, in build/tools.
        const QString dir = QCoreApplication::applicationDirPath();
        for (const QString& c : {dir + "/cortland-ctl", dir + "/tools/cortland-ctl"})
            if (QFileInfo(c).isExecutable()) {
                m_ctl = c;
                break;
            }
        if (m_ctl.isEmpty()) m_ctl = "cortland-ctl";
    }
    refresh();
}

QString Integrations::pluginDirectory() const { return m_home + "/.config/omarchy/plugins/cortland"; }
QString Integrations::terminalListPath() const { return m_home + "/.config/xdg-terminals.list"; }

QString Integrations::tilde(const QString& path) const {
    return path.startsWith(m_home + "/") ? "~" + path.mid(m_home.size()) : path;
}

QString Integrations::offeredMarkerPath() const { return m_home + "/.local/state/cortland/integrations-offered"; }

bool Integrations::offerPending() const {
    if (!m_omarchyShell || QFileInfo::exists(offeredMarkerPath())) return false;
    const bool terminalLeft = m_terminalChooser && m_desktopFile && !isDefaultTerminal();
    return !barWidgetInstalled() || terminalLeft;
}

void Integrations::dismissOffer() {
    QDir().mkpath(QFileInfo(offeredMarkerPath()).absolutePath());
    QFile f(offeredMarkerPath());
    if (f.open(QIODevice::WriteOnly)) f.write("Preferences → Integrations was offered once.\n");
    emit changed();
}

bool Integrations::barWidgetInstalled() const { return QFileInfo::exists(pluginDirectory() + "/manifest.json"); }

void Integrations::refresh() {
    m_omarchyShell = !QStandardPaths::findExecutable("omarchy-shell").isEmpty();
    m_waybar = !QStandardPaths::findExecutable("waybar").isEmpty();
    m_hyprland = qEnvironmentVariableIsSet("HYPRLAND_INSTANCE_SIGNATURE") ||
                 !QStandardPaths::findExecutable("Hyprland").isEmpty();
    m_terminalChooser = !QStandardPaths::findExecutable("xdg-terminal-exec").isEmpty();
    m_desktopFile = !QStandardPaths::locate(QStandardPaths::ApplicationsLocation, kDesktopId).isEmpty();
    m_defaultTerminal.clear();
    if (m_terminalChooser) {
        QProcess p;
        p.start("xdg-terminal-exec", {"--print-id"});
        if (p.waitForFinished(3000)) m_defaultTerminal = QString::fromUtf8(p.readAllStandardOutput()).trimmed().section(':', 0, 0);
    }
    // xdg-terminal-exec reads <desktop>-xdg-terminals.list, for each desktop
    // in XDG_CURRENT_DESKTOP, before xdg-terminals.list.
    m_desktopTerminalLists.clear();
    for (const QString& d : qEnvironmentVariable("XDG_CURRENT_DESKTOP").toLower().split(':', Qt::SkipEmptyParts)) {
        const QString list = m_home + "/.config/" + d + "-xdg-terminals.list";
        if (QFileInfo::exists(list)) m_desktopTerminalLists << tilde(list);
    }
    const History history = readHistory(terminalHistoryPath());
    m_previousTerminal.clear();
    if (history.exists) {
        m_terminalUndo = QStringLiteral("history");
        m_previousTerminal = history.record.value("previousDefault").toString();
        if (m_previousTerminal.isEmpty() || m_previousTerminal == kDesktopId)
            m_previousTerminal = history.record.value("entries").toArray().at(0).toString();
        if (m_previousTerminal == kDesktopId) m_previousTerminal.clear();
    } else {
        const QStringList lines = readList(terminalListPath()).lines;
        const int first = firstEntry(lines);
        m_terminalUndo = first >= 0 && lines[first].trimmed() == kDesktopId ? QStringLiteral("legacy") : QStringLiteral("none");
    }
    emit changed();
}

void Integrations::setResult(const QString& error, const QString& message) {
    m_lastError = error;
    m_message = message;
    emit changed();
}

// Writes the plugin's files where they differ; true when any did.
bool Integrations::writePlugin() {
    if (!QDir().mkpath(pluginDirectory())) {
        m_lastError = tr("Couldn't create %1").arg(pluginDirectory());
        return false;
    }
    QString ctl = m_ctl;
    ctl.replace('\\', "\\\\").replace('"', "\\\"");
    QFile widgetSource(QStringLiteral(":/integrations/omarchy/BarWidget.qml"));
    QFile manifestSource(QStringLiteral(":/integrations/omarchy/manifest.json"));
    if (!widgetSource.open(QIODevice::ReadOnly) || !manifestSource.open(QIODevice::ReadOnly)) return false;
    QByteArray widget = widgetSource.readAll();
    widget.replace("@CORTLAND_CTL@", ctl.toUtf8());
    // The widget's file is named for its contents. omarchy-shell keeps the
    // component it first loaded from a URL for as long as it runs (Quickshell
    // has no Qt.clearComponentCache), so a new build's widget gets a new name
    // and is loaded fresh on the next plugin rescan.
    const QString widgetName = QStringLiteral("BarWidget-%1.qml")
                                   .arg(QString::fromLatin1(QCryptographicHash::hash(widget, QCryptographicHash::Sha1).toHex().left(10)));
    QByteArray manifest = manifestSource.readAll();
    manifest.replace("\"BarWidget.qml\"", "\"" + widgetName.toUtf8() + "\"");
    bool wrote = false;
    for (const auto& [name, bytes] : {std::pair{widgetName, widget}, std::pair{QStringLiteral("manifest.json"), manifest}}) {
        const QString path = pluginDirectory() + "/" + name;
        QFile existing(path);
        if (existing.open(QIODevice::ReadOnly) && existing.readAll() == bytes) continue;
        existing.close();
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly) || out.write(bytes) != bytes.size() || !out.commit()) {
            m_lastError = tr("Couldn't write %1").arg(path);
            return false;
        }
        wrote = true;
    }
    // Earlier builds' widgets.
    const QDir dir(pluginDirectory());
    for (const QString& old : dir.entryList({QStringLiteral("BarWidget*.qml")}, QDir::Files))
        if (old != widgetName) QFile::remove(dir.filePath(old));
    return wrote;
}

void Integrations::runOmarchy(const QStringList& args, CommandDone done) {
    if (!runsCommands()) {
        if (done) done(0, {});
        return;
    }
    auto* p = new QProcess(this);
    p->setProcessChannelMode(QProcess::MergedChannels);
    auto* deadline = new QTimer(p);
    deadline->setSingleShot(true);
    // finished and errorOccurred can both fire (a crash); answer once.
    auto answered = std::make_shared<bool>(false);
    auto answer = [p, done, answered](int code) {
        if (*answered) return;
        *answered = true;
        if (done) done(code, QString::fromUtf8(p->readAll()).trimmed());
        p->deleteLater();
    };
    connect(deadline, &QTimer::timeout, p, [p] { p->kill(); });
    connect(p, &QProcess::finished, this, [p, answer](int code, QProcess::ExitStatus status) {
        answer(status == QProcess::NormalExit ? code : -1);
    });
    connect(p, &QProcess::errorOccurred, this, [answer](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) answer(-1);
    });
    deadline->start(m_commandTimeoutMs);
    p->start(args.first(), args.mid(1));
}

void Integrations::finishBarWidget(bool ok, const QString& error, const QString& message) {
    m_barWidgetBusy = false;
    setResult(error, message);
    emit barWidgetFinished(ok);
}

bool Integrations::installBarWidget() {
    if (m_barWidgetBusy) return false;
    m_lastError.clear();
    writePlugin();
    if (!m_lastError.isEmpty()) {
        setResult(m_lastError, {});
        return false;
    }
    if (!runsCommands()) {
        finishBarWidget(true, {}, tr("Added to the right side of your bar."));
        return true;
    }
    m_barWidgetBusy = true;
    emit changed();
    runOmarchy({"omarchy-shell", "shell", "rescanPlugins"}, [this](int, const QString&) { tryEnable(0); });
    return true;
}

void Integrations::tryEnable(int attempt) {
    // The shell rescans in the background, so the new plugin isn't known
    // for a moment; keep asking until it is.
    runOmarchy({"omarchy", "plugin", "enable", kPluginId, "right"}, [this, attempt](int code, const QString& output) {
        if (code == 0) {
            finishBarWidget(true, {}, tr("Added to the right side of your bar."));
        } else if (attempt + 1 < kEnableAttempts) {
            QTimer::singleShot(kEnableRetryMs, this, [this, attempt] { tryEnable(attempt + 1); });
        } else {
            finishBarWidget(false,
                            tr("The widget is installed but Omarchy didn't enable it (%1). Run: omarchy plugin enable %2")
                                .arg(output.isEmpty() ? tr("no answer") : output, kPluginId),
                            {});
        }
    });
}

bool Integrations::removeBarWidget() {
    if (m_barWidgetBusy) return false;
    m_barWidgetBusy = true;
    emit changed();
    runOmarchy({"omarchy", "plugin", "disable", kPluginId}, [this](int, const QString&) {
        if (!QDir(pluginDirectory()).removeRecursively()) {
            finishBarWidget(false, tr("Couldn't remove %1").arg(pluginDirectory()), {});
            return;
        }
        runOmarchy({"omarchy-shell", "shell", "rescanPlugins"});
        finishBarWidget(true, {}, tr("The Cortland widget is removed from the bar."));
    });
    return true;
}

bool Integrations::refreshBarWidget() {
    if (!barWidgetInstalled()) return false;
    m_lastError.clear();
    if (!writePlugin()) return false;
    // A running bar picks the new widget up now, not at its next restart.
    runOmarchy({"omarchy-shell", "-q", "shell", "rescanPlugins"});
    return true;
}

// --- Default terminal ---------------------------------------------------------


struct Integrations::TerminalPlan {
    QString error;        // refused: nothing is written
    QStringList changes;  // what it will do
    QStringList keeps;    // what it leaves alone
    QString result;       // what follows
    bool write = false;
    bool removeFile = false;  // instead of writing: the list Cortland created
    bool forget = false;      // the record is done with once this succeeds
    QByteArray bytes;
    QJsonObject record;  // to save first, on the first change
};

QString Integrations::terminalHistoryPath() const { return m_home + "/.local/state/cortland/default-terminal.json"; }

const QStringList& Integrations::terminalListHeader() {
    static const QStringList header{QStringLiteral("# Terminal emulator preference order for xdg-terminal-exec"),
                                    QStringLiteral("# The first found and valid terminal will be used")};
    return header;
}

QStringList Integrations::withFirst(const QStringList& lines, const QString& id) {
    QStringList out;
    for (const QString& l : lines)
        if (l.trimmed() != id) out << l;
    bool blank = true;
    for (const QString& l : out)
        if (!l.trimmed().isEmpty()) blank = false;
    if (blank) return terminalListHeader() + QStringList{id};
    const int at = firstEntry(out);
    // Comments above the first entry stay on top; with no entries, it goes last.
    if (at < 0) out << id;
    else out.insert(at, id);
    return out;
}

Integrations::TerminalPlan Integrations::planDefaultTerminal() const {
    TerminalPlan plan;
    const QString path = terminalListPath();
    const QString shown = tilde(path);
    const ListFile f = readList(path);
    if (!f.error.isEmpty()) {
        plan.error = tr("Couldn't read %1 (%2), so nothing was changed.").arg(shown, f.error);
        return plan;
    }
    if (f.symlink && !f.exists) {
        plan.error = tr("%1 is a link to %2, which doesn't exist. Cortland won't create a file there: fix or remove the link first.")
                         .arg(shown, tilde(f.target));
        return plan;
    }
    const History history = readHistory(terminalHistoryPath());
    if (history.exists && !history.ok) {
        plan.error = tr("Cortland's record of your earlier list, %1, can't be read, and Cortland won't overwrite it. Move it away to go on.")
                         .arg(tilde(terminalHistoryPath()));
        return plan;
    }
    const int first = firstEntry(f.lines);
    if (first >= 0 && f.lines[first].trimmed() == kDesktopId) {
        plan.result = tr("cortland.desktop is already first in %1.").arg(shown);
        return plan;
    }
    const QStringList before = entriesOf(f.lines);
    const QStringList after = withFirst(f.lines, kDesktopId);
    const int was = before.indexOf(kDesktopId);
    bool blank = true;
    for (const QString& l : f.lines)
        if (!l.trimmed().isEmpty()) blank = false;
    if (!f.exists)
        plan.changes << tr("Create %1 with cortland.desktop as its only entry").arg(shown);
    else if (was > 0)
        plan.changes << tr("Move cortland.desktop to the top of %1 (it's below %2 now)").arg(shown, before[was - 1]);
    else
        plan.changes << tr("Add cortland.desktop at the top of %1").arg(shown);
    if (blank) plan.changes << tr("Add xdg-terminal-exec's two comment lines above it");

    QStringList others = before;
    others.removeAll(kDesktopId);
    if (!others.isEmpty()) plan.keeps << tr("%1 below it, in the same order").arg(named(others));
    if (f.lines.size() > before.size()) plan.keeps << tr("Your comments and blank lines");
    if (f.symlink) plan.keeps << tr("The link: %1 points at %2, and that file is the one edited").arg(shown, tilde(f.target));
    if (history.exists) {
        plan.keeps << tr("Cortland's record of the list from before it first changed it, so Restore still goes back to that");
    } else {
        plan.changes << tr("Record the list as it is now in %1, so Restore can undo this").arg(tilde(terminalHistoryPath()));
        QJsonArray entries;
        for (const QString& e : before) entries << e;
        plan.record = QJsonObject{{"version", 1},
                                  {"target", f.target},
                                  {"symlink", f.symlink},
                                  {"existed", f.exists},
                                  {"entries", entries},
                                  {"cortlandIndex", was},
                                  {"addedHeader", blank},
                                  {"previousDefault", m_defaultTerminal},
                                  {"recordedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}};
    }
    plan.result = m_omarchyShell ? tr("Super+Return will open Cortland.")
                                 : tr("Anything that opens a terminal through xdg-terminal-exec will open Cortland.");
    if (!m_desktopTerminalLists.isEmpty())
        plan.result += " " + tr("But xdg-terminal-exec reads %1 first, and Cortland doesn't change it, so a terminal listed there still wins.")
                                 .arg(m_desktopTerminalLists.join(", "));
    plan.write = true;
    plan.bytes = serialize(after);
    return plan;
}

Integrations::TerminalPlan Integrations::planRestoreTerminal() const {
    TerminalPlan plan;
    const QString path = terminalListPath();
    const QString shown = tilde(path);
    const ListFile f = readList(path);
    const History history = readHistory(terminalHistoryPath());
    if (!history.exists) {
        const int first = firstEntry(f.lines);
        if (first >= 0 && f.lines[first].trimmed() == kDesktopId)
            plan.error = tr("Cortland has no record of %1 from before it made itself the default (an older build made that change), "
                            "so it won't guess what you used before. To switch back, move or delete the cortland.desktop line in it.")
                             .arg(shown);
        else
            plan.result = tr("Cortland hasn't changed %1, so there's nothing to restore.").arg(shown);
        return plan;
    }
    if (!history.ok) {
        plan.error = tr("Cortland's record of your earlier list, %1, can't be read, so nothing was changed.").arg(tilde(terminalHistoryPath()));
        return plan;
    }
    const QJsonObject rec = history.record;
    if (!f.error.isEmpty()) {
        plan.error = tr("Couldn't read %1 (%2), so nothing was changed.").arg(shown, f.error);
        return plan;
    }
    const QString recTarget = rec.value("target").toString();
    const bool sameFile = f.target == recTarget && f.symlink == rec.value("symlink").toBool();
    if (!sameFile && (f.exists || f.symlink)) {
        plan.error = tr("%1 now leads to %2, but Cortland changed %3. It won't edit a different file: edit the list yourself, "
                        "or put the link back and try again.")
                         .arg(shown, tilde(f.target), tilde(recTarget));
        return plan;
    }
    plan.forget = true;
    if (!f.exists) {
        plan.result = tr("%1 is gone, so nothing of Cortland's is left to undo. Cortland won't recreate it.").arg(shown);
        return plan;
    }
    const int first = firstEntry(f.lines);
    if (first < 0 || f.lines[first].trimmed() != kDesktopId) {
        plan.result = tr("cortland.desktop isn't first in %1 any more (the list changed since), so nothing of Cortland's is left to undo.")
                          .arg(shown);
        return plan;
    }
    QStringList recEntries;
    for (const QJsonValue& v : rec.value("entries").toArray()) recEntries << v.toString();
    const int was = rec.value("cortlandIndex").toInt(-1);
    if (was == 0) {
        plan.result = tr("cortland.desktop was already first in %1 before Cortland's change, so there's nothing to undo.").arg(shown);
        return plan;
    }

    QStringList lines = f.lines;
    const QString ours = lines.takeAt(first);
    plan.changes << tr("Take cortland.desktop off the top of %1").arg(shown);
    const auto count = [&](const QString& id) {
        int n = 0;
        for (const QString& l : lines)
            if (isEntry(l) && l.trimmed() == id) ++n;
        return n;
    };
    const auto indexOf = [&](const QString& id) {
        for (int i = 0; i < lines.size(); ++i)
            if (isEntry(lines[i]) && lines[i].trimmed() == id) return i;
        return -1;
    };
    if (was > 0 && count(kDesktopId) > 0) {
        plan.keeps << tr("cortland.desktop further down, where it is now");
    } else if (was > 0) {
        // Put it back between its old neighbours: before the entry that
        // followed it, else after the one before it.
        const QString pred = recEntries.value(was - 1), succ = recEntries.value(was + 1);
        if (!succ.isEmpty() && count(succ) == 1) {
            lines.insert(indexOf(succ), ours);
            plan.changes << tr("Put cortland.desktop back above %1, where it was before").arg(succ);
        } else if (!pred.isEmpty() && count(pred) == 1) {
            lines.insert(indexOf(pred) + 1, ours);
            plan.changes << tr("Put cortland.desktop back below %1, where it was before").arg(pred);
        } else {
            plan.error = tr("Before Cortland's change, cortland.desktop came after %1 in %2, and %1 is now %3 there, "
                            "so Cortland can't tell where to put it back. Nothing was changed: move the cortland.desktop line yourself.")
                             .arg(pred, shown, count(pred) == 0 ? tr("missing") : tr("listed more than once"));
            plan.changes.clear();
            plan.forget = false;
            return plan;
        }
    }
    if (rec.value("addedHeader").toBool() && lines.mid(0, 2) == terminalListHeader()) {
        lines.remove(0, 2);
        plan.changes << tr("Remove the two comment lines Cortland added");
    }
    bool blank = true;
    for (const QString& l : lines)
        if (!l.trimmed().isEmpty()) blank = false;
    if (!rec.value("existed").toBool() && blank && !f.symlink) {
        plan.changes = {tr("Delete %1, which Cortland created; nothing else was added to it").arg(shown)};
        plan.removeFile = true;
    }

    // What changed in the list since Cortland's edit stays as it is.
    QStringList now = entriesOf(lines), then = recEntries;
    now.removeAll(kDesktopId);
    then.removeAll(kDesktopId);
    QStringList added, removed;
    for (const QString& e : now)
        if (!then.contains(e)) added << e;
    for (const QString& e : then)
        if (!now.contains(e)) removed << e;
    if (!added.isEmpty()) plan.keeps << tr("Entries added since: %1").arg(named(added));
    if (!removed.isEmpty()) plan.keeps << tr("Entries taken out since stay out: %1").arg(named(removed));
    if (added.isEmpty() && removed.isEmpty() && now != then) plan.keeps << tr("Your reordering since");
    QStringList stay = now;
    for (const QString& e : added) stay.removeAll(e);
    if (!stay.isEmpty()) plan.keeps << tr("%1, in your order").arg(named(stay));
    if (!plan.removeFile && lines.size() > entriesOf(lines).size()) plan.keeps << tr("Your comments and blank lines");
    if (f.symlink) plan.keeps << tr("The link: %1 points at %2, and that file is the one edited").arg(shown, tilde(f.target));

    const QString newFirst = entriesOf(lines).value(0), oldFirst = recEntries.value(0);
    const QString previous = rec.value("previousDefault").toString();
    if (newFirst.isEmpty())
        plan.result = tr("The list will have no entries, so xdg-terminal-exec goes on to the other lists it reads, then to any terminal it finds.");
    else if (newFirst == oldFirst)
        plan.result = tr("%1 will be first again, as it was before Cortland's change.").arg(newFirst);
    else
        plan.result = tr("%1 will be first. Before Cortland's change %2; the list has changed since.")
                          .arg(newFirst, oldFirst.isEmpty() ? tr("the list had no entries") : tr("%1 was first").arg(oldFirst));
    if (!previous.isEmpty() && previous != newFirst && previous != kDesktopId)
        plan.result += " " + tr("(xdg-terminal-exec was picking %1 then.)").arg(previous);
    plan.write = true;
    plan.bytes = serialize(lines);
    return plan;
}

QVariantMap Integrations::previewOf(const TerminalPlan& plan) {
    return {{"ok", plan.error.isEmpty()},
            {"error", plan.error},
            {"changes", plan.error.isEmpty() ? plan.changes : QStringList()},
            {"keeps", plan.error.isEmpty() ? plan.keeps : QStringList()},
            {"result", plan.result},
            {"write", plan.error.isEmpty() && plan.write}};
}

QVariantMap Integrations::defaultTerminalPreview() const { return previewOf(planDefaultTerminal()); }
QVariantMap Integrations::restoreTerminalPreview() const { return previewOf(planRestoreTerminal()); }

bool Integrations::makeDefaultTerminal() {
    const TerminalPlan plan = planDefaultTerminal();
    if (!plan.error.isEmpty()) {
        setResult(plan.error, {});
        return false;
    }
    const QString path = terminalListPath();
    if (plan.write) {
        // The record first: Restore never finds a change it has no record
        // of, and a failed write leaves no record of a change.
        const QString historyPath = terminalHistoryPath();
        if (!plan.record.isEmpty()) {
            QDir().mkpath(QFileInfo(historyPath).absolutePath());
            QSaveFile h(historyPath);
            const QByteArray json = QJsonDocument(plan.record).toJson();
            if (!h.open(QIODevice::WriteOnly) || h.write(json) != json.size() || !h.commit()) {
                setResult(tr("Couldn't record your current list in %1, so nothing was changed.").arg(tilde(historyPath)), {});
                return false;
            }
        }
        QDir().mkpath(QFileInfo(path).absolutePath());
        // Through a symlink to its target, so a stowed list stays a link.
        const QString error = editorfile::write(path, plan.bytes);
        if (!error.isEmpty()) {
            if (!plan.record.isEmpty()) QFile::remove(historyPath);
            setResult(tr("Couldn't write %1: %2. Nothing was changed.").arg(tilde(path), error), {});
            return false;
        }
    }
    refresh();
    if (m_terminalChooser && !isDefaultTerminal()) {
        // Said as it is: the list changed, but something else still wins.
        setResult({}, m_desktopTerminalLists.isEmpty()
                          ? tr("cortland.desktop is first in %1, but xdg-terminal-exec still picks %2.")
                                .arg(tilde(path), m_defaultTerminal.isEmpty() ? tr("nothing") : m_defaultTerminal)
                          : tr("cortland.desktop is first in %1, but xdg-terminal-exec still picks %2: it reads %3 first.")
                                .arg(tilde(path), m_defaultTerminal.isEmpty() ? tr("nothing") : m_defaultTerminal,
                                     m_desktopTerminalLists.join(", ")));
        return true;
    }
    // Super+Return is Omarchy's binding; elsewhere only xdg-terminal-exec is
    // known to follow the list.
    setResult({}, m_omarchyShell
                      ? tr("Cortland is the default terminal. Omarchy's Super+Return now opens it.")
                      : tr("Cortland is the default terminal. Anything that opens a terminal through xdg-terminal-exec now opens it."));
    return true;
}

bool Integrations::restoreTerminal() {
    const TerminalPlan plan = planRestoreTerminal();
    if (!plan.error.isEmpty()) {
        setResult(plan.error, {});
        return false;
    }
    const QString path = terminalListPath();
    if (plan.write) {
        QString error;
        if (plan.removeFile) {
            QFile f(path);
            if (!f.remove()) error = f.errorString();
        } else {
            error = editorfile::write(path, plan.bytes);
        }
        if (!error.isEmpty()) {
            setResult(tr("Couldn't write %1: %2. Nothing was changed, and Restore stays available.").arg(tilde(path), error), {});
            return false;
        }
    }
    if (plan.forget) QFile::remove(terminalHistoryPath());
    refresh();
    if (!plan.write) {
        setResult({}, plan.result);
        return true;
    }
    QString now;
    if (m_terminalChooser)
        now = m_defaultTerminal.isEmpty() ? tr("xdg-terminal-exec finds no terminal now.")
              : m_omarchyShell            ? tr("Super+Return opens %1 now.").arg(shortName(m_defaultTerminal))
                                          : tr("xdg-terminal-exec picks %1 now.").arg(m_defaultTerminal);
    setResult({}, (plan.removeFile ? tr("Removed %1, which Cortland created.").arg(tilde(path))
                                   : tr("Cortland's change to %1 is undone.").arg(tilde(path))) +
                      (now.isEmpty() ? QString() : " " + now));
    return true;
}

// The command for a snippet: plain `cortland-ctl` when that is the one on
// PATH, so a pasted line survives reinstalls.
static QString snippetCtl(const QString& ctl) {
    return QStandardPaths::findExecutable("cortland-ctl") == ctl ? QStringLiteral("cortland-ctl") : ctl;
}

QString Integrations::waybarModule() const {
    return QStringLiteral(
               "\"custom/cortland\": {\n"
               "    \"exec\": \"%1 status --follow\",\n"
               "    \"return-type\": \"json\",\n"
               "    \"format\": \"\U000F018D {}\",\n"
               "    \"on-click\": \"%1 attention\",\n"
               "    \"tooltip\": true\n"
               "}")
        .arg(snippetCtl(m_ctl));
}

QString Integrations::keybinding() const {
    if (QFileInfo::exists(m_home + "/.config/hypr/bindings.lua"))
        return QStringLiteral("o.bind(\"SUPER + SHIFT + J\", \"Cortland: agent needing you\", \"%1 attention\")").arg(snippetCtl(m_ctl));
    return QStringLiteral("bind = SUPER SHIFT, J, exec, %1 attention").arg(snippetCtl(m_ctl));
}
