#pragma once

#include "doctor.h"

#include <QFutureWatcher>
#include <QObject>
#include <QString>
#include <QVariantList>

// Preferences > About: the `cortland doctor` report (doctor.h) inside the
// window, with the build's version and id, and a Copy diagnostics action.
//
// refresh() runs doctor::run() once on a worker thread (each probe there is
// bounded, so a run ends within seconds) and ignores calls while one runs:
// the dialog never blocks and never queues up work. The renderer, which the
// command line can't see, is read from the window when one is given; it is
// mapped to a fixed name, so the report stays an allowlist.
//
// copy() puts `report` on the clipboard, exactly the text the preview shows.
// Nothing is uploaded, installed or written anywhere else.
class Diagnostics : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString version READ version CONSTANT)
    Q_PROPERTY(QString buildId READ buildId CONSTANT)
    // "appimage", "package" (an Arch package in /usr/bin) or "build" (run
    // from a build directory or copied by hand).
    Q_PROPERTY(QString installKind READ installKind CONSTANT)
    Q_PROPERTY(QString renderer READ renderer NOTIFY changed)
    Q_PROPERTY(QString report READ report NOTIFY changed)
    // The same checks as `report`, one map each ({label, status, detail,
    // remedy}; status as statusName gives it), for a table in the window.
    Q_PROPERTY(QVariantList checks READ checks NOTIFY changed)
    Q_PROPERTY(bool running READ running NOTIFY changed)
    Q_PROPERTY(int failures READ failures NOTIFY changed)
    Q_PROPERTY(int warnings READ warnings NOTIFY changed)
    // Bumped on every successful copy, so the view can show "Copied".
    Q_PROPERTY(int copies READ copies NOTIFY copied)

public:
    explicit Diagnostics(const doctor::Options& options = {}, QObject* parent = nullptr);
    ~Diagnostics() override;

    QString version() const;
    QString buildId() const;
    QString installKind() const { return m_installKind; }
    QString renderer() const { return m_renderer; }
    QString report() const { return m_report; }
    QVariantList checks() const { return m_checks; }
    bool running() const { return m_running; }
    int failures() const { return m_failures; }
    int warnings() const { return m_warnings; }
    int copies() const { return m_copies; }

    // Runs the report again unless a run is in progress. `window`, when it is
    // a QQuickWindow with a scene graph, gives the renderer actually in use.
    Q_INVOKABLE void refresh(QObject* window = nullptr);
    // Copies `report`; false when there is nothing to copy yet or the
    // clipboard didn't take it.
    Q_INVOKABLE bool copy();

    // The renderer a QQuickWindow uses, as a fixed name ("opengl", "vulkan",
    // "software", ...); empty when it can't be told yet.
    static QString observedRenderer(QObject* window);
    // The report with the renderer row replaced by what the window shows.
    static QList<doctor::Check> withRenderer(QList<doctor::Check> checks, const QString& renderer);
    static QString installKindFor(bool portable, const QString& appDirectory);

signals:
    void changed();
    void copied();

private:
    void finished();

    doctor::Options m_options;
    QFutureWatcher<QList<doctor::Check>> m_watcher;
    QString m_installKind;
    QString m_renderer;
    QString m_report;
    QVariantList m_checks;
    bool m_running = false;
    int m_failures = 0;
    int m_warnings = 0;
    int m_copies = 0;
};
