#include "searchcore.h"

#include <QCollator>
#include <QCoreApplication>
#include <QDir>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QStandardPaths>

#include <algorithm>

namespace search {

namespace {

// Very long lines (minified code) are cut to a window around the match, so
// a row never lays out a megabyte of text.
constexpr int kContextBefore = 40;
constexpr int kMaxText = 240;

Match finish(QString path, int line, QString text, int start, int length) {
    while (!text.isEmpty() && text.back().isSpace()) text.chop(1);
    int lead = 0;
    while (lead < text.size() && text[lead].isSpace()) ++lead;
    text.remove(0, lead);
    start = std::max(0, start - lead);
    if (text.size() > kMaxText) {
        const int from = std::max(0, start - kContextBefore);
        text = (from > 0 ? QStringLiteral("…") : QString()) + text.mid(from, kMaxText);
        start = start - from + (from > 0 ? 1 : 0);
    }
    length = std::max(0, std::min(length, int(text.size()) - start));
    return {std::move(path), line, start, length, std::move(text)};
}

}  // namespace

BroadRootKind broadRootKind(const QString& path, const QString& homePath) {
    const QString clean = QDir::cleanPath(path);
    if (!homePath.isEmpty() && clean == QDir::cleanPath(homePath)) return BroadRootKind::Home;
    if (clean == QLatin1String("/")) return BroadRootKind::Other;
    return BroadRootKind::None;
}

bool isBroadRoot(const QString& path, const QString& homePath) {
    return broadRootKind(path, homePath) != BroadRootKind::None;
}

QString broadRootMessage(BroadRootKind kind, const QString& hostName) {
    if (hostName.isEmpty()) {
        return QCoreApplication::translate("SearchModel", "Install ripgrep to search this folder");
    }
    if (kind == BroadRootKind::Home) {
        return QCoreApplication::translate("SearchModel", "Install ripgrep on %1 to search your home folder").arg(hostName);
    }
    return QCoreApplication::translate("SearchModel", "Install ripgrep on %1 to search this folder").arg(hostName);
}

CommandSpec buildCommand(const QString& directory, const QString& query, const QString& programOverride,
                         bool programOverrideIsRipgrep, const QString& homePath) {
    CommandSpec spec;
    QString program = programOverride;
    bool ripgrep = programOverrideIsRipgrep;
    if (program.isEmpty()) {
        program = QStandardPaths::findExecutable(QStringLiteral("rg"));
        ripgrep = !program.isEmpty();
        if (!ripgrep) program = QStandardPaths::findExecutable(QStringLiteral("grep"));
    }
    if (program.isEmpty()) {
        spec.error = QCoreApplication::translate("SearchModel", "Search failed: grep not found");
        return spec;
    }
    // grep has no ignore files, so the home folder would take forever.
    if (!ripgrep) {
        const BroadRootKind br = broadRootKind(directory, homePath);
        if (br != BroadRootKind::None) {
            spec.broadRoot = br;
            spec.error = broadRootMessage(br);
            return spec;
        }
    }

    QStringList args;
    if (ripgrep) {
        args << QStringLiteral("--json") << QStringLiteral("--line-number") << QStringLiteral("--column")
             << QStringLiteral("--fixed-strings") << QStringLiteral("--max-count") << QStringLiteral("10")
             << QStringLiteral("--max-filesize") << QStringLiteral("2M") << QStringLiteral("--") << query << directory;
    } else {
        // -r, not -R: a symlinked directory isn't followed (a loop, or a
        // link out of the folder), as ripgrep doesn't by default.
        args << QStringLiteral("-r") << QStringLiteral("-n") << QStringLiteral("-I") << QStringLiteral("-F")
             << QStringLiteral("-Z") << QStringLiteral("-m") << QStringLiteral("1000")
             << QStringLiteral("--exclude-dir=.git") << QStringLiteral("--exclude-dir=node_modules")
             << QStringLiteral("--exclude-dir=.build") << QStringLiteral("--exclude-dir=target")
             << QStringLiteral("--") << query << directory;
    }
    spec.program = program;
    spec.args = args;
    spec.ripgrep = ripgrep;
    return spec;
}

std::optional<Match> parseRipgrepLine(const QByteArray& line) {
    if (!line.contains("\"type\":\"match\"")) return std::nullopt;
    const QJsonObject root = QJsonDocument::fromJson(line).object();
    if (root.value(QStringLiteral("type")).toString() != QLatin1String("match")) return std::nullopt;
    const QJsonObject data = root.value(QStringLiteral("data")).toObject();
    // Paths and lines that aren't UTF-8 come as base64 "bytes"; skipped.
    const QString path = data.value(QStringLiteral("path")).toObject().value(QStringLiteral("text")).toString();
    const QString text = data.value(QStringLiteral("lines")).toObject().value(QStringLiteral("text")).toString();
    const int lineNumber = data.value(QStringLiteral("line_number")).toInt();
    if (path.isEmpty() || lineNumber <= 0) return std::nullopt;
    // Submatch offsets are bytes into the line's UTF-8.
    int start = 0, length = 0;
    const QJsonArray subs = data.value(QStringLiteral("submatches")).toArray();
    if (!subs.isEmpty()) {
        const QJsonObject first = subs.first().toObject();
        const QByteArray utf8 = text.toUtf8();
        const int from = std::clamp(first.value(QStringLiteral("start")).toInt(), 0, int(utf8.size()));
        const int to = std::clamp(first.value(QStringLiteral("end")).toInt(), from, int(utf8.size()));
        start = int(QString::fromUtf8(utf8.left(from)).size());
        length = int(QString::fromUtf8(utf8.mid(from, to - from)).size());
    }
    return finish(path, lineNumber, text, start, length);
}

std::optional<Match> parseGrepLine(const QByteArray& line, const QString& query) {
    // `grep -Z` ends the file name with a NUL, so a ':' in it is harmless.
    const int nul = line.indexOf('\0');
    if (nul <= 0) return std::nullopt;
    const int colon = line.indexOf(':', nul + 1);
    if (colon < 0) return std::nullopt;
    bool ok = false;
    const int number = line.mid(nul + 1, colon - nul - 1).toInt(&ok);
    if (!ok || number <= 0) return std::nullopt;
    const QString text = QString::fromUtf8(line.mid(colon + 1));
    const int start = std::max(0, int(text.indexOf(query)));
    return finish(QString::fromUtf8(line.left(nul)), number, text, start, int(query.size()));
}

QVector<FileResult> group(const QVector<Match>& matches) {
    QVector<FileResult> files;
    QHash<QString, int> at;
    for (const Match& m : matches) {
        auto it = at.constFind(m.path);
        if (it == at.constEnd()) {
            it = at.insert(m.path, int(files.size()));
            files.push_back({m.path, {}});
        }
        files[*it].matches.push_back(m);
    }
    // The C locale (LANG unset, as in containers) makes QCollator ignore
    // numeric mode, so b10 would sort before b2; collate as English there.
    const QLocale system = QLocale::system();
    QCollator collator(system.language() == QLocale::C ? QLocale(QLocale::English) : system);
    collator.setNumericMode(true);
    collator.setCaseSensitivity(Qt::CaseInsensitive);
    std::sort(files.begin(), files.end(),
              [&](const FileResult& a, const FileResult& b) { return collator.compare(a.path, b.path) < 0; });
    for (FileResult& f : files)
        std::stable_sort(f.matches.begin(), f.matches.end(), [](const Match& a, const Match& b) {
            return a.line != b.line ? a.line < b.line : a.start < b.start;
        });
    return files;
}

QString summary(int fileCount, int matchCount, Outcome outcome) {
    const auto tr = [](const char* s) { return QCoreApplication::translate("SearchModel", s); };
    const QString files = fileCount == 1 ? tr("1 file") : tr("%1 files").arg(fileCount);
    const QString matches = matchCount == 1 ? tr("1 match") : tr("%1 matches").arg(matchCount);
    const int seconds = kTimeoutMs / 1000;
    switch (outcome) {
    case Outcome::Failed: return tr("Search failed");
    case Outcome::Complete: return matchCount > 0 ? files + QStringLiteral(", ") + matches : tr("No results");
    case Outcome::CappedAtLimit: return tr("%1, first %2 (limit reached)").arg(files, matches);
    case Outcome::StoppedByTimeout:
        return matchCount > 0 ? tr("Stopped after %1s: %2, %3 so far").arg(seconds).arg(files, matches)
                              : tr("Stopped after %1s: no matches yet").arg(seconds);
    }
    return {};
}

}  // namespace search
