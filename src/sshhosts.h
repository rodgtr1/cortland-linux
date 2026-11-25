#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVector>

#include <functional>

// The Hosts sidebar, as on the Mac (HostsPanelViewController): the
// connectable hosts in ~/.ssh/config, each opening `ssh <alias>` in a new
// tab. Linux additions: `Include` lines are followed (a config.d folder is
// common), and each host shows the user@hostname it reaches.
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

class SshHosts : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    // [{alias, detail, command}] for the panel.
    Q_INVOKABLE QVariantList list() const;
};
