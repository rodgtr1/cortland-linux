#include "daemonserver.h"

#include "gitbranch.h"
#include "gitservice.h"
#include "gitwatch.h"
#include "pathutil.h"
#include "searchcore.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <sys/stat.h>
#include <unistd.h>

namespace cortlandd {
namespace {

constexpr qint64 kMaxFileBytes = 10 * 1024 * 1024;        // 10 MiB (matches editorfile::kMaxFileSize)
constexpr qint64 kMaxBinaryReadBytes = 4 * 1024 * 1024;   // 4 MiB for allowBinary (e.g. image previews)
constexpr qint64 kMaxGitOutputBytes = 10 * 1024 * 1024;   // 10 MiB cap on git stdout/stderr
constexpr int kMaxListDirEntries = 10000;
constexpr int kMaxWatchedPathsPerClient = 2000;
constexpr int kWatchDebounceMs = 150;

bool looksBinary(const QByteArray& bytes) {
    if (bytes.size() >= 2) {
        const auto b0 = static_cast<unsigned char>(bytes[0]);
        const auto b1 = static_cast<unsigned char>(bytes[1]);
        if ((b0 == 0xFF && b1 == 0xFE) || (b0 == 0xFE && b1 == 0xFF)) return false;
    }
    const qsizetype limit = std::min<qsizetype>(bytes.size(), 8192);
    for (qsizetype i = 0; i < limit; ++i) {
        if (bytes[i] == '\0') return true;
    }
    return false;
}

QString sha256Hex(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QString sha256File(const QString& path, qint64 maxBytes = kMaxFileBytes) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 total = 0;
    char buf[65536];
    while (total < maxBytes) {
        const qint64 n = f.read(buf, std::min<qint64>(sizeof(buf), maxBytes - total));
        if (n <= 0) break;
        hash.addData(QByteArrayView(buf, qsizetype(n)));
        total += n;
    }
    return QString::fromLatin1(hash.result().toHex());
}

qint64 fileMtimeMs(const QFileInfo& info) {
    const QDateTime dt = info.lastModified();
    return dt.isValid() ? dt.toMSecsSinceEpoch() : 0;
}

bool containsNul(const QString& s) {
    return s.contains(QChar(u'\0'));
}

// Resolves `requestedRoot` and verifies it lies within one of `allowedRoots`.
QString resolveAllowedRoot(const QString& requestedRoot, const QStringList& allowedRoots, QString* errorCode,
                           QString* errorOut) {
    if (requestedRoot.isEmpty() || containsNul(requestedRoot)) {
        if (errorCode) *errorCode = QStringLiteral("invalid_path");
        if (errorOut) *errorOut = QStringLiteral("Invalid root path");
        return {};
    }
    const QString canonRoot = QFileInfo(requestedRoot).canonicalFilePath();
    if (canonRoot.isEmpty()) {
        if (errorCode) *errorCode = QStringLiteral("not_found");
        if (errorOut) *errorOut = QStringLiteral("Project root does not exist");
        return {};
    }
    for (const QString& allowed : allowedRoots) {
        if (pathutil::isWithin(canonRoot, allowed)) return canonRoot;
    }
    if (errorCode) *errorCode = QStringLiteral("path_escape");
    if (errorOut) *errorOut = QStringLiteral("Path is outside allowed project roots");
    return {};
}

// Resolves `requestedPath` against `canonRoot`, rejecting `..` escapes and
// symlinks whose targets resolve outside `canonRoot`.
QString resolveWithinRoot(const QString& canonRoot, const QString& requestedPath, bool allowMissingTarget,
                          QString* errorCode, QString* errorOut) {
    if (requestedPath.isEmpty() || containsNul(requestedPath)) {
        if (errorCode) *errorCode = QStringLiteral("invalid_path");
        if (errorOut) *errorOut = QStringLiteral("Invalid path");
        return {};
    }
    const QString combined = QDir::isAbsolutePath(requestedPath)
                                 ? requestedPath
                                 : (canonRoot + QLatin1Char('/') + requestedPath);
    const QString clean = QDir::cleanPath(combined);
    if (!pathutil::isWithin(clean, canonRoot)) {
        if (errorCode) *errorCode = QStringLiteral("path_escape");
        if (errorOut) *errorOut = QStringLiteral("Path escapes project root");
        return {};
    }

    const QFileInfo fi(clean);
    if (fi.exists()) {
        const QString canon = fi.canonicalFilePath();
        if (canon.isEmpty() || !pathutil::isWithin(canon, canonRoot)) {
            if (errorCode) *errorCode = QStringLiteral("path_escape");
            if (errorOut) *errorOut = QStringLiteral("Path escapes project root via symlink");
            return {};
        }
        return canon;
    }

    // Check for a broken symlink via lstat.
    struct stat st{};
    if (::lstat(QFile::encodeName(clean).constData(), &st) == 0 && S_ISLNK(st.st_mode)) {
        const QString target = fi.symLinkTarget();
        const QString targetClean = QDir::cleanPath(target);
        if (!targetClean.isEmpty() && !pathutil::isWithin(targetClean, canonRoot)) {
            if (errorCode) *errorCode = QStringLiteral("path_escape");
            if (errorOut) *errorOut = QStringLiteral("Symlink escapes project root");
            return {};
        }
        if (!allowMissingTarget) {
            if (errorCode) *errorCode = QStringLiteral("not_found");
            if (errorOut) *errorOut = QStringLiteral("File does not exist");
            return {};
        }
    }

    if (!allowMissingTarget) {
        if (errorCode) *errorCode = QStringLiteral("not_found");
        if (errorOut) *errorOut = QStringLiteral("File does not exist");
        return {};
    }

    const QString parentCanon = QFileInfo(fi.absolutePath()).canonicalFilePath();
    if (parentCanon.isEmpty() || !pathutil::isWithin(parentCanon, canonRoot)) {
        if (errorCode) *errorCode = QStringLiteral("path_escape");
        if (errorOut) *errorOut = QStringLiteral("Parent directory escapes project root");
        return {};
    }
    return QDir::cleanPath(parentCanon + QLatin1Char('/') + fi.fileName());
}

// Allowlist derived directly from real callers in src/gitservice.cpp,
// src/worktrees.cpp, src/filetreemodel.cpp, and src/turnsnapshots.cpp.
const QSet<QString>& allowedGitSubcommands() {
    static const QSet<QString> kAllowed = {
        QStringLiteral("rev-parse"),
        QStringLiteral("rev-list"),
        QStringLiteral("status"),
        QStringLiteral("diff"),
        QStringLiteral("ls-files"),
        QStringLiteral("symbolic-ref"),
        QStringLiteral("for-each-ref"),
        QStringLiteral("add"),
        QStringLiteral("reset"),
        QStringLiteral("rm"),
        QStringLiteral("clean"),
        QStringLiteral("checkout"),
        QStringLiteral("commit"),
        QStringLiteral("push"),
        QStringLiteral("pull"),
        QStringLiteral("fetch"),
        QStringLiteral("worktree"),
        QStringLiteral("merge"),
        QStringLiteral("update-index"),
    };
    return kAllowed;
}

bool isDangerousGitFlag(const QString& arg) {
    return arg == QLatin1String("-c") || arg.startsWith(QLatin1String("-c=")) ||
           arg == QLatin1String("--exec-path") || arg.startsWith(QLatin1String("--exec-path=")) ||
           arg == QLatin1String("--git-dir") || arg.startsWith(QLatin1String("--git-dir=")) ||
           arg == QLatin1String("--work-tree") || arg.startsWith(QLatin1String("--work-tree=")) ||
           arg == QLatin1String("--config-env") || arg.startsWith(QLatin1String("--config-env=")) ||
           arg == QLatin1String("--upload-pack") || arg.startsWith(QLatin1String("--upload-pack=")) ||
           arg == QLatin1String("--receive-pack") || arg.startsWith(QLatin1String("--receive-pack=")) ||
           arg == QLatin1String("--ext-diff") || arg == QLatin1String("--textconv");
}

bool validateGitArgs(const QStringList& rawArgs, QStringList* outArgs, QString* errorOut) {
    if (rawArgs.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("Empty git command");
        return false;
    }
    int idx = 0;
    QStringList cleaned;
    // Allow only the internal `-c core.fsmonitor=false` / `-c color.ui=never` leading forms.
    while (idx < rawArgs.size() && rawArgs[idx].startsWith(QLatin1Char('-'))) {
        const QString& flag = rawArgs[idx];
        if (flag == QLatin1String("-c") && idx + 1 < rawArgs.size()) {
            const QString& val = rawArgs[idx + 1];
            if (val == QLatin1String("core.fsmonitor=false") || val == QLatin1String("color.ui=never")) {
                cleaned << flag << val;
                idx += 2;
                continue;
            }
        }
        if (errorOut) *errorOut = QStringLiteral("Disallowed git option: %1").arg(flag);
        return false;
    }
    if (idx >= rawArgs.size()) {
        if (errorOut) *errorOut = QStringLiteral("Missing git subcommand");
        return false;
    }
    const QString& subcmd = rawArgs[idx];
    // Pull reads how the person wants to pull. No other `git config` runs: it
    // could write settings, or read credentials out of them.
    const bool pullConfig = rawArgs.mid(idx) == git::pullConfigArgs();
    if (!pullConfig && !allowedGitSubcommands().contains(subcmd)) {
        if (errorOut) *errorOut = QStringLiteral("Disallowed git subcommand: %1").arg(subcmd);
        return false;
    }
    cleaned << subcmd;
    bool afterDoubleDash = false;
    for (int i = idx + 1; i < rawArgs.size(); ++i) {
        const QString& arg = rawArgs[i];
        if (containsNul(arg)) {
            if (errorOut) *errorOut = QStringLiteral("Invalid git argument");
            return false;
        }
        if (!afterDoubleDash) {
            if (arg == QLatin1String("--") || arg == QLatin1String("--end-of-options")) {
                afterDoubleDash = true;
            } else if (isDangerousGitFlag(arg)) {
                if (errorOut) *errorOut = QStringLiteral("Disallowed git option: %1").arg(arg);
                return false;
            }
        }
        cleaned << arg;
    }
    if (outArgs) *outArgs = std::move(cleaned);
    return true;
}

QJsonObject makeErrorResponse(quint64 id, const QString& code, const QString& error) {
    return {
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), false},
        {QStringLiteral("code"), code},
        {QStringLiteral("error"), error},
    };
}

QJsonObject runListDir(quint64 id, const QJsonObject& req, const QStringList& allowedRoots) {
    QString code, err;
    const QString canonRoot = resolveAllowedRoot(req.value(QStringLiteral("root")).toString(), allowedRoots, &code, &err);
    if (canonRoot.isEmpty()) return makeErrorResponse(id, code, err);

    const QString reqPath = req.value(QStringLiteral("path")).toString();
    const QString targetPath = reqPath.isEmpty() ? canonRoot : reqPath;
    const QString resolved = resolveWithinRoot(canonRoot, targetPath, false, &code, &err);
    if (resolved.isEmpty()) return makeErrorResponse(id, code, err);

    const QFileInfo dirInfo(resolved);
    if (!dirInfo.isDir()) return makeErrorResponse(id, QStringLiteral("not_dir"), QStringLiteral("Path is not a directory"));

    const QDir dir(resolved);
    const QFileInfoList infos =
        dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::NoSort);

    const QString displayDir = QDir::cleanPath(reqPath.isEmpty() ? canonRoot : reqPath);
    const QString prefix = displayDir.endsWith(QLatin1Char('/')) ? displayDir : (displayDir + QLatin1Char('/'));

    QJsonArray entries;
    bool truncated = false;
    int count = 0;
    for (const QFileInfo& info : infos) {
        if (count >= kMaxListDirEntries) {
            truncated = true;
            break;
        }
        const QString name = info.fileName();
        const bool isSymlink = info.isSymLink();
        bool isDir = info.isDir();
        if (isSymlink && isDir) {
            // Do not mark a symlink escaping canonRoot as an expandable directory.
            const QString targetCanon = info.canonicalFilePath();
            if (targetCanon.isEmpty() || !pathutil::isWithin(targetCanon, canonRoot)) isDir = false;
        }
        entries.append(QJsonObject{
            {QStringLiteral("name"), name},
            {QStringLiteral("path"), prefix + name},
            {QStringLiteral("isDir"), isDir},
            {QStringLiteral("isSymlink"), isSymlink},
            {QStringLiteral("isHidden"), name.startsWith(QLatin1Char('.'))},
            {QStringLiteral("size"), info.size()},
            {QStringLiteral("mtimeMs"), fileMtimeMs(info)},
        });
        ++count;
    }

    return {
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), true},
        {QStringLiteral("entries"), entries},
        {QStringLiteral("truncated"), truncated},
    };
}

QJsonObject runStat(quint64 id, const QJsonObject& req, const QStringList& allowedRoots) {
    QString code, err;
    const QString canonRoot = resolveAllowedRoot(req.value(QStringLiteral("root")).toString(), allowedRoots, &code, &err);
    if (canonRoot.isEmpty()) return makeErrorResponse(id, code, err);

    const QString resolved =
        resolveWithinRoot(canonRoot, req.value(QStringLiteral("path")).toString(), true, &code, &err);
    if (resolved.isEmpty()) return makeErrorResponse(id, code, err);

    const QFileInfo info(resolved);
    bool writable = true;
    bool ownedByCurrentUser = true;
    QString owner;
    if (info.exists()) {
        const QByteArray encoded = QFile::encodeName(resolved);
        writable = (::access(encoded.constData(), W_OK) == 0);
        struct stat st{};
        if (::stat(encoded.constData(), &st) == 0) {
            ownedByCurrentUser = (st.st_uid == ::geteuid());
        }
        owner = info.owner();
    }
    QJsonObject res{
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), true},
        {QStringLiteral("exists"), info.exists()},
        {QStringLiteral("isFile"), info.isFile()},
        {QStringLiteral("isDir"), info.isDir()},
        {QStringLiteral("isSymlink"), info.isSymLink()},
        {QStringLiteral("size"), info.exists() ? info.size() : qint64(-1)},
        {QStringLiteral("mtimeMs"), info.exists() ? fileMtimeMs(info) : qint64(0)},
        {QStringLiteral("writable"), writable},
        {QStringLiteral("ownedByCurrentUser"), ownedByCurrentUser},
        {QStringLiteral("owner"), owner},
    };
    if (info.isFile() && req.value(QStringLiteral("hash")).toBool(false) && info.size() <= kMaxFileBytes) {
        res[QStringLiteral("sha256")] = sha256File(resolved);
    }
    return res;
}

QJsonObject runReadFile(quint64 id, const QJsonObject& req, const QStringList& allowedRoots) {
    QString code, err;
    const QString canonRoot = resolveAllowedRoot(req.value(QStringLiteral("root")).toString(), allowedRoots, &code, &err);
    if (canonRoot.isEmpty()) return makeErrorResponse(id, code, err);

    const QString resolved =
        resolveWithinRoot(canonRoot, req.value(QStringLiteral("path")).toString(), false, &code, &err);
    if (resolved.isEmpty()) return makeErrorResponse(id, code, err);

    const QFileInfo info(resolved);
    if (!info.isFile()) {
        return makeErrorResponse(id, QStringLiteral("not_file"), QStringLiteral("Path is not a regular file"));
    }

    const bool allowBinary = req.value(QStringLiteral("allowBinary")).toBool(false);
    const qint64 hardCap = allowBinary ? kMaxBinaryReadBytes : kMaxFileBytes;
    const qint64 requestedMax = req.value(QStringLiteral("maxBytes")).toInteger(hardCap);
    const qint64 maxBytes = std::clamp<qint64>(requestedMax, 1, hardCap);

    if (info.size() > maxBytes) {
        QJsonObject r = makeErrorResponse(id, QStringLiteral("too_large"),
                                          QStringLiteral("File exceeds maximum size (%1 bytes)").arg(maxBytes));
        r[QStringLiteral("size")] = info.size();
        return r;
    }

    QFile f(resolved);
    if (!f.open(QIODevice::ReadOnly)) {
        return makeErrorResponse(id, QStringLiteral("io_error"), f.errorString());
    }
    const QByteArray bytes = f.read(maxBytes + 1);
    if (bytes.size() > maxBytes) {
        QJsonObject r = makeErrorResponse(id, QStringLiteral("too_large"),
                                          QStringLiteral("File exceeds maximum size (%1 bytes)").arg(maxBytes));
        r[QStringLiteral("size")] = qint64(bytes.size());
        return r;
    }

    const bool binary = looksBinary(bytes);
    const QString hash = sha256Hex(bytes);
    const QByteArray encoded = QFile::encodeName(resolved);
    const bool writable = (::access(encoded.constData(), W_OK) == 0);
    bool ownedByCurrentUser = true;
    struct stat st{};
    if (::stat(encoded.constData(), &st) == 0) {
        ownedByCurrentUser = (st.st_uid == ::geteuid());
    }
    QJsonObject res{
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), true},
        {QStringLiteral("size"), qint64(bytes.size())},
        {QStringLiteral("mtimeMs"), fileMtimeMs(info)},
        {QStringLiteral("sha256"), hash},
        {QStringLiteral("binary"), binary},
        {QStringLiteral("truncated"), false},
        {QStringLiteral("writable"), writable},
        {QStringLiteral("ownedByCurrentUser"), ownedByCurrentUser},
        {QStringLiteral("owner"), info.owner()},
    };
    if (!binary || allowBinary) {
        res[QStringLiteral("bytesBase64")] = QString::fromLatin1(bytes.toBase64());
    }
    return res;
}

QJsonObject runWriteFile(quint64 id, const QJsonObject& req, const QStringList& allowedRoots) {
    QString code, err;
    const QString canonRoot = resolveAllowedRoot(req.value(QStringLiteral("root")).toString(), allowedRoots, &code, &err);
    if (canonRoot.isEmpty()) return makeErrorResponse(id, code, err);

    const QString resolved =
        resolveWithinRoot(canonRoot, req.value(QStringLiteral("path")).toString(), true, &code, &err);
    if (resolved.isEmpty()) return makeErrorResponse(id, code, err);

    const QByteArray bytes = QByteArray::fromBase64(req.value(QStringLiteral("bytesBase64")).toString().toLatin1());
    if (bytes.size() > kMaxFileBytes) {
        return makeErrorResponse(id, QStringLiteral("too_large"),
                                 QStringLiteral("File exceeds maximum write size (%1 bytes)").arg(kMaxFileBytes));
    }

    const QFileInfo existing(resolved);
    const bool overwrite = req.value(QStringLiteral("overwrite")).toBool(false);
    if (!overwrite && existing.exists()) {
        if (!existing.isFile()) {
            return makeErrorResponse(id, QStringLiteral("not_file"), QStringLiteral("Target is not a regular file"));
        }
        const qint64 curMtime = fileMtimeMs(existing);
        const qint64 curSize = existing.size();
        const QString curHash = sha256File(resolved);

        bool conflict = false;
        if (req.contains(QStringLiteral("expectedMtimeMs")) &&
            req.value(QStringLiteral("expectedMtimeMs")).toInteger() != curMtime) {
            conflict = true;
        }
        if (req.contains(QStringLiteral("expectedSize")) &&
            req.value(QStringLiteral("expectedSize")).toInteger() != curSize) {
            conflict = true;
        }
        const QString expectedHash = req.value(QStringLiteral("expectedSha256")).toString();
        if (!expectedHash.isEmpty() && expectedHash != curHash) {
            conflict = true;
        }
        if (conflict) {
            return {
                {QStringLiteral("id"), qint64(id)},
                {QStringLiteral("ok"), false},
                {QStringLiteral("code"), QStringLiteral("conflict")},
                {QStringLiteral("error"), QStringLiteral("File changed on disk")},
                {QStringLiteral("currentMtimeMs"), curMtime},
                {QStringLiteral("currentSize"), curSize},
                {QStringLiteral("currentSha256"), curHash},
            };
        }
    }

    const bool hadExisting = existing.exists();
    const QFileDevice::Permissions existingPerms = hadExisting ? existing.permissions() : QFileDevice::Permissions();

    QSaveFile out(resolved);
    if (!out.open(QIODevice::WriteOnly)) {
        return makeErrorResponse(id, QStringLiteral("io_error"), out.errorString());
    }
    if (out.write(bytes) != bytes.size()) {
        out.cancelWriting();
        return makeErrorResponse(id, QStringLiteral("io_error"), out.errorString());
    }
    if (hadExisting) out.setPermissions(existingPerms);
    if (!out.commit()) {
        return makeErrorResponse(id, QStringLiteral("io_error"), out.errorString());
    }

    const QFileInfo after(resolved);
    return {
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), true},
        {QStringLiteral("size"), after.size()},
        {QStringLiteral("mtimeMs"), fileMtimeMs(after)},
        {QStringLiteral("sha256"), sha256Hex(bytes)},
    };
}

QJsonObject runSearch(quint64 id, const QJsonObject& req, const QStringList& allowedRoots,
                      const std::shared_ptr<std::atomic<bool>>& cancel) {
    QString code, err;
    const QString canonRoot = resolveAllowedRoot(req.value(QStringLiteral("root")).toString(), allowedRoots, &code, &err);
    if (canonRoot.isEmpty()) return makeErrorResponse(id, code, err);

    const QString reqDir = req.value(QStringLiteral("path")).toString();
    const QString resolvedDir =
        reqDir.isEmpty() ? canonRoot : resolveWithinRoot(canonRoot, reqDir, false, &code, &err);
    if (resolvedDir.isEmpty()) return makeErrorResponse(id, code, err);

    const QString query = req.value(QStringLiteral("query")).toString().trimmed();
    if (query.isEmpty()) {
        return {
            {QStringLiteral("id"), qint64(id)},
            {QStringLiteral("ok"), true},
            {QStringLiteral("outcome"), QStringLiteral("complete")},
            {QStringLiteral("matches"), QJsonArray{}},
        };
    }

    const int maxResults = std::clamp(req.value(QStringLiteral("maxResults")).toInt(search::kMaxResults), 1, 5000);
    const int timeoutMs = std::clamp(req.value(QStringLiteral("timeoutMs")).toInt(search::kTimeoutMs), 250, 30000);

    const search::CommandSpec cmd = search::buildCommand(resolvedDir, query);
    if (!cmd.error.isEmpty()) {
        QJsonObject r = makeErrorResponse(id, QStringLiteral("search_unavailable"), cmd.error);
        if (cmd.broadRoot != search::BroadRootKind::None) {
            r[QStringLiteral("broadRoot")] =
                (cmd.broadRoot == search::BroadRootKind::Home) ? QStringLiteral("home") : QStringLiteral("other");
        }
        return r;
    }

    QProcess proc;
    proc.setWorkingDirectory(resolvedDir);
    proc.setStandardErrorFile(QProcess::nullDevice());
    proc.start(cmd.program, cmd.args);
    if (!proc.waitForStarted(3000)) {
        return makeErrorResponse(id, QStringLiteral("search_failed"), proc.errorString());
    }

    QByteArray buffer;
    QVector<search::Match> matches;
    bool capped = false;
    bool timedOut = false;
    bool cancelled = false;
    QElapsedTimer timer;
    timer.start();

    const auto drainBuffer = [&]() {
        int from = 0;
        for (int nl = buffer.indexOf('\n'); nl >= 0 && !capped; nl = buffer.indexOf('\n', from)) {
            const QByteArray line = buffer.mid(from, nl - from);
            from = nl + 1;
            const auto m = cmd.ripgrep ? search::parseRipgrepLine(line) : search::parseGrepLine(line, query);
            if (!m) continue;
            matches.push_back(*m);
            if (matches.size() >= maxResults) {
                capped = true;
                proc.kill();
                break;
            }
        }
        buffer.remove(0, from);
    };

    while (proc.state() != QProcess::NotRunning) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            cancelled = true;
            proc.kill();
            proc.waitForFinished(1000);
            break;
        }
        if (timer.elapsed() >= timeoutMs) {
            timedOut = true;
            proc.kill();
            proc.waitForFinished(1000);
            break;
        }
        proc.waitForReadyRead(25);
        buffer += proc.readAllStandardOutput();
        drainBuffer();
        if (capped) {
            proc.waitForFinished(1000);
            break;
        }
    }
    if (!cancelled) {
        buffer += proc.readAllStandardOutput();
        if (!buffer.isEmpty() && !buffer.endsWith('\n')) buffer.append('\n');
        drainBuffer();
    }

    if (cancelled) {
        return makeErrorResponse(id, QStringLiteral("cancelled"), QStringLiteral("Search cancelled"));
    }

    QString outcome = QStringLiteral("complete");
    if (capped) {
        outcome = QStringLiteral("capped");
    } else if (timedOut) {
        outcome = QStringLiteral("timeout");
    } else {
        const bool normal = proc.exitStatus() == QProcess::NormalExit;
        const int exitCode = proc.exitCode();
        if (!normal || (exitCode != 0 && exitCode != 1 && matches.isEmpty())) {
            outcome = QStringLiteral("failed");
        }
    }

    QJsonArray arr;
    for (const search::Match& m : matches) {
        arr.append(QJsonObject{
            {QStringLiteral("path"), m.path},
            {QStringLiteral("line"), m.line},
            {QStringLiteral("start"), m.start},
            {QStringLiteral("length"), m.length},
            {QStringLiteral("text"), m.text},
        });
    }
    return {
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), true},
        {QStringLiteral("outcome"), outcome},
        {QStringLiteral("matches"), arr},
    };
}

// Runs `git <cleanArgs>` with what `guard` adds, and makes the reply, whose
// output starts with `stdoutBytes` and `stderrBytes`.
QJsonObject runGuardedGit(quint64 id, const QString& resolvedDir, const QStringList& cleanArgs, const gitguard::Guard& guard,
                          bool optionalLocks, int timeoutMs, const std::shared_ptr<std::atomic<bool>>& cancel,
                          QByteArray stdoutBytes = {}, QByteArray stderrBytes = {}) {
    QProcess proc;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    if (!env.contains(QStringLiteral("GIT_ASKPASS"))) env.insert(QStringLiteral("GIT_ASKPASS"), QStringLiteral("true"));
    if (!optionalLocks) env.insert(QStringLiteral("GIT_OPTIONAL_LOCKS"), QStringLiteral("0"));
    if (!guard.reflogAction.isEmpty()) env.insert(QStringLiteral("GIT_REFLOG_ACTION"), guard.reflogAction);
    gitguard::readRealCommits(env);
    proc.setProcessEnvironment(env);

    QStringList fullArgs;
    // Prepend -c core.fsmonitor=false unless already present.
    if (cleanArgs.size() < 2 || cleanArgs[0] != QLatin1String("-c") ||
        cleanArgs[1] != QLatin1String("core.fsmonitor=false")) {
        fullArgs << QStringLiteral("-c") << QStringLiteral("core.fsmonitor=false");
    }
    fullArgs << QStringLiteral("-C") << resolvedDir << guard.args << cleanArgs;

    const QString gitBin = QStandardPaths::findExecutable(QStringLiteral("git"));
    if (gitBin.isEmpty()) {
        return {
            {QStringLiteral("id"), qint64(id)},
            {QStringLiteral("ok"), true},
            {QStringLiteral("started"), false},
            {QStringLiteral("timedOut"), false},
            {QStringLiteral("exitCode"), -1},
            {QStringLiteral("startError"), QStringLiteral("git not found")},
            {QStringLiteral("gitMissing"), true},
        };
    }

    proc.start(gitBin, fullArgs);
    if (!proc.waitForStarted(5000)) {
        return {
            {QStringLiteral("id"), qint64(id)},
            {QStringLiteral("ok"), true},
            {QStringLiteral("started"), false},
            {QStringLiteral("timedOut"), false},
            {QStringLiteral("exitCode"), -1},
            {QStringLiteral("startError"), proc.errorString()},
            {QStringLiteral("gitMissing"), proc.error() == QProcess::FailedToStart},
        };
    }

    bool timedOut = false;
    bool cancelled = false;
    QElapsedTimer timer;
    timer.start();

    const auto appendCapped = [](QByteArray& dst, const QByteArray& chunk) {
        if (dst.size() >= kMaxGitOutputBytes) return;
        const qsizetype take = std::min<qsizetype>(chunk.size(), qsizetype(kMaxGitOutputBytes - dst.size()));
        if (take > 0) dst.append(chunk.constData(), take);
    };

    while (proc.state() != QProcess::NotRunning) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            cancelled = true;
            proc.kill();
            proc.waitForFinished(1000);
            break;
        }
        if (timer.elapsed() >= timeoutMs) {
            timedOut = true;
            proc.kill();
            proc.waitForFinished(1000);
            break;
        }
        proc.waitForReadyRead(25);
        appendCapped(stdoutBytes, proc.readAllStandardOutput());
        appendCapped(stderrBytes, proc.readAllStandardError());
    }
    appendCapped(stdoutBytes, proc.readAllStandardOutput());
    appendCapped(stderrBytes, proc.readAllStandardError());

    if (cancelled) {
        return makeErrorResponse(id, QStringLiteral("cancelled"), QStringLiteral("Git command cancelled"));
    }

    const int exitCode = (!timedOut && proc.exitStatus() == QProcess::NormalExit) ? proc.exitCode() : -1;
    QStringList unfiltered;
    if (exitCode == 0) unfiltered = git::unfilteredIn(resolvedDir, cleanArgs, guard, stdoutBytes);
    return {
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), true},
        {QStringLiteral("started"), true},
        {QStringLiteral("timedOut"), timedOut},
        {QStringLiteral("exitCode"), exitCode},
        {QStringLiteral("stdoutBase64"), QString::fromLatin1(stdoutBytes.toBase64())},
        {QStringLiteral("stderrBase64"), QString::fromLatin1(stderrBytes.toBase64())},
        {QStringLiteral("unfiltered"), QJsonArray::fromStringList(unfiltered)},
        {QStringLiteral("skippedHooks"), guard.skipped.toJson()},
    };
}

QJsonObject runGitRpc(quint64 id, const QJsonObject& req, const QStringList& allowedRoots,
                      const std::shared_ptr<std::atomic<bool>>& cancel) {
    QString code, err;
    const QString canonRoot = resolveAllowedRoot(req.value(QStringLiteral("root")).toString(), allowedRoots, &code, &err);
    if (canonRoot.isEmpty()) return makeErrorResponse(id, code, err);

    const QString reqDir = req.value(QStringLiteral("path")).toString();
    const QString resolvedDir =
        reqDir.isEmpty() ? canonRoot : resolveWithinRoot(canonRoot, reqDir, false, &code, &err);
    if (resolvedDir.isEmpty()) return makeErrorResponse(id, code, err);

    QStringList rawArgs;
    for (const QJsonValue& v : req.value(QStringLiteral("args")).toArray()) rawArgs << v.toString();

    QStringList cleanArgs;
    if (!validateGitArgs(rawArgs, &cleanArgs, &err)) {
        return makeErrorResponse(id, QStringLiteral("git_disallowed"), err);
    }

    const bool optionalLocks = req.value(QStringLiteral("optionalLocks")).toBool(true);
    const int timeoutMs = std::clamp(req.value(QStringLiteral("timeoutMs")).toInt(120000), 1000, 30 * 60 * 1000);

    // A sandboxed agent may have worked there: its filters don't run
    // (gitguard.h). Decided here, on the host, from its own record.
    auto refused = [id](const QString& why) {
        return QJsonObject{
            {QStringLiteral("id"), qint64(id)},
            {QStringLiteral("ok"), true},
            {QStringLiteral("started"), false},
            {QStringLiteral("refused"), true},
            {QStringLiteral("timedOut"), false},
            {QStringLiteral("exitCode"), -1},
            {QStringLiteral("startError"), why},
        };
    };
    gitguard::Guard guard = gitguard::forCommand(resolvedDir, cleanArgs);
    if (!guard.refusal.isEmpty()) return refused(guard.refusal);
    // What the window runs next is looked at too, before anything changes.
    for (const QJsonValue& command : req.value(QStringLiteral("next")).toArray()) {
        QStringList raw, next;
        for (const QJsonValue& v : command.toArray()) raw << v.toString();
        if (!validateGitArgs(raw, &next, &err)) return makeErrorResponse(id, QStringLiteral("git_disallowed"), err);
        if (const QString why = gitguard::forCommand(resolvedDir, next).refusal; !why.isEmpty()) return refused(why);
    }
    QByteArray fetchedOut, fetchedErr;
    if (guard.fetchFirst) {
        const QJsonObject fetched = runGuardedGit(id, resolvedDir, {QStringLiteral("fetch")}, guard, optionalLocks, timeoutMs, cancel);
        if (!fetched.value(QStringLiteral("ok")).toBool() || fetched.value(QStringLiteral("exitCode")).toInt(-1) != 0) return fetched;
        guard = gitguard::afterFetch(resolvedDir, cleanArgs, guard);
        if (!guard.refusal.isEmpty()) return refused(guard.refusal);
        fetchedOut = QByteArray::fromBase64(fetched.value(QStringLiteral("stdoutBase64")).toString().toLatin1());
        fetchedErr = QByteArray::fromBase64(fetched.value(QStringLiteral("stderrBase64")).toString().toLatin1());
    }
    if (!guard.instead.isEmpty()) cleanArgs = guard.instead;
    const QJsonObject reply = runGuardedGit(id, resolvedDir, cleanArgs, guard, optionalLocks, timeoutMs, cancel, fetchedOut, fetchedErr);
    if (guard.after.isEmpty() || !reply.value(QStringLiteral("ok")).toBool() || reply.value(QStringLiteral("exitCode")).toInt(-1) != 0)
        return reply;
    return runGuardedGit(id, resolvedDir, guard.after, guard, optionalLocks, timeoutMs, cancel);
}

QJsonObject runHead(quint64 id, const QJsonObject& req, const QStringList& allowedRoots) {
    QString code, err;
    const QString canonRoot = resolveAllowedRoot(req.value(QStringLiteral("root")).toString(), allowedRoots, &code, &err);
    if (canonRoot.isEmpty()) return makeErrorResponse(id, code, err);

    const QString reqDir = req.value(QStringLiteral("path")).toString();
    const QString resolvedDir =
        reqDir.isEmpty() ? canonRoot : resolveWithinRoot(canonRoot, reqDir, false, &code, &err);
    if (resolvedDir.isEmpty()) return makeErrorResponse(id, code, err);

    const git::HeadInfo info = git::headAtLocal(resolvedDir);
    return {
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), true},
        {QStringLiteral("root"), info.root},
        {QStringLiteral("branch"), info.branch},
        {QStringLiteral("linkedWorktree"), info.linkedWorktree},
    };
}

QJsonObject runTools(quint64 id) {
    const bool hasGit = !QStandardPaths::findExecutable(QStringLiteral("git")).isEmpty();
    const bool hasRg = !QStandardPaths::findExecutable(QStringLiteral("rg")).isEmpty();
    return {
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), true},
        {QStringLiteral("tools"), QJsonObject{
            {QStringLiteral("git"), hasGit},
            {QStringLiteral("rg"), hasRg},
        }},
    };
}

}  // namespace

QStringList DaemonServer::allowedProjectRoots() const {
    QSet<QString> roots;
    for (const DaemonSession* s : m_sessions) {
        if (!s) continue;
        // Correctness guard: derive allowed roots from the project each session
        // was opened in (repoRoot or spawnCwd), never from live currentCwd.
        const QString rr = s->repoRoot();
        if (!rr.isEmpty()) {
            const QString canon = QFileInfo(rr).canonicalFilePath();
            if (!canon.isEmpty()) roots.insert(canon);
        }
        if (!s->spawnCwd.isEmpty()) {
            const QString canon = QFileInfo(s->spawnCwd).canonicalFilePath();
            if (!canon.isEmpty()) roots.insert(canon);
        }
    }
    return QStringList(roots.cbegin(), roots.cend());
}

void DaemonServer::handleFsRequest(DaemonClient* client, const QByteArray& payload) {
    const QJsonObject req = QJsonDocument::fromJson(payload).object();
    const quint64 id = quint64(req.value(QStringLiteral("id")).toInteger(0));
    const QString op = req.value(QStringLiteral("op")).toString();
    if (id == 0 || op.isEmpty()) {
        client->sendJson(FrameType::FsResponse,
                         makeErrorResponse(id, QStringLiteral("invalid_request"), QStringLiteral("Missing id or op")));
        return;
    }

    const QStringList roots = allowedProjectRoots();
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_fsJobs[client][id] = cancel;

    QPointer<DaemonClient> weakClient(client);
    QPointer<DaemonServer> weakSelf(this);

    m_fsPool.start([weakSelf, weakClient, client, id, op, req, roots, cancel]() {
        QJsonObject response;
        if (op == QLatin1String("list_dir")) {
            response = runListDir(id, req, roots);
        } else if (op == QLatin1String("stat")) {
            response = runStat(id, req, roots);
        } else if (op == QLatin1String("read_file")) {
            response = runReadFile(id, req, roots);
        } else if (op == QLatin1String("write_file")) {
            response = runWriteFile(id, req, roots);
        } else if (op == QLatin1String("search")) {
            response = runSearch(id, req, roots, cancel);
        } else if (op == QLatin1String("git")) {
            response = runGitRpc(id, req, roots, cancel);
        } else if (op == QLatin1String("head")) {
            response = runHead(id, req, roots);
        } else if (op == QLatin1String("tools")) {
            response = runTools(id);
        } else {
            response = makeErrorResponse(id, QStringLiteral("unknown_op"),
                                         QStringLiteral("Unknown fs operation: %1").arg(op));
        }

        if (!weakSelf) return;
        QMetaObject::invokeMethod(
            weakSelf.data(),
            [weakSelf, weakClient, client, id, response]() {
                if (!weakSelf) return;
                auto it = weakSelf->m_fsJobs.find(client);
                if (it != weakSelf->m_fsJobs.end()) {
                    it->remove(id);
                    if (it->isEmpty()) weakSelf->m_fsJobs.erase(it);
                }
                if (weakClient && !weakClient->isClosed()) {
                    weakClient->sendJson(FrameType::FsResponse, response);
                }
            },
            Qt::QueuedConnection);
    });
}

void DaemonServer::handleFsCancel(DaemonClient* client, const QByteArray& payload) {
    const QJsonObject obj = QJsonDocument::fromJson(payload).object();
    const quint64 id = quint64(obj.value(QStringLiteral("id")).toInteger(0));
    auto it = m_fsJobs.find(client);
    if (it == m_fsJobs.end()) return;
    if (auto jobIt = it->find(id); jobIt != it->end() && jobIt.value()) {
        jobIt.value()->store(true, std::memory_order_release);
    }
}

void DaemonServer::handleFsWatch(DaemonClient* client, const QByteArray& payload) {
    const QJsonObject obj = QJsonDocument::fromJson(payload).object();
    const QString action = obj.value(QStringLiteral("action")).toString();
    const quint64 watchId = quint64(obj.value(QStringLiteral("watchId")).toInteger(0));

    if (action == QLatin1String("clear")) {
        if (ClientFsWatchState* st = m_fsWatches.take(client)) {
            delete st->owner;
            delete st;
        }
        return;
    }

    if (action == QLatin1String("remove")) {
        ClientFsWatchState* st = m_fsWatches.value(client, nullptr);
        if (!st) return;
        if (gitwatch::RepositoryWatcher* gw = st->gitWatchers.take(watchId)) {
            gw->stop();
            gw->deleteLater();
        }
        if (!st->watches.contains(watchId)) return;
        auto* watcher = st->owner->findChild<QFileSystemWatcher*>();
        const FsWatchEntry entry = st->watches.take(watchId);
        for (const QString& p : entry.paths) {
            auto it = st->pathToWatches.find(p);
            if (it == st->pathToWatches.end()) continue;
            it->remove(watchId);
            if (it->isEmpty()) {
                st->pathToWatches.erase(it);
                if (watcher) watcher->removePath(p);
            }
        }
        return;
    }

    if (action != QLatin1String("add") || watchId == 0) return;

    const QString kind = obj.value(QStringLiteral("kind")).toString();
    const bool isGitWatch = (kind == QLatin1String("git_status") || kind == QLatin1String("git_branch"));
    if (kind != QLatin1String("dir") && kind != QLatin1String("file") && !isGitWatch) return;

    QString code, err;
    const QStringList roots = allowedProjectRoots();
    const QString canonRoot = resolveAllowedRoot(obj.value(QStringLiteral("root")).toString(), roots, &code, &err);
    if (canonRoot.isEmpty()) return;

    ClientFsWatchState* st = m_fsWatches.value(client, nullptr);
    if (!st) {
        st = new ClientFsWatchState();
        st->owner = new QObject(this);
        auto* watcher = new QFileSystemWatcher(st->owner);
        st->debounce = new QTimer(st->owner);
        st->debounce->setSingleShot(true);
        st->debounce->setInterval(kWatchDebounceMs);

        QPointer<DaemonClient> weakClient(client);
        const auto onPathChanged = [this, client, st, watcher](const QString& path) {
            if (!m_fsWatches.contains(client)) return;
            // Re-add replaced file if it still exists and is tracked.
            if (st->pathToWatches.contains(path) && QFileInfo::exists(path) &&
                !watcher->files().contains(path) && !watcher->directories().contains(path)) {
                watcher->addPath(path);
            }
            st->dirtyPaths.insert(path);
            if (!st->debounce->isActive()) st->debounce->start();
        };
        connect(watcher, &QFileSystemWatcher::fileChanged, st->owner, onPathChanged);
        connect(watcher, &QFileSystemWatcher::directoryChanged, st->owner, onPathChanged);
        connect(st->debounce, &QTimer::timeout, st->owner, [this, weakClient, client, st]() {
            if (!weakClient || weakClient->isClosed() || !m_fsWatches.contains(client)) return;
            const QSet<QString> dirty = std::exchange(st->dirtyPaths, {});
            QHash<quint64, QStringList> perWatch;
            for (const QString& p : dirty) {
                for (quint64 wid : st->pathToWatches.value(p)) perWatch[wid].append(p);
            }
            for (auto it = perWatch.cbegin(); it != perWatch.cend(); ++it) {
                const auto wIt = st->watches.constFind(it.key());
                if (wIt == st->watches.constEnd()) continue;
                QJsonArray arr;
                for (const QString& p : it.value()) arr.append(p);
                weakClient->sendJson(FrameType::FsEvent, {
                    {QStringLiteral("watchId"), qint64(it.key())},
                    {QStringLiteral("kind"), wIt->kind},
                    {QStringLiteral("root"), wIt->root},
                    {QStringLiteral("paths"), arr},
                });
            }
        });
        m_fsWatches.insert(client, st);
    }

    if (isGitWatch) {
        if (gitwatch::RepositoryWatcher* prev = st->gitWatchers.take(watchId)) {
            prev->stop();
            prev->deleteLater();
        }
        auto* gw = new gitwatch::RepositoryWatcher(st->owner);
        gw->setForceLocal(true);
        gw->setWatchLimit(kMaxWatchedPathsPerClient);
        QPointer<DaemonClient> weakClient(client);
        connect(gw, &gitwatch::RepositoryWatcher::changed, st->owner,
                [this, weakClient, client, watchId, kind, canonRoot]() {
                    if (!weakClient || weakClient->isClosed() || !m_fsWatches.contains(client)) return;
                    weakClient->sendJson(FrameType::FsEvent, {
                        {QStringLiteral("watchId"), qint64(watchId)},
                        {QStringLiteral("kind"), kind},
                        {QStringLiteral("root"), canonRoot},
                        {QStringLiteral("paths"), QJsonArray{canonRoot}},
                    });
                });
        st->gitWatchers.insert(watchId, gw);
        if (kind == QLatin1String("git_status")) gw->watchStatus(canonRoot);
        else gw->watchBranch(canonRoot);
        return;
    }

    // Remove previous paths for this watchId if replacing.
    auto* watcher = st->owner->findChild<QFileSystemWatcher*>();
    if (st->watches.contains(watchId)) {
        const FsWatchEntry prev = st->watches.take(watchId);
        for (const QString& p : prev.paths) {
            auto it = st->pathToWatches.find(p);
            if (it == st->pathToWatches.end()) continue;
            it->remove(watchId);
            if (it->isEmpty()) {
                st->pathToWatches.erase(it);
                if (watcher) watcher->removePath(p);
            }
        }
    }

    FsWatchEntry entry;
    entry.watchId = watchId;
    entry.kind = kind;
    entry.root = canonRoot;

    const QJsonArray pathsArr = obj.value(QStringLiteral("paths")).toArray();
    for (const QJsonValue& v : pathsArr) {
        if (st->pathToWatches.size() >= kMaxWatchedPathsPerClient) {
            st->truncated = true;
            break;
        }
        const QString resolved = resolveWithinRoot(canonRoot, v.toString(), false, &code, &err);
        if (resolved.isEmpty()) continue;
        if (!st->pathToWatches.contains(resolved)) {
            if (!watcher || !watcher->addPath(resolved)) {
                // Hit inotify limit or disappeared: degrade silently without error spam.
                st->truncated = true;
                continue;
            }
        }
        st->pathToWatches[resolved].insert(watchId);
        entry.paths.append(resolved);
    }
    st->watches.insert(watchId, std::move(entry));
}

void DaemonServer::cleanupClientFs(DaemonClient* client) {
    if (auto it = m_fsJobs.find(client); it != m_fsJobs.end()) {
        for (const auto& flag : it.value()) {
            if (flag) flag->store(true, std::memory_order_release);
        }
        m_fsJobs.erase(it);
    }
    if (ClientFsWatchState* st = m_fsWatches.take(client)) {
        delete st->owner;
        delete st;
    }
}

void DaemonServer::cleanupAllFs() {
    for (auto it = m_fsJobs.begin(); it != m_fsJobs.end(); ++it) {
        for (const auto& flag : it.value()) {
            if (flag) flag->store(true, std::memory_order_release);
        }
    }
    m_fsJobs.clear();
    for (auto it = m_fsWatches.begin(); it != m_fsWatches.end(); ++it) {
        if (it.value()) {
            delete it.value()->owner;
            delete it.value();
        }
    }
    m_fsWatches.clear();
    m_fsPool.waitForDone();
}

QJsonObject runHead(quint64 id, const QJsonObject& req, const QStringList& allowedRoots) {
    QString code, err;
    const QString canonRoot = resolveAllowedRoot(req.value(QStringLiteral("root")).toString(), allowedRoots, &code, &err);
    if (canonRoot.isEmpty()) return makeErrorResponse(id, code, err);

    const QString reqDir = req.value(QStringLiteral("path")).toString();
    const QString resolvedDir =
        reqDir.isEmpty() ? canonRoot : resolveWithinRoot(canonRoot, reqDir, false, &code, &err);
    if (resolvedDir.isEmpty()) return makeErrorResponse(id, code, err);

    const git::HeadInfo info = git::headAtLocal(resolvedDir);
    return {
        {QStringLiteral("id"), qint64(id)},
        {QStringLiteral("ok"), true},
        {QStringLiteral("root"), info.root},
        {QStringLiteral("branch"), info.branch},
        {QStringLiteral("linkedWorktree"), info.linkedWorktree},
    };
}

}  // namespace cortlandd
