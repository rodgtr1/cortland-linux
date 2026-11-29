#include "formatter.h"

#include <QDir>
#include <QFileInfo>
#include <QMutex>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSet>

namespace formatter {

QList<Tool> tools(const QString& extension) {
    static const QSet<QString> prettier{"js",  "jsx",  "mjs",  "cjs",      "ts",  "tsx", "mts",  "cts",
                                        "json", "jsonc", "json5", "css",    "scss", "less", "html", "htm",
                                        "vue", "md",   "markdown", "mdx", "yaml", "yml", "graphql", "gql"};
    const QString e = extension.toLower();
    if (prettier.contains(e)) return {Tool{"prettier", {"--stdin-filepath", "{file}"}}};
    // The Mac reaches swift-format through xcrun; here it is on PATH.
    if (e == "swift") return {Tool{"swift-format", {"format", "--assume-filename", "{file}", "-"}}};
    // rustfmt on stdin doesn't read the edition from Cargo.toml and defaults
    // to 2015, which rejects `async fn`.
    if (e == "rs") return {Tool{"rustfmt", {"--edition", "2021", "--emit", "stdout"}}};
    if (e == "go") return {Tool{"gofmt", {}}};
    if (e == "py")
        return {Tool{"ruff", {"format", "--stdin-filename", "{file}", "-"}},
                Tool{"black", {"--quiet", "--stdin-filename", "{file}", "-"}}};
    return {};
}

static bool isExecutable(const QString& path) {
    const QFileInfo info(path);
    return info.isFile() && info.isExecutable();
}

QString executable(const Tool& tool, const QString& filePath, const QString& searchPath) {
    // Only from the search path, for every tool: a repository's own
    // node_modules/.bin/prettier is whatever the repository (or a package it
    // installed) put there, and formatting a file must not run it. Relative
    // entries ("." or "bin") are skipped for the same reason.
    Q_UNUSED(filePath);
    for (const QString& entry : searchPath.split(':', Qt::SkipEmptyParts)) {
        if (!QDir::isAbsolutePath(entry)) continue;
        const QString candidate = QDir(entry).filePath(tool.name);
        if (isExecutable(candidate)) return candidate;
    }
    return {};
}

struct RunResult {
    int status = -1;
    bool started = false;
    QString out, err, startError;
};

static RunResult run(const QString& program, const QStringList& args, const QString& input,
                     const QString& searchPath, const QString& directory, int timeoutMs) {
    QProcess p;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // The child gets the search path the lookup used: Prettier's launcher is
    // an `env node` script and needs to find node.
    if (!searchPath.isEmpty()) env.insert("PATH", searchPath);
    p.setProcessEnvironment(env);
    if (!directory.isEmpty()) p.setWorkingDirectory(directory);
    p.start(program, args);
    RunResult r;
    if (!p.waitForStarted(5000)) {
        r.startError = p.errorString();
        return r;
    }
    r.started = true;
    p.write(input.toUtf8());
    p.closeWriteChannel();
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(2000);
        r.err = QStringLiteral("Timed out after %1 seconds.").arg(timeoutMs / 1000);
        return r;
    }
    r.status = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    r.out = QString::fromUtf8(p.readAllStandardOutput());
    if (r.err.isEmpty()) r.err = QString::fromUtf8(p.readAllStandardError());
    return r;
}

Outcome format(const QString& text, const QString& filePath, const QString& searchPath) {
    const QList<Tool> candidates = tools(QFileInfo(filePath).suffix());
    for (const Tool& tool : candidates) {
        const QString exe = executable(tool, filePath, searchPath);
        if (exe.isEmpty()) continue;
        QStringList args;
        for (const QString& a : tool.arguments) args << (a == "{file}" ? filePath : a);
        const RunResult r = run(exe, args, text, searchPath, QFileInfo(filePath).absolutePath(), 15000);
        if (!r.started) return {Outcome::Failed, QString("Could not run %1: %2").arg(tool.name, r.startError), {}};
        if (r.status != 0) {
            const QString message = r.err.trimmed();
            return {Outcome::Failed,
                    message.isEmpty() ? QString("%1 exited with status %2.").arg(tool.name).arg(r.status) : message,
                    {}};
        }
        // Never trade a non-empty buffer for an empty one.
        if (r.out.isEmpty() && !text.isEmpty())
            return {Outcome::Failed, QString("%1 produced no output.").arg(tool.name), {}};
        return {Outcome::Formatted, r.out, {}};
    }
    QStringList names;
    for (const Tool& t : candidates) names << t.name;
    return {Outcome::NoFormatter, {}, names};
}

bool prettierConfigMissing(const QString& filePath, const QString& searchPath) {
    const QList<Tool> t = tools(QFileInfo(filePath).suffix());
    if (t.isEmpty() || t.first().name != "prettier") return false;
    const QString exe = executable(t.first(), filePath, searchPath);
    if (exe.isEmpty()) return false;
    // Prints the config's path and exits 0, or exits non-zero when there is none.
    const RunResult r = run(exe, {"--find-config-path", filePath}, {}, searchPath,
                            QFileInfo(filePath).absolutePath(), 15000);
    return r.started && r.status != 0;
}

QString shellSearchPath() {
    static QMutex mutex;
    static QString cached;
    QMutexLocker lock(&mutex);
    if (!cached.isEmpty()) return cached;
    const QString inherited = qEnvironmentVariable("PATH", "/usr/local/bin:/usr/bin:/bin");
    const QString shell = qEnvironmentVariable("SHELL", "/bin/bash");
    // printenv rather than `echo $PATH`: fish holds PATH as a list.
    const RunResult r = run(shell, {"-ilc", "printenv PATH"}, {}, {}, {}, 5000);
    QString path;
    if (r.status == 0) {
        // Startup files can print; PATH is the last line.
        const QStringList lines = r.out.split('\n', Qt::SkipEmptyParts);
        if (!lines.isEmpty()) path = lines.last().trimmed();
    }
    cached = path.contains('/') ? path : inherited;
    return cached;
}

MinimalEdit minimalEdit(const QString& oldText, const QString& newText) {
    const int limit = int(std::min(oldText.size(), newText.size()));
    int prefix = 0;
    while (prefix < limit && oldText[prefix] == newText[prefix]) ++prefix;
    // Never cut between the halves of a surrogate pair.
    if (prefix > 0 && oldText[prefix - 1].isHighSurrogate()) --prefix;
    int suffix = 0;
    while (suffix < limit - prefix && oldText[oldText.size() - 1 - suffix] == newText[newText.size() - 1 - suffix])
        ++suffix;
    if (suffix > 0 && oldText[oldText.size() - suffix].isLowSurrogate()) --suffix;
    return {prefix, int(oldText.size()) - prefix - suffix, newText.mid(prefix, newText.size() - prefix - suffix)};
}

int caretAfter(const MinimalEdit& edit, int caret) {
    const int replaced = int(edit.replacement.size());
    if (caret <= edit.start) return caret;
    if (caret >= edit.start + edit.length) return caret + replaced - edit.length;
    return edit.start + std::min(caret - edit.start, replaced);
}

} // namespace formatter
