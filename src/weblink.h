#pragma once

#include "sandbox.h"

#include <QString>
#include <QUrl>

#include <optional>

// The links a program in a pane may ask Cortland to open in the person's
// browser (`open_url`, docs/protocol.md §13.10). cortlandd decides with this, and
// the window that opens the link decides again.
namespace weblink {

constexpr int kMaxBytes = 8192;

QString notAWebLink();
QString noWindow();
QString cantOpen(const QString& why);
QString remoteWindow(const QString& host);

// `text` as a link, nullopt when it isn't one Cortland opens. Open what this
// gives, never `text` again: then the browser goes to the host that was checked.
std::optional<QUrl> parse(const QString& text);

struct Decision {
    QUrl url;
    QString error;  // empty when `url` may be opened
};
// Whether `text` may be opened for a caller. `restricted`: it's on the sandbox
// socket or in a sandboxed pane. `caller` is then that pane's own sandbox,
// nullopt when it can't be found. A link can carry data out, so a pane's go
// only where its own network does.
Decision decide(const QString& text, bool restricted, const std::optional<Sandbox::Confinement>& caller);

} // namespace weblink
