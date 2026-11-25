#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>
#include <functional>
#include <optional>

// The cortland-mcp tool catalog: the same tools, descriptions, and input
// schemas as the macOS server, each turning MCP arguments into a control-
// socket request and the reply into text. Kept apart from the stdio loop so
// it can be tested without a running Cortland.
namespace mcp {

struct ToolError {
    QString message;
};

struct Tool {
    QString name;
    QString description;
    QJsonObject inputSchema;
    // The socket request for these arguments; throws ToolError on bad ones.
    std::function<QJsonObject(const QJsonObject& args)> buildRequest;
    // Text for a successful reply's `result` (which may be empty).
    std::function<QString(const QJsonObject& result)> render;
    // Set for tools that consume the event stream instead of one reply.
    std::function<QString(const QJsonObject& args)> execute;
};

QList<Tool> tools();
QString prettyJson(const QJsonValue& value);

} // namespace mcp
