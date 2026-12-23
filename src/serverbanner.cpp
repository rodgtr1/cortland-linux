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
    // Both patterns are the Mac app's, as they are there.
    static const QRegularExpression address(QStringLiteral(
        R"(https?://(?:localhost|127\.0\.0\.1|0\.0\.0\.0)(?::\d{2,5})?(?:/[A-Za-z0-9_\-./?#=&%]*)?)"));
    if (const auto m = address.match(text); m.hasMatch())
        return m.captured()
            .replace(QLatin1String("0.0.0.0"), QLatin1String("localhost"))
            .replace(QLatin1String("127.0.0.1"), QLatin1String("localhost"));
    static const QRegularExpression listening(
        QStringLiteral(R"((?i)listening on (?:port )?(?:[a-z.*]*:)?(\d{2,5})\b)"));
    if (const auto m = listening.match(text); m.hasMatch())
        if (const int port = m.captured(1).toInt(); port >= 80) return QStringLiteral("http://localhost:%1/").arg(port);
    return {};
}

QString ServerBannerDetector::label(const QString& url) {
    return url.section(QLatin1Char('/'), 2, 2);
}
