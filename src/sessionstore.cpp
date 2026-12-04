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
#include <QSet>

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

QString SessionStore::quitPromptText(int daemonCount, const QStringList& localProcesses,
                                     bool keepRunningOnQuit, const QStringList& unsavedFiles) {
    QStringList parts;
    if (daemonCount > 0) {
        if (keepRunningOnQuit) {
            parts << (daemonCount == 1
                          ? tr("1 agent will keep running in the background. Quit Cortland?")
                          : tr("%1 agents will keep running in the background. Quit Cortland?").arg(daemonCount));
        } else {
            parts << (daemonCount == 1
                          ? tr("1 agent will be stopped. Quit Cortland?")
                          : tr("%1 agents will be stopped. Quit Cortland?").arg(daemonCount));
        }
    }
    if (!localProcesses.isEmpty()) {
        if (daemonCount > 0) {
            parts << tr("Still running locally: %1.").arg(localProcesses.join(QStringLiteral(", ")));
        } else {
            parts << tr("Quit Cortland? It is still running %1.").arg(localProcesses.join(QStringLiteral(", ")));
        }
    }
    if (!unsavedFiles.isEmpty()) {
        const QString files = unsavedFiles.join(QStringLiteral(", "));
        if (parts.isEmpty()) {
            parts << tr("Quit Cortland? Unsaved changes to %1 will be lost.").arg(files);
        } else {
            parts << tr("Unsaved changes to %1 will be lost.").arg(files);
        }
    }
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

QVariantMap SessionStore::reconcileOrphanSessions(const QStringList& claimedSessionIds,
                                                  const QString& socketPathOverride, bool includeAttached) {
    QJsonArray listed;
    if (!DaemonPty::listSessions(listed, socketPathOverride)) {
        return {
            {QStringLiteral("sessions"), QVariantList{}},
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
                };
            }
        } else {
            bool isBwrap = false;
            if (!exited && pid > 0) {
                QFile comm(QStringLiteral("/proc/%1/comm").arg(pid));
                if (comm.open(QIODevice::ReadOnly) && comm.readAll().trimmed() == "bwrap") isBwrap = true;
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
        {QStringLiteral("count"), count},
        {QStringLiteral("notice"), reopenedNoticeText(count)},
    };
}
