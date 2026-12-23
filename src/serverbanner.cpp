#include "serverbanner.h"

#include "streamscanner.h"

#include <QRegularExpression>

QString ServerBannerDetector::feed(const QString& chunk) {
    // Runs on all output: most of it stops here.
    if (!chunk.contains(QLatin1String("http"), Qt::CaseInsensitive) &&
        !chunk.contains(QLatin1String("listening on"), Qt::CaseInsensitive))
        return {};
    const QString url = urlIn(StreamScanner::stripOsc(StreamScanner::stripCsi(chunk)));
    if (url.isEmpty() || url == m_last) return {};
    m_last = url;
    return url;
}

QString ServerBannerDetector::urlIn(const QString& text) {
    // The host ends there: not localhost.example.com.
    static const QRegularExpression address(
        QStringLiteral(R"((https?)://(?:localhost|127\.0\.0\.1|0\.0\.0\.0)(?![\w-]|\.\w)(:\d{1,5}(?!\d))?(/[^\s\p{C}"'`<>()\[\]{}]*)?)"),
        QRegularExpression::CaseInsensitiveOption);
    if (const auto m = address.match(text); m.hasMatch()) {
        QString path = m.captured(3);
        // The sentence's punctuation, not the URL's.
        while (!path.isEmpty() && QStringLiteral(".,;:!?").contains(path.back())) path.chop(1);
        return m.captured(1).toLower() + QStringLiteral("://localhost") + m.captured(2) + path;
    }
    // A whole number: not the start of an address (listening on 127.0.0.1:80).
    static const QRegularExpression listening(QStringLiteral(R"(listening on (?:port )?(\d{2,5})(?!\d|[.:]\d))"),
                                              QRegularExpression::CaseInsensitiveOption);
    if (const auto m = listening.match(text); m.hasMatch()) {
        const int port = m.captured(1).toInt();
        if (port >= 80 && port <= 65535) return QStringLiteral("http://localhost:%1/").arg(port);
    }
    return {};
}

QString ServerBannerDetector::label(const QString& url) {
    QString s = url.section(QStringLiteral("://"), 1);
    if (s.count(QLatin1Char('/')) == 1 && s.endsWith(QLatin1Char('/'))) s.chop(1);
    return s;
}
