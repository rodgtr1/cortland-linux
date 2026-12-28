#include "sessionstore.h"

#include "daemonpty.h"
#include "panelayout.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QHash>
#include <QSet>

#include <algorithm>

SessionStore::SessionStore(const QString& path, QObject* parent)
    : QObject(parent),
      m_path(path.isEmpty()
                 ? (qEnvironmentVariableIsSet("XDG_STATE_HOME") && !qEnvironmentVariable("XDG_STATE_HOME").isEmpty()
                        ? qEnvironmentVariable("XDG_STATE_HOME") + "/cortland/session.json"
                        : QDir::homePath() + "/.local/state/cortland/session.json")
                 : path) {}

QVariantMap SessionStore::load() {
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QByteArray data = f.readAll();
    f.close();
    if (data.trimmed().isEmpty()) return {};
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    QVariantMap session = doc.object().toVariantMap();
    const QVariantList saved = session.value("tabs").toList();
    QVariantList tabs;
    for (const QVariant& t : saved) {
        const QVariantMap tab = t.toMap();
        if (PaneLayout::valid(tab.value("tree").toMap())) tabs << tab;
    }
    // A session with no tabs is valid (the last one was closed); one whose
    // tabs are all unreadable is not.
    if (err.error != QJsonParseError::NoError || !doc.isObject() || (tabs.isEmpty() && !saved.isEmpty())) {
        // Unreadable: keep it for inspection rather than overwrite it later.
        QFile::remove(m_path + ".bak");
        QFile::rename(m_path, m_path + ".bak");
        return {};
    }
    if (tabs.isEmpty()) return {};
    session["tabs"] = tabs;
    return session;
}

bool SessionStore::save(const QVariantMap& session) {
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile f(m_path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    QVariantMap out = session;
    out["version"] = 1;
    f.write(QJsonDocument::fromVariant(out).toJson(QJsonDocument::Indented));
    return f.commit();
}

bool SessionStore::stopAllDaemonSessions() {
    return DaemonPty::killAllSessions();
}

int SessionStore::runningDaemonSessionCount() {
    QJsonArray listed;
    if (!DaemonPty::listSessions(listed)) return -1;
    return int(std::count_if(listed.begin(), listed.end(), [](const QJsonValue& s) {
        return !s.toObject().value(QStringLiteral("exited")).toBool();
    }));
}

QString SessionStore::endAllDaemonSessions() {
    switch (DaemonPty::endAllSessions()) {
    case DaemonPty::KillAllResult::Ended: return QStringLiteral("ended");
    case DaemonPty::KillAllResult::Unreachable: return QStringLiteral("unreachable");
    case DaemonPty::KillAllResult::Unconfirmed: break;
    }
    return QStringLiteral("unconfirmed");
}

QString SessionStore::reopenedNoticeText(int count) {
    if (count <= 0) return {};
    if (count == 1) return tr("1 session was reopened");
    return tr("%1 sessions were reopened").arg(count);
}

QString SessionStore::legacyDaemonNoticeText(int sessionCount) {
    if (sessionCount == 1) {
        return tr("An older cortlandd from a previous install is still running 1 session. "
                  "It keeps running but can't be shown; quit Cortland and run 'pkill -x cortlandd' "
                  "to switch (that ends it).");
    }
    if (sessionCount > 1) {
        return tr("An older cortlandd from a previous install is still running %1 sessions. "
                  "They keep running but can't be shown; quit Cortland and run 'pkill -x cortlandd' "
                  "to switch (that ends them).")
            .arg(sessionCount);
    }
    return tr("An older cortlandd from a previous install is still running. "
              "Quit Cortland and run 'pkill -x cortlandd' to switch.");
}

QString SessionStore::quitPromptText(const QVariantMap& running) {
    const auto list = [&](const char* key) { return running.value(QLatin1String(key)).toStringList().join(QStringLiteral(", ")); };
    const int needsYou = running.value(QStringLiteral("needsYou")).toInt();
    const int working = running.value(QStringLiteral("working")).toInt();
    const int idle = running.value(QStringLiteral("idle")).toInt();
    const int headless = running.value(QStringLiteral("headless")).toInt();
    const QString programs = list("programs"), local = list("local"), unsaved = list("unsaved");
    QStringList parts;
    // "1 agent needs you, 2 are working, and 1 is idle."
    QStringList agents;
    const auto add = [&](int n, const QString& firstOne, const QString& firstMany, const QString& one, const QString& many) {
        if (n <= 0) return;
        const QString phrase = agents.isEmpty() ? (n == 1 ? firstOne : firstMany) : (n == 1 ? one : many);
        agents << (n == 1 ? phrase : phrase.arg(n));
    };
    add(needsYou, tr("1 agent needs you"), tr("%1 agents need you"), tr("1 needs you"), tr("%1 need you"));
    add(working, tr("1 agent is working"), tr("%1 agents are working"), tr("1 is working"), tr("%1 are working"));
    add(idle, tr("1 agent is idle"), tr("%1 agents are idle"), tr("1 is idle"), tr("%1 are idle"));
    if (agents.size() > 1) agents.last().prepend(tr("and "));
    if (!agents.isEmpty()) parts << agents.join(QStringLiteral(", ")) + QLatin1Char('.');
    // "them" is the agents: before the sentences about anything else.
    if (const int leads = running.value(QStringLiteral("queueLeads")).toInt(); leads > 0 && !agents.isEmpty())
        parts << (leads == 1 ? tr("1 of them leads queue workers.") : tr("%1 of them lead queue workers.").arg(leads));
    if (headless > 0)
        parts << (headless == 1 ? tr("1 runs in the background, with no pane.")
                                : tr("%1 run in the background, with no pane.").arg(headless));
    if (!programs.isEmpty())
        parts << (parts.isEmpty() ? tr("Still running: %1.") : tr("Also running: %1.")).arg(programs);
    if (!parts.isEmpty() && running.value(QStringLiteral("otherWindows")).toBool())
        parts << tr("Ending sessions ends them in your other windows too.");
    if (!local.isEmpty()) parts << tr("Quitting will stop %1.").arg(local);
    if (!unsaved.isEmpty()) parts << tr("Unsaved changes to %1 will be lost.").arg(unsaved);
    return parts.join(QLatin1Char(' '));
}

QVariantMap SessionStore::checkDaemonOnStartup(const QString& socketPathOverride) {
    const DaemonProbeResult probe = DaemonPty::probeDaemon(socketPathOverride);
    const bool remote = DaemonPty::isRemoteMode();
    if (!probe.running) {
        return {
            {QStringLiteral("legacyDaemon"), false},
            {QStringLiteral("upgraded"), false},
            {QStringLiteral("error"), probe.error},
            {QStringLiteral("notice"), QString()},
        };
    }
    if (probe.legacyV1 || (remote && !probe.error.isEmpty())) {
        const QString notice =
            remote ? tr("Protocol mismatch with remote cortlandd (local v%1, remote v%2%3). "
                        "Upgrade cortlandd on the remote host.")
                         .arg(cortlandd::kProtocolVersion)
                         .arg(probe.protocolVersion)
                         .arg(probe.error.isEmpty() ? QString() : QStringLiteral(": ") + probe.error)
                   : legacyDaemonNoticeText(probe.legacySessionCount);
        return {
            {QStringLiteral("legacyDaemon"), true},
            {QStringLiteral("versionMismatch"), true},
            {QStringLiteral("legacySessionCount"), probe.legacySessionCount},
            {QStringLiteral("upgraded"), false},
            {QStringLiteral("error"), probe.error},
            {QStringLiteral("notice"), notice},
        };
    }
    if (probe.buildMismatch) {
        if (remote) {
            return {
                {QStringLiteral("legacyDaemon"), false},
                {QStringLiteral("upgraded"), false},
                {QStringLiteral("buildMismatch"), true},
                {QStringLiteral("remoteBuildId"), probe.buildId},
                {QStringLiteral("notice"),
                 tr("Remote cortlandd is running a different build (%1); some newer features may be unavailable.")
                     .arg(probe.buildId)},
            };
        }
        if (DaemonPty::autoStartEnabled()) {
            QString err;
            const bool ok = DaemonPty::takeoverDaemon(socketPathOverride, &err);
            return {
                {QStringLiteral("legacyDaemon"), false},
                {QStringLiteral("upgraded"), ok},
                {QStringLiteral("error"), err},
                {QStringLiteral("notice"), QString()},
            };
        }
    }
    return {
        {QStringLiteral("legacyDaemon"), false},
        {QStringLiteral("upgraded"), false},
        {QStringLiteral("notice"), QString()},
    };
}

namespace {

QVariantMap renamePanes(const QVariantMap& node, const QHash<QString, QString>& to) {
    if (node.contains(QStringLiteral("pane"))) {
        QVariantMap out = node;
        const QString id = node.value(QStringLiteral("pane")).toString();
        out[QStringLiteral("pane")] = to.value(id, id);
        return out;
    }
    QVariantList children;
    for (const QVariant& c : node.value(QStringLiteral("children")).toList()) children << renamePanes(c.toMap(), to);
    QVariantMap out = node;
    out[QStringLiteral("children")] = children;
    return out;
}

}  // namespace

QVariantList SessionStore::groupReopenedTabs(const QVariantList& sessions, const QJsonArray& tabLayouts,
                                             QStringList taken) {
    QHash<QString, int> indexOf;
    for (int i = 0; i < sessions.size(); ++i) {
        const QString sid = sessions[i].toMap().value(QStringLiteral("sessionId")).toString();
        if (!sid.isEmpty() && !indexOf.contains(sid)) indexOf.insert(sid, i);
    }

    struct Group {
        int pos = 0;
        int single = -1;  // a session's own tab
        QVariantMap tree;
        QString activePane;
        QString title;
        QHash<QString, int> sessionOf;  // layout pane id -> index in `sessions`
    };
    QList<Group> groups;
    QSet<int> used;
    for (qsizetype l = tabLayouts.size() - 1; l >= 0; --l) {
        const QJsonObject layout = tabLayouts.at(l).toObject();
        QVariantMap tree = layout.value(QStringLiteral("tree")).toObject().toVariantMap();
        if (!PaneLayout::valid(tree)) continue;
        const QJsonObject listed = layout.value(QStringLiteral("sessions")).toObject();
        Group g;
        g.pos = int(sessions.size());
        QSet<int> mine;
        for (const QString& pane : PaneLayout::panes(tree)) {
            const QString sid = listed.value(pane).toString();
            const int idx = indexOf.value(sid, -1);
            if (sid.isEmpty() || idx < 0 || used.contains(idx) || mine.contains(idx)) {
                tree = PaneLayout::remove(tree, pane);
                continue;
            }
            mine.insert(idx);
            g.sessionOf.insert(pane, idx);
            g.pos = std::min(g.pos, idx);
        }
        if (g.sessionOf.isEmpty() || !PaneLayout::valid(tree)) continue;
        used.unite(mine);
        g.tree = tree;
        g.activePane = layout.value(QStringLiteral("activePane")).toString();
        g.title = layout.value(QStringLiteral("title")).toString();
        groups << g;
    }
    for (int i = 0; i < sessions.size(); ++i) {
        if (used.contains(i)) continue;
        Group g;
        g.pos = i;
        g.single = i;
        groups << g;
    }
    std::stable_sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) { return a.pos < b.pos; });

    QVariantList out;
    for (const Group& g : std::as_const(groups)) {
        QVariantMap panes;
        if (g.single >= 0) {
            const QVariantMap s = sessions[g.single].toMap();
            QString paneId = s.value(QStringLiteral("paneId")).toString();
            if (paneId.isEmpty() || taken.contains(paneId)) paneId = PaneLayout::newPaneId(taken);
            taken << paneId;
            panes[paneId] = s;
            out << QVariantMap{
                {QStringLiteral("tree"), PaneLayout::leaf(paneId)},
                {QStringLiteral("activePane"), paneId},
                {QStringLiteral("title"), s.value(QStringLiteral("title")).toString()},
                {QStringLiteral("panes"), panes},
            };
            continue;
        }
        QHash<QString, QString> rename;
        for (const QString& pane : PaneLayout::panes(g.tree)) {
            QString id = pane;
            if (taken.contains(id)) id = PaneLayout::newPaneId(taken);
            taken << id;
            rename.insert(pane, id);
            panes[id] = sessions[g.sessionOf.value(pane)];
        }
        const QVariantMap tree = renamePanes(g.tree, rename);
        const QString active = rename.contains(g.activePane) ? rename.value(g.activePane)
                                                             : PaneLayout::panes(tree).value(0);
        out << QVariantMap{
            {QStringLiteral("tree"), tree},
            {QStringLiteral("activePane"), active},
            {QStringLiteral("title"), g.title},
            {QStringLiteral("panes"), panes},
        };
    }
    return out;
}

QVariantMap SessionStore::reconcileOrphanSessions(const QStringList& claimedSessionIds,
                                                  const QString& socketPathOverride, bool includeAttached,
                                                  const QStringList& takenPaneIds) {
    QJsonArray listed;
    QJsonArray tabLayouts;
    if (!DaemonPty::listSessions(listed, socketPathOverride, nullptr, &tabLayouts)) {
        return {
            {QStringLiteral("sessions"), QVariantList{}},
            {QStringLiteral("tabs"), QVariantList{}},
            {QStringLiteral("count"), 0},
            {QStringLiteral("notice"), QString()},
        };
    }

    const QSet<QString> claimed(claimedSessionIds.begin(), claimedSessionIds.end());
    QVariantList reopenList;

    for (const QJsonValue& val : listed) {
        const QJsonObject s = val.toObject();
        const QString sid = s.value(QStringLiteral("sessionId")).toString().trimmed();
        if (sid.isEmpty()) continue;
        if (!includeAttached && s.value(QStringLiteral("attached")).toBool(false)) continue;
        if (claimed.contains(sid)) continue;

        const bool exited = s.value(QStringLiteral("exited")).toBool(false);
        const pid_t pid = pid_t(s.value(QStringLiteral("pid")).toInteger(0));
        const QJsonObject meta = s.value(QStringLiteral("meta")).toObject();
        // A worker started with no pane stays in the Agents inbox until opened.
        if (meta.value(QStringLiteral("headless")).toBool()) continue;

        QStringList argv;
        for (const QJsonValue& a : meta.value(QStringLiteral("argv")).toArray()) argv << a.toString();
        const QString command = meta.value(QStringLiteral("command")).toString();

        QString cwd = s.value(QStringLiteral("cwd")).toString();
        if (cwd.isEmpty() && !exited && pid > 0 && !DaemonPty::isRemoteMode()) {
            const pid_t shell = ptyutil::shellPidForRoot(pid);
            const pid_t fg = ptyutil::foregroundPgrpForPid(pid);
            cwd = ptyutil::workingDirectoryForPgrp(fg, shell > 0 ? shell : pid);
        }
        if (cwd.isEmpty()) cwd = meta.value(QStringLiteral("cwd")).toString();

        QVariantMap sandbox;
        if (meta.contains(QStringLiteral("sandbox"))) {
            const bool isSandboxed = meta.value(QStringLiteral("sandbox")).toBool(false);
            sandbox[QStringLiteral("sandbox")] = isSandboxed;
            if (meta.contains(QStringLiteral("sandboxAllowNetwork")))
                sandbox[QStringLiteral("sandboxNetwork")] = meta.value(QStringLiteral("sandboxAllowNetwork")).toBool(true);
            if (isSandboxed && meta.contains(QStringLiteral("sandboxRoot"))) {
                sandbox[QStringLiteral("confine")] = QVariantMap{
                    {QStringLiteral("root"), meta.value(QStringLiteral("sandboxRoot")).toString()},
                    {QStringLiteral("gitCommonDir"), meta.value(QStringLiteral("sandboxGitCommonDir")).toString()},
                    {QStringLiteral("gitConfigProtected"),
                     meta.value(QStringLiteral("sandboxGitConfigProtected")).toBool()},
                };
                if (meta.contains(QStringLiteral("sandboxHosts"))) {
                    QVariantMap confine = sandbox.value(QStringLiteral("confine")).toMap();
                    confine[QStringLiteral("hosts")] =
                        meta.value(QStringLiteral("sandboxHosts")).toVariant().toStringList();
                    sandbox[QStringLiteral("confine")] = confine;
                }
            }
        } else {
            bool isBwrap = false;
            if (!exited && pid > 0) {
                QFile comm(QStringLiteral("/proc/%1/comm").arg(pid));
                if (comm.open(QIODevice::ReadOnly) && comm.readAll().trimmed() == "bwrap") isBwrap = true;
                else if (ptyutil::isSandboxParent(pid)) isBwrap = true;
            }
            sandbox[QStringLiteral("sandbox")] = isBwrap;
        }

        QVariantMap item{
            {QStringLiteral("sessionId"), sid},
            {QStringLiteral("paneId"), meta.value(QStringLiteral("paneId")).toString()},
            {QStringLiteral("cwd"), cwd},
            {QStringLiteral("name"), meta.value(QStringLiteral("name")).toString()},
            {QStringLiteral("title"), meta.value(QStringLiteral("title")).toString()},
            {QStringLiteral("command"), command},
            {QStringLiteral("argv"), argv},
            {QStringLiteral("sandbox"), sandbox},
            {QStringLiteral("worktreeBranch"), meta.value(QStringLiteral("worktreeBranch")).toString()},
            {QStringLiteral("exited"), exited},
            {QStringLiteral("exitCode"), s.value(QStringLiteral("exitCode")).toInt(0)},
        };
        reopenList << item;
    }

    const int count = int(reopenList.size());
    return {
        {QStringLiteral("sessions"), reopenList},
        {QStringLiteral("tabs"), groupReopenedTabs(reopenList, tabLayouts, takenPaneIds)},
        {QStringLiteral("count"), count},
        {QStringLiteral("notice"), reopenedNoticeText(count)},
    };
}
