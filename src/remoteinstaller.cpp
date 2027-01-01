#include "remoteinstaller.h"

#include "config.h"
#include "daemonprotocol.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>

namespace {

constexpr const char* kDefaultReleaseBaseUrl = "https://github.com/rodgtr1/cortland-linux/releases/download";

QString shellQuote(const QString& s) {
    QString q = s;
    q.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return QLatin1Char('\'') + q + QLatin1Char('\'');
}

// ssh hands the remote command to the user's login shell, which may be fish
// or csh rather than a POSIX sh, and csh refuses a newline inside quotes. So
// every script runs as `sh -c` on a one-line argument made only of characters
// every shell treats literally inside single quotes: sh decodes the script
// from base64 and evals it. stdin is left alone (install streams the tarball).
QString wrapForPosixShell(const QString& script) {
    const QString b64 = QString::fromLatin1(script.toUtf8().toBase64());
    return QStringLiteral("sh -c 'eval \"$(printf %s %1 | base64 -d)\"'").arg(b64);
}

QString parseVersionLine(const QString& line) {
    const QString trimmed = line.trimmed();
    if (trimmed.isEmpty()) return {};
    const QStringList parts = trimmed.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    return parts.isEmpty() ? QString() : parts.last();
}

RemoteInstaller::Manifest parseManifestFile(const QString& path, bool official) {
    RemoteInstaller::Manifest m;
    m.official = official;
    m.manifestPath = path;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        m.error = QStringLiteral("Cannot open manifest %1: %2").arg(path, f.errorString());
        return m;
    }
    QJsonParseError jerr;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &jerr);
    if (jerr.error != QJsonParseError::NoError || !doc.isObject()) {
        m.error = QStringLiteral("Invalid manifest JSON in %1: %2").arg(path, jerr.errorString());
        return m;
    }
    const QJsonObject root = doc.object();
    m.version = root.value(QStringLiteral("version")).toString().trimmed();
    m.buildId = root.value(QStringLiteral("buildId")).toString().trimmed();
    const QJsonObject arches = root.value(QStringLiteral("arches")).toObject();
    for (auto it = arches.constBegin(); it != arches.constEnd(); ++it) {
        const QJsonObject ao = it.value().toObject();
        RemoteInstaller::ManifestEntry e;
        e.arch = it.key().trimmed();
        e.file = ao.value(QStringLiteral("file")).toString().trimmed();
        e.sha256 = ao.value(QStringLiteral("sha256")).toString().trimmed().toLower();
        e.downloadBytes = ao.value(QStringLiteral("downloadBytes")).toVariant().toLongLong();
        e.unpackedBytes = ao.value(QStringLiteral("unpackedBytes")).toVariant().toLongLong();
        e.glibcBaseline = ao.value(QStringLiteral("glibcBaseline")).toString().trimmed();
        if (!e.arch.isEmpty() && RemoteInstaller::isValidTarballName(e.file) &&
            RemoteInstaller::isValidSha256Hex(e.sha256)) {
            m.arches.insert(e.arch, e);
        }
    }
    if (m.version.isEmpty() || !RemoteInstaller::isValidVersionToken(m.version) || m.arches.isEmpty()) {
        m.error = QStringLiteral("Manifest %1 has no valid architecture entries").arg(path);
        return m;
    }
    m.ok = true;
    return m;
}

}  // namespace

RemoteInstaller::RemoteInstaller(const Config* config) : m_config(config) {}

bool RemoteInstaller::isValidSha256Hex(const QString& s) {
    if (s.size() != 64) return false;
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        const bool ok = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F');
        if (!ok) return false;
    }
    return true;
}

bool RemoteInstaller::isValidTarballName(const QString& name) {
    static const QRegularExpression re(QStringLiteral("^cortlandd-[0-9A-Za-z.+_-]+-linux-[a-z0-9_]+\\.tar\\.gz$"));
    return re.match(name).hasMatch();
}

bool RemoteInstaller::isValidVersionToken(const QString& v) {
    if (v.isEmpty() || v.size() > 64 || v.startsWith(QLatin1Char('.')) || v.startsWith(QLatin1Char('-')) ||
        v.contains(QStringLiteral(".."))) {
        return false;
    }
    for (const QChar c : v) {
        const char16_t u = c.unicode();
        const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '.' ||
                        u == '-' || u == '_' || u == '+';
        if (!ok) return false;
    }
    return true;
}

QString RemoteInstaller::fileSha256Hex(const QString& filePath, QString* error) {
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Cannot open %1: %2").arg(filePath, f.errorString());
        return {};
    }
    QCryptographicHash hasher(QCryptographicHash::Sha256);
    if (!hasher.addData(&f)) {
        if (error) *error = QStringLiteral("Failed to read %1").arg(filePath);
        return {};
    }
    return QString::fromLatin1(hasher.result().toHex());
}

bool RemoteInstaller::verifyFileSha256(const QString& filePath, const QString& expectedSha256, QString* actualOut,
                                       QString* error) {
    if (!isValidSha256Hex(expectedSha256)) {
        if (error) *error = QStringLiteral("Pinned SHA-256 checksum is missing or invalid");
        return false;
    }
    QString hashErr;
    const QString actual = fileSha256Hex(filePath, &hashErr);
    if (actual.isEmpty()) {
        if (error) *error = hashErr;
        return false;
    }
    if (actualOut) *actualOut = actual;
    if (actual.compare(expectedSha256, Qt::CaseInsensitive) != 0) {
        if (error) {
            *error = QStringLiteral("SHA-256 checksum mismatch for %1 (expected %2, got %3)")
                         .arg(QFileInfo(filePath).fileName(), expectedSha256.toLower(), actual);
        }
        return false;
    }
    return true;
}

QString RemoteInstaller::formatSize(qint64 bytes) {
    if (bytes <= 0) return QStringLiteral("~5 MB");
    if (bytes < 1024) return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024 * 1024) return QStringLiteral("%1 KB").arg(QString::number(double(bytes) / 1024.0, 'f', 1));
    return QStringLiteral("%1 MB").arg(QString::number(double(bytes) / (1024.0 * 1024.0), 'f', 1));
}

QStringList RemoteInstaller::plainSshCommand(const QString& host, QString* error) {
    const QString trimmed = host.trimmed();
    if (!RemoteTransport::isValidRemoteHost(trimmed)) {
        if (error) *error = QStringLiteral("Invalid remote host name: %1").arg(trimmed);
        return {};
    }
    return {QStringLiteral("ssh"), QStringLiteral("--"), trimmed};
}

QString RemoteInstaller::manualInstallInstructions(const QString& host, const ResolvedTarball& tarball) {
    const QString ver = tarball.version.isEmpty() ? QStringLiteral("1.1.1") : tarball.version;
    const QString file = tarball.fileName.isEmpty()
                             ? QStringLiteral("cortlandd-%1-linux-x86_64.tar.gz").arg(ver)
                             : tarball.fileName;
    const QString src = tarball.sourceDisplay.isEmpty()
                            ? QStringLiteral("%1/v%2/%3").arg(QString::fromLatin1(kDefaultReleaseBaseUrl), ver, file)
                            : tarball.sourceDisplay;
    const QString sha = tarball.pinnedSha256.isEmpty() ? QStringLiteral("<pinned-sha256>") : tarball.pinnedSha256;

    return QStringLiteral(
               "Manual cortlandd install for %1:\n"
               "1. Copy or download %2 (%3)\n"
               "2. Verify SHA-256: echo \"%4  %2\" | sha256sum -c -\n"
               "3. Unpack into ~/.local/share/cortland/remote/%5:\n"
               "   mkdir -p ~/.local/share/cortland/remote/%5 && tar -xzf %2 -C ~/.local/share/cortland/remote/%5\n"
               "   ln -sfn %5 ~/.local/share/cortland/remote/current\n"
               "Or install the cortlandd package from your distro if available.")
        .arg(host, file, src, sha, ver);
}

QString RemoteInstaller::defaultAuditLogPath() {
    const QString env = qEnvironmentVariable("CORTLAND_REMOTE_LOG");
    if (!env.isEmpty()) return env;
    const QString stateHome = qEnvironmentVariable("XDG_STATE_HOME");
    const QString base = stateHome.isEmpty() ? (QDir::homePath() + QStringLiteral("/.local/state")) : stateHome;
    return QDir::cleanPath(base + QStringLiteral("/cortland/remote-install.log"));
}

QString RemoteInstaller::effectiveBundleDir() const {
    if (!m_bundleDirOverride.isEmpty()) return m_bundleDirOverride;
    const QString env = qEnvironmentVariable("CORTLAND_REMOTE_BUNDLE_DIR");
    if (!env.isEmpty()) return env;
    if (m_config) {
        const QString cfg = m_config->remoteBundleDir().trimmed();
        if (!cfg.isEmpty()) return cfg;
    }
    return {};
}

QString RemoteInstaller::effectiveReleaseUrl() const {
    if (!m_releaseUrlOverride.isEmpty()) return m_releaseUrlOverride;
    if (m_config) {
        const QString cfg = m_config->remoteReleaseUrl().trimmed();
        if (!cfg.isEmpty()) return cfg;
    }
    return QString::fromLatin1(kDefaultReleaseBaseUrl);
}

QString RemoteInstaller::effectiveAppDir() const {
    if (!m_appDirOverride.isEmpty()) return m_appDirOverride;
    return QCoreApplication::applicationDirPath();
}

QString RemoteInstaller::effectiveCacheDir() const {
    if (!m_cacheDirOverride.isEmpty()) return m_cacheDirOverride;
    const QString xdg = qEnvironmentVariable("XDG_CACHE_HOME");
    const QString base = xdg.isEmpty() ? (QDir::homePath() + QStringLiteral("/.cache")) : xdg;
    return QDir::cleanPath(base + QStringLiteral("/cortland/remote"));
}

QString RemoteInstaller::effectiveAuditLogPath() const {
    if (!m_auditLogPathOverride.isEmpty()) return m_auditLogPathOverride;
    return defaultAuditLogPath();
}

void RemoteInstaller::appendAuditLog(const QString& action, const QString& host, const QString& version,
                                     const QString& buildId, const QString& sha256, const QString& source,
                                     const QString& remotePath, bool ok, const QString& error,
                                     const QString& fromVersion) const {
    const QString path = effectiveAuditLogPath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append)) return;

    QJsonObject obj{
        {QStringLiteral("ts"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
        {QStringLiteral("action"), action},
        {QStringLiteral("host"), host},
        {QStringLiteral("ok"), ok},
    };
    if (!version.isEmpty()) obj[QStringLiteral("version")] = version;
    if (!fromVersion.isEmpty()) obj[QStringLiteral("fromVersion")] = fromVersion;
    if (!buildId.isEmpty()) obj[QStringLiteral("buildId")] = buildId;
    if (!sha256.isEmpty()) obj[QStringLiteral("sha256")] = sha256;
    if (!source.isEmpty()) obj[QStringLiteral("source")] = source;
    if (!remotePath.isEmpty()) obj[QStringLiteral("remotePath")] = remotePath;
    if (!error.isEmpty()) obj[QStringLiteral("error")] = error;

    QByteArray line = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    line.append('\n');
    f.write(line);
}

RemoteInstaller::SshExecResult RemoteInstaller::runSsh(const QString& host, const QString& remoteCmd,
                                                       const QByteArray& stdinData, int timeoutMs) const {
    if (!RemoteTransport::isValidRemoteHost(host)) {
        SshExecResult r;
        r.error = QStringLiteral("Invalid remote host name: %1").arg(host);
        return r;
    }
    const QString wrappedCmd = wrapForPosixShell(remoteCmd);
    if (m_sshExec) {
        return m_sshExec(host, wrappedCmd, stdinData, timeoutMs);
    }

    const QString sshOverride = qEnvironmentVariable("CORTLAND_REMOTE_SSH_BIN");
    const QString sshBin = sshOverride.isEmpty() ? QStringLiteral("ssh") : sshOverride;
    const QStringList args{
        QStringLiteral("-T"),
        QStringLiteral("-o"),
        QStringLiteral("BatchMode=yes"),
        QStringLiteral("-o"),
        QStringLiteral("ConnectTimeout=10"),
        QStringLiteral("--"),
        host,
        wrappedCmd,
    };

    QProcess proc;
    proc.start(sshBin, args);
    SshExecResult res;
    if (!proc.waitForStarted(5000)) {
        res.error = QStringLiteral("Failed to start %1: %2").arg(sshBin, proc.errorString());
        return res;
    }
    res.started = true;
    if (!stdinData.isEmpty()) {
        proc.write(stdinData);
    }
    proc.closeWriteChannel();
    if (!proc.waitForFinished(timeoutMs)) {
        proc.kill();
        proc.waitForFinished(1000);
        res.error = QStringLiteral("SSH command to %1 timed out").arg(host);
        return res;
    }
    res.exitCode = proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
    res.stdoutData = proc.readAllStandardOutput();
    res.stderrData = proc.readAllStandardError();
    if (res.exitCode != 0) {
        const QString errText = QString::fromUtf8(res.stderrData).trimmed();
        res.error = errText.isEmpty() ? QStringLiteral("SSH exited with code %1").arg(res.exitCode) : errText;
    }
    return res;
}

bool RemoteInstaller::downloadTarball(const QString& url, const QString& destPath, QString* error) const {
    if (m_downloadFn) {
        return m_downloadFn(url, destPath, error);
    }
    const QString curl = QStandardPaths::findExecutable(QStringLiteral("curl"));
    if (curl.isEmpty()) {
        if (error) *error = QStringLiteral("curl is not installed; cannot download %1").arg(url);
        return false;
    }
    QDir().mkpath(QFileInfo(destPath).absolutePath());
    QProcess proc;
    proc.start(curl, {QStringLiteral("-fsSL"), QStringLiteral("--connect-timeout"), QStringLiteral("15"),
                      QStringLiteral("--max-time"), QStringLiteral("120"), QStringLiteral("-o"), destPath, url});
    if (!proc.waitForFinished(130000)) {
        proc.kill();
        proc.waitForFinished(1000);
        if (error) *error = QStringLiteral("Timed out downloading %1").arg(url);
        return false;
    }
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
        const QString errText = QString::fromUtf8(proc.readAllStandardError()).trimmed();
        if (error) {
            *error = errText.isEmpty() ? QStringLiteral("Download failed (curl exit %1)").arg(proc.exitCode())
                                       : errText;
        }
        return false;
    }
    return true;
}

RemoteInstaller::Manifest RemoteInstaller::loadManifest() const {
    const QString overrideDir = effectiveBundleDir();
    if (!overrideDir.isEmpty()) {
        const QString overrideManifest = QDir::cleanPath(overrideDir + QStringLiteral("/manifest.json"));
        if (QFileInfo::exists(overrideManifest)) {
            return parseManifestFile(overrideManifest, /*official=*/false);
        }
    }

    const QString appDir = effectiveAppDir();
    const QStringList candidates{
        QStringLiteral("/usr/share/cortland/remote/manifest.json"),
        QDir::cleanPath(appDir + QStringLiteral("/../share/cortland/remote/manifest.json")),
        QDir::cleanPath(appDir + QStringLiteral("/remote/manifest.json")),
        QDir::cleanPath(appDir + QStringLiteral("/../dist/manifest.json")),
    };
    for (const QString& c : candidates) {
        if (QFileInfo::exists(c)) {
            return parseManifestFile(c, /*official=*/true);
        }
    }

    Manifest m;
    m.error = QStringLiteral(
        "No pinned cortlandd manifest.json found (checked /usr/share/cortland/remote/ and dev dist/). "
        "Run bin/package-cortlandd to build a self-contained tarball.");
    return m;
}

RemoteInstaller::ResolvedTarball RemoteInstaller::resolveTarball(const QString& arch, const Manifest& manifest) const {
    ResolvedTarball out;
    out.arch = arch;
    out.official = manifest.official;
    if (!manifest.ok) {
        out.error = manifest.error;
        return out;
    }
    if (!manifest.arches.contains(arch)) {
        out.error = QStringLiteral("No pinned cortlandd tarball for architecture '%1' in %2")
                        .arg(arch, manifest.manifestPath);
        return out;
    }
    const ManifestEntry entry = manifest.arches.value(arch);
    out.version = manifest.version;
    out.buildId = manifest.buildId;
    out.fileName = entry.file;
    out.pinnedSha256 = entry.sha256;
    out.downloadBytes = entry.downloadBytes;
    out.unpackedBytes = entry.unpackedBytes;
    out.glibcBaseline = entry.glibcBaseline;
    out.remoteInstallDir = QStringLiteral("~/.local/share/cortland/remote/%1").arg(manifest.version);

    const QString overrideDir = effectiveBundleDir();
    const QString appDir = effectiveAppDir();
    const QString cacheDir = effectiveCacheDir();
    QStringList searchDirs;
    if (!overrideDir.isEmpty()) searchDirs << overrideDir;
    searchDirs << QStringLiteral("/usr/share/cortland/remote")
               << QDir::cleanPath(appDir + QStringLiteral("/../share/cortland/remote"))
               << QDir::cleanPath(appDir + QStringLiteral("/remote"))
               << QDir::cleanPath(appDir + QStringLiteral("/../dist"))
               << cacheDir;

    for (const QString& dir : searchDirs) {
        const QString candidate = QDir::cleanPath(dir + QLatin1Char('/') + entry.file);
        if (QFileInfo::exists(candidate)) {
            out.localPath = candidate;
            out.sourceDisplay = candidate;
            if (out.downloadBytes <= 0) out.downloadBytes = QFileInfo(candidate).size();
            out.ok = true;
            return out;
        }
    }

    // Not bundled locally: prepare release URL fallback (never fetched until user consents).
    QString baseUrl = effectiveReleaseUrl();
    while (baseUrl.endsWith(QLatin1Char('/'))) baseUrl.chop(1);
    out.downloadUrl = QStringLiteral("%1/v%2/%3").arg(baseUrl, manifest.version, entry.file);
    out.sourceDisplay = out.downloadUrl;
    out.ok = true;
    return out;
}

RemoteInstaller::ProbeResult RemoteInstaller::probe(const RemoteHostSpec& spec, const QString& localVersion,
                                                    const QString& localBuildId) const {
    ProbeResult res;
    if (spec.transport == QLatin1String("command")) {
        res.status = ProbeStatus::UsePath;
        return res;
    }
    if (!RemoteTransport::isValidRemoteHost(spec.host)) {
        res.status = ProbeStatus::Error;
        res.error = QStringLiteral("Invalid remote host name: %1").arg(spec.host);
        return res;
    }

    const QString explicitBin =
        (!spec.remoteBin.isEmpty() && spec.remoteBin != QLatin1String("cortlandd")) ? spec.remoteBin : QString();
    if (!explicitBin.isEmpty() && !RemoteTransport::isValidRemoteBin(explicitBin)) {
        res.status = ProbeStatus::Error;
        res.error = QStringLiteral("Invalid remote_bin path: %1").arg(explicitBin);
        return res;
    }

    // Single read-only POSIX sh probe. Writes nothing to the remote host.
    QString script = QStringLiteral(
        "[ -n \"${HOME:-}\" ] && [ \"$HOME\" != \"/\" ] || { echo 'Refusing to run with empty or root HOME' >&2; exit 11; }\n"
        "printf 'UNAME=%s\\n' \"$(uname -sm 2>/dev/null || true)\"\n"
        "printf 'HOME=%s\\n' \"$HOME\"\n");
    if (!explicitBin.isEmpty()) {
        script += QStringLiteral(
                      "if [ -x %1 ]; then\n"
                      "  printf 'PATH_BIN=%s\\n' %1\n"
                      "  printf 'PATH_VER=%s\\n' \"$(%1 --version 2>/dev/null | head -n1 || true)\"\n"
                      "  printf 'PATH_BUILD=%s\\n' \"$(%1 --build-id 2>/dev/null | head -n1 || true)\"\n"
                      "fi\n")
                      .arg(shellQuote(explicitBin));
    } else {
        script += QStringLiteral(
            "pbin=\"$(command -v cortlandd 2>/dev/null || true)\"\n"
            "if [ -n \"$pbin\" ]; then\n"
            "  printf 'PATH_BIN=%s\\n' \"$pbin\"\n"
            "  printf 'PATH_VER=%s\\n' \"$(\"$pbin\" --version 2>/dev/null | head -n1 || true)\"\n"
            "  printf 'PATH_BUILD=%s\\n' \"$(\"$pbin\" --build-id 2>/dev/null | head -n1 || true)\"\n"
            "fi\n");
    }
    script += QStringLiteral(
        "if [ -d \"$HOME/.local/share/cortland/remote\" ]; then printf 'MANAGED_DIR=1\\n'; else printf 'MANAGED_DIR=0\\n'; fi\n"
        "mbin=\"$HOME/.local/share/cortland/remote/current/cortlandd\"\n"
        "if [ -x \"$mbin\" ]; then\n"
        "  printf 'MANAGED_BIN=%s\\n' \"$mbin\"\n"
        "  printf 'MANAGED_VER=%s\\n' \"$(\"$mbin\" --version 2>/dev/null | head -n1 || true)\"\n"
        "  printf 'MANAGED_BUILD=%s\\n' \"$(\"$mbin\" --build-id 2>/dev/null | head -n1 || true)\"\n"
        "  printf 'MANAGED_SESSIONS=%s\\n' \"$(\"$mbin\" --session-count 2>/dev/null | head -n1 || printf 0)\"\n"
        "fi\n");

    const SshExecResult exec = runSsh(spec.host, script, {}, 15000);
    if (!exec.started || exec.exitCode != 0) {
        res.status = ProbeStatus::Error;
        res.error = exec.error.isEmpty() ? QStringLiteral("Failed to reach %1 over SSH").arg(spec.host) : exec.error;
        return res;
    }

    QHash<QString, QString> kv;
    const QString outStr = QString::fromUtf8(exec.stdoutData);
    for (const QString& rawLine : outStr.split(QLatin1Char('\n'))) {
        const int eq = rawLine.indexOf(QLatin1Char('='));
        if (eq > 0) {
            kv.insert(rawLine.left(eq).trimmed(), rawLine.mid(eq + 1).trimmed());
        }
    }

    const QStringList unameParts = kv.value(QStringLiteral("UNAME")).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (unameParts.size() >= 1) res.os = unameParts[0];
    if (unameParts.size() >= 2) res.arch = unameParts[1];
    res.remoteHome = kv.value(QStringLiteral("HOME"));
    res.managedDirExists = (kv.value(QStringLiteral("MANAGED_DIR")) == QLatin1String("1"));

    const QString pathBin = kv.value(QStringLiteral("PATH_BIN"));
    const QString pathVer = parseVersionLine(kv.value(QStringLiteral("PATH_VER")));
    const QString pathBuild = kv.value(QStringLiteral("PATH_BUILD"));

    const QString managedBin = kv.value(QStringLiteral("MANAGED_BIN"));
    const QString managedVer = parseVersionLine(kv.value(QStringLiteral("MANAGED_VER")));
    const QString managedBuild = kv.value(QStringLiteral("MANAGED_BUILD"));
    res.activeSessions = kv.value(QStringLiteral("MANAGED_SESSIONS")).toInt();

    // PATH / explicit remote_bin always takes priority and is never modified or removed.
    if (!pathBin.isEmpty()) {
        res.status = ProbeStatus::UsePath;
        res.remoteBin = explicitBin.isEmpty() ? QStringLiteral("cortlandd") : explicitBin;
        res.isManaged = false;
        res.remoteVersion = pathVer;
        res.remoteBuildId = pathBuild;
        const bool versionDiffers = (!pathBuild.isEmpty() && !localBuildId.isEmpty() && pathBuild != localBuildId) ||
                                    (!pathVer.isEmpty() && !localVersion.isEmpty() && pathVer != localVersion);
        if (versionDiffers) {
            const QString displayHost = spec.name.isEmpty() ? spec.host : spec.name;
            res.pathNotice = QStringLiteral(
                                 "%1's cortlandd comes from a package; update it with your package manager.")
                                 .arg(displayHost);
        }
        return res;
    }

    if (res.os != QLatin1String("Linux")) {
        res.status = ProbeStatus::Error;
        res.error = QStringLiteral("Remote host %1 is running '%2' (only Linux remote installs are supported)")
                        .arg(spec.host, res.os.isEmpty() ? QStringLiteral("unknown OS") : res.os);
        return res;
    }

    const Manifest manifest = loadManifest();
    const ResolvedTarball tarball = resolveTarball(res.arch, manifest);
    res.tarball = tarball;

    if (!managedBin.isEmpty()) {
        res.remoteBin = managedBin;
        res.isManaged = true;
        res.remoteVersion = managedVer;
        res.remoteBuildId = managedBuild;
        const bool sameBuild = !managedBuild.isEmpty() && !localBuildId.isEmpty() && managedBuild == localBuildId;
        const bool sameVerNoBuild =
            managedBuild.isEmpty() && !managedVer.isEmpty() && !localVersion.isEmpty() && managedVer == localVersion;
        if (sameBuild || sameVerNoBuild) {
            res.status = ProbeStatus::Ready;
        } else {
            res.status = ProbeStatus::NeedsUpdate;
        }
        return res;
    }

    res.status = ProbeStatus::NeedsInstall;
    res.isManaged = true;
    return res;
}

RemoteInstaller::ActionResult RemoteInstaller::installOrUpdate(const RemoteHostSpec& spec,
                                                               const ResolvedTarball& tarball, bool isUpdate,
                                                               const QString& previousVersion, ProgressFn progress,
                                                               const QString& expectedBuildId) const {
    ActionResult res;
    const QString action = isUpdate ? QStringLiteral("update") : QStringLiteral("install");
    const QString hostLabel = spec.name.isEmpty() ? spec.host : spec.name;
    const QString localBuildId = !expectedBuildId.isEmpty()
                                     ? expectedBuildId
                                     : (!m_localBuildIdOverride.isEmpty() ? m_localBuildIdOverride : cortlandd::buildId());

    if (!tarball.ok || !isValidSha256Hex(tarball.pinnedSha256) || !isValidVersionToken(tarball.version)) {
        res.error = tarball.error.isEmpty() ? QStringLiteral("Invalid or unpinned cortlandd tarball metadata")
                                            : tarball.error;
        appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256, tarball.sourceDisplay,
                       tarball.remoteInstallDir, false, res.error, previousVersion);
        return res;
    }

    if (!localBuildId.isEmpty() && tarball.buildId != localBuildId) {
        const QString pkgId = tarball.buildId.isEmpty() ? QStringLiteral("unknown") : tarball.buildId;
        res.error = QStringLiteral(
                        "The cortlandd package (%1) doesn't match this Cortland (%2). "
                        "Rebuild it with bin/package-cortlandd.")
                        .arg(pkgId, localBuildId);
        cortlandd::logMessage(QStringLiteral("cortland"),
                              QStringLiteral("refusing remote %1 on %2: %3").arg(action, hostLabel, res.error));
        appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256, tarball.sourceDisplay,
                       tarball.remoteInstallDir, false, res.error, previousVersion);
        return res;
    }

    // 1. Obtain local tarball (download from release URL only if not bundled locally).
    QString localTarballPath = tarball.localPath;
    if (localTarballPath.isEmpty()) {
        if (tarball.downloadUrl.isEmpty()) {
            res.error = QStringLiteral("No local bundle or download URL available for %1").arg(tarball.fileName);
            appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256,
                           tarball.sourceDisplay, tarball.remoteInstallDir, false, res.error, previousVersion);
            return res;
        }
        if (progress) progress(QStringLiteral("downloading"), QStringLiteral("Downloading %1…").arg(tarball.fileName));
        const QString cacheDir = effectiveCacheDir();
        QDir().mkpath(cacheDir);
        const QString finalCachePath = QDir::cleanPath(cacheDir + QLatin1Char('/') + tarball.fileName);
        const QString tmpCachePath = finalCachePath + QStringLiteral(".tmp");
        QFile::remove(tmpCachePath);
        QString dlErr;
        if (!downloadTarball(tarball.downloadUrl, tmpCachePath, &dlErr)) {
            QFile::remove(tmpCachePath);
            res.error = dlErr;
            appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256,
                           tarball.sourceDisplay, tarball.remoteInstallDir, false, res.error, previousVersion);
            return res;
        }
        QString verifyErr;
        if (!verifyFileSha256(tmpCachePath, tarball.pinnedSha256, nullptr, &verifyErr)) {
            QFile::remove(tmpCachePath);
            res.error = verifyErr;
            appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256,
                           tarball.sourceDisplay, tarball.remoteInstallDir, false, res.error, previousVersion);
            return res;
        }
        QFile::remove(finalCachePath);
        if (!QFile::rename(tmpCachePath, finalCachePath)) {
            QFile::remove(tmpCachePath);
            res.error = QStringLiteral("Failed to cache downloaded tarball at %1").arg(finalCachePath);
            appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256,
                           tarball.sourceDisplay, tarball.remoteInstallDir, false, res.error, previousVersion);
            return res;
        }
        localTarballPath = finalCachePath;
    }

    // 2. Verify local file against the pinned SHA-256 before uploading a single byte.
    if (progress) progress(QStringLiteral("verifying_local"), QStringLiteral("Verifying pinned SHA-256 checksum…"));
    QString localVerifyErr;
    if (!verifyFileSha256(localTarballPath, tarball.pinnedSha256, nullptr, &localVerifyErr)) {
        res.error = localVerifyErr;
        appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256, tarball.sourceDisplay,
                       tarball.remoteInstallDir, false, res.error, previousVersion);
        return res;
    }

    QFile tarFile(localTarballPath);
    if (!tarFile.open(QIODevice::ReadOnly)) {
        res.error = QStringLiteral("Cannot read %1: %2").arg(localTarballPath, tarFile.errorString());
        appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256, tarball.sourceDisplay,
                       tarball.remoteInstallDir, false, res.error, previousVersion);
        return res;
    }
    const QByteArray tarBytes = tarFile.readAll();
    tarFile.close();

    // 3. Stream tarball over SSH stdin; verify SHA-256 ON THE REMOTE HOST
    //    (sha256sum / shasum -a 256; refuse if neither exists) before unpacking;
    //    unpack into a temp dir under ~/.local/share/cortland/, move into <ver>/,
    //    and atomically replace the `current` symlink.
    if (progress) {
        progress(QStringLiteral("uploading"),
                 QStringLiteral("Uploading cortlandd %1 to %2…").arg(tarball.version, hostLabel));
    }
    const QString verQuoted = shellQuote(tarball.version);
    const QString shaQuoted = shellQuote(tarball.pinnedSha256.toLower());
    const QString installScript = QStringLiteral(
                                      "set -eu\n"
                                      "[ -n \"${HOME:-}\" ] && [ \"$HOME\" != \"/\" ] || { echo 'Refusing to run with empty or root HOME' >&2; exit 11; }\n"
                                      "if command -v sha256sum >/dev/null 2>&1; then\n"
                                      "  HASH_CMD='sha256sum'\n"
                                      "elif command -v shasum >/dev/null 2>&1; then\n"
                                      "  HASH_CMD='shasum -a 256'\n"
                                      "else\n"
                                      "  echo 'Remote host has neither sha256sum nor shasum; refusing to unpack unverified tarball' >&2\n"
                                      "  exit 12\n"
                                      "fi\n"
                                      "BASE=\"$HOME/.local/share/cortland/remote\"\n"
                                      "mkdir -p -m 0700 \"$BASE\"\n"
                                      "TMP_TAR=\"$BASE/.upload.$$.tar.gz\"\n"
                                      "TMP_DIR=\"$BASE/.extract.$$\"\n"
                                      "TMP_LINK=\"$BASE/.current.$$\"\n"
                                      // Set before the trap: an OLD in the host's own environment must not
                                      // name a folder to delete.
                                      "OLD=\"\"\n"
                                      "cleanup() {\n"
                                      "  rm -rf -- \"$TMP_TAR\" \"$TMP_DIR\" \"$TMP_LINK\"\n"
                                      "  if [ -n \"$OLD\" ] && [ -e \"$OLD\" ]; then\n"
                                      "    if [ -e \"$DEST\" ]; then rm -rf -- \"$OLD\"; else mv -- \"$OLD\" \"$DEST\"; fi\n"
                                      "  fi\n"
                                      "}\n"
                                      "trap cleanup EXIT INT TERM\n"
                                      "cat > \"$TMP_TAR\"\n"
                                      "ACTUAL=\"$($HASH_CMD \"$TMP_TAR\" | awk '{print tolower($1)}')\"\n"
                                      "if [ \"$ACTUAL\" != %2 ]; then\n"
                                      "  echo \"Remote SHA-256 mismatch: expected %2, got $ACTUAL\" >&2\n"
                                      "  exit 13\n"
                                      "fi\n"
                                      "mkdir -p -m 0700 \"$TMP_DIR\"\n"
                                      "tar -xzf \"$TMP_TAR\" -C \"$TMP_DIR\"\n"
                                      "if [ ! -f \"$TMP_DIR/cortlandd\" ]; then\n"
                                      "  echo 'Tarball did not contain cortlandd binary' >&2\n"
                                      "  exit 14\n"
                                      "fi\n"
                                      "for bin in cortlandd cortland-agent-status cortland-ctl cortland-telemetry cortland-sandbox-net; do\n"
                                      "  [ -f \"$TMP_DIR/$bin\" ] && chmod 0755 \"$TMP_DIR/$bin\"\n"
                                      "done\n"
                                      "DEST=\"$BASE/\"%1\n"
                                      "if [ -e \"$DEST\" ]; then\n"
                                      "  OLD=\"$BASE/.old.$$\"\n"
                                      "  mv -- \"$DEST\" \"$OLD\"\n"
                                      "fi\n"
                                      "mv -- \"$TMP_DIR\" \"$DEST\"\n"
                                      "ln -s -- %1 \"$TMP_LINK\"\n"
                                      "mv -Tf -- \"$TMP_LINK\" \"$BASE/current\"\n"
                                      "if [ -n \"$OLD\" ]; then rm -rf -- \"$OLD\"; fi\n"
                                      "printf 'INSTALLED_BIN=%s\\n' \"$BASE/current/cortlandd\"\n")
                                      .arg(verQuoted, shaQuoted);

    const SshExecResult up = runSsh(spec.host, installScript, tarBytes, 60000);
    if (!up.started || up.exitCode != 0) {
        res.error = up.error.isEmpty() ? QStringLiteral("Remote install failed on %1").arg(hostLabel) : up.error;
        appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256, tarball.sourceDisplay,
                       tarball.remoteInstallDir, false, res.error, previousVersion);
        return res;
    }

    QString installedBin;
    for (const QString& line : QString::fromUtf8(up.stdoutData).split(QLatin1Char('\n'))) {
        if (line.startsWith(QLatin1String("INSTALLED_BIN="))) {
            installedBin = line.mid(14).trimmed();
        }
    }

    // 4. On updates, hand off live sessions on the remote host via --takeover-detached
    //    so running terminals and agents survive seamlessly, then prune old versions.
    if (isUpdate) {
        if (progress) {
            progress(QStringLiteral("takeover"),
                     QStringLiteral("Handing over running sessions to cortlandd %1…").arg(tarball.version));
        }
        const QString takeoverScript = QStringLiteral(
                                           "set -eu\n"
                                           "[ -n \"${HOME:-}\" ] && [ \"$HOME\" != \"/\" ] || { echo 'Refusing to run with empty or root HOME' >&2; exit 11; }\n"
                                           "BASE=\"$HOME/.local/share/cortland/remote\"\n"
                                           "\"$BASE/current/cortlandd\" --takeover-detached --remote-managed\n"
                                           "printf 'BINARY_BUILD_ID=%s\\n' \"$(\"$BASE/current/cortlandd\" --build-id 2>/dev/null | head -n1 || true)\"\n"
                                           "KEEP=%1\n"
                                           "for entry in \"$BASE\"/*; do\n"
                                           "  name=\"$(basename \"$entry\")\"\n"
                                           "  [ \"$name\" = \"current\" ] && continue\n"
                                           "  [ \"$name\" = \"$KEEP\" ] && continue\n"
                                           // Only old version directories go; shell/ (shell
                                           // integration) and anything else stay.
                                           "  case \"$name\" in [0-9]*) ;; *) continue ;; esac\n"
                                           "  rm -rf -- \"$entry\"\n"
                                           "done\n")
                                           .arg(verQuoted);
        const SshExecResult tk = runSsh(spec.host, takeoverScript, {}, 15000);
        if (!tk.started || tk.exitCode != 0) {
            res.error = tk.error.isEmpty() ? QStringLiteral("Remote takeover failed on %1").arg(hostLabel) : tk.error;
            appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256,
                           tarball.sourceDisplay, tarball.remoteInstallDir, false, res.error, previousVersion);
            return res;
        }
        if (!localBuildId.isEmpty()) {
            QString runningBuildId;
            QString binaryBuildId;
            for (const QString& line : QString::fromUtf8(tk.stdoutData).split(QLatin1Char('\n'))) {
                if (line.startsWith(QLatin1String("BUILD_ID="))) {
                    runningBuildId = line.mid(9).trimmed();
                } else if (line.startsWith(QLatin1String("BINARY_BUILD_ID="))) {
                    binaryBuildId = line.mid(16).trimmed();
                }
            }
            const QString observedBuildId = !runningBuildId.isEmpty() ? runningBuildId : binaryBuildId;
            if (observedBuildId != localBuildId) {
                const QString got = observedBuildId.isEmpty() ? QStringLiteral("unknown") : observedBuildId;
                res.error = QStringLiteral(
                                "Remote cortlandd on %1 answered with build %2 after takeover (expected %3).")
                                .arg(hostLabel, got, localBuildId);
                cortlandd::logMessage(
                    QStringLiteral("cortland"),
                    QStringLiteral("remote takeover build mismatch on %1: %2").arg(hostLabel, res.error));
                appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256,
                               tarball.sourceDisplay, tarball.remoteInstallDir, false, res.error, previousVersion);
                return res;
            }
        }
    }

    if (progress) progress(QStringLiteral("starting"), QStringLiteral("Starting cortlandd on %1…").arg(hostLabel));
    res.ok = true;
    res.remoteBin = installedBin.isEmpty() ? QStringLiteral(".local/share/cortland/remote/current/cortlandd") : installedBin;
    res.message = isUpdate ? QStringLiteral("Updated cortlandd on %1 to %2").arg(hostLabel, tarball.version)
                           : QStringLiteral("Installed cortlandd %1 on %2").arg(tarball.version, hostLabel);
    appendAuditLog(action, hostLabel, tarball.version, tarball.buildId, tarball.pinnedSha256, tarball.sourceDisplay,
                   tarball.remoteInstallDir, true, {}, previousVersion);
    return res;
}

RemoteInstaller::ActionResult RemoteInstaller::uninstall(const RemoteHostSpec& spec, bool forceStopSessions,
                                                         ProgressFn progress) const {
    ActionResult res;
    const QString hostLabel = spec.name.isEmpty() ? spec.host : spec.name;

    if (progress) progress(QStringLiteral("probing"), QStringLiteral("Checking cortlandd on %1…").arg(hostLabel));
    const ProbeResult pr = probe(spec, {}, {});
    if (pr.status == ProbeStatus::Error) {
        res.error = pr.error;
        return res;
    }

    if (!pr.managedDirExists) {
        if (pr.status == ProbeStatus::UsePath) {
            res.error = QStringLiteral(
                            "%1's cortlandd comes from a package (PATH) and was not installed by Cortland. "
                            "Remove it with your package manager.")
                            .arg(hostLabel);
        } else {
            res.error = QStringLiteral("cortlandd is not installed under ~/.local/share/cortland/remote/ on %1.").arg(hostLabel);
        }
        return res;
    }

    // Even if a PATH cortlandd exists alongside a leftover ~/.local/share/cortland/remote/,
    // we only ever stop/remove ~/.local/share/cortland/remote/ (and rmdir parent if empty).
    if (pr.activeSessions > 0 && !forceStopSessions) {
        res.ok = false;
        res.needsConfirmation = true;
        res.activeSessions = pr.activeSessions;
        res.message = QStringLiteral("%1 has %2 running session(s). Removing cortlandd will stop them.")
                          .arg(hostLabel)
                          .arg(pr.activeSessions);
        return res;
    }

    if (progress) {
        progress(QStringLiteral("removing"),
                 QStringLiteral("Stopping cortlandd and removing ~/.local/share/cortland/remote/ on %1…").arg(hostLabel));
    }
    const QString uninstallScript = QStringLiteral(
        "set -eu\n"
        "[ -n \"${HOME:-}\" ] && [ \"$HOME\" != \"/\" ] || { echo 'Refusing to run with empty or root HOME' >&2; exit 11; }\n"
        "BASE=\"$HOME/.local/share/cortland/remote\"\n"
        // --stop succeeds even when it reached no cortlandd (the running one may have
        // another socket), so look for the process itself. A window's --bridge isn't
        // the daemon and ends by itself. An update can have deleted a running
        // version's file: /proc then says "cortlandd (deleted)".
        "REAL=\"$(cd \"$BASE\" && pwd -P)\"\n"
        "is_running() {\n"
        "  for exe in /proc/[0-9]*/exe; do\n"
        "    case \"$(readlink \"$exe\" 2>/dev/null || true)\" in\n"
        "      \"$REAL\"/*/cortlandd*) ;;\n"
        "      *) continue ;;\n"
        "    esac\n"
        "    case \"$(tr '\\0' ' ' 2>/dev/null <\"${exe%exe}cmdline\" || true)\" in\n"
        "      *' --bridge '*) ;;\n"
        "      *) return 0 ;;\n"
        "    esac\n"
        "  done\n"
        "  return 1\n"
        "}\n"
        "if [ -x \"$BASE/current/cortlandd\" ]; then\n"
        "  \"$BASE/current/cortlandd\" --stop </dev/null || true\n"
        "fi\n"
        "tries=0\n"
        "while is_running; do\n"
        "  tries=$((tries + 1))\n"
        "  if [ \"$tries\" -gt 5 ]; then\n"
        "    echo \"cortlandd didn't stop, so nothing was deleted.\" >&2\n"
        "    exit 17\n"
        "  fi\n"
        "  sleep 1\n"
        "done\n"
        "rm -rf -- \"$BASE\"\n"
        "rmdir -- \"$HOME/.local/share/cortland\" 2>/dev/null || true\n");
    // --stop alone can take about 11 seconds, and the wait after it 5 more.
    const SshExecResult rm = runSsh(spec.host, uninstallScript, {}, 60000);
    if (!rm.started || rm.exitCode != 0) {
        res.error = rm.error.isEmpty() ? QStringLiteral("Failed to remove cortlandd from %1").arg(hostLabel) : rm.error;
        appendAuditLog(QStringLiteral("uninstall"), hostLabel, pr.remoteVersion, pr.remoteBuildId, {}, {},
                       QStringLiteral("~/.local/share/cortland/remote"), false, res.error);
        return res;
    }

    res.ok = true;
    res.message = QStringLiteral("Removed cortlandd from %1 (~/.local/share/cortland/remote/).").arg(hostLabel);
    appendAuditLog(QStringLiteral("uninstall"), hostLabel, pr.remoteVersion, pr.remoteBuildId, {}, {},
                   QStringLiteral("~/.local/share/cortland/remote"), true);
    return res;
}
