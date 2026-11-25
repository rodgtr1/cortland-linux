#include "links.h"

#include <QDir>
#include <QFileInfo>
#include <QStringList>
#include <QUrl>

namespace links {

namespace {

bool isBoundary(QChar c, bool narrow) {
    if (c.isSpace()) return true;
    switch (c.unicode()) {
    case '"': case '\'': case '`': case '(': case ')': case '[': case ']':
    case '{': case '}': case '<': case '>': case '|':
        return true;
    case '=': case ',':
        return narrow;
    }
    return false;
}

QString tokenAround(const QString& text, int offset, bool narrow) {
    if (offset < 0 || offset >= text.size() || isBoundary(text[offset], narrow)) return {};
    int start = offset, end = offset + 1;
    while (start > 0 && !isBoundary(text[start - 1], narrow)) --start;
    while (end < text.size() && !isBoundary(text[end], narrow)) ++end;
    QString token = text.mid(start, end - start);
    // Prose punctuation after a path or link isn't part of it.
    while (!token.isEmpty() && QStringLiteral(".,;:!?").contains(token.back())) token.chop(1);
    // Nor before (`:src/a.c` after a label).
    while (!token.isEmpty() && QStringLiteral(":,;").contains(token.front())) token.remove(0, 1);
    return token;
}

QString resolvedPath(const QString& candidate, const QString& cwd) {
    if (candidate.isEmpty()) return {};
    QString expanded;
    if (candidate == "~" || candidate.startsWith("~/"))
        expanded = QDir::homePath() + candidate.mid(1);
    else if (candidate.startsWith('/'))
        expanded = candidate;
    else if (!cwd.isEmpty())
        expanded = cwd + '/' + candidate;
    else
        return {};
    return QDir::cleanPath(expanded);
}

std::optional<Target> fileTarget(QString candidate, const QString& cwd,
                                 const std::function<bool(const QString&)>& isFile) {
    if (candidate.startsWith("file://", Qt::CaseInsensitive)) {
        // Emitters hand these over unencoded as often as not, so the scheme
        // and host come off by hand.
        const QString after = candidate.mid(7);
        const int slash = after.indexOf('/');
        if (slash < 0) return std::nullopt;
        candidate = QUrl::fromPercentEncoding(after.mid(slash).toUtf8());
    }
    const QString whole = resolvedPath(candidate, cwd);
    if (!whole.isEmpty() && isFile(whole)) return Target{Target::File, whole, 0, 0, {}};

    // At most two trailing `:<digits>` groups: `file.cpp:120:8`.
    QString stem = candidate;
    QList<int> numbers;
    while (numbers.size() < 2) {
        const int colon = stem.lastIndexOf(':');
        if (colon < 0) break;
        const QString tail = stem.mid(colon + 1);
        bool ok = false;
        const int value = tail.toInt(&ok);
        if (tail.isEmpty() || !ok || value < 0) return std::nullopt;
        for (const QChar c : tail)
            if (!c.isDigit()) return std::nullopt;
        stem = stem.left(colon);
        numbers.prepend(value);
        const QString path = resolvedPath(stem, cwd);
        if (!path.isEmpty() && isFile(path))
            return Target{Target::File, path, numbers.value(0), numbers.size() > 1 ? numbers.value(1) : 0, {}};
    }
    return std::nullopt;
}

// A dotted authority (`docs.example.com`, `example.co.uk:8080`) rather than
// a relative path: two or more labels and an alphabetic last one, so
// `src/main.rs` and `build/out.tar.gz` stay paths.
bool looksLikeHostname(QString host) {
    const int colon = host.lastIndexOf(':');
    if (colon >= 0) {
        const QString port = host.mid(colon + 1);
        if (port.isEmpty()) return false;
        for (const QChar c : port)
            if (!c.isDigit()) return false;
        host = host.left(colon);
    }
    const QStringList labels = host.split('.');
    if (labels.size() < 2) return false;
    for (const QString& label : labels) {
        if (label.isEmpty() || label.front() == '-' || label.back() == '-') return false;
        for (const QChar c : label)
            if (c.unicode() > 127 || !(c.isLetterOrNumber() || c == '-')) return false;
    }
    const QString tld = labels.last();
    if (tld.size() < 2 || tld.size() > 24) return false;
    for (const QChar c : tld)
        if (c.unicode() > 127 || !c.isLetter()) return false;
    return true;
}

std::optional<QString> openableUrl(QString candidate) {
    while (!candidate.isEmpty() && QStringLiteral(".,;:!?").contains(candidate.back())) candidate.chop(1);
    if (candidate.isEmpty()) return std::nullopt;
    const QString lower = candidate.toLower();
    if (lower.startsWith("http://") || lower.startsWith("https://")) return candidate;
    // Checked before the hostname test: `host.com:8080/x` would otherwise
    // read as a scheme.
    if (lower.contains("://")) return std::nullopt;
    const int slash = candidate.indexOf('/');
    if (!looksLikeHostname(slash < 0 ? candidate : candidate.left(slash))) return std::nullopt;
    return "https://" + candidate;
}

// A real scheme that isn't ours to interpret (mailto:, ssh://). `file:`
// is refused: a file URL that got this far names nothing on disk.
std::optional<QString> systemSchemeUrl(const QString& raw) {
    const int colon = raw.indexOf(':');
    if (colon <= 0) return std::nullopt;
    const QString scheme = raw.left(colon).toLower();
    if (scheme.front().unicode() > 127 || !scheme.front().isLetter()) return std::nullopt;
    for (const QChar c : scheme)
        if (c.unicode() > 127 || !(c.isLetterOrNumber() || c == '+' || c == '-')) return std::nullopt;
    if (scheme == "file") return std::nullopt;
    const QString rest = raw.mid(colon + 1);
    if (!rest.startsWith("//") && scheme != "mailto" && scheme != "tel") return std::nullopt;
    return raw;
}

}  // namespace

QString tokenAt(const QString& text, int offset) { return tokenAround(text, offset, false); }

std::optional<Target> target(const QString& raw, const QString& cwd,
                             const std::function<bool(const QString&)>& isFile) {
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty()) return std::nullopt;
    if (auto file = fileTarget(trimmed, cwd, isFile)) return file;
    if (auto url = openableUrl(trimmed)) return Target{Target::Url, {}, 0, 0, *url};
    if (auto url = systemSchemeUrl(trimmed)) return Target{Target::Url, {}, 0, 0, *url};
    return std::nullopt;
}

std::optional<Target> targetAt(const QString& text, int offset, const QString& cwd,
                               const std::function<bool(const QString&)>& isFile) {
    QStringList candidates;
    for (const bool narrow : {false, true}) {
        const QString token = tokenAround(text, offset, narrow);
        if (token.isEmpty() || candidates.contains(token)) continue;
        candidates << token;
    }
    // git's diff headers print `a/src/x.c` and `b/src/x.c`.
    for (const QString& c : QStringList(candidates))
        if (c.startsWith("a/") || c.startsWith("b/")) candidates << c.mid(2);
    for (const QString& c : std::as_const(candidates)) {
        auto t = target(c, cwd, isFile);
        // A URL only from the whole token: a narrower piece of a URL is not
        // a link of its own.
        if (t && (t->kind == Target::File || c == candidates.first())) return t;
    }
    return std::nullopt;
}

bool opensWithoutConfirmation(const QString& url) {
    const QString scheme = QUrl(url).scheme().toLower();
    return scheme == "http" || scheme == "https" || scheme == "mailto";
}

bool isRegularFile(const QString& path) {
    const QFileInfo info(path);
    return info.exists() && info.isFile();
}

}  // namespace links
