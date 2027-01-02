#include "weblink.h"

#include "allowedhosts.h"

#include <algorithm>

namespace weblink {

QString notAWebLink() {
    return QStringLiteral("Only web links can be opened: http or https with a host, no user name or password, no control "
                          "characters, and at most %1 bytes")
        .arg(kMaxBytes);
}

QString noWindow() { return cantOpen(QStringLiteral("Cortland has no window open.")); }

QString cantOpen(const QString& why) { return QStringLiteral("Couldn't open the link: %1").arg(why); }

QString remoteWindow(const QString& host) {
    return QStringLiteral("Not available in remote windows: the link is from a program on %1.").arg(host);
}

std::optional<QUrl> parse(const QString& text) {
    if (text.toUtf8().size() > kMaxBytes) return std::nullopt;
    // C0, DEL and C1.
    if (std::any_of(text.begin(), text.end(), [](QChar c) { return c < u' ' || (c >= u'\x7f' && c <= u'\x9f'); }))
        return std::nullopt;
    const qsizetype separator = text.indexOf(QLatin1String("://"));
    if (separator < 0) return std::nullopt;
    const QString scheme = text.left(separator).toLower();
    if (scheme != QLatin1String("http") && scheme != QLatin1String("https")) return std::nullopt;
    // Browsers read "\" as "/", and skip extra slashes to find a host.
    const auto from = text.begin() + separator + 3;
    const auto to = std::find_if(from, text.end(), [](QChar c) { return c == u'/' || c == u'?' || c == u'#'; });
    if (from == to || std::any_of(from, to, [](QChar c) { return c == u'@' || c == u'\\'; })) return std::nullopt;
    const QUrl url(text, QUrl::StrictMode);
    // QUrl itself refuses a port above 65535.
    if (!url.isValid() || url.host().isEmpty() || !url.userInfo().isEmpty()) return std::nullopt;
    return url;
}

Decision decide(const QString& text, bool restricted, const std::optional<Sandbox::Confinement>& caller) {
    if (restricted && !caller)
        return {{}, QStringLiteral("Not allowed from a sandboxed pane Cortland can't find: open_url")};
    if (restricted && !caller->network) return {{}, QStringLiteral("Not allowed from an offline pane: open_url")};
    const std::optional<QUrl> url = parse(text);
    if (!url) return {{}, notAWebLink()};
    if (restricted && caller->hosts) {
        // As the browser looks it up, and as allow_hosts writes it: in ASCII.
        const QString host = url->host(QUrl::FullyEncoded);
        const int port = url->port(url->scheme() == QLatin1String("http") ? 80 : 443);
        if (!AllowedHosts::parse(*caller->hosts).allows(host, quint16(port)))
            return {{}, QStringLiteral("Not allowed from this pane: its sandbox reaches only the hosts in allow_hosts, and "
                                       "%1:%2 isn't one")
                            .arg(host.contains(u':') && !host.startsWith(u'[') ? u'[' + host + u']' : host)
                            .arg(port)};
    }
    return {*url, {}};
}

} // namespace weblink
