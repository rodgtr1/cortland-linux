#include "ollamamodels.h"

#include "sessionrecall.h"

namespace {
constexpr int kTimeoutMs = 5000;
}

OllamaModels::OllamaModels(QObject* parent) : QObject(parent) {
    m_process.setStandardInputFile(QProcess::nullDevice());
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, &m_process, &QProcess::kill);
    connect(&m_process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_timeout.stop();
        const QStringList found = status == QProcess::NormalExit && code == 0
                                      ? textModels(QString::fromUtf8(m_process.readAllStandardOutput()))
                                      : QStringList{};
        if (found != m_models) {
            m_models = found;
            emit changed();
        }
    });
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart && !m_models.isEmpty()) {
            m_models.clear();
            emit changed();
        }
    });
    refresh();
}

void OllamaModels::refresh() {
    if (m_process.state() != QProcess::NotRunning) return;
    const QString binary = sessionrecall::Titler::findOllama();
    const bool available = !binary.isEmpty();
    if (available != m_available || (!available && !m_models.isEmpty())) {
        m_available = available;
        if (!available) m_models.clear();
        emit changed();
    }
    if (!available) return;
    m_process.start(binary, {QStringLiteral("list")});
    m_timeout.start(kTimeoutMs);
}

QStringList OllamaModels::textModels(const QString& listOutput) {
    QStringList out;
    for (const QString& name : sessionrecall::Titler::parseModelList(listOutput))
        if (!name.contains(QStringLiteral("embed"), Qt::CaseInsensitive)) out << name;
    return out;
}
