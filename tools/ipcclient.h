#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <functional>
#include <optional>

// Client side of Cortland's control socket (docs/protocol.md §1.5), shared by
// the command-line helpers. One request per connection.
namespace ipc {

// $CORTLAND_SOCKET_PATH if set, else ~/.config/cortland/cortland.sock.
QString socketPath();

// Sends a request and reads the reply (up to the first newline). Empty when
// Cortland isn't running or didn't answer. Has no timeout: the server bounds
// every wait, and a hook's own timeout bounds the rest.
std::optional<QJsonObject> send(const QJsonObject& request);

// Sends a request without reading the reply. False if it couldn't be sent.
bool sendFireAndForget(const QJsonObject& request);

// Sends a request, keeps the connection open, and hands every line to
// `onLine` until the server closes. False if the connection failed.
bool stream(const QJsonObject& request, const std::function<void(const QByteArray&)>& onLine);

// When Cortland refused a request for not knowing its action ("Unknown
// command: queue_resume") and the Cortland running (`runningBuild`, from
// ping; empty from one too old to say) isn't the build of this client
// (`ownBuild`): what to tell the person instead, that the running Cortland is
// older and needs a restart. Empty otherwise, and the error stands.
QString staleServerError(const QString& error, const QString& runningBuild, const QString& ownBuild);

enum class WaitOutcome { Matched, TimedOut, Disconnected };
// Like stream(), but returns once `match` accepts a line or `timeoutMs` passes,
// connecting and writing the request included.
WaitOutcome waitForLine(const QJsonObject& request, int timeoutMs,
                        const std::function<bool(const QByteArray&)>& match);

} // namespace ipc
