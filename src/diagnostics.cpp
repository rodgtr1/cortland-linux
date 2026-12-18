#include "diagnostics.h"

#include "daemonprotocol.h"
#include "portableruntime.h"

#include <QClipboard>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QtConcurrent/QtConcurrentRun>

Diagnostics::Diagnostics(const doctor::Options& options, QObject* parent)
    : QObject(parent), m_options(options),
      m_installKind(installKindFor(portableruntime::active(), options.appDirectory.isEmpty()
                                                                  ? QCoreApplication::applicationDirPath()
                                                                  : options.appDirectory)) {
    connect(&m_watcher, &QFutureWatcher<QList<doctor::Check>>::finished, this, &Diagnostics::finished);
}

// A run still going finishes on its own thread: it holds a copy of the
// options and nothing of this object.
Diagnostics::~Diagnostics() = default;

QString Diagnostics::version() const { return QString::fromLatin1(doctor::kAppVersion); }

QString Diagnostics::buildId() const { return doctor::safeBuildId(cortlandd::buildId()); }

QString Diagnostics::installKindFor(bool portable, const QString& appDirectory) {
    return doctor::installKind(portable, appDirectory);
}

QString Diagnostics::observedRenderer(QObject* window) {
    auto* quick = qobject_cast<QQuickWindow*>(window);
    if (!quick) return {};
    QSGRendererInterface* ri = quick->rendererInterface();
    if (!ri) return {};
    switch (ri->graphicsApi()) {
    case QSGRendererInterface::Software: return QStringLiteral("software");
    case QSGRendererInterface::OpenVG: return QStringLiteral("openvg");
    case QSGRendererInterface::OpenGL: return QStringLiteral("opengl");
    case QSGRendererInterface::Direct3D11: return QStringLiteral("direct3d11");
    case QSGRendererInterface::Direct3D12: return QStringLiteral("direct3d12");
    case QSGRendererInterface::Vulkan: return QStringLiteral("vulkan");
    case QSGRendererInterface::Metal: return QStringLiteral("metal");
    case QSGRendererInterface::Null: return QStringLiteral("null");
    default: return {};
    }
}

QList<doctor::Check> Diagnostics::withRenderer(QList<doctor::Check> checks, const QString& renderer) {
    if (renderer.isEmpty()) return checks;
    for (doctor::Check& c : checks) {
        if (c.id != QLatin1String("display.renderer")) continue;
        c.status = doctor::Status::Ok;
        c.detail = QStringLiteral("%1 (in use by this window)").arg(doctor::safeToken(renderer));
        c.remedy.clear();
    }
    return checks;
}

void Diagnostics::refresh(QObject* window) {
    const QString seen = observedRenderer(window);
    if (!seen.isEmpty()) m_renderer = seen;
    if (m_running) return;
    m_running = true;
    emit changed();
    const doctor::Options options = m_options;
    m_watcher.setFuture(QtConcurrent::run([options] { return doctor::run(options); }));
}

void Diagnostics::finished() {
    const QList<doctor::Check> checks = withRenderer(m_watcher.result(), m_renderer);
    m_report = doctor::format(checks);
    m_checks.clear();
    for (const doctor::Check& c : checks)
        m_checks << QVariantMap{{"label", c.label},
                                {"status", doctor::statusName(c.status)},
                                {"detail", c.detail},
                                {"remedy", c.remedy}};
    m_failures = 0;
    m_warnings = 0;
    for (const doctor::Check& c : checks) {
        if (c.status == doctor::Status::Fail) ++m_failures;
        if (c.status == doctor::Status::Warn) ++m_warnings;
    }
    m_running = false;
    emit changed();
}

bool Diagnostics::copy() {
    if (m_report.isEmpty()) return false;
    QClipboard* clipboard = QGuiApplication::clipboard();
    if (!clipboard) return false;
    clipboard->setText(m_report);
    if (clipboard->text() != m_report) return false;
    ++m_copies;
    emit copied();
    return true;
}
