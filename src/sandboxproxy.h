#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <memory>

class AllowedHosts;
namespace cortlandd { class EgressProxy; }

// The way out of one sandbox limited to listed hosts (Sandbox::ListedNetwork):
// a proxy on its own socket, with its own list. cortlandd runs one for each such
// pane; a check run in a pane's sandbox gets another, with the pane's list, so
// it doesn't depend on the pane still being there. Closed when destroyed.
class SandboxProxy {
public:
    // Null, with `error` set, when it can't listen: whatever needed it must not
    // start then.
    static std::unique_ptr<SandboxProxy> open(const QString& socketPath, const QStringList& hosts, QString* error);
    ~SandboxProxy();

    const QString& socketPath() const { return m_path; }
    // Its sandbox has ended: the folder goes too when this does. Otherwise it
    // stays, for the cortlandd that takes over: a running sandbox has it mounted.
    void removeFolderToo() { m_removeFolder = true; }

    // Each host it refuses, and each time a listed one has sent something
    // (EgressProxy::onRefused, onReceived).
    void watch(std::function<void(const QString& host, quint16 port)> refused, std::function<void()> received = {});

    // For tests, which have no internet to reach. Null restores the real one.
    using Make = std::function<std::unique_ptr<cortlandd::EgressProxy>(const AllowedHosts&)>;
    static void setMakeForTest(Make make);

private:
    SandboxProxy() = default;
    std::unique_ptr<cortlandd::EgressProxy> m_proxy;
    QString m_path;
    bool m_removeFolder = false;
};
