#pragma once

#include "remotetransport.h"

#include <QByteArray>
#include <QHash>
#include <QString>
#include <QStringList>

#include <functional>

class Config;

// Step 3c: Visible, consent-gated install, update (with remote-side takeover),
// and one-step uninstall of a self-contained `cortlandd` tarball on a remote
// host over SSH. Strictly confined to `~/.local/share/cortland/remote/` on the remote
// host; never modifies shell rc, PATH, crontabs, systemd units, or PATH-installed
// daemons.
class RemoteInstaller {
public:
    struct SshExecResult {
        bool started = false;
        int exitCode = -1;
        QByteArray stdoutData;
        QByteArray stderrData;
        QString error;
    };

    // Injectable SSH command runner so tests can simulate a remote host locally
    // (temp HOME + temp XDG_RUNTIME_DIR) without ever touching real SSH hosts.
    using SshExecFn = std::function<SshExecResult(const QString& host, const QString& remoteCmd,
                                                  const QByteArray& stdinData, int timeoutMs)>;

    // Injectable HTTP download function (used only after user consent when the
    // target arch tarball is not bundled locally).
    using DownloadFn = std::function<bool(const QString& url, const QString& destPath, QString* error)>;

    using ProgressFn = std::function<void(const QString& stage, const QString& detail)>;

    struct ManifestEntry {
        QString arch;
        QString file;
        QString sha256;
        qint64 downloadBytes = 0;
        qint64 unpackedBytes = 0;
        QString glibcBaseline;
    };

    struct Manifest {
        bool ok = false;
        bool official = true;  // false when loaded from CORTLAND_REMOTE_BUNDLE_DIR / bundle_dir override
        QString version;
        QString buildId;
        QString manifestPath;
        QString error;
        QHash<QString, ManifestEntry> arches;
    };

    struct ResolvedTarball {
        bool ok = false;
        bool official = true;
        QString error;
        QString arch;
        QString version;
        QString buildId;
        QString fileName;
        QString pinnedSha256;
        QString localPath;       // non-empty if present locally or cached
        QString downloadUrl;     // non-empty if release URL fallback will be used on consent
        QString sourceDisplay;   // path or URL shown in Details...
        QString remoteInstallDir;  // ~/.local/share/cortland/remote/<version>
        qint64 downloadBytes = 0;
        qint64 unpackedBytes = 0;
        QString glibcBaseline;
    };

    enum class ProbeStatus {
        Error,
        UsePath,      // PATH or explicit remote_bin cortlandd found (never modified/removed)
        Ready,        // Managed ~/.local/share/cortland/remote/current/cortlandd matches local build
        NeedsUpdate,  // Managed cortlandd exists but version/buildId differs
        NeedsInstall, // No cortlandd found on PATH or ~/.local/share/cortland/remote/
    };

    struct ProbeResult {
        ProbeStatus status = ProbeStatus::Error;
        QString error;
        QString os;
        QString arch;
        QString remoteHome;
        QString remoteBin;          // effective binary to run --bridge
        bool isManaged = false;
        bool managedDirExists = false;
        QString remoteVersion;
        QString remoteBuildId;
        int activeSessions = 0;
        QString pathNotice;         // non-empty when UsePath has older/different build
        ResolvedTarball tarball;    // populated for NeedsInstall / NeedsUpdate
    };

    struct ActionResult {
        bool ok = false;
        bool needsConfirmation = false;  // set by uninstall() when sessions are running and !forceStopSessions
        int activeSessions = 0;
        QString remoteBin;               // effective binary after install/update
        QString error;
        QString message;
    };

    explicit RemoteInstaller(const Config* config = nullptr);

    void setSshExec(SshExecFn fn) { m_sshExec = std::move(fn); }
    void setDownloadFn(DownloadFn fn) { m_downloadFn = std::move(fn); }
    void setBundleDirOverride(const QString& dir) { m_bundleDirOverride = dir; }
    void setReleaseUrlOverride(const QString& url) { m_releaseUrlOverride = url; }
    void setAppDirOverride(const QString& dir) { m_appDirOverride = dir; }
    void setCacheDirOverride(const QString& dir) { m_cacheDirOverride = dir; }
    void setAuditLogPathOverride(const QString& path) { m_auditLogPathOverride = path; }
    void setLocalBuildIdOverride(const QString& buildId) { m_localBuildIdOverride = buildId; }

    // Single read-only SSH probe: inspects uname -sm, PATH/remote_bin cortlandd,
    // and ~/.local/share/cortland/remote/current/cortlandd without writing anything.
    ProbeResult probe(const RemoteHostSpec& spec, const QString& localVersion, const QString& localBuildId) const;

    // Installs or updates ~/.local/share/cortland/remote/<ver>/ after user consent.
    // Verifies pinned SHA-256 locally AND on the remote host before unpacking,
    // extracts atomically, swaps `current` atomically, runs --takeover-detached
    // on updates so live sessions survive, and appends a local audit log entry.
    ActionResult installOrUpdate(const RemoteHostSpec& spec, const ResolvedTarball& tarball, bool isUpdate,
                                 const QString& previousVersion = {}, ProgressFn progress = nullptr,
                                 const QString& expectedBuildId = {}) const;

    // One-step uninstall: refuses to touch PATH-installed daemons; warns first
    // (returns needsConfirmation=true) if sessions are running and
    // !forceStopSessions; otherwise stops the managed daemon via --stop,
    // deletes ONLY ~/.local/share/cortland/remote/ (and rmdir parent if empty), and logs locally.
    ActionResult uninstall(const RemoteHostSpec& spec, bool forceStopSessions = false,
                           ProgressFn progress = nullptr) const;

    // Manifest & tarball helpers (also directly unit-testable).
    Manifest loadManifest() const;
    ResolvedTarball resolveTarball(const QString& arch, const Manifest& manifest) const;

    static bool isValidSha256Hex(const QString& s);
    static bool isValidVersionToken(const QString& v);
    // A manifest's tarball name, checked before it is used in a path or URL:
    // cortlandd-<version>-linux-<arch>.tar.gz and nothing else.
    static bool isValidTarballName(const QString& name);
    static QString fileSha256Hex(const QString& filePath, QString* error = nullptr);
    static bool verifyFileSha256(const QString& filePath, const QString& expectedSha256, QString* actualOut = nullptr,
                                 QString* error = nullptr);
    static QString formatSize(qint64 bytes);
    static QStringList plainSshCommand(const QString& host, QString* error = nullptr);
    static QString manualInstallInstructions(const QString& host, const ResolvedTarball& tarball);
    static QString defaultAuditLogPath();

    void appendAuditLog(const QString& action, const QString& host, const QString& version, const QString& buildId,
                        const QString& sha256, const QString& source, const QString& remotePath, bool ok,
                        const QString& error = {}, const QString& fromVersion = {}) const;

private:
    SshExecResult runSsh(const QString& host, const QString& remoteCmd, const QByteArray& stdinData = {},
                         int timeoutMs = 15000) const;
    bool downloadTarball(const QString& url, const QString& destPath, QString* error) const;
    QString effectiveBundleDir() const;
    QString effectiveReleaseUrl() const;
    QString effectiveAppDir() const;
    QString effectiveCacheDir() const;
    QString effectiveAuditLogPath() const;

    const Config* m_config = nullptr;
    SshExecFn m_sshExec;
    DownloadFn m_downloadFn;
    QString m_bundleDirOverride;
    QString m_releaseUrlOverride;
    QString m_appDirOverride;
    QString m_cacheDirOverride;
    QString m_auditLogPathOverride;
    QString m_localBuildIdOverride;
};
