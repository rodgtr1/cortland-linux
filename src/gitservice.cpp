#include "gitservice.h"
#ifndef CORTLANDD_DAEMON
#include "workspacebackend.h"
#endif

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <algorithm>

namespace git {
namespace {

// Pins the patch format splitDiffByFile and gitdiff::parse read, whatever the
// user's config says (diff.noprefix, diff.mnemonicPrefix, color.ui=always),
// and keeps a repository's external diff or textconv driver from running.
// --ignore-submodules=dirty: a nested repository's work tree is never
// looked at, so its config (a clean filter) never runs from here.
const QStringList kPatchFlags{"--no-color", "--no-ext-diff", "--no-textconv", "--ignore-submodules=dirty", "--src-prefix=a/",
                              "--dst-prefix=b/"};
// --name-status prints no a/ b/ headers, so only color and drivers matter.
const QStringList kNameStatusFlags{"--no-color", "--no-ext-diff"};

// Working-tree files this size or larger are not read to render a diff:
// untracked and conflicted files are arbitrary content (a multi-GB log).
constexpr qint64 kMaxDiffFileBytes = 1'000'000;

QString subcommandOf(const QStringList& args) {
    // Skip leading `-c key=value` pairs so the error names the real command.
    int i = 0;
    while (i + 1 < args.size() && args[i] == "-c") i += 2;
    return i < args.size() ? args[i] : QString();
}

// A revision or branch git will read as one, never as an option: a ref name
// from the repository (origin/HEAD, say) is the repository's to choose.
bool isRevision(const QString& rev) { return !rev.isEmpty() && !rev.startsWith('-'); }

Error invalidRevision(const QString& rev) {
    return Error::invalid(QStringLiteral("Not a revision: %1").arg(rev));
}

// Reads a working-tree file for a synthetic patch, or nullopt when it is
// missing, not a regular file, too large, or looks binary (a NUL in the
// first 8000 bytes). Not through a symlink (it could point anywhere outside
// the repository), and never a FIFO or device, which could block the read
// or never end.
std::optional<QString> readableTextForDiff(const QString& path) {
    QFileInfo info(path);
    if (info.isSymLink() || !info.isFile() || info.size() > kMaxDiffFileBytes) return std::nullopt;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
    // Bounded, in case it grew (or was swapped) since the size was checked.
    const QByteArray data = f.read(kMaxDiffFileBytes + 1);
    if (data.size() > kMaxDiffFileBytes || data.left(8000).contains('\0')) return std::nullopt;
    // Lossy, like git output: a Latin-1 file still shows, with U+FFFD for
    // the bytes that are not UTF-8.
    return QString::fromUtf8(data);
}

QString newFileHeader(const QString& path) {
    return QStringLiteral("diff --git a/%1 b/%1\nnew file\n--- /dev/null\n+++ b/%1\n").arg(path);
}

bool isOctal(char c) { return c >= '0' && c <= '7'; }

// Index of the quote closing a C-quoted path that starts at 0, skipping
// backslash escapes; -1 when it is unterminated.
int closingQuoteIndex(const QString& raw) {
    int i = 1;
    while (i < raw.size()) {
        if (raw[i] == '\\') {
            i += 2;
            continue;
        }
        if (raw[i] == '"') return i;
        ++i;
    }
    return -1;
}

// The real " -> " in a rename field, as renameDestination describes.
int renameSeparator(const QString& raw) {
    int from = 0;
    if (raw.startsWith('"')) {
        const int close = closingQuoteIndex(raw);
        if (close >= 0) from = close + 1;
    }
    return raw.indexOf(QStringLiteral(" -> "), from);
}

} // namespace

QString Error::message() const {
    switch (kind) {
    case None:
        return {};
    case GitFailed:
        return detail.isEmpty() ? QStringLiteral("git %1 failed.").arg(command)
                                : QStringLiteral("git %1 failed: %2").arg(command, detail);
    case TimedOut:
        return QStringLiteral("git %1 timed out and was stopped.").arg(command);
    case FailedToStart:
        return detail.isEmpty() ? QStringLiteral("git could not be run.") : QStringLiteral("git could not be run: %1").arg(detail);
    case GitNotInstalled:
        return detail.isEmpty() ? QStringLiteral("git isn't installed.") : detail;
    case InvalidArgument:
    case Io:
        return detail;
    case NoRewindUndo:
        return QStringLiteral("There is no rewind to undo.");
    case RestoreBlocked:
        if (isDirectory)
            return QStringLiteral(
                       "The directory \"%1\" is in the way of a file that needs to be restored, and it holds files "
                       "that are not deleted (ignored files, for example). Nothing was changed. "
                       "Move or remove \"%1\", then try again.")
                .arg(path);
        return QStringLiteral(
                   "The file \"%1\" is in the way of a directory that needs to be restored, and it is "
                   "not deleted (it is ignored, for example). Nothing was changed. "
                   "Move or remove \"%1\", then try again.")
            .arg(path);
    }
    return detail;
}

namespace {

// Runs `git <args>` with what `guard` adds.
ProcessResult runGuarded(const QString& repositoryRoot, const QStringList& args, const RunOptions& options, const gitguard::Guard& guard) {
    ProcessResult r;
    QProcess p;
    // git -C reports a missing root itself; QProcess would only say it failed to start.
    if (!repositoryRoot.isEmpty() && QFileInfo(repositoryRoot).isDir()) p.setWorkingDirectory(repositoryRoot);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // Untranslated messages, and never a prompt that would hang a worker.
    env.insert("LC_ALL", "C");
    env.insert("GIT_TERMINAL_PROMPT", "0");
    // An askpass program the user configured (a desktop dialog) does not
    // hang us, so only an unset one is replaced by one that answers nothing.
    if (!env.contains("GIT_ASKPASS")) env.insert("GIT_ASKPASS", QFileInfo::exists("/usr/bin/true") ? "/usr/bin/true" : "true");
    if (!options.optionalLocks) env.insert("GIT_OPTIONAL_LOCKS", "0");
    for (auto it = options.env.begin(); it != options.env.end(); ++it) env.insert(it.key(), it.value());
    gitguard::readRealCommits(env);
    p.setProcessEnvironment(env);
    // core.fsmonitor names a program git runs: never one a repository's
    // config (written from inside a sandboxed pane, say) chose.
    QStringList full{"-c", "core.fsmonitor=false", "-C", repositoryRoot};
    full += guard.args + args;
    p.start("git", full);
    if (!p.waitForStarted(30000)) {
        r.startError = p.errorString();
        return r;
    }
    r.started = true;
    // Nothing is ever piped in; EOF keeps a command that reads stdin from waiting.
    p.closeWriteChannel();
    if (!p.waitForFinished(options.timeoutMs < 0 ? -1 : options.timeoutMs)) {
        if (p.state() != QProcess::NotRunning) {
            r.timedOut = true;
            p.terminate();
            if (!p.waitForFinished(2000)) {
                p.kill();
                p.waitForFinished(-1);
            }
        }
    }
    r.stdoutBytes = p.readAllStandardOutput();
    r.stderrBytes = p.readAllStandardError();
    r.exitCode = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    if (r.succeeded()) r.unfiltered = unfilteredIn(repositoryRoot, args, guard, r.stdoutBytes);
    r.skippedHooks = guard.skipped;
    return r;
}

} // namespace

ProcessResult runGit(const QString& repositoryRoot, const QStringList& args, const RunOptions& options) {
    auto refused = [](const QString& why) {
        ProcessResult r;
        r.refused = true;
        r.startError = why;
        return r;
    };
    const QString dir = repositoryRoot.isEmpty() ? QDir::currentPath() : repositoryRoot;
    const bool privateIndex = options.env.contains(QStringLiteral("GIT_INDEX_FILE"));
    gitguard::Guard guard = gitguard::forCommand(dir, args, privateIndex);
    if (!guard.refusal.isEmpty()) return refused(guard.refusal);
    for (const QStringList& next : options.next)
        if (const QString why = gitguard::forCommand(dir, next, privateIndex).refusal; !why.isEmpty()) return refused(why);
    if (!guard.fetchFirst) {
        ProcessResult r = runGuarded(repositoryRoot, guard.instead.isEmpty() ? args : guard.instead, options, guard);
        return r.succeeded() && !guard.after.isEmpty() ? runGuarded(repositoryRoot, guard.after, options, guard) : r;
    }
    const ProcessResult fetched = runGuarded(repositoryRoot, {"fetch"}, options, guard);
    if (!fetched.succeeded()) return fetched;
    guard = gitguard::afterFetch(dir, args, guard);
    if (!guard.refusal.isEmpty()) return refused(guard.refusal);
    RunOptions second = options;
    if (!guard.reflogAction.isEmpty()) second.env.insert(QStringLiteral("GIT_REFLOG_ACTION"), guard.reflogAction);
    ProcessResult r = runGuarded(repositoryRoot, guard.instead.isEmpty() ? args : guard.instead, second, guard);
    r.stdoutBytes.prepend(fetched.stdoutBytes);
    r.stderrBytes.prepend(fetched.stderrBytes);
    return r;
}

QStringList unfilteredIn(const QString& root, const QStringList& args, const gitguard::Guard& guard, const QByteArray& out) {
    if (guard.filters.isEmpty() || !args.contains(QLatin1String("status")) || !args.contains(QLatin1String("--porcelain")) ||
        args.contains(QLatin1String("-z")))
        return {};
    QStringList modified;
    for (const StatusEntry& e : parseStatusOutput(QString::fromUtf8(out)))
        if (e.unstaged == 'M') modified << e.path;
    return gitguard::filteredFiles(root, modified).value_or(QStringList());
}

Error failureOf(const QStringList& args, const ProcessResult& result) {
    Error e;
    e.command = subcommandOf(args);
    if (result.gitMissing) {
        e.kind = Error::GitNotInstalled;
        e.detail = result.startError;
    } else if (result.refused) {
        e.kind = Error::Io;
        e.detail = result.startError;
    } else if (!result.started) {
        e.kind = Error::FailedToStart;
        e.detail = result.startError;
    } else if (result.timedOut) {
        e.kind = Error::TimedOut;
    } else {
        e.kind = Error::GitFailed;
        e.detail = result.err().trimmed();
    }
    return e;
}

// MARK: - Status values

FileStatus fileStatusFromChar(QChar c) {
    switch (c.unicode()) {
    case 'M': return FileStatus::Modified;
    case 'A': return FileStatus::Added;
    case 'D': return FileStatus::Deleted;
    case 'R': return FileStatus::Renamed;
    case 'C': return FileStatus::Copied;
    case 'U': return FileStatus::Unmerged;
    case '?': return FileStatus::Untracked;
    case '!': return FileStatus::Ignored;
    default: return FileStatus::Unmodified;
    }
}

QChar statusChar(FileStatus s) {
    switch (s) {
    case FileStatus::Modified: return 'M';
    case FileStatus::Added: return 'A';
    case FileStatus::Deleted: return 'D';
    case FileStatus::Renamed: return 'R';
    case FileStatus::Copied: return 'C';
    case FileStatus::Unmerged: return 'U';
    case FileStatus::Untracked: return '?';
    case FileStatus::Ignored: return '!';
    case FileStatus::Unmodified: return ' ';
    }
    return ' ';
}

QString displayName(FileStatus s) {
    switch (s) {
    case FileStatus::Modified: return QStringLiteral("Modified");
    case FileStatus::Added: return QStringLiteral("Added");
    case FileStatus::Deleted: return QStringLiteral("Deleted");
    case FileStatus::Renamed: return QStringLiteral("Renamed");
    case FileStatus::Copied: return QStringLiteral("Copied");
    case FileStatus::Unmerged: return QStringLiteral("Conflict");
    case FileStatus::Untracked: return QStringLiteral("Untracked");
    case FileStatus::Ignored: return QStringLiteral("Ignored");
    case FileStatus::Unmodified: return {};
    }
    return {};
}

bool StatusEntry::isConflicted() const {
    return staged == 'U' || unstaged == 'U' || (staged == 'A' && unstaged == 'A') || (staged == 'D' && unstaged == 'D');
}

QString StatusEntry::fileName() const {
    QString p = path;
    if (p.endsWith('/')) p.chop(1);
    return p.mid(p.lastIndexOf('/') + 1);
}

FileStatus StatusEntry::displayStatus() const {
    if (isConflicted()) return FileStatus::Unmerged;
    if (stagedStatus() != FileStatus::Unmodified) return stagedStatus();
    return unstagedStatus();
}

StatusSummary StatusSummary::of(const QList<StatusEntry>& entries) {
    StatusSummary s;
    for (const StatusEntry& e : entries) (e.isConflicted() ? s.conflicted : s.changed) += 1;
    return s;
}

std::optional<std::pair<QChar, QChar>> optimisticStatusChars(const StatusEntry& entry, bool staged) {
    if (entry.isConflicted()) return std::nullopt;
    if (staged) {
        // `git add` folds the worktree change into the index: untracked becomes
        // an add, a modify or delete keeps its letter in the staged slot, and a
        // clean worktree leaves the index as it was.
        QChar s;
        switch (entry.unstagedStatus()) {
        case FileStatus::Untracked: s = 'A'; break;
        case FileStatus::Unmodified: s = statusChar(entry.stagedStatus()); break;
        default: s = statusChar(entry.unstagedStatus()); break;
        }
        return std::make_pair(s, QChar(' '));
    }
    // `git reset` moves the index change back to the worktree; a staged add
    // returns to untracked, which porcelain reports in both slots.
    if (entry.stagedStatus() == FileStatus::Added) return std::make_pair(QChar('?'), QChar('?'));
    const QChar u = entry.stagedStatus() == FileStatus::Unmodified ? statusChar(entry.unstagedStatus())
                                                                   : statusChar(entry.stagedStatus());
    return std::make_pair(QChar(' '), u);
}

FileStatus BranchDiffEntry::fileStatus() const {
    const FileStatus s = fileStatusFromChar(status);
    return s == FileStatus::Unmodified ? FileStatus::Modified : s;
}

// MARK: - Parsing

QList<StatusEntry> parseStatusOutput(const QString& output) {
    QList<StatusEntry> out;
    for (const QString& line : output.split('\n', Qt::SkipEmptyParts))
        if (auto e = parseStatusLine(line)) out << *e;
    return out;
}

std::optional<StatusEntry> parseStatusLine(const QString& line) {
    if (line.size() < 4) return std::nullopt;
    StatusEntry e;
    e.staged = line[0];
    e.unstaged = line[1];
    const QString raw = line.mid(3);
    const bool renameOrCopy = QStringLiteral("RC").contains(e.staged) || QStringLiteral("RC").contains(e.unstaged);
    // Only a rename or copy has two halves; splitting any other entry would
    // cut a name holding " -> " at the arrow.
    e.path = unquotePath(renameOrCopy ? renameDestination(raw) : raw);
    if (renameOrCopy)
        if (auto source = renameSource(raw)) e.originalPath = unquotePath(*source);
    return e;
}

QString renameDestination(const QString& raw) {
    const int sep = renameSeparator(raw);
    return sep < 0 ? raw : raw.mid(sep + 4);
}

std::optional<QString> renameSource(const QString& raw) {
    const int sep = renameSeparator(raw);
    if (sep < 0) return std::nullopt;
    return raw.left(sep);
}

QString unquotePath(const QString& raw) {
    if (raw.size() < 2 || !raw.startsWith('"') || !raw.endsWith('"')) return raw;
    // Octal escapes encode UTF-8 bytes, so unescape bytes and decode once.
    const QByteArray inner = raw.mid(1, raw.size() - 2).toUtf8();
    QByteArray bytes;
    int i = 0;
    while (i < inner.size()) {
        const char c = inner[i];
        if (c != '\\' || i + 1 >= inner.size()) {
            bytes += c;
            ++i;
            continue;
        }
        const char esc = inner[i + 1];
        switch (esc) {
        case 't': bytes += '\t'; i += 2; break;
        case 'n': bytes += '\n'; i += 2; break;
        case 'r': bytes += '\r'; i += 2; break;
        case 'a': bytes += '\a'; i += 2; break;
        case 'b': bytes += '\b'; i += 2; break;
        case 'f': bytes += '\f'; i += 2; break;
        case 'v': bytes += '\v'; i += 2; break;
        default:
            if (isOctal(esc)) {
                int value = 0, digits = 0, j = i + 1;
                while (j < inner.size() && digits < 3 && isOctal(inner[j])) {
                    value = value * 8 + (inner[j] - '0');
                    ++j;
                    ++digits;
                }
                bytes += char(value & 0xFF);
                i = j;
            } else {
                // \" and \\ along with anything unrecognized.
                bytes += esc;
                i += 2;
            }
        }
    }
    return QString::fromUtf8(bytes);
}

QList<BranchDiffEntry> parseNameStatusOutput(const QString& output) {
    QList<BranchDiffEntry> out;
    for (const QString& line : output.split('\n', Qt::SkipEmptyParts))
        if (auto e = parseNameStatusLine(line)) out << *e;
    return out;
}

std::optional<BranchDiffEntry> parseNameStatusLine(const QString& line) {
    const QStringList fields = line.split('\t');
    if (fields.size() < 2 || fields[0].isEmpty()) return std::nullopt;
    // A rename or copy carries old and new paths; the destination is last.
    return BranchDiffEntry{unquotePath(fields.last()), fields[0][0]};
}

QHash<QString, QString> splitDiffByFile(const QString& output) {
    QHash<QString, QString> result;
    std::optional<QString> current;
    QStringList lines;
    auto flush = [&] {
        if (current && !lines.isEmpty()) result[*current] += lines.join('\n');
        lines.clear();
    };
    for (const QString& line : output.split('\n')) {
        if (line.startsWith(QStringLiteral("diff --git "))) {
            flush();
            current = pathFromDiffHeader(line);
        }
        // An unmerged path prints a bare "* Unmerged path <file>" line with no
        // header; it must not end up in the previous file's patch.
        if (line.startsWith(QStringLiteral("* Unmerged path "))) continue;
        if (current) lines << line;
    }
    flush();
    return result;
}

std::optional<QString> pathFromDiffHeader(const QString& line) {
    // Quoted form: diff --git "a/pa\tth" "b/pa\tth". The key must come back
    // unquoted, or it never matches the unquoted status path.
    const int quoted = line.lastIndexOf(QStringLiteral("\"b/"));
    if (quoted >= 0) {
        const QString tail = line.mid(quoted + 3);
        const int close = tail.lastIndexOf('"');
        if (close >= 0) return unquotePath('"' + tail.left(close) + '"');
    }
    const int plain = line.lastIndexOf(QStringLiteral(" b/"));
    if (plain >= 0) return line.mid(plain + 3);
    return std::nullopt;
}

QString conflictMarkerDiff(const QString& relativePath, const QString& content, int contextLines) {
    QStringList lines = content.split('\n');
    for (QString& l : lines)
        if (l.endsWith('\r')) l.chop(1);
    if (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();

    QString out = QStringLiteral("diff --git a/%1 b/%1\nconflict\n--- a/%1\n+++ b/%1\n").arg(relativePath);
    // Only the regions around the markers, so a conflict deep in a large file
    // is not pushed past the first screenful.
    QList<int> markers;
    for (int i = 0; i < lines.size(); ++i) {
        const QString& l = lines[i];
        if (l.startsWith(QStringLiteral("<<<<<<<")) || l.startsWith(QStringLiteral("|||||||"))
            || l.startsWith(QStringLiteral("=======")) || l.startsWith(QStringLiteral(">>>>>>>")))
            markers << i;
    }
    if (markers.isEmpty()) {
        out += QStringLiteral("@@ -1,%1 +1,%1 @@\n").arg(lines.size());
        for (const QString& l : lines) out += ' ' + l + '\n';
        return out;
    }
    QList<std::pair<int, int>> regions;
    for (int index : markers) {
        const int start = std::max(0, index - contextLines);
        const int end = std::min(int(lines.size()) - 1, index + contextLines);
        if (!regions.isEmpty() && start <= regions.last().second + 1)
            regions.last().second = std::max(regions.last().second, end);
        else
            regions << std::make_pair(start, end);
    }
    for (const auto& [start, end] : regions) {
        const int count = end - start + 1;
        out += QStringLiteral("@@ -%1,%2 +%1,%2 @@\n").arg(start + 1).arg(count);
        for (int i = start; i <= end; ++i) out += ' ' + lines[i] + '\n';
    }
    return out;
}

std::optional<QString> gitdirPointer(const QString& contents) {
    for (const QString& line : contents.split('\n')) {
        const QString t = line.trimmed();
        if (!t.startsWith(QStringLiteral("gitdir:"))) continue;
        const QString path = t.mid(7).trimmed();
        if (path.isEmpty()) return std::nullopt;
        return path;
    }
    return std::nullopt;
}

QList<StatusEntry> sortedByPath(QList<StatusEntry> entries) {
    std::stable_sort(entries.begin(), entries.end(),
                     [](const StatusEntry& a, const StatusEntry& b) { return a.path < b.path; });
    return entries;
}

// MARK: - Service

Service::Service(Runner runner)
    : m_runner(runner ? std::move(runner)
                      : Runner([](const QString& root, const QStringList& args, const RunOptions& options) {
#ifndef CORTLANDD_DAEMON
                            if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
                                return b->runGit(root, args, options);
                            }
#endif
                            return runGit(root, args, options);
                        })) {}

ProcessResult Service::exec(const QString& root, const QStringList& args, int timeoutMs, bool optionalLocks) const {
    RunOptions o;
    o.timeoutMs = timeoutMs;
    o.optionalLocks = optionalLocks;
    return m_runner(root, args, o);
}

ProcessResult Service::run(const QString& root, const QStringList& args, const RunOptions& options) const {
    return m_runner(root, args, options);
}

QString Service::repositoryRoot(const QString& path) const {
    if (path.isEmpty()) return {};
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        const ProcessResult r = exec(QDir::cleanPath(path), {"rev-parse", "--show-toplevel"}, 10000, false);
        return r.succeeded() ? r.out().trimmed() : QString();
    }
#endif
    QFileInfo info(path);
    // A file path resolves through its directory.
    const QString dir = info.isDir() ? info.absoluteFilePath() : info.absolutePath();
    if (!QFileInfo(dir).isDir()) return {};
    const ProcessResult r = exec(dir, {"rev-parse", "--show-toplevel"}, 10000, false);
    return r.succeeded() ? r.out().trimmed() : QString();
}

bool Service::hasHead(const QString& root) const {
    return exec(root, {"rev-parse", "--verify", "--quiet", "HEAD^{commit}"}, kDefaultTimeoutMs, false).succeeded();
}

Result<QList<StatusEntry>> Service::status(const QString& root, QStringList* unfiltered,
                                          gitguard::SkippedHooks* skippedHooks) const {
    // --untracked-files=all lists each untracked file instead of collapsing a
    // new directory into one "?? dir/" entry (nested repositories still come
    // back as one entry; git will not recurse into them). A nested
    // repository committed as a gitlink is not recursed into either: only a
    // changed commit shows, so its config (a clean filter, an fsmonitor a
    // sandboxed pane wrote) never runs out here.
    const QStringList args{"status", "--porcelain", "--untracked-files=all", "--ignore-submodules=dirty"};
    const ProcessResult r = exec(root, args, kDefaultTimeoutMs, false);
    // A non-zero exit (not a repository, a deleted root) must not read as a
    // clean tree.
    if (!r.succeeded()) return Result<QList<StatusEntry>>::failure(failureOf(args, r));
    if (unfiltered) *unfiltered = r.unfiltered;
    if (skippedHooks) *skippedHooks = r.skippedHooks;
    return Result<QList<StatusEntry>>::success(parseStatusOutput(r.out()));
}

Result<StatusSummary> Service::statusSummary(const QString& root) const {
    const auto s = status(root);
    if (!s.ok()) return Result<StatusSummary>::failure(s.error);
    return Result<StatusSummary>::success(StatusSummary::of(*s));
}

QStringList pullConfigArgs() {
    return {"config", "--get-regexp", R"(^(pull\.(rebase|ff)|branch\..*\.rebase)$)"};
}

bool pullIsConfigured(const QString& configOutput, const QString& branch) {
    // Lines are "<key> <value>", or just the key for a setting with no value.
    // git lowercases a key except for the branch name in it.
    const QString branchKey = "branch." + branch + ".rebase";
    for (const QString& line : configOutput.split('\n', Qt::SkipEmptyParts)) {
        const QString key = line.section(' ', 0, 0);
        if (key == QLatin1String("pull.rebase") || key == QLatin1String("pull.ff") || key == branchKey) return true;
    }
    return false;
}

Result<QString> Service::currentBranch(const QString& root) const {
    const ProcessResult symbolic = exec(root, {"symbolic-ref", "--short", "HEAD"}, kDefaultTimeoutMs, false);
    if (symbolic.succeeded()) return Result<QString>::success(symbolic.out().trimmed());
    const QStringList args{"rev-parse", "--short", "HEAD"};
    const ProcessResult detached = exec(root, args, kDefaultTimeoutMs, false);
    if (detached.succeeded()) return Result<QString>::success('(' + detached.out().trimmed() + ')');
    return Result<QString>::failure(failureOf(args, detached));
}

Result<std::optional<Upstream>> Service::upstream(const QString& root) const {
    using R = Result<std::optional<Upstream>>;
    // A branch that was never pushed has no upstream: that is an answer, not
    // a failure, so it is asked separately from the counts.
    const ProcessResult name =
        exec(root, {"rev-parse", "--abbrev-ref", "--symbolic-full-name", "@{upstream}"}, kDefaultTimeoutMs, false);
    if (!name.succeeded()) {
        if (!name.started || name.timedOut) return R::failure(failureOf({"rev-parse"}, name));
        return R::success(std::nullopt);
    }
    const QStringList args{"rev-list", "--left-right", "--count", "@{upstream}...HEAD"};
    const ProcessResult counts = exec(root, args, kDefaultTimeoutMs, false);
    if (!counts.succeeded()) return R::failure(failureOf(args, counts));
    const QStringList parts = counts.out().trimmed().split('\t');
    bool okBehind = false, okAhead = false;
    Upstream u;
    u.name = name.out().trimmed();
    if (parts.size() == 2) {
        u.behind = parts[0].toInt(&okBehind);
        u.ahead = parts[1].toInt(&okAhead);
    }
    if (!okBehind || !okAhead) {
        Error e{Error::GitFailed, "rev-list", QStringLiteral("unexpected output: %1").arg(counts.out().trimmed()), {}, false};
        return R::failure(e);
    }
    return R::success(u);
}

Result<std::optional<QString>> Service::defaultBranch(const QString& root) const {
    using R = Result<std::optional<QString>>;
    const ProcessResult symbolic =
        exec(root, {"symbolic-ref", "refs/remotes/origin/HEAD", "--short"}, kDefaultTimeoutMs, false);
    if (!symbolic.started || symbolic.timedOut) return R::failure(failureOf({"symbolic-ref"}, symbolic));
    if (symbolic.succeeded()) {
        const QString ref = symbolic.out().trimmed();
        const QString branch = ref.startsWith("origin/") ? ref.mid(7) : ref;
        if (isRevision(branch)) return R::success(branch);
    }
    // Only a local branch that exists, so a diff never names a missing ref.
    for (const QString& candidate : {QStringLiteral("main"), QStringLiteral("master")})
        if (exec(root, {"rev-parse", "--verify", "--quiet", "refs/heads/" + candidate}, kDefaultTimeoutMs, false)
                .succeeded())
            return R::success(candidate);
    return R::success(std::nullopt);
}

Result<QList<BranchDiffEntry>> Service::changedFilesAgainstDefaultBranch(const QString& root, const QString& base) const {
    if (!isRevision(base)) return Result<QList<BranchDiffEntry>>::failure(invalidRevision(base));
    QStringList args{"diff"};
    args << kNameStatusFlags << "--name-status" << "--end-of-options" << base + "...HEAD";
    const ProcessResult r = exec(root, args, kDefaultTimeoutMs, false);
    if (!r.succeeded()) return Result<QList<BranchDiffEntry>>::failure(failureOf(args, r));
    QList<BranchDiffEntry> entries = parseNameStatusOutput(r.out());
    std::stable_sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
    return Result<QList<BranchDiffEntry>>::success(entries);
}

Result<RepositoryState> Service::repositoryState(const QString& root) const {
    RepositoryState state;
    state.repositoryRoot = root;
    const auto files = status(root, &state.unfiltered, &state.skippedHooks);
    if (!files.ok()) return Result<RepositoryState>::failure(files.error);
    state.files = sortedByPath(*files);

    const auto branch = currentBranch(root);
    if (branch.ok())
        state.branch = *branch;
    else
        state.warnings << branch.error.message();
    const auto up = upstream(root);
    if (up.ok())
        state.upstream = *up;
    else
        state.warnings << up.error.message();

    // The "Changes vs <default>" section, hidden on the default branch itself.
    const auto base = defaultBranch(root);
    if (!base.ok()) {
        state.warnings << base.error.message();
    } else if (base->has_value() && **base != state.branch) {
        const auto changed = changedFilesAgainstDefaultBranch(root, **base);
        if (!changed.ok()) {
            state.warnings << changed.error.message();
        } else if (!changed->isEmpty()) {
            state.branchDiffBase = **base;
            state.branchDiffFiles = *changed;
        }
    }
    return Result<RepositoryState>::success(state);
}

Result<QString> Service::patch(const QString& root, QStringList args, const QStringList& paths) const {
    if (!paths.isEmpty()) args << "--" << paths;
    // The changes pane runs these on every watcher event while agents work,
    // so they never take index.lock: that could fail an agent's concurrent
    // `git add`, and the index write would re-fire the watcher.
    const ProcessResult r = exec(root, args, kDefaultTimeoutMs, false);
    if (!r.succeeded()) return Result<QString>::failure(failureOf(args, r));
    return Result<QString>::success(r.out());
}

Result<QString> Service::unstagedDiff(const QString& root, const QStringList& paths) const {
    return patch(root, QStringList{"diff"} + kPatchFlags, paths);
}

Result<QString> Service::stagedDiff(const QString& root, const QStringList& paths) const {
    return patch(root, QStringList{"diff"} + kPatchFlags + QStringList{"--cached"}, paths);
}

Result<QString> Service::diffAgainstCommit(const QString& root, const QString& commit, const QStringList& paths) const {
    if (!isRevision(commit)) return Result<QString>::failure(invalidRevision(commit));
    return patch(root, QStringList{"diff"} + kPatchFlags + QStringList{"--end-of-options", commit}, paths);
}

Result<QString> Service::diffAgainstDefaultBranch(const QString& root, const QString& base, const QStringList& paths) const {
    if (!isRevision(base)) return Result<QString>::failure(invalidRevision(base));
    return patch(root, QStringList{"diff"} + kPatchFlags + QStringList{"--end-of-options", base + "...HEAD"}, paths);
}

Result<QHash<QString, QString>> Service::diffsByPath(const QList<StatusEntry>& entries, const QString& root) const {
    using R = Result<QHash<QString, QString>>;
    const auto staged = stagedDiff(root);
    if (!staged.ok()) return R::failure(staged.error);
    const auto unstaged = unstagedDiff(root);
    if (!unstaged.ok()) return R::failure(unstaged.error);
    const QHash<QString, QString> stagedByPath = splitDiffByFile(*staged);
    const QHash<QString, QString> unstagedByPath = splitDiffByFile(*unstaged);

    QHash<QString, QString> combined;
    for (const StatusEntry& e : entries) {
        if (e.isUntracked()) {
            const auto d = untrackedFileDiff(e.path, root);
            combined[e.path] = d.ok() ? *d : QStringLiteral("No changes");
            continue;
        }
        if (e.isConflicted()) {
            combined[e.path] = conflictedFileDiff(e.path, root);
            continue;
        }
        QString out = stagedByPath.value(e.path);
        if (unstagedByPath.contains(e.path)) {
            if (!out.isEmpty()) out += '\n';
            out += unstagedByPath.value(e.path);
        }
        combined[e.path] = out.isEmpty() ? QStringLiteral("No changes") : out;
    }
    return R::success(combined);
}

Result<QHash<QString, QString>> Service::diffsAgainstDefaultBranchByPath(const QString& root, const QString& base) const {
    const auto d = diffAgainstDefaultBranch(root, base);
    if (!d.ok()) return Result<QHash<QString, QString>>::failure(d.error);
    return Result<QHash<QString, QString>>::success(splitDiffByFile(*d));
}

Result<QString> Service::untrackedFileDiff(const QString& relativePath, const QString& root) const {
    const QString trimmed = relativePath.endsWith('/') ? relativePath.chopped(1) : relativePath;
    const QString filePath = root + '/' + trimmed;
    std::optional<QString> content;
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        const workspace::StatResult st = b->stat(root, filePath, false);
        if (st.ok && st.isDir && !st.isSymlink) {
            return Result<QString>::success(
                newFileHeader(trimmed)
                + QStringLiteral("@@ -0,0 +1,1 @@\n+(untracked directory, likely a nested repository; open it to view its contents)\n"));
        }
        if (!st.ok || (!st.exists && !st.isSymlink)) {
            return Result<QString>::failure(Error::io(st.ok ? QStringLiteral("%1 does not exist.").arg(trimmed) : st.error));
        }
        const workspace::ReadFileResult rf = b->readFile(root, filePath, 1024 * 1024, false);
        if (rf.ok && !rf.binary) content = QString::fromUtf8(rf.bytes);
    } else
#endif
    {
        const QFileInfo info(filePath);
        // A wholly untracked directory (a nested repository git will not recurse
        // into) arrives as one "?? dir/" entry: a note reads better than a blank.
        if (info.isDir() && !info.isSymLink())
            return Result<QString>::success(
                newFileHeader(trimmed)
                + QStringLiteral("@@ -0,0 +1,1 @@\n+(untracked directory, likely a nested repository; open it to view its contents)\n"));
        if (!info.exists() && !info.isSymLink())
            return Result<QString>::failure(Error::io(QStringLiteral("%1 does not exist.").arg(trimmed)));
        content = readableTextForDiff(filePath);
    }
    if (!content)
        return Result<QString>::success(newFileHeader(trimmed)
                                        + QStringLiteral("@@ -0,0 +1,1 @@\n+(file too large or binary to preview)\n"));
    // Split on "\n" alone and drop a trailing "\r", so a CRLF file does not
    // grow a blank added line after every line.
    QStringList lines = content->split('\n');
    if (content->endsWith('\n') || content->isEmpty()) lines.removeLast();
    QString out = newFileHeader(trimmed)
                  + (lines.isEmpty() ? QStringLiteral("@@ -0,0 +0,0 @@\n") : QStringLiteral("@@ -0,0 +1,%1 @@\n").arg(lines.size()));
    for (QString l : lines) {
        if (l.endsWith('\r')) l.chop(1);
        out += '+' + l + '\n';
    }
    return Result<QString>::success(out);
}

QString Service::conflictedFileDiff(const QString& relativePath, const QString& root) const {
    // Unmerged paths cannot be diffed against the index (`git diff` prints a
    // combined diff), so show the working copy with its conflict markers.
    const QString filePath = root + '/' + relativePath;
    std::optional<QString> content;
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        const workspace::ReadFileResult rf = b->readFile(root, filePath, 1024 * 1024, false);
        if (!rf.ok && rf.code == QLatin1String("not_found"))
            return QStringLiteral("Conflicted: file not present in working tree");
        if (rf.ok && !rf.binary) content = QString::fromUtf8(rf.bytes);
    } else
#endif
    {
        if (!QFileInfo::exists(filePath)) return QStringLiteral("Conflicted: file not present in working tree");
        content = readableTextForDiff(filePath);
    }
    if (!content) return QStringLiteral("Conflicted: file too large or binary to preview");
    return conflictMarkerDiff(relativePath, *content);
}

VoidResult Service::stage(const QString& root, const QString& path) const {
    // `--` so a path like "-f" cannot be read as a flag.
    const QStringList args{"add", "--", path};
    const ProcessResult r = exec(root, args);
    return r.succeeded() ? succeeded() : VoidResult::failure(failureOf(args, r));
}

VoidResult Service::unstage(const QString& root, const QString& path) const {
    // A repository with no commits has no HEAD to reset to; removing the path
    // from the index is the same thing there.
    const QStringList args = hasHead(root) ? QStringList{"reset", "-q", "HEAD", "--", path}
                                           : QStringList{"rm", "--cached", "-r", "-q", "--", path};
    const ProcessResult r = exec(root, args);
    return r.succeeded() ? succeeded() : VoidResult::failure(failureOf(args, r));
}

VoidResult Service::stageAll(const QString& root) const {
    const QStringList args{"add", "-A"};
    const ProcessResult r = exec(root, args);
    return r.succeeded() ? succeeded() : VoidResult::failure(failureOf(args, r));
}

VoidResult Service::unstageAll(const QString& root) const {
    const QStringList args = hasHead(root) ? QStringList{"reset", "-q", "HEAD"}
                                           : QStringList{"rm", "--cached", "-r", "-q", "--", "."};
    const ProcessResult r = exec(root, args);
    return r.succeeded() ? succeeded() : VoidResult::failure(failureOf(args, r));
}

VoidResult Service::discard(const QString& root, const StatusEntry& entry) const {
    QStringList command;
    QStringList followUp;  // runs after `command` succeeds, for a rename
    if (entry.unstagedStatus() == FileStatus::Untracked) {
        // `git clean -fd` deletes untracked files and directories but leaves
        // nested repositories alone (removing those needs -ff), unlike a
        // blind recursive delete. The trailing-slash path works as an argument.
        command = {"clean", "-fd", "--", entry.path};
    } else if (entry.stagedStatus() == FileStatus::Added) {
        // A staged new file is not in HEAD, so there is nothing to restore:
        // discarding it means unstaging and deleting it.
        command = {"rm", "-f", "--", entry.path};
    } else if ((entry.stagedStatus() == FileStatus::Renamed || entry.stagedStatus() == FileStatus::Copied)
               && !entry.originalPath.isEmpty()) {
        // The destination is not in HEAD either; a rename then gets its source
        // back from HEAD, while a copy's source was never touched.
        command = {"rm", "-f", "--", entry.path};
        if (entry.stagedStatus() == FileStatus::Renamed) followUp = {"checkout", "HEAD", "--", entry.originalPath};
    } else if (entry.isStaged()) {
        // Restores from HEAD, dropping staged and unstaged changes alike.
        command = {"checkout", "HEAD", "--", entry.path};
    } else {
        // Restores from the index, dropping only the unstaged changes.
        command = {"checkout", "--", entry.path};
    }
    RunOptions o;
    if (!followUp.isEmpty()) o.next << followUp;
    const ProcessResult first = m_runner(root, command, o);
    if (!first.succeeded()) return VoidResult::failure(failureOf(command, first));
    if (followUp.isEmpty()) return succeeded();
    const ProcessResult second = exec(root, followUp);
    return second.succeeded() ? succeeded() : VoidResult::failure(failureOf(followUp, second));
}

Result<QString> Service::userOperation(const QString& root, const QStringList& args) const {
    return userOperationResult(args, exec(root, args, kUserOperationTimeoutMs));
}

Result<QString> Service::userOperationResult(const QStringList& args, const ProcessResult& r) {
    if (!r.succeeded()) return Result<QString>::failure(failureOf(args, r));
    // Pull and push report progress and summaries on stderr.
    QString text = r.out().trimmed();
    const QString err = r.err().trimmed();
    if (!err.isEmpty()) text += (text.isEmpty() ? QString() : QStringLiteral("\n")) + err;
    return Result<QString>::success(text);
}

QString Service::nothingStagedMessage() {
    return QStringLiteral("No files are staged. Stage the files you want to include, then commit again.");
}

Result<QString> Service::commit(const QString& root, const QString& message) const {
    if (message.trimmed().isEmpty()) return Result<QString>::failure(Error::invalid(QStringLiteral("Commit message cannot be empty")));
    const QStringList args{"commit", "-m", message};
    const ProcessResult r = exec(root, args, kUserOperationTimeoutMs);
    // git's two wordings for changes that exist but aren't staged.
    if (!r.succeeded() && (r.out().contains(QLatin1String("no changes added to commit"))
                           || r.out().contains(QLatin1String("nothing added to commit"))))
        return Result<QString>::failure(Error::invalid(nothingStagedMessage()));
    return userOperationResult(args, r);
}

Result<QString> Service::push(const QString& root) const { return userOperation(root, {"push"}); }

Result<QString> Service::pull(const QString& root) const {
    const QStringList plain{"pull"};
    const ProcessResult config = exec(root, pullConfigArgs(), kDefaultTimeoutMs, false);
    // git config exits 1 when nothing matches. Any other failure (a broken
    // config, a cortlandd too old to allow the query) leaves the choice to git.
    const bool noneSet = config.started && !config.timedOut && config.exitCode == 1;
    if (!config.succeeded() && !noneSet) return userOperation(root, plain);
    // The full ref: --short says "heads/x" when a tag is also called x.
    const ProcessResult head = exec(root, {"symbolic-ref", "--quiet", "HEAD"}, kDefaultTimeoutMs, false);
    const QString prefix = QStringLiteral("refs/heads/");
    QString branch = head.succeeded() ? head.out() : QString();
    if (branch.endsWith('\n')) branch.chop(1);
    branch = branch.startsWith(prefix) ? branch.mid(prefix.size()) : QString();
    if (branch.isEmpty() || pullIsConfigured(config.out(), branch)) return userOperation(root, plain);
    return userOperation(root, {"pull", "--no-rebase"});
}

Result<QString> Service::fetch(const QString& root) const { return userOperation(root, {"fetch"}); }

} // namespace git
