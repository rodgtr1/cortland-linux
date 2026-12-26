#include "sandboxproxy.h"

#include "daemon/egressproxy.h"
#include "droppaths.h"

#include <QDir>
#include <QFileInfo>

namespace {
SandboxProxy::Make g_make;
}

void SandboxProxy::setMakeForTest(Make make) { g_make = std::move(make); }

std::unique_ptr<SandboxProxy> SandboxProxy::open(const QString& socketPath, const QStringList& hosts, QString* error) {
    // Both folders this user's alone: the one above may be in /tmp.
    const QString folder = QFileInfo(socketPath).path();
    for (const QString& dir : {QFileInfo(folder).path(), folder}) {
        if (droppaths::ensurePrivateDirectory(dir)) continue;
        if (error) *error = QStringLiteral("%1 can't be made, or isn't yours").arg(dir);
        return nullptr;
    }
    const AllowedHosts allowed = AllowedHosts::parse(hosts);
    std::unique_ptr<SandboxProxy> out(new SandboxProxy);
    out->m_path = socketPath;
    out->m_proxy = g_make ? g_make(allowed) : std::make_unique<cortlandd::EgressProxy>(allowed);
    if (!out->m_proxy->listen(socketPath, error)) return nullptr;
    return out;
}

void SandboxProxy::watch(std::function<void(const QString&, quint16)> refused, std::function<void()> received) {
    m_proxy->onRefused = std::move(refused);
    m_proxy->onReceived = std::move(received);
}

SandboxProxy::~SandboxProxy() {
    m_proxy.reset();
    if (m_removeFolder) QDir().rmdir(QFileInfo(m_path).path());
}
