#pragma once

#include <QObject>
#include <QProcess>
#include <QStringList>
#include <QTimer>

// The local Ollama's installed text models, for the model pickers in
// Preferences → Agents. `ollama list` runs in the background, so opening the
// dialog never waits on a slow or stopped Ollama server.
class OllamaModels : public QObject {
    Q_OBJECT
    // Installed models that can write text, in `ollama list` order.
    Q_PROPERTY(QStringList models READ models NOTIFY changed)
    // Whether the ollama binary is here at all.
    Q_PROPERTY(bool available READ available NOTIFY changed)

public:
    explicit OllamaModels(QObject* parent = nullptr);

    QStringList models() const { return m_models; }
    bool available() const { return m_available; }

    // Asks `ollama list` again; a no-op while a listing is still running.
    Q_INVOKABLE void refresh();

    // Model names from `ollama list` output, without embedding models, which
    // can't write a title or a commit message.
    static QStringList textModels(const QString& listOutput);

signals:
    void changed();

private:
    QProcess m_process;
    QTimer m_timeout;
    QStringList m_models;
    bool m_available = false;
};
