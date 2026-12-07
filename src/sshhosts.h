#pragma once

#include <QString>
#include <QVector>

#include <functional>

// The connectable hosts in ~/.ssh/config, for `cortland --remote` and the
// palette's Connect to Remote Host. `Include` lines are followed (a config.d
// folder is common).
namespace sshhosts {

struct Host {
    QString alias;
    QString hostName;  // HostName, when set
    QString user;      // User, when set
    bool operator==(const Host&) const = default;
};

// The hosts in one config's text, in order, without wildcard (`*`, `?`) or
// negated (`!`) patterns. Includes are resolved through `readInclude`,
// which gets each Include argument and returns the texts it names.
QVector<Host> parse(const QString& text,
                    const std::function<QStringList(const QString& pattern)>& readInclude = {}, int depth = 0);
// Whether `alias` can go into a shell command as is: letters, digits, `.`,
// `-`, `_`, not starting with `-` (ssh would read it as an option).
bool isPlausibleHost(const QString& alias);
// ~/.ssh/config and what it includes (relative includes resolve in ~/.ssh).
QVector<Host> load(const QString& home);

}  // namespace sshhosts
