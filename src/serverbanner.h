#pragma once

#include <QString>

// Finds a local dev server starting in a pane's output, ported from the Mac
// app's ServerBannerDetector: an http(s) URL on this machine, or "listening
// on [port] N". One per pane: it remembers the last URL it gave.
class ServerBannerDetector {
public:
    // The URL to offer for a chunk of output, escape codes and all; empty when
    // there is none, or when it is the one given last.
    QString feed(const QString& chunk);

    // The URL in plain text, 127.0.0.1 and 0.0.0.0 written as localhost;
    // empty when there is none.
    static QString urlIn(const QString& text);
    // How the bar names it: "localhost:5173", without the scheme or a lone "/".
    static QString label(const QString& url);

private:
    QString m_last;
};
