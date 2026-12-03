#pragma once

#include <QByteArray>
#include <QDir>
#include <QString>
#include <QStringList>
#include <QVector>

#include <optional>

namespace search {

struct Match {
    QString path;
    int line = 0;
    // Where the match starts in `text`, in characters, and its length.
    int start = 0;
    int length = 0;
    QString text;
};

struct FileResult {
    QString path;
    QVector<Match> matches;
};

enum class Outcome { Complete, CappedAtLimit, StoppedByTimeout, Failed };

constexpr int kMaxResults = 1000;
constexpr int kTimeoutMs = 8000;
constexpr int kDebounceMs = 200;

enum class BroadRootKind { None, Home, Other };

struct CommandSpec {
    QString program;
    QStringList args;
    bool ripgrep = true;
    BroadRootKind broadRoot = BroadRootKind::None;
    // Non-empty when search cannot be started (e.g. missing grep or broad root without rg).
    QString error;
};

BroadRootKind broadRootKind(const QString& path, const QString& homePath = QDir::homePath());
bool isBroadRoot(const QString& path, const QString& homePath = QDir::homePath());
QString broadRootMessage(BroadRootKind kind, const QString& hostName = {});

// Shared command/argv builder used by both local SearchModel and remote cortlandd.
// Probes `rg` on PATH, falls back to `grep`, and applies the isBroadRoot guard
// ("Install ripgrep to search this folder") against `homePath`.
CommandSpec buildCommand(const QString& directory, const QString& query, const QString& programOverride = {},
                         bool programOverrideIsRipgrep = true, const QString& homePath = QDir::homePath());

// One line of `rg --json`; nothing unless it is a match.
std::optional<Match> parseRipgrepLine(const QByteArray& line);
// One line of `grep -n` output (`path\0line:text`).
std::optional<Match> parseGrepLine(const QByteArray& line, const QString& query);
// Matches grouped by file, files in path order, matches by line.
QVector<FileResult> group(const QVector<Match>& matches);
// The status line under the field.
QString summary(int fileCount, int matchCount, Outcome outcome);

}  // namespace search
