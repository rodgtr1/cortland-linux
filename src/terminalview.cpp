#include "terminalview.h"
#include "workspacebackend.h"

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QCoreApplication>
#include <QStandardPaths>
#include <QMetaMethod>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>

#include "automation.h"
#include "boxdrawing.h"
#include "droppaths.h"
#include "gitbranch.h"
#include "keymap.h"
#include "panelaunch.h"
#include "proofdir.h"
#include "sessionrecall.h"
#include "daemonpty.h"
#include "ptyprocess.h"
#include "sandbox.h"
#include "shellintegration.h"
#include "theme.h"

#include <QBuffer>
#include <QClipboard>
#include <QImage>
#include <QMimeData>
#include <QCursor>
#include <QDir>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSGFlatColorMaterial>
#include <QSGGeometryNode>
#include <QSGTextNode>
#include <QSGVertexColorMaterial>
#include <QTextLayout>
#include <QUrl>
#include <bit>
#include <cmath>
#include <sys/stat.h>
#include <unistd.h>


namespace {

struct Quad {
    QRectF rect;
    QRgb color;
    qreal alpha = 1.0;
};

QSGGeometryNode* newGeometryNode() {
    auto* node = new QSGGeometryNode;
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    node->setGeometry(geometry);
    node->setFlag(QSGNode::OwnsGeometry);
    node->setMaterial(new QSGVertexColorMaterial);
    node->setFlag(QSGNode::OwnsMaterial);
    return node;
}

void fillGeometry(QSGGeometryNode* node, const std::vector<Quad>& quads) {
    QSGGeometry* g = node->geometry();
    g->allocate(int(quads.size() * 6));
    auto* v = g->vertexDataAsColoredPoint2D();
    for (const Quad& q : quads) {
        // The vertex color material expects premultiplied alpha.
        const qreal a = q.alpha;
        const uchar r = uchar(qRed(q.color) * a), gr = uchar(qGreen(q.color) * a),
                    b = uchar(qBlue(q.color) * a), al = uchar(255 * a);
        const float x0 = float(q.rect.left()), y0 = float(q.rect.top());
        const float x1 = float(q.rect.right()), y1 = float(q.rect.bottom());
        v[0].set(x0, y0, r, gr, b, al);
        v[1].set(x1, y0, r, gr, b, al);
        v[2].set(x0, y1, r, gr, b, al);
        v[3].set(x1, y0, r, gr, b, al);
        v[4].set(x1, y1, r, gr, b, al);
        v[5].set(x0, y1, r, gr, b, al);
        v += 6;
    }
    node->markDirty(QSGNode::DirtyGeometry);
}

// The scene-graph state of one view, owned by the scene graph so it is freed
// with it on the render thread.
class RootNode : public QSGNode {
public:
    struct Row {
        QSGTextNode* node = nullptr;
        quint64 key = 0;
    };
    // Back to front: cell backgrounds, a focused block cursor, text, glyph
    // decorations, the other cursors (and the cursor cell's decorations), the
    // inactive-pane dimming. The cursor has nodes of its own so a blink
    // redraws a quad or two, not the whole grid.
    QSGGeometryNode* background = nullptr;
    QSGGeometryNode* cursorBack = nullptr;
    QSGNode* text = nullptr;
    QSGGeometryNode* foreground = nullptr;
    QSGGeometryNode* cursorFront = nullptr;
    QSGGeometryNode* dim = nullptr;
    QSGTextNode* preedit = nullptr;
    std::vector<Row> rows;
    // What the background and foreground geometry were built from.
    quint64 gridKey = 0;
    bool dimmed = false;
};

quint64 mix(quint64 h, quint64 v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

// True for text that should draw as emoji: anything in the emoji blocks, or a
// sequence joined by ZWJ, a variation selector, skin tones, or flag letters.
bool isEmoji(const QString& text) {
    for (char32_t cp : text.toUcs4()) {
        if (cp == 0x200D || cp == 0xFE0F) return true;
        if (cp >= 0x1F000 && cp <= 0x1FAFF) return true;
        if (cp >= 0x2600 && cp <= 0x27BF && text.size() > 1) return true;
    }
    return false;
}

// Local files on a clipboard or drag, in order. Only files: a drag out of
// a browser also carries its page's http address, which isn't a path.
QStringList localFiles(const QMimeData* md) {
    QStringList out;
    if (!md || !md->hasUrls()) return out;
    for (const QUrl& u : md->urls())
        if (u.isLocalFile()) out << u.toLocalFile();
    return out;
}

// The image on a clipboard or drag as PNG bytes: the PNG itself when one
// is offered, else whatever image Qt can decode, re-encoded.
QByteArray pngFrom(const QMimeData* md) {
    if (!md) return {};
    if (md->hasFormat("image/png")) return md->data("image/png");
    if (!md->hasImage()) return {};
    const QImage image = qvariant_cast<QImage>(md->imageData());
    if (image.isNull()) return {};
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return png;
}

} // namespace

TerminalView::TerminalView(QQuickItem* parent) : QQuickItem(parent) {
    setFlag(ItemHasContents, true);
    setFlag(ItemAcceptsInputMethod, true);
    setFlag(ItemIsFocusScope, true);
    setAcceptedMouseButtons(Qt::AllButtons);
    setAcceptHoverEvents(true);
    setFlag(ItemAcceptsDrops, true);
    setActiveFocusOnTab(false);
    setCursor(Qt::IBeamCursor);

    m_font = QFont(QStringLiteral("monospace"));
    m_font.setStyleHint(QFont::Monospace);
    m_font.setFixedPitch(true);
    m_font.setPointSizeF(m_baseFontSize);
    m_font.setKerning(false);

    m_outputFrameTimer.setSingleShot(true);
    m_outputFrameTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_outputFrameTimer, &QTimer::timeout, this, [this] { if (m_frameDirty) polish(); });
    m_fallbackStartTimer.setSingleShot(true);
    connect(&m_fallbackStartTimer, &QTimer::timeout, this, &TerminalView::startAtFallbackSize);
    m_serverTimer.setSingleShot(true);
    m_serverTimer.setInterval(20000);
    m_serverTimer.setObjectName(QStringLiteral("serverTimer"));
    connect(&m_serverTimer, &QTimer::timeout, this, &TerminalView::dismissServer);
    m_blinkTimer.setInterval(600);
    connect(&m_blinkTimer, &QTimer::timeout, this, [this] {
        m_blinkOn = !m_blinkOn;
        update();
    });

    m_core = new TerminalCore(m_cols, m_rows, this);
    m_core->setPalette(TerminalPalette{});
    // The setters skip a value they already hold, so start the engine on
    // the view's defaults.
    m_core->setDefaultCursor(m_cursorShape, m_cursorBlinkEnabled);

    m_agent = new AgentStateDetector(this);
    m_agent->setScreenReader([this] { return readVisible(); });
    connect(m_agent, &AgentStateDetector::stateChanged, this, &TerminalView::agentStateChanged);

    connect(m_core, &TerminalCore::writeToPty, this, [this](const QByteArray& d) {
        if (m_pty && !m_pty->isReplaying()) m_pty->write(d);
    });
    connect(m_core, &TerminalCore::titleChanged, this, [this](const QString& t) {
        if (t == m_title) return;
        m_title = t;
        emit titleChanged();
    });
    connect(m_core, &TerminalCore::pwdChanged, this, [this](const QString& url) {
        // file://<host>/<path>: the host names this machine (it's the
        // shell's $HOSTNAME), so only the path matters. toLocalFile() would
        // turn a host into a //host/share path.
        const QUrl parsed(url);
        const QString path = parsed.scheme() == "file" ? parsed.path(QUrl::FullyDecoded) : QString();
        if (path.isEmpty() || path == m_oscDirectory) return;
        m_oscDirectory = path;
        emit workingDirectoryChanged();
    });
    connect(m_core, &TerminalCore::clipboardWrite, this, [this](const QString& t) {
        if (m_clipboardWrite) QGuiApplication::clipboard()->setText(t);
    });
    connect(m_core, &TerminalCore::bell, this, &TerminalView::bell);
    connect(m_core, &TerminalCore::bell, this, &TerminalView::ringBell);
    connect(m_core, &TerminalCore::unknownOsc, this,
            [this](const QByteArray& c) { emit unknownOsc(QString::fromUtf8(c)); });
    connect(m_core, &TerminalCore::semanticPrompt, this, &TerminalView::semanticPrompt);
    connect(this, &TerminalView::workingDirectoryChanged, this, &TerminalView::refreshBranch);
    // A command can switch branches or directories, so the branch is read
    // again when one ends (D) and at the next prompt (A); B and C (input and
    // output starting) change nothing.
    connect(m_core, &TerminalCore::semanticPrompt, this, [this](int kind, int, bool) {
        if (kind == GHOSTTY_SEMANTIC_PROMPT_PROMPT_START || kind == GHOSTTY_SEMANTIC_PROMPT_COMMAND_END) {
            refreshBranch();
            if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
                b->recheckToolsAsync();
            }
            emit promptReturned();
        }
    });
    connect(m_core, &TerminalCore::desktopNotification, this, &TerminalView::desktopNotification);
    connect(m_core, &TerminalCore::renderHoldChanged, this, [this](bool held) {
        if (!held) requestFrame();
    });

    updateMetrics();
}

TerminalView::~TerminalView() {
    if (!m_claudeStateCopy.isEmpty()) QFile::remove(m_claudeStateCopy);
}

// --- properties ----------------------------------------------------------------

QString TerminalView::workingDirectory() const {
    if (!m_oscDirectory.isEmpty()) return m_oscDirectory;
    if (m_running && m_pty) {
        const QString live = m_pty->foregroundWorkingDirectory();
        if (!live.isEmpty()) return live;
    }
    return m_startDirectory.isEmpty() ? QDir::homePath() : m_startDirectory;
}

void TerminalView::setWorkingDirectory(const QString& dir) {
    if (m_started) return;  // only the starting directory is settable
    m_startDirectory = dir;
    emit workingDirectoryChanged();
}

void TerminalView::setFontFamily(const QString& f) {
    if (f.isEmpty() || f == m_font.family()) return;
    m_font.setFamily(f);
    updateMetrics();
    relayout();
}

void TerminalView::setFontSize(qreal s) {
    // Config::changed() fires for any setting; the same size again must not
    // undo the pane's zoom or rebuild every row.
    if (s <= 0 || qFuzzyCompare(s, m_baseFontSize)) return;
    m_baseFontSize = s;
    m_font.setPointSizeF(s);
    updateMetrics();
    relayout();
}

void TerminalView::setPadding(int p) {
    if (p == m_padding) return;
    m_padding = std::max(0, p);
    emit metricsChanged();
    relayout();
}

void TerminalView::setTheme(Theme* theme) {
    if (m_theme == theme) return;
    if (m_theme) disconnect(m_theme, nullptr, this, nullptr);
    m_theme = theme;
    if (m_theme) connect(m_theme, &Theme::changed, this, &TerminalView::applyTheme);
    applyTheme();
}

void TerminalView::applyTheme() {
    m_core->setPalette(m_theme ? m_theme->palette() : TerminalPalette{});
    ++m_renderGeneration;
    requestFrame();
}

void TerminalView::setBoldIsBright(bool on) {
    if (on == m_boldIsBright) return;
    m_boldIsBright = on;
    m_core->setBoldIsBright(on);
    ++m_renderGeneration;
    requestFrame();
}

void TerminalView::setCursorBlink(bool on) {
    if (on == m_cursorBlinkEnabled) return;
    m_cursorBlinkEnabled = on;
    m_core->setDefaultCursor(m_cursorShape, on);
    resetBlink();
}

void TerminalView::setCursorShape(const QString& shape) {
    if (shape == m_cursorShape) return;
    m_cursorShape = shape;
    m_core->setDefaultCursor(shape, m_cursorBlinkEnabled);
    requestFrame();
}

void TerminalView::setBackgroundOpacity(qreal o) {
    const qreal clamped = std::clamp(o, 0.0, 1.0);
    if (clamped == m_opacity) return;
    m_opacity = clamped;
    update();
}

void TerminalView::setDimmed(bool d) {
    if (d == m_dimmed) return;
    m_dimmed = d;
    update();
}

bool TerminalView::hasRunningProcess() const {
    if (!m_running || !m_pty) return false;
    const pid_t pgid = m_pty->foregroundPgrp();
    if (pgid <= 0 || pgid == m_pty->pid()) return false;
    // Until the shell inside bwrap is found, nothing counts as running in it.
    const pid_t shell = shellPid();
    return shell > 0 && pgid != shell;
}

bool TerminalView::isBusySession() const {
    // Still connecting or attaching: what the session is doing is unknown, so
    // keep it (and the saved session id) rather than close it on quit.
    if (m_connecting && m_pty && m_pty->isDaemonBacked()) return true;
    if (!m_running || !m_pty) return false;
    if (!m_argv.isEmpty() || !m_command.isEmpty()) return true;
    if (hasRunningProcess()) return true;
    // Only a local process can be inspected (a remote pane has no pgrp here).
    if (m_pty->foregroundPgrp() <= 0) return false;
    const pid_t shell = shellPid();
    if (shell <= 0) return false;
    // The shell was replaced (`exec claude`): its pgrp is the foreground one,
    // but it's a program, not a prompt. A job suspended with ^Z would die
    // with the shell. A job sent to the background with `&` still counts as
    // idle.
    return !ptyutil::isBareShellProcess(shell) || ptyutil::hasStoppedJob(shell);
}

pid_t TerminalView::shellPid() const {
    if (!m_sandboxed || !m_pty) return m_pty ? m_pty->pid() : 0;
    if (m_shellPid > 0) return m_shellPid;
    // bwrap runs the shell as its child (through its own init with a new pid
    // namespace); the first process down the chain that isn't bwrap is it.
    const pid_t pid = ptyutil::shellPidForRoot(m_pty->pid());
    if (pid > 0) m_shellPid = pid;
    return pid;
}

void TerminalView::setSandboxed(bool on) {
    if (on == m_sandboxed || m_started) return;
    m_sandboxed = on;
    emit sandboxedChanged();
}

void TerminalView::setSandboxAllowNetwork(bool on) {
    if (on == m_sandboxAllowNetwork || m_started) return;
    m_sandboxAllowNetwork = on;
    emit sandboxedChanged();
}

QVariantMap TerminalView::sandboxScope() const {
    if (!m_sandboxed || !m_started) return {};
    return {{QStringLiteral("root"), m_sandboxRoot},
            {QStringLiteral("gitCommonDir"), m_sandboxGitCommonDir},
            // For this session attached again; a pane started with this scope
            // works out its own.
            {QStringLiteral("gitConfigProtected"), m_sandboxGitConfigProtected}};
}

QString TerminalView::gitDirectory() const {
    if (!m_sandboxed) return workingDirectory();
    return m_sandboxGitConfigProtected ? m_sandboxRoot : QString();
}

bool TerminalView::applySandbox(QString& program, QStringList& args, QStringList& env, QString& dir) {
    if (!m_sandboxed) return true;
    if (!Sandbox::available()) {
        // Never run unsandboxed: a worker asked to be sandboxed (an agent in
        // its bypass mode, say) would otherwise run on the host.
        setNotice(tr("This pane didn't start: sandboxing needs bubblewrap. Install the bubblewrap package "
                     "(it provides bwrap), then open a new sandboxed pane."));
        return false;
    }
    const QString home = QDir::homePath();
    // The workspace comes from the confinement when there is one, never from
    // a start directory a sandboxed program could have chosen (Sandbox::place).
    const Sandbox::Placement placement = Sandbox::place(dir, m_sandboxConfine);
    Sandbox::Options opts;
    opts.workspaceRoot = placement.workspaceRoot;
    opts.gitCommonDir = placement.gitCommonDir;
    opts.workingDirectory = placement.workingDirectory;
    dir = placement.workingDirectory;
    opts.socketPath = Automation::socketPath();
    opts.sandboxSocketPath = Automation::sandboxSocketPath();
    opts.daemonSocketPath = DaemonPty::socketPath();

    // A [[sandbox.profile]] for this repository adds paths and variables,
    // and can only take the network away.
    const QString mainRepo = opts.gitCommonDir.isEmpty() ? opts.workspaceRoot : QFileInfo(opts.gitCommonDir).absolutePath();
    const QList<Sandbox::Profile> profiles = Sandbox::parseProfiles(m_sandboxProfiles);
    const Sandbox::Profile* profile = Sandbox::matchProfile(profiles, opts.workspaceRoot, mainRepo);
    if (profile && !profile->allowNetwork && m_sandboxAllowNetwork) {
        m_sandboxAllowNetwork = false;
        emit sandboxedChanged();
    }
    opts.allowNetwork = m_sandboxAllowNetwork;
    opts.extraReadWrite = m_sandboxExtraRw + (profile ? profile->extraReadWrite : QStringList{});
    opts.proofDir = proofdir::ensure(m_paneId);
    // Pasted and dropped images are saved here and typed in as paths.
    droppaths::ensurePrivateDirectory(droppaths::pasteDirectory());
    opts.extraReadOnly = m_sandboxExtraRo + (profile ? profile->extraReadOnly : QStringList{}) +
                         QStringList{droppaths::pasteDirectory()};

    // Claude Code's state file, as a private copy (sandbox.h).
    const QString state = home + QStringLiteral("/.claude.json");
    if (QFileInfo(state).isFile()) {
        const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
        const QString folder = (runtime.isEmpty() ? QDir::tempPath() : runtime) + QStringLiteral("/cortland-sandbox");
        QDir().mkpath(folder);
        QFile::setPermissions(folder, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        const QString owner = !m_paneId.isEmpty() ? m_paneId
                              : QString::number(QCoreApplication::applicationPid()) + '-' + QString::number(quintptr(this), 16);
        const QString copy = folder + '/' + owner + QStringLiteral(".claude.json");
        QFile::remove(copy);
        if (QFile::copy(state, copy)) {
            QFile::setPermissions(copy, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            opts.claudeStateCopy = copy;
            m_claudeStateCopy = copy;
        }
    }

    // Only an allowlist of the environment goes in; Cortland's own variables
    // and [sandbox] env (and the profile's) are kept.
    QStringList names = QProcessEnvironment::systemEnvironment().keys();
    QStringList keep = m_sandboxEnv + (profile ? profile->env : QStringList{});
    for (const QString& e : env) keep << e.section('=', 0, 0);
    opts.unsetEnv = Sandbox::envToUnset(names, keep);

    Sandbox::ensureProtectedPlaceholders(opts);
    args = Sandbox::buildArgs(program, args, opts);
    program = Sandbox::bwrapPath();
    m_sandboxArgs = args;
    // Setuid bwrap would lose its privileges under no_new_privs.
    struct stat st {};
    m_scopedToSelf = ::stat(QFile::encodeName(program).constData(), &st) == 0 && !(st.st_mode & S_ISUID);
    m_sandboxRoot = Sandbox::mountsWorkspace(opts.workspaceRoot) ? opts.workspaceRoot : QString();
    m_sandboxGitCommonDir = m_sandboxRoot.isEmpty() ? QString() : opts.gitCommonDir;
    const QString config = home + QStringLiteral("/.config/cortland");
    env << QStringLiteral("CORTLAND_SANDBOX=1") << QStringLiteral("CORTLAND_SANDBOX_ROOT=") + m_sandboxRoot
        << QStringLiteral("CORTLAND_APPROVAL_MODE_FILE=") + config + QStringLiteral("/approval-mode-sandbox");
    emit sandboxedChanged();
    QStringList notices;
    if (m_sandboxRoot.isEmpty())
        notices << tr("Sandboxed with an empty home: your home folder can't be a sandbox's workspace. Open the "
                      "pane in a project folder to work on its files.");
    // With the network shared, only Landlock keeps abstract unix sockets
    // made outside (X11's, some D-Bus setups) out of reach.
    if (opts.allowNetwork && !(m_scopedToSelf && Pty::canScopeToSelf()))
        notices << tr("This kernel can't keep the sandbox from abstract sockets outside it, such as X11's (that needs "
                      "Linux 6.12 or later, and bwrap without setuid). An offline sandboxed pane is fully isolated.");
    if (!notices.isEmpty()) setNotice(notices.join(QLatin1Char(' ')));
    return true;
}

QString TerminalView::foregroundProcess() const { return m_running && m_pty ? m_pty->foregroundProcessName() : QString(); }

void TerminalView::setScrollbackLines(qint64 lines) {
    if (lines == m_scrollbackLines) return;
    m_scrollbackLines = lines;
    m_core->setScrollbackLines(lines);
}

qreal TerminalView::scrollPosition() const {
    return m_scroll.total ? qreal(m_scroll.offset) / qreal(m_scroll.total) : 0;
}

qreal TerminalView::scrollSize() const {
    return m_scroll.total ? qreal(m_scroll.length) / qreal(m_scroll.total) : 1;
}

// --- layout ----------------------------------------------------------------------

void TerminalView::updateMetrics() {
    m_dpr = window() ? window()->effectiveDevicePixelRatio() : 1.0;
    QFont base = m_font;
    base.setLetterSpacing(QFont::AbsoluteSpacing, 0);
    QFontMetricsF fm(base);
    const qreal advance = fm.horizontalAdvance(QLatin1Char('M'));
    // Cells are whole device pixels so backgrounds tile without seams and every
    // glyph starts on the grid. The font gets letter spacing equal to the
    // rounding, so text advances exactly one cell per character.
    m_cellW = std::ceil(advance * m_dpr) / m_dpr;
    m_cellH = std::ceil(fm.height() * m_dpr) / m_dpr;
    m_ascent = std::round(fm.ascent() * m_dpr) / m_dpr;
    m_line = std::max(1.0, std::round(fm.lineWidth() * m_dpr)) / m_dpr;
    m_underlineY = std::min(m_cellH - m_line, m_ascent + std::max(m_line, std::round(fm.underlinePos() * m_dpr) / m_dpr));
    m_font.setLetterSpacing(QFont::AbsoluteSpacing, m_cellW - advance);
    m_safeCache.clear();
    ++m_renderGeneration;
    emit metricsChanged();
}

// The engine works in device pixels: cells are whole device pixels (see
// updateMetrics), so mouse reports and selection drags land on the right
// cell at any scale, where rounded logical sizes drifted across a row.
void TerminalView::resizeCore() {
    const int cellW = int(std::lround(m_cellW * m_dpr));
    const int cellH = int(std::lround(m_cellH * m_dpr));
    const int padding = int(std::lround(m_padding * m_dpr));
    if (m_coreCols == m_cols && m_coreRows == m_rows && m_coreCellW == cellW && m_coreCellH == cellH &&
        m_corePadding == padding)
        return;
    m_coreCols = m_cols;
    m_coreRows = m_rows;
    m_coreCellW = cellW;
    m_coreCellH = cellH;
    m_corePadding = padding;
    m_core->resize(m_cols, m_rows, cellW, cellH, padding);
}

void TerminalView::relayout() {
    if (width() <= 0 || height() <= 0) return;
    const int cols = std::max(2, int((width() - 2 * m_padding) / m_cellW));
    const int rows = std::max(1, int((height() - 2 * m_padding) / m_cellH));
    if (!m_started) {
        m_viewCols = m_cols = cols;
        m_viewRows = m_rows = rows;
        resizeCore();
        // QML sets properties (the command, the directory, the sandbox) in
        // any order, and a size can arrive before the rest: start only once
        // they are all in. componentComplete() lays out again.
        if (!isComponentComplete()) return;
        start();
        applyGrid();
        return;
    }
    // The PTY always hears this view's own size: the daemon keeps it for
    // when this window owns the size again (docs/cortlandd.md, section 2).
    if (cols != m_viewCols || rows != m_viewRows) {
        m_viewCols = cols;
        m_viewRows = rows;
        if (m_pty) m_pty->resize(cols, rows, int(cols * m_cellW * m_dpr), int(rows * m_cellH * m_dpr));
    }
    applyGrid();
}

// Sizes the engine to the view, or to another window's PTY size while that
// window owns it (decision 3: clip, never reflow to a size the PTY isn't).
void TerminalView::applyGrid() {
    const bool over = m_started && m_overrideCols > 0 && m_overrideRows > 0;
    const int cols = over ? m_overrideCols : m_viewCols;
    const int rows = over ? m_overrideRows : m_viewRows;
    if (cols != m_cols || rows != m_rows) {
        m_cols = cols;
        m_rows = rows;
        resizeCore();
        emit gridChanged();
    } else {
        resizeCore();  // the scale may have changed
    }
    requestFrame();
    if (const int shown = shownRows(); shown != m_lastShownRows) {
        m_lastShownRows = shown;
        emit shownRowsChanged();
    }
}

int TerminalView::shownRows() const {
    if (!(m_started && m_overrideCols > 0 && m_overrideRows > 0)) return m_rows;
    return std::min(m_overrideRows, std::max(1, m_viewRows - 1));
}

void TerminalView::setSizeOverride(int cols, int rows, const QString& badge) {
    if (cols <= 0 || rows <= 0) {
        cols = rows = 0;
    }
    const QString text = cols > 0 ? badge : QString();
    if (cols == m_overrideCols && rows == m_overrideRows && text == m_sizeBadge) return;
    m_overrideCols = cols;
    m_overrideRows = rows;
    const bool badgeChanged = text != m_sizeBadge;
    m_sizeBadge = text;
    if (m_started) applyGrid();
    if (badgeChanged) emit sizeOverrideChanged();
}

void TerminalView::attachBackend(PtyBackend* backend) {
    if (m_pty) {
        m_pty->disconnect(this);
        // Often called from inside the old backend's own signal (startFailed,
        // attachFailed): deleting it now would free the sender, and the error
        // string the signal passed by reference, under its feet.
        m_pty->deleteLater();
    }
    m_pty = backend;
    if (!m_pty) return;
    connect(m_pty, &PtyBackend::output, this, &TerminalView::handleOutput);
    connect(m_pty, &PtyBackend::finished, this, [this](int code) {
        m_running = false;
        m_exited = true;
        m_agent->processExited(isWorker());
        emit runningChanged();
        emit finished(code);
    });
}

bool TerminalView::daemonBacked() const { return m_pty && m_pty->isDaemonBacked(); }

bool TerminalView::replaying() const { return m_pty && m_pty->isReplaying(); }

void TerminalView::closeSession() {
    const bool wasConnecting = m_connecting;
    m_connecting = false;
    m_pendingLaunch.reset();
    if (m_pty) m_pty->closeSession();
    if (!m_daemonSessionId.isEmpty()) {
        m_daemonSessionId.clear();
        emit daemonSessionIdChanged();
    }
    if (wasConnecting) emit runningChanged();
}

void TerminalView::pauseForDisplacement() {
    if (auto* daemon = qobject_cast<DaemonPty*>(m_pty)) {
        daemon->pauseForDisplacement();
    }
}

void TerminalView::resumeFromDisplacement() {
    if (auto* daemon = qobject_cast<DaemonPty*>(m_pty)) {
        daemon->resumeFromDisplacement();
    }
}

panelaunch::ConfigFields TerminalView::launchConfig() const {
    panelaunch::ConfigFields launchCfg;
    launchCfg.shellProgram = m_shellProgram;
    launchCfg.shellArgs = m_shellArgs;
    launchCfg.shellIntegration = m_shellIntegration;
    launchCfg.sandboxEnabled = m_sandboxed;
    launchCfg.sandboxAllowNetwork = m_sandboxAllowNetwork;
    launchCfg.sandboxProfiles = m_sandboxProfiles;
    launchCfg.sandboxExtraRw = m_sandboxExtraRw;
    launchCfg.sandboxExtraRo = m_sandboxExtraRo;
    launchCfg.sandboxEnv = m_sandboxEnv;
    return launchCfg;
}

// Not the arguments the pane started with, kept somewhere: those name a copy of
// ~/.claude.json that is gone with the old window, and hide the variables of
// the environment it had, not of this one.
void TerminalView::rebuildSandboxArgs() {
    m_rebuiltSandboxArgs.clear();
    if (DaemonPty::isRemoteMode() || !Sandbox::mountsWorkspace(m_sandboxRoot)) return;
    panelaunch::Request req;
    req.paneId = m_paneId;
    req.argv = {QStringLiteral("true")};  // checks put their own command here
    req.startDirectory = m_sandboxRoot;
    req.controlSocketPath = Automation::socketPath();
    req.sandboxSocketPath = Automation::sandboxSocketPath();
    req.daemonSocketPath = DaemonPty::socketPath();
    req.sandboxed = true;
    req.sandboxAllowNetwork = m_sandboxAllowNetwork;
    req.sandboxConfine = m_sandboxConfine;
    panelaunch::Spec spec = panelaunch::buildSpec(launchConfig(), req);
    spec.sandboxClaudeState = false;  // the running agent has it
    const panelaunch::Result built = panelaunch::prepare(spec);
    if (built.ok && built.sandboxRoot == m_sandboxRoot) m_rebuiltSandboxArgs = built.sandboxArgs;
}

QStringList TerminalView::checkSandboxArgs() const {
    if (!m_sandboxed) return {};
    return m_sandboxArgs.isEmpty() ? m_rebuiltSandboxArgs : m_sandboxArgs;
}

void TerminalView::restoreAgentState(const QJsonObject& state) {
    AgentStateDetector::State s = AgentStateDetector::Idle;
    if (!m_agent || !AgentStateDetector::stateFromName(state.value(QStringLiteral("state")).toString(), s)) return;
    const qint64 ms = qint64(state.value(QStringLiteral("changedAtMs")).toInteger(0));
    const QDateTime at = ms > 0 ? QDateTime::fromMSecsSinceEpoch(ms).toUTC() : QDateTime::currentDateTimeUtc();
    m_agent->restoreState(s, at, state.value(QStringLiteral("hookAuthoritative")).toBool(false));
}

void TerminalView::applyDaemonAgentState(const QJsonObject& state) {
    // One being spawned has no session id yet, and no turn to wait for.
    if (!m_daemonSessionId.isEmpty() && (m_connecting || !m_started)) m_waitingStates << state;
    else restoreAgentState(state);
}

void TerminalView::onDaemonAttached(DaemonPty* daemon) {
    if (m_pty != daemon) return;
    m_connecting = false;
    m_reattachedExited = daemon->attachedExited();
    m_attachFailed = false;
    m_running = true;
    m_exited = false;
    const QJsonObject agentObj = daemon->attachedAgentState();
    m_attachedTurn = agentObj.value(QStringLiteral("turn")).toObject();
    restoreAgentState(agentObj);
    m_attachedTurn = {};
    // What changed since that reply, such as the turn's end.
    for (const QJsonObject& st : std::exchange(m_waitingStates, {}))
        if (st.value(QStringLiteral("changedAtMs")).toInteger() >= agentObj.value(QStringLiteral("changedAtMs")).toInteger())
            restoreAgentState(st);
    if (m_sandboxed && m_sandboxConfine.contains(QStringLiteral("root"))) {
        m_sandboxRoot = m_sandboxConfine.value(QStringLiteral("root")).toString();
        m_sandboxGitCommonDir = m_sandboxConfine.value(QStringLiteral("gitCommonDir")).toString();
        m_sandboxGitConfigProtected = m_sandboxConfine.value(QStringLiteral("gitConfigProtected")).toBool();
        rebuildSandboxArgs();
        emit sandboxedChanged();
    }
    refreshBranch();
    emit runningChanged();
    emit gridChanged();
}

// err arrives by value: the signal passes DaemonPty::m_lastError by
// reference, and attachBackend() below lets go of that DaemonPty.
void TerminalView::onDaemonAttachFailed(DaemonPty* daemon, const QString& targetSid, QString err) {
    if (m_pty != daemon) return;
    m_connecting = false;
    const QString reason = err.isEmpty()
                               ? tr("Failed to attach to session %1").arg(targetSid)
                               : tr("Failed to attach to session %1: %2").arg(targetSid, err);
    qWarning("cortlandd: %s", qPrintable(reason));
    cortlandd::logMessage(QStringLiteral("terminalview"), reason);
    attachBackend(nullptr);
    m_waitingStates.clear();
    m_daemonSessionId.clear();
    emit daemonSessionIdChanged();
    m_attachFailed = true;
    m_running = false;
    setNotice(reason);
    m_core->feed(QStringLiteral("\r\n  %1\r\n").arg(reason).toUtf8());
    emit runningChanged();
    emit gridChanged();
    requestFrame();
}

void TerminalView::onDaemonStarted(DaemonPty* daemon) {
    if (m_pty != daemon) return;
    m_connecting = false;
    const QString dir = m_pendingLaunch ? m_pendingLaunch->dir : m_startDirectory;
    m_pendingLaunch.reset();
    m_running = true;
    m_exited = false;
    if (m_daemonSessionId != daemon->sessionId()) {
        m_daemonSessionId = daemon->sessionId();
        emit daemonSessionIdChanged();
    }
    emit runningChanged();
    emit gridChanged();
    if (m_running && !m_argv.isEmpty())
        sessionrecall::ledger::record(m_argv, dir.isEmpty() ? QDir::homePath() : dir);
}

void TerminalView::onDaemonStartFailed(DaemonPty* daemon, QString err) {
    if (m_pty != daemon) return;
    m_connecting = false;
    const bool isLegacy = daemon->legacyDaemon();
    const bool isVersionMismatch = daemon->versionMismatch();
    const QByteArray queuedInput = daemon->takePendingInput();
    const PendingLaunch pending = m_pendingLaunch.value_or(PendingLaunch{});
    m_pendingLaunch.reset();

    if (isVersionMismatch || DaemonPty::isRemoteMode()) {
        qWarning("cortlandd: %s", qPrintable(err));
        cortlandd::logMessage(QStringLiteral("terminalview"), err);
        attachBackend(nullptr);
        setNotice(err);
        m_core->feed(QStringLiteral("\r\n  %1\r\n").arg(err).toUtf8());
        emit runningChanged();
        emit gridChanged();
        requestFrame();
        return;
    }

    if (isLegacy) {
        // Legacy v1 daemon cannot be taken over and must not be killed;
        // fall back silently to an in-process PTY (the window shows one banner).
        qWarning("cortlandd: legacy v1 daemon running (%s); falling back to in-process PTY", qPrintable(err));
        cortlandd::logMessage(QStringLiteral("terminalview"),
                              QStringLiteral("legacy v1 daemon; falling back to in-process PTY (%1)").arg(err));
    } else {
        qWarning("cortlandd unavailable (%s); falling back to in-process PTY", qPrintable(err));
        cortlandd::logMessage(QStringLiteral("terminalview"),
                              QStringLiteral("cortlandd unavailable (%1); falling back to in-process PTY").arg(err));
    }

    const int pxW = int(m_viewCols * m_cellW * m_dpr);
    const int pxH = int(m_viewRows * m_cellH * m_dpr);
    auto* local = new Pty(this);
    local->setScopedToSelf(m_scopedToSelf);
    attachBackend(local);
    m_running = local->start(pending.program, pending.args, pending.dir, pending.env, m_viewCols, m_viewRows, pxW, pxH);
    m_exited = false;
    if (m_running && !queuedInput.isEmpty()) local->write(queuedInput);

    emit runningChanged();
    emit gridChanged();
    if (!m_running) emit finished(-1);
    if (m_running && !m_argv.isEmpty())
        sessionrecall::ledger::record(m_argv, pending.dir.isEmpty() ? QDir::homePath() : pending.dir);
}

void TerminalView::start() {
    if (m_started) return;
    m_fallbackStartTimer.stop();
    m_started = true;

    const int pxW = int(m_viewCols * m_cellW * m_dpr);
    const int pxH = int(m_viewRows * m_cellH * m_dpr);

    // Restoring a persisted or reopened daemon session: reattach asynchronously
    // so the UI thread never blocks on cortlandd. If attach fails, stay open in
    // exited state with a one-line reason rather than closing the tab.
    if (!m_daemonSessionId.isEmpty()) {
        const QString targetSid = m_daemonSessionId;
        m_connecting = true;
        m_attachFailed = false;
        auto* daemon = new DaemonPty(this);
        daemon->setKeepHeadless(m_keepHeadless);
        attachBackend(daemon);
        connect(daemon, &DaemonPty::attached, this, [this, daemon] { onDaemonAttached(daemon); });
        connect(daemon, &DaemonPty::attachFailed, this,
                [this, daemon, targetSid](const QString& err) { onDaemonAttachFailed(daemon, targetSid, err); });
        connect(daemon, &DaemonPty::reconnectedWithReplay, this, [this] {
            if (m_core) m_core->feed(QByteArrayLiteral("\x1b" "c"));
        });
        daemon->attachAsync(targetSid, m_viewCols, m_viewRows, pxW, pxH);
        emit runningChanged();
        emit gridChanged();
        return;
    }

    if (DaemonPty::isRemoteMode()) {
        m_connecting = true;
        auto* daemon = new DaemonPty(this);
        daemon->setServerPrepare(true);
        QJsonObject spawnOpts;
        spawnOpts[QStringLiteral("sandbox")] = m_sandboxed;
        spawnOpts[QStringLiteral("sandboxAllowNetwork")] = m_sandboxAllowNetwork;
        if (!m_sandboxConfine.isEmpty())
            spawnOpts[QStringLiteral("sandboxConfine")] = QJsonObject::fromVariantMap(m_sandboxConfine);
        daemon->setServerSpawnOptions(spawnOpts);
        QJsonObject meta;
        if (!m_paneId.isEmpty()) meta[QStringLiteral("paneId")] = m_paneId;
        if (!m_tabId.isEmpty()) meta[QStringLiteral("tabId")] = m_tabId;
        if (!m_startDirectory.isEmpty()) meta[QStringLiteral("cwd")] = m_startDirectory;
        if (!m_paneName.isEmpty()) meta[QStringLiteral("name")] = m_paneName;
        if (!m_title.isEmpty()) meta[QStringLiteral("title")] = m_title;
        if (!m_command.isEmpty()) meta[QStringLiteral("command")] = m_command;
        if (!m_argv.isEmpty()) meta[QStringLiteral("argv")] = QJsonArray::fromStringList(m_argv);
        meta[QStringLiteral("sandbox")] = m_sandboxed;
        daemon->setSpawnMetadata(meta);
        attachBackend(daemon);
        connect(daemon, &DaemonPty::started, this, [this, daemon] { onDaemonStarted(daemon); });
        connect(daemon, &DaemonPty::startFailed, this,
                [this, daemon](const QString& err) { onDaemonStartFailed(daemon, err); });
        connect(daemon, &DaemonPty::reconnectedWithReplay, this, [this] {
            if (m_core) m_core->feed(QByteArrayLiteral("\x1b" "c"));
        });
        QString prog;
        QStringList args;
        if (!m_argv.isEmpty()) {
            prog = m_argv.first();
            args = m_argv.mid(1);
        } else if (!m_command.isEmpty()) {
            prog = QStringLiteral("/bin/sh");
            args = {QStringLiteral("-c"), m_command};
        }
        daemon->startAsync(prog, args, m_startDirectory, m_environment, m_viewCols, m_viewRows, pxW, pxH);
        emit runningChanged();
        emit gridChanged();
        return;
    }

    const panelaunch::ConfigFields launchCfg = launchConfig();
    panelaunch::Request launchReq;
    launchReq.paneId = m_paneId;
    launchReq.argv = m_argv;
    launchReq.command = m_command;
    launchReq.startDirectory = m_startDirectory;
    launchReq.extraEnv = m_environment;
    launchReq.controlSocketPath = Automation::socketPath();
    launchReq.sandboxSocketPath = Automation::sandboxSocketPath();
    launchReq.daemonSocketPath = DaemonPty::socketPath();
    launchReq.sandboxed = m_sandboxed;
    launchReq.sandboxAllowNetwork = m_sandboxAllowNetwork;
    launchReq.sandboxConfine = m_sandboxConfine;
    launchReq.sandboxTrustWorkspace = m_sandboxTrustWorkspace;

    const panelaunch::Spec launchSpec = panelaunch::buildSpec(launchCfg, launchReq);
    const panelaunch::Result launch = panelaunch::prepare(launchSpec);
    if (!launch.ok) {
        if (!launch.notice.isEmpty()) setNotice(launch.notice);
        m_core->feed(QStringLiteral("\r\n  %1\r\n").arg(m_notice).toUtf8());
        emit gridChanged();
        requestFrame();
        // A worker's lead hears that it never ran; a shell pane stays open
        // with the message.
        if (!m_argv.isEmpty()) emit finished(127);
        return;
    }

    QString program = launch.program;
    QStringList args = launch.args;
    QStringList env = launch.env;
    QString dir = launch.workingDirectory;
    m_proofDir = launch.proofDir;
    if (m_sandboxed) {
        m_sandboxAllowNetwork = launch.sandboxAllowNetwork;
        m_sandboxArgs = launch.sandboxArgs;
        m_scopedToSelf = launch.scopedToSelf;
        m_sandboxRoot = launch.sandboxRoot;
        m_sandboxGitCommonDir = launch.sandboxGitCommonDir;
        m_sandboxGitConfigProtected = launch.sandboxGitConfigProtected;
        m_claudeStateCopy = launch.claudeStateCopy;
        emit sandboxedChanged();
        if (!launch.notice.isEmpty()) setNotice(launch.notice);
    }

    m_pendingLaunch = PendingLaunch{program, args, dir, env};
    m_connecting = true;
    auto* daemon = new DaemonPty(this);
    daemon->setScopedToSelf(m_scopedToSelf);
    QJsonObject meta;
    if (!m_paneId.isEmpty()) meta[QStringLiteral("paneId")] = m_paneId;
    if (!m_tabId.isEmpty()) meta[QStringLiteral("tabId")] = m_tabId;
    if (!dir.isEmpty()) meta[QStringLiteral("cwd")] = dir;
    if (!m_paneName.isEmpty()) meta[QStringLiteral("name")] = m_paneName;
    if (!m_title.isEmpty()) meta[QStringLiteral("title")] = m_title;
    if (!m_command.isEmpty()) meta[QStringLiteral("command")] = m_command;
    if (!m_argv.isEmpty()) meta[QStringLiteral("argv")] = QJsonArray::fromStringList(m_argv);
    if (!m_proofDir.isEmpty()) meta[QStringLiteral("proofDir")] = m_proofDir;
    meta[QStringLiteral("sandbox")] = m_sandboxed;
    if (m_sandboxed) {
        meta[QStringLiteral("sandboxAllowNetwork")] = m_sandboxAllowNetwork;
        meta[QStringLiteral("sandboxRoot")] = m_sandboxRoot;
        meta[QStringLiteral("sandboxGitCommonDir")] = m_sandboxGitCommonDir;
        meta[QStringLiteral("sandboxGitConfigProtected")] = launch.sandboxGitConfigProtected;
    }
    if (m_inWorktree && !m_branch.isEmpty()) meta[QStringLiteral("worktreeBranch")] = m_branch;
    daemon->setSpawnMetadata(meta);
    attachBackend(daemon);
    connect(daemon, &DaemonPty::started, this, [this, daemon] { onDaemonStarted(daemon); });
    connect(daemon, &DaemonPty::startFailed, this,
            [this, daemon](const QString& err) { onDaemonStartFailed(daemon, err); });
    connect(daemon, &DaemonPty::reconnectedWithReplay, this, [this] {
        if (m_core) m_core->feed(QByteArrayLiteral("\x1b" "c"));
    });
    daemon->startAsync(program, args, dir, env, m_viewCols, m_viewRows, pxW, pxH);
    emit runningChanged();
    emit gridChanged();
}

void TerminalView::startAtFallbackSize() {
    if (m_started || !isComponentComplete()) return;
    if (width() > 0 && height() > 0) {
        relayout();
        return;
    }
    int cols = 80;
    int rows = 24;
    if (QQuickWindow* win = window(); win && win->width() > 0 && win->height() > 0) {
        cols = std::max(2, int((win->width() - 2 * m_padding) / m_cellW));
        rows = std::max(1, int((win->height() - 2 * m_padding) / m_cellH));
    }
    m_viewCols = m_cols = cols;
    m_viewRows = m_rows = rows;
    resizeCore();
    start();
    applyGrid();
}

void TerminalView::componentComplete() {
    QQuickItem::componentComplete();
    relayout();
    // An undrawn window (for instance when the screen is off) never lays out
    // a newly opened tab, so geometryChange won't arrive until the screen
    // wakes. Start at a fallback size shortly after componentComplete() so
    // the pane's process still runs; relayout() resizes the PTY once real
    // geometry arrives.
    if (!m_started) m_fallbackStartTimer.start(kFallbackStartMs);
}

void TerminalView::geometryChange(const QRectF& g, const QRectF& old) {
    QQuickItem::geometryChange(g, old);
    if (g.size() != old.size()) relayout();
}

void TerminalView::itemChange(ItemChange change, const ItemChangeData& value) {
    QQuickItem::itemChange(change, value);
    if (change == ItemSceneChange || change == ItemDevicePixelRatioHasChanged) {
        updateMetrics();
        relayout();
    }
}

// --- frames ----------------------------------------------------------------------

void TerminalView::requestFrame() {
    m_frameDirty = true;
    polish();
}

void TerminalView::requestOutputFrame() {
    // A flood of output (a build log, `cat` of a big file) would otherwise
    // draw a whole new screen for every chunk read, and drawing, not parsing,
    // is what limits throughput. Output frames come at most every
    // kOutputFrameMs; the first after a pause, like echoed typing, at once.
    m_frameDirty = true;
    if (m_outputFrameTimer.isActive()) return;
    const qint64 since = m_lastFrame.isValid() ? m_lastFrame.elapsed() : kOutputFrameMs;
    if (since >= kOutputFrameMs) {
        polish();
        return;
    }
    m_outputFrameTimer.start(int(kOutputFrameMs - since));
}

void TerminalView::refreshScroll() {
    const ScrollState s = m_core->scrollState();
    if (s.total != m_scroll.total || s.offset != m_scroll.offset || s.length != m_scroll.length) {
        m_scroll = s;
        emit scrollChanged();
    }
}

void TerminalView::updatePolish() {
    // Copying the engine's state happens on the GUI thread, once per frame
    // however much output arrived since the last one.
    // While another window owns the size, the engine's grid is larger or
    // smaller than the view: copy it whole, then keep what fits.
    const bool over = m_overrideCols > 0 && m_overrideRows > 0;
    if (m_frameDirty && m_core->snapshot(over ? m_fullFrame : m_frame)) {
        if (over) {
            m_frame = m_fullFrame;
            clipFrameToView(m_frame);
        } else {
            m_fullFrame = Frame{};
            m_paintOffsetRows = 0;
        }
        m_frameDirty = false;
        ++m_frameSerial;
        m_lastFrame.start();
        const bool sel = m_core->hasSelection();
        if (sel != m_hasSelection) {
            m_hasSelection = sel;
            emit selectionChanged();
        }
    }
    refreshScroll();
    update();
}

// Decision 3: a pane rendering another window's PTY size clips it to the
// view rather than reflowing. Rows past the bottom and cells past the right
// edge are dropped; when the cursor is below the view, the rows scroll up
// just far enough that it shows.
void TerminalView::clipFrameToView(Frame& f) {
    const int visRows = shownRows();
    const int visCols = std::max(2, m_viewCols);
    const int total = int(f.rows_.size());
    int offset = 0;
    if (total > visRows && f.cursorY >= visRows) offset = std::min(f.cursorY - visRows + 1, total - visRows);
    m_paintOffsetRows = offset;
    if (offset > 0) f.rows_.remove(0, offset);
    if (f.rows_.size() > visRows) f.rows_.resize(visRows);
    for (FrameRow& row : f.rows_) {
        if (row.cells.size() <= visCols) continue;
        row.cells.resize(visCols);
        // A wide character cut in half would spill past the edge.
        if (row.cells.last().wide) row.cells.last() = FrameCell{};
    }
    f.cursorY -= offset;
    if (f.cursorX >= visCols || f.cursorY < 0 || f.cursorY >= visRows) f.cursorVisible = false;
    f.rows = int(f.rows_.size());
    f.cols = std::min(f.cols, visCols);
}

bool TerminalView::isGridSafe(char32_t cp) {
    // A cell's text can go into the row's shared layout when the primary font
    // draws it at exactly one cell's advance; anything else (fallback fonts,
    // emoji, wide characters) is placed on its own so it can't shift the row.
    if (cp >= 0x20 && cp < 0x7f) return true;
    if (cp > 0xFFFF || boxdrawing::handles(cp)) return false;
    auto it = m_safeCache.constFind(cp);
    if (it != m_safeCache.constEnd()) return *it;
    QFont base = m_font;
    base.setLetterSpacing(QFont::AbsoluteSpacing, 0);
    QFontMetricsF fm(base);
    const QString s = QString(QChar(char16_t(cp)));
    const bool safe = fm.inFontUcs4(uint(cp)) &&
                      std::abs(fm.horizontalAdvance(s) - fm.horizontalAdvance(QLatin1Char('M'))) < 0.5;
    m_safeCache.insert(cp, safe);
    return safe;
}

QSGNode* TerminalView::updatePaintNode(QSGNode* old, UpdatePaintNodeData*) {
    auto* root = static_cast<RootNode*>(old);
    if (!root) {
        root = new RootNode;
        root->background = newGeometryNode();
        root->cursorBack = newGeometryNode();
        root->text = new QSGNode;
        root->foreground = newGeometryNode();
        root->cursorFront = newGeometryNode();
        root->dim = newGeometryNode();
        root->appendChildNode(root->background);
        root->appendChildNode(root->cursorBack);
        root->appendChildNode(root->text);
        root->appendChildNode(root->foreground);
        root->appendChildNode(root->cursorFront);
        root->appendChildNode(root->dim);
    }
    QQuickWindow* win = window();
    const Frame& f = m_frame;
    const qreal ox = m_padding, oy = m_padding;
    const bool focused = hasActiveFocus();
    const bool blinking = m_cursorBlinkEnabled && f.cursorBlinking && focused;
    const bool cursorShown = f.cursorVisible && (!blinking || m_blinkOn) && m_preedit.isEmpty();
    const bool blockCursor = cursorShown && focused && f.cursorStyle == GHOSTTY_CURSOR_STYLE_BLOCK;
    const int cursorW = f.cursorWide ? 2 : 1;
    auto atCursor = [&](int x, int y) { return y == f.cursorY && x >= f.cursorX && x < f.cursorX + cursorW; };

    // A cell's box-drawing pieces, underline and strikethrough.
    QVector<boxdrawing::Piece> pieces;
    auto decorate = [&](std::vector<Quad>& out, const FrameCell& c, int x, int y, QRgb fg) {
        const qreal alpha = (c.flags & GHOSTTY_STYLE_FLAG_FAINT) ? 0.6 : 1.0;
        const qreal left = ox + x * m_cellW, top = oy + y * m_cellH;
        if (c.codepoint && boxdrawing::handles(c.codepoint) && !(c.flags & GHOSTTY_STYLE_FLAG_INVISIBLE)) {
            pieces.clear();
            boxdrawing::pieces(c.codepoint, m_cellW, m_cellH, m_line, pieces);
            for (const auto& p : pieces)
                out.push_back({p.rect.translated(left, top), fg, p.alpha * alpha});
        }
        if (c.underline)
            out.push_back({QRectF(left, top + m_underlineY, m_cellW * (c.wide ? 2 : 1), m_line), fg, alpha});
        if (c.flags & GHOSTTY_STYLE_FLAG_STRIKETHROUGH)
            out.push_back({QRectF(left, top + std::round(m_ascent * 0.68), m_cellW * (c.wide ? 2 : 1), m_line), fg, alpha});
    };

    // The grid's geometry depends on the frame and the metrics, never on the
    // blink: the cursor cell's decorations are left to the cursor node.
    quint64 gridKey = mix(m_frameSerial, quint64(m_renderGeneration));
    for (const qreal v : {width(), height(), m_opacity, qreal(m_padding), m_cellW, m_cellH, m_line, m_underlineY, m_ascent})
        gridKey = mix(gridKey, std::bit_cast<quint64>(double(v)));
    gridKey = mix(gridKey, quint64(f.cursorX) | quint64(f.cursorY) << 20 | quint64(cursorW) << 40);
    if (gridKey != root->gridKey || !root->gridKey) {
        root->gridKey = gridKey ? gridKey : 1;
        std::vector<Quad> back;
        std::vector<Quad> front;
        back.reserve(512);
        back.push_back({QRectF(0, 0, width(), height()), f.background, m_opacity});
        for (int y = 0; y < f.rows_.size(); ++y) {
            const auto& cells = f.rows_[y].cells;
            const qreal top = oy + y * m_cellH;
            // Backgrounds, merged into runs of one color.
            for (int x = 0; x < cells.size();) {
                const FrameCell& c = cells[x];
                if (!c.hasBg && !c.selected) { ++x; continue; }
                const QRgb color = c.selected ? f.selection : c.bg;
                const int start = x;
                while (x < cells.size() && (cells[x].hasBg || cells[x].selected) &&
                       (cells[x].selected ? f.selection : cells[x].bg) == color)
                    ++x;
                back.push_back({QRectF(ox + start * m_cellW, top, (x - start) * m_cellW, m_cellH), color,
                                color == f.background ? m_opacity : 1.0});
            }
            // Procedural glyphs and decorations.
            for (int x = 0; x < cells.size(); ++x)
                if (!atCursor(x, y)) decorate(front, cells[x], x, y, cells[x].fg);
        }
        fillGeometry(root->background, back);
        fillGeometry(root->foreground, front);
    }

    // The cursor: a filled block behind the text when focused, an outline when
    // not, or a bar or underline in front; the cells under it keep their
    // decorations here, in the text color behind a block.
    std::vector<Quad> cursorBack, cursorFront;
    if (f.cursorY >= 0 && f.cursorY < f.rows_.size()) {
        const auto& cells = f.rows_[f.cursorY].cells;
        for (int x = std::max(0, f.cursorX); x < std::min<int>(cells.size(), f.cursorX + cursorW); ++x)
            decorate(cursorFront, cells[x], x, f.cursorY, blockCursor ? f.background : cells[x].fg);
    }
    if (cursorShown && f.cursorY < f.rows_.size()) {
        const QRectF cell(ox + f.cursorX * m_cellW, oy + f.cursorY * m_cellH, m_cellW * cursorW, m_cellH);
        const qreal thick = std::max(m_line, std::round(1.5 * m_dpr) / m_dpr);
        switch (f.cursorStyle) {
        case GHOSTTY_CURSOR_STYLE_BAR:
            cursorFront.push_back({QRectF(cell.left(), cell.top(), thick * 1.4, cell.height()), f.cursorColor});
            break;
        case GHOSTTY_CURSOR_STYLE_UNDERLINE:
            cursorFront.push_back({QRectF(cell.left(), cell.bottom() - thick, cell.width(), thick), f.cursorColor});
            break;
        default:
            if (focused) {
                cursorBack.push_back({cell, f.cursorColor});
            } else {
                cursorFront.push_back({QRectF(cell.left(), cell.top(), cell.width(), m_line), f.cursorColor});
                cursorFront.push_back({QRectF(cell.left(), cell.bottom() - m_line, cell.width(), m_line), f.cursorColor});
                cursorFront.push_back({QRectF(cell.left(), cell.top(), m_line, cell.height()), f.cursorColor});
                cursorFront.push_back({QRectF(cell.right() - m_line, cell.top(), m_line, cell.height()), f.cursorColor});
            }
        }
    }
    fillGeometry(root->cursorBack, cursorBack);
    fillGeometry(root->cursorFront, cursorFront);
    // Inactive panes recede slightly, so the focused one is easy to find.
    std::vector<Quad> dim;
    if (m_dimmed) dim.push_back({QRectF(0, 0, width(), height()), f.background, 0.35});
    fillGeometry(root->dim, dim);

    // Text, one node per row, rebuilt only when the row changed.
    const int rowCount = int(f.rows_.size());
    while (int(root->rows.size()) > rowCount) {
        RootNode::Row r = root->rows.back();
        root->rows.pop_back();
        root->text->removeChildNode(r.node);
        delete r.node;
    }
    while (int(root->rows.size()) < rowCount) {
        QSGTextNode* node = win->createTextNode();
        node->setRenderType(QSGTextNode::NativeRendering);
        root->text->appendChildNode(node);
        root->rows.push_back({node, 0});
    }

    QFont bold = m_font, italic = m_font, boldItalic = m_font;
    bold.setBold(true);
    italic.setItalic(true);
    boldItalic.setBold(true);
    boldItalic.setItalic(true);

    for (int y = 0; y < rowCount; ++y) {
        const FrameRow& row = f.rows_[y];
        quint64 key = mix(row.hash, quint64(y) << 32 | quint64(m_renderGeneration));
        key = mix(key, f.foreground);
        const bool cursorRow = blockCursor && y == f.cursorY;
        if (cursorRow) key = mix(key, 0xC0FFEEULL ^ quint64(f.cursorX) ^ (quint64(f.background) << 20));
        RootNode::Row& slot = root->rows[size_t(y)];
        if (slot.key == key) continue;
        slot.key = key;
        QSGTextNode* node = slot.node;
        node->clear();
        node->setColor(QColor(f.foreground));

        const qreal top = oy + y * m_cellH;
        QString line;
        line.reserve(row.cells.size());
        QList<QTextLayout::FormatRange> formats;
        auto colorFor = [&](int x, const FrameCell& c) {
            const bool underCursor = cursorRow && x >= f.cursorX && x < f.cursorX + cursorW;
            QColor color(underCursor ? f.background : c.fg);
            if (c.flags & GHOSTTY_STYLE_FLAG_FAINT) color.setAlphaF(0.6);
            return color;
        };
        auto fontFor = [&](const FrameCell& c) -> const QFont& {
            const bool b = c.flags & GHOSTTY_STYLE_FLAG_BOLD, i = c.flags & GHOSTTY_STYLE_FLAG_ITALIC;
            return b && i ? boldItalic : b ? bold : i ? italic : m_font;
        };
        struct Loose { int x; const FrameCell* cell; };
        std::vector<Loose> loose;
        // The last run's look, so a cell like its neighbour extends the run
        // without building a QTextCharFormat to compare.
        struct Look {
            QRgb fg;
            quint32 flags;
            bool operator==(const Look&) const = default;
        };
        constexpr quint32 lookFlags = GHOSTTY_STYLE_FLAG_BOLD | GHOSTTY_STYLE_FLAG_ITALIC | GHOSTTY_STYLE_FLAG_FAINT;
        Look lastLook{0, 0xFFFFFFFFu};

        for (int x = 0; x < row.cells.size(); ++x) {
            const FrameCell& c = row.cells[x];
            const bool drawable = !c.text.isEmpty() && !c.spacer && !(c.flags & GHOSTTY_STYLE_FLAG_INVISIBLE) &&
                                  !boxdrawing::handles(c.codepoint);
            if (drawable && !c.wide && c.text.size() == 1 && isGridSafe(c.codepoint)) {
                line += c.text;
                const bool underCursor = cursorRow && x >= f.cursorX && x < f.cursorX + cursorW;
                const Look look{underCursor ? f.background : c.fg, quint32(c.flags) & lookFlags};
                if (!formats.isEmpty() && formats.last().start + formats.last().length == x && look == lastLook) {
                    formats.last().length++;
                } else {
                    QTextCharFormat fmt;
                    fmt.setForeground(colorFor(x, c));
                    fmt.setFont(fontFor(c), QTextCharFormat::FontPropertiesAll);
                    formats.append({x, 1, fmt});
                    lastLook = look;
                }
            } else {
                line += QLatin1Char(' ');
                if (drawable) loose.push_back({x, &c});
            }
        }
        if (!line.trimmed().isEmpty()) {
            QTextLayout layout(line, m_font);
            QTextOption opt;
            opt.setWrapMode(QTextOption::NoWrap);
            layout.setTextOption(opt);
            layout.setFormats(formats);
            layout.setCacheEnabled(false);
            layout.beginLayout();
            QTextLine tl = layout.createLine();
            tl.setLineWidth(1e6);
            layout.endLayout();
            tl.setPosition(QPointF(0, m_ascent - tl.ascent()));
            node->addTextLayout(QPointF(ox, top), &layout);
        }
        for (const Loose& l : loose) {
            // A cell drawn on its own needs no letter spacing (spacing would
            // split an emoji sequence apart), and emoji go to the color emoji
            // font first so a sequence shapes as one glyph.
            QFont font = fontFor(*l.cell);
            font.setLetterSpacing(QFont::AbsoluteSpacing, 0);
            if (isEmoji(l.cell->text)) font.setFamilies({QStringLiteral("emoji"), m_font.family()});
            QTextLayout layout(l.cell->text, font);
            QTextCharFormat fmt;
            fmt.setForeground(colorFor(l.x, *l.cell));
            layout.setFormats({{0, int(l.cell->text.size()), fmt}});
            layout.beginLayout();
            QTextLine tl = layout.createLine();
            tl.setLineWidth(1e6);
            layout.endLayout();
            // Center the glyph in its cell(s): fallback fonts rarely match the
            // primary font's advance.
            const qreal span = m_cellW * (l.cell->wide ? 2 : 1);
            const qreal dx = std::max(0.0, (span - tl.naturalTextWidth()) / 2);
            tl.setPosition(QPointF(0, m_ascent - tl.ascent()));
            node->addTextLayout(QPointF(ox + l.x * m_cellW + std::round(dx * m_dpr) / m_dpr, top), &layout);
        }
    }

    // Text being composed in an input method, drawn at the cursor.
    if (!m_preedit.isEmpty()) {
        if (!root->preedit) {
            root->preedit = win->createTextNode();
            root->preedit->setRenderType(QSGTextNode::NativeRendering);
            root->appendChildNode(root->preedit);
        }
        root->preedit->clear();
        QTextLayout layout(m_preedit, m_font);
        QTextCharFormat fmt;
        fmt.setForeground(QColor(f.foreground));
        fmt.setFontUnderline(true);
        fmt.setBackground(QColor(f.selection));
        layout.setFormats({{0, int(m_preedit.size()), fmt}});
        layout.beginLayout();
        QTextLine tl = layout.createLine();
        tl.setLineWidth(1e6);
        layout.endLayout();
        tl.setPosition(QPointF(0, m_ascent - tl.ascent()));
        root->preedit->addTextLayout(QPointF(ox + f.cursorX * m_cellW, oy + f.cursorY * m_cellH), &layout);
    } else if (root->preedit) {
        root->removeChildNode(root->preedit);
        delete root->preedit;
        root->preedit = nullptr;
    }
    return root;
}

void TerminalView::releaseResources() {}

// --- input: keyboard ---------------------------------------------------------------

bool TerminalView::sendKey(QKeyEvent* e, GhosttyKeyAction action) {
    const GhosttyKey key = keymap::physicalKey(e);
    const QString text = e->text();
    if (key == GHOSTTY_KEY_UNIDENTIFIED && text.isEmpty()) return false;
    // Shift that went into producing the text (":" from Shift+;) is consumed:
    // under the kitty protocol an unconsumed Shift would send the key as
    // Shift+; instead of the ":" it typed, and nvim or Claude Code would never
    // see a colon or a capital letter.
    GhosttyMods consumed = 0;
    if ((e->modifiers() & Qt::ShiftModifier) && !text.isEmpty() && text[0].isPrint()) consumed |= GHOSTTY_MODS_SHIFT;
    const QByteArray bytes = m_core->encodeKey(key, keymap::mods(e->modifiers()), action, text,
                                               keymap::unshiftedCodepoint(e), false, consumed);
    if (qEnvironmentVariableIsSet("CORTLAND_DEBUG_KEYS"))
        qInfo() << "key" << e->key() << e->modifiers() << "action" << int(action) << "->" << bytes;
    if (bytes.isEmpty()) return action == GHOSTTY_KEY_ACTION_RELEASE || key != GHOSTTY_KEY_UNIDENTIFIED;
    if (action != GHOSTTY_KEY_ACTION_RELEASE) {
        if (m_scrollOnKeystroke && !m_scroll.atBottom()) m_core->scrollToBottom();
        hidePointerWhileTyping();
        resetBlink();
        userInput(bytes);
    }
    if (m_pty) m_pty->write(bytes);
    return true;
}

void TerminalView::keyPressEvent(QKeyEvent* e) {
    m_lastKey.start();
    {
        // Track unsent input, so messages from other agents wait for it.
        const auto m = e->modifiers() & ~Qt::KeypadModifier;
        const int k = e->key();
        if ((k == Qt::Key_Return || k == Qt::Key_Enter) && !(m & Qt::ShiftModifier)) m_unsent = false;  // Shift+Enter: a newline
        else if (k == Qt::Key_Escape) m_unsent = false;
        else if (m == Qt::ControlModifier && (k == Qt::Key_C || k == Qt::Key_U)) m_unsent = false;
        else if (!(m & (Qt::ControlModifier | Qt::AltModifier)) && !e->text().isEmpty() && e->text().at(0).isPrint())
            m_unsent = true;
    }
    const auto mods = e->modifiers() & ~Qt::KeypadModifier;
    const auto ctrlShift = Qt::ControlModifier | Qt::ShiftModifier;
    if (mods == ctrlShift) {
        switch (e->key()) {
        case Qt::Key_C: copySelection(); return;
        case Qt::Key_V: pasteClipboard(); return;
        case Qt::Key_Up: jumpToPrompt(-1); return;
        case Qt::Key_Down: jumpToPrompt(1); return;
        default: break;
        }
    }
    if (mods == Qt::ShiftModifier) {
        switch (e->key()) {
        case Qt::Key_PageUp: scrollPage(-1); return;
        case Qt::Key_PageDown: scrollPage(1); return;
        case Qt::Key_Insert: pasteClipboard(); return;
        default: break;
        }
    }
    if (mods == Qt::ControlModifier) {
        switch (e->key()) {
        case Qt::Key_Equal: case Qt::Key_Plus: zoom(1); return;
        case Qt::Key_Minus: zoom(-1); return;
        case Qt::Key_0: resetZoom(); return;
        default: break;
        }
    }
    if (sendKey(e, e->isAutoRepeat() ? GHOSTTY_KEY_ACTION_REPEAT : GHOSTTY_KEY_ACTION_PRESS))
        m_pressedKeys.insert(int(keymap::physicalKey(e)));
    else
        QQuickItem::keyPressEvent(e);
}

void TerminalView::keyReleaseEvent(QKeyEvent* e) {
    if (e->isAutoRepeat()) return;
    if (!m_pressedKeys.remove(int(keymap::physicalKey(e)))) return;
    sendKey(e, GHOSTTY_KEY_ACTION_RELEASE);
}

void TerminalView::inputMethodEvent(QInputMethodEvent* e) {
    if (!e->commitString().isEmpty()) {
        // Committed text from an input method has no physical key; the encoder
        // sends it as plain text in every keyboard mode.
        QByteArray bytes = m_core->encodeKey(GHOSTTY_KEY_UNIDENTIFIED, 0, GHOSTTY_KEY_ACTION_PRESS,
                                             e->commitString(), 0);
        if (bytes.isEmpty()) bytes = e->commitString().toUtf8();
        if (m_scrollOnKeystroke && !m_scroll.atBottom()) m_core->scrollToBottom();
        hidePointerWhileTyping();
        userInput(bytes);
        if (m_pty) m_pty->write(bytes);
        resetBlink();
    }
    if (e->preeditString() != m_preedit) {
        m_preedit = e->preeditString();
        update();
    }
    e->accept();
}

QVariant TerminalView::inputMethodQuery(Qt::InputMethodQuery q) const {
    switch (q) {
    case Qt::ImEnabled: return true;
    case Qt::ImHints: return int(Qt::ImhNoPredictiveText | Qt::ImhNoAutoUppercase);
    case Qt::ImCursorRectangle:
        return QRectF(m_padding + m_frame.cursorX * m_cellW, m_padding + m_frame.cursorY * m_cellH, m_cellW, m_cellH);
    case Qt::ImFont: return m_font;
    case Qt::ImCursorPosition: return 0;
    case Qt::ImSurroundingText: return QString();
    default: return QQuickItem::inputMethodQuery(q);
    }
}

void TerminalView::resetBlink() {
    m_blinkOn = true;
    if (hasActiveFocus() && m_cursorBlinkEnabled) m_blinkTimer.start();
    update();
}

// --- input: mouse --------------------------------------------------------------------

QPoint TerminalView::cellAt(QPointF pos) const {
    const int x = int(std::floor((pos.x() - m_padding) / m_cellW));
    const int y = int(std::floor((pos.y() - m_padding) / m_cellH)) + m_paintOffsetRows;
    return QPoint(std::clamp(x, 0, std::max(0, m_cols - 1)), std::clamp(y, 0, std::max(0, m_rows - 1)));
}

static GhosttyMouseButton toGhostty(Qt::MouseButton b) {
    switch (b) {
    case Qt::LeftButton: return GHOSTTY_MOUSE_BUTTON_LEFT;
    case Qt::RightButton: return GHOSTTY_MOUSE_BUTTON_RIGHT;
    case Qt::MiddleButton: return GHOSTTY_MOUSE_BUTTON_MIDDLE;
    case Qt::BackButton: return GHOSTTY_MOUSE_BUTTON_EIGHT;
    case Qt::ForwardButton: return GHOSTTY_MOUSE_BUTTON_NINE;
    default: return GHOSTTY_MOUSE_BUTTON_UNKNOWN;
    }
}

bool TerminalView::reportMouse(GhosttyMouseAction action, Qt::MouseButton button, Qt::KeyboardModifiers mods,
                               QPointF pos, Qt::MouseButtons held) {
    // As on the Mac: only a full-screen program (the alternate screen: vim,
    // lazygit) that turned on mouse tracking gets clicks and drags. On the
    // normal screen they belong to Cortland even when the program asked for
    // them. Claude Code and other inline REPLs keep tracking on, which made a
    // drag unable to select and a click able to pick whatever prompt option
    // sat under the pointer. Shift always selects, by convention.
    if (!m_core->mouseTracking() || (mods & Qt::ShiftModifier) || !m_core->alternateScreen()) return false;
    // Hover isn't sent, only a drag: a program that re-renders on every
    // pixel of pointer motion flickers.
    if (action == GHOSTTY_MOUSE_ACTION_MOTION && held == Qt::NoButton) return true;
    // The click that switched to this pane only does that, as on the Mac.
    if (m_focusClick & (action == GHOSTTY_MOUSE_ACTION_MOTION ? held : Qt::MouseButtons(button))) return true;
    const QByteArray bytes =
        m_core->encodeMouse(action, toGhostty(button), keymap::mods(mods), pos * m_dpr, held != Qt::NoButton);
    if (!bytes.isEmpty() && m_pty) m_pty->write(bytes);
    return true;
}

std::optional<links::Target> TerminalView::linkTargetAt(QPoint cell) const {
    const QString cwd = workingDirectory();
    const QString osc8 = m_core->hyperlinkAt(cell);
    if (!osc8.isEmpty()) return links::target(osc8, cwd, links::isRegularFile);
    // The logical line: the clicked row with the rows it soft-wraps from and
    // into, so a path broken across rows is read whole.
    int top = cell.y(), bottom = cell.y();
    while (top > 0 && m_core->rowWraps(top - 1)) --top;
    while (bottom < m_rows - 1 && m_core->rowWraps(bottom)) ++bottom;
    QString text;
    int offset = 0;
    for (int y = top; y <= bottom; ++y) {
        QList<int> starts;
        const QString row = m_core->rowText(y, &starts);
        if (y == cell.y())
            offset = int(text.size()) + (cell.x() < starts.size() ? starts[cell.x()] : int(row.size()));
        // Only the last row's trailing blanks are padding; a wrapped row is
        // full by definition.
        text += row;
    }
    return links::targetAt(text, offset, cwd, links::isRegularFile);
}

void TerminalView::mousePressEvent(QMouseEvent* e) {
    // Before the focus moves here. Every press decides anew for its button, so
    // a release that never came can't cost a later click. A double-click event
    // follows a press of its own, which has decided.
    if (e->type() == QEvent::MouseButtonPress) m_focusClick.setFlag(e->button(), m_dimmed);
    forceActiveFocus(Qt::MouseFocusReason);
    e->accept();
    const QPoint cell = cellAt(e->position());
    // Ctrl+click on a file or link is Cortland's even inside a program that
    // tracks the mouse, as ⌘+click is on the Mac; on anything else it goes
    // on to the program or the selection as usual.
    m_linkClick = false;
    if (e->button() == Qt::LeftButton && (e->modifiers() & Qt::ControlModifier) && m_allowHyperlinks) {
        if (const auto t = linkTargetAt(cell)) {
            m_linkClick = true;
            if (t->kind == links::Target::File) emit fileActivated(t->path, t->line, t->column);
            else emit linkActivated(t->url);
            return;
        }
    }
    // A plain click clears a selection even when the click itself goes to
    // the program (a full-screen one tracking the mouse, where selecting
    // took Shift): otherwise only another Shift+click could clear it.
    if (e->button() == Qt::LeftButton && !(e->modifiers() & Qt::ShiftModifier) && m_core->hasSelection()) {
        m_core->selectionClear();
        m_frameDirty = true;
        requestFrame();
    }
    if (reportMouse(GHOSTTY_MOUSE_ACTION_PRESS, e->button(), e->modifiers(), e->position(), e->buttons()))
        return;
    if (e->button() == Qt::MiddleButton) {
        paste(QGuiApplication::clipboard()->text(QClipboard::Selection));
        return;
    }
    if (e->button() == Qt::LeftButton) {
        m_selecting = true;
        m_core->selectionPress(cell, e->position() * m_dpr, quint64(e->timestamp()) * 1000000ULL);
        requestFrame();
    }
}

void TerminalView::mouseDoubleClickEvent(QMouseEvent* e) {
    // Qt turns the second click into a double-click event; the selection
    // gesture counts clicks itself, so treat it as another press.
    mousePressEvent(e);
}

void TerminalView::mouseMoveEvent(QMouseEvent* e) {
    if (m_linkClick) return;
    if (reportMouse(GHOSTTY_MOUSE_ACTION_MOTION, Qt::NoButton, e->modifiers(), e->position(), e->buttons()))
        return;
    if (m_selecting && (e->buttons() & Qt::LeftButton)) {
        m_core->selectionDrag(cellAt(e->position()), e->position() * m_dpr, int(std::lround(m_cellW * m_dpr)),
                              int(std::lround(m_padding * m_dpr)), int(std::lround(height() * m_dpr)));
        requestFrame();
    }
}

void TerminalView::mouseReleaseEvent(QMouseEvent* e) {
    if (m_linkClick) {
        m_linkClick = false;
        return;
    }
    if (reportMouse(GHOSTTY_MOUSE_ACTION_RELEASE, e->button(), e->modifiers(), e->position(), e->buttons()))
        return;
    if (m_selecting && e->button() == Qt::LeftButton) {
        m_selecting = false;
        m_core->selectionRelease(cellAt(e->position()));
        // Selecting copies to the primary selection, as Linux terminals do,
        // so middle-click pastes it anywhere.
        const QString text = m_core->selectionText();
        if (!text.isEmpty()) QGuiApplication::clipboard()->setText(text, QClipboard::Selection);
        requestFrame();
    }
}

void TerminalView::hidePointerWhileTyping() {
    if (!m_mouseAutohide || m_pointerHidden || !isUnderMouse()) return;
    m_pointerHidden = true;
    m_pointerHiddenAt = mapFromGlobal(QCursor::pos());
    setCursor(Qt::BlankCursor);
}

void TerminalView::hoverMoveEvent(QHoverEvent* e) {
    // Hover motion is never reported (see reportMouse).
    if (m_pointerHidden) {
        if ((e->position() - m_pointerHiddenAt).manhattanLength() < 2) return;
        m_pointerHidden = false;
    }
    bool overLink = false;
    if ((e->modifiers() & Qt::ControlModifier) && m_allowHyperlinks) {
        const QPoint cell = cellAt(e->position());
        if (cell != m_hoverCell) {
            m_hoverCell = cell;
            m_hoverIsLink = linkTargetAt(cell).has_value();
        }
        overLink = m_hoverIsLink;
    } else {
        m_hoverCell = QPoint(-1, -1);
    }
    setCursor(overLink ? Qt::PointingHandCursor : Qt::IBeamCursor);
}

void TerminalView::wheelEvent(QWheelEvent* e) {
    // Touchpads report pixels, wheels report notches (120 per notch, 3 lines).
    const qreal lines = !e->pixelDelta().isNull() ? -e->pixelDelta().y() / m_cellH
                                                  : -e->angleDelta().y() / 120.0 * 3;
    m_wheelAccumulator += lines;
    const int whole = int(m_wheelAccumulator);
    if (whole == 0) return;
    m_wheelAccumulator -= whole;
    // On the normal screen the wheel scrolls Cortland's scrollback, which is
    // the program's output, even when the program tracks the mouse: scrolling
    // over an inline prompt must not pick an option.
    if (m_core->mouseTracking() && m_core->alternateScreen() && !(e->modifiers() & Qt::ShiftModifier)) {
        const GhosttyMouseButton b = whole < 0 ? GHOSTTY_MOUSE_BUTTON_FOUR : GHOSTTY_MOUSE_BUTTON_FIVE;
        for (int i = 0; i < std::abs(whole); ++i) {
            const QByteArray bytes = m_core->encodeMouse(GHOSTTY_MOUSE_ACTION_PRESS, b,
                                                         keymap::mods(e->modifiers()), e->position() * m_dpr,
                                                         false);
            if (m_pty) m_pty->write(bytes);
        }
        return;
    }
    if (m_core->alternateScreen()) {
        // Full-screen programs without mouse support get arrow keys.
        for (int i = 0; i < std::abs(whole); ++i) {
            QKeyEvent k(QEvent::KeyPress, whole < 0 ? Qt::Key_Up : Qt::Key_Down, Qt::NoModifier);
            sendKey(&k, GHOSTTY_KEY_ACTION_PRESS);
        }
        return;
    }
    m_core->scrollRows(whole);
    requestFrame();
}

void TerminalView::focusInEvent(QFocusEvent* e) {
    QQuickItem::focusInEvent(e);
    const QByteArray b = m_core->encodeFocus(true);
    if (!b.isEmpty() && m_pty) m_pty->write(b);
    resetBlink();
}

void TerminalView::focusOutEvent(QFocusEvent* e) {
    QQuickItem::focusOutEvent(e);
    const QByteArray b = m_core->encodeFocus(false);
    if (!b.isEmpty() && m_pty) m_pty->write(b);
    m_blinkTimer.stop();
    m_pressedKeys.clear();
    m_blinkOn = true;
    update();
}

// --- actions -------------------------------------------------------------------------

void TerminalView::sendText(const QString& text) { if (m_pty) m_pty->write(text.toUtf8()); }

void TerminalView::paste(const QString& text) {
    if (text.isEmpty()) return;
    if (!m_scroll.atBottom()) m_core->scrollToBottom();
    const QByteArray bytes = m_core->encodePaste(text);
    userInput(bytes);
    if (m_pty) m_pty->write(bytes);
}

// Text pastes as text. With no text, copied files paste as their quoted
// paths, and an image (a screenshot) depends on who's listening, as on the
// Mac: at a shell prompt it's saved as a PNG and its path pasted; a running
// program gets Ctrl+V, which is how Claude Code and Codex read a clipboard
// image themselves on Linux.
void TerminalView::pasteClipboard() {
    const QMimeData* md = QGuiApplication::clipboard()->mimeData();
    if (!md) return;
    m_unsent = true;
    const QString text = md->text();
    if (!text.isEmpty()) {
        paste(text);
        return;
    }
    const QStringList files = localFiles(md);
    if (!files.isEmpty()) {
        paste(droppaths::typedText(files));
        return;
    }
    const QByteArray png = pngFrom(md);
    if (png.isEmpty()) return;
    if (hasRunningProcess()) {
        const QByteArray ctrlV("\x16");
        userInput(ctrlV);
        if (m_pty) m_pty->write(ctrlV);
        return;
    }
    const QString path = droppaths::storePng(png);
    if (!path.isEmpty()) paste(droppaths::typedText({path}));
}

void TerminalView::dragEnterEvent(QDragEnterEvent* e) {
    if (!localFiles(e->mimeData()).isEmpty() || e->mimeData()->hasImage() || e->mimeData()->hasFormat("image/png"))
        e->acceptProposedAction();
    else
        e->ignore();
}

void TerminalView::dragMoveEvent(QDragMoveEvent* e) { e->acceptProposedAction(); }

void TerminalView::dropEvent(QDropEvent* e) {
    QStringList paths = localFiles(e->mimeData());
    if (paths.isEmpty()) {
        const QString saved = droppaths::storePng(pngFrom(e->mimeData()));
        if (saved.isEmpty()) {
            e->ignore();
            return;
        }
        paths << saved;
    }
    paste(droppaths::typedText(paths));
    e->acceptProposedAction();
}

void TerminalView::copySelection() {
    const QString text = m_core->selectionText();
    if (!text.isEmpty()) QGuiApplication::clipboard()->setText(text);
}

void TerminalView::scrollToFraction(qreal fraction) {
    if (!m_scroll.total) return;
    const qreal maxOffset = qreal(m_scroll.total - std::min(m_scroll.total, m_scroll.length));
    m_core->scrollToRow(quint64(std::clamp(fraction, 0.0, 1.0) * maxOffset));
    requestFrame();
}

void TerminalView::scrollPage(int direction) {
    m_core->scrollRows(direction * std::max(1, m_rows - 1));
    requestFrame();
}

void TerminalView::refreshBranch() {
    // headAt reads files up the directory tree, which can stall on a slow
    // or network mount, so it runs off the GUI thread. One read at a time;
    // asks while it runs fold into one more read when it's done.
    if (m_branchWatcher) {
        m_branchPending = true;
        return;
    }
    m_branchPending = false;
    m_branchWatcher = new QFutureWatcher<git::HeadInfo>(this);
    connect(m_branchWatcher, &QFutureWatcher<git::HeadInfo>::finished, this, [this] {
        const git::HeadInfo head = m_branchWatcher->result();
        m_branchWatcher->deleteLater();
        m_branchWatcher = nullptr;
        if (head.root != m_repoRoot || head.branch != m_branch || head.linkedWorktree != m_inWorktree) {
            m_repoRoot = head.root;
            m_branch = head.branch;
            m_inWorktree = head.linkedWorktree;
            emit branchChanged();
        }
        if (m_branchPending) refreshBranch();
    });
    const QString dir = workingDirectory();
    m_branchWatcher->setFuture(QtConcurrent::run([dir] { return git::headAt(dir); }));
}

QVariantMap TerminalView::find(const QString& needle, int direction) {
    const TerminalCore::FindResult r = m_core->find(needle, direction);
    requestFrame();
    return {{"index", r.index}, {"total", r.total}};
}

void TerminalView::endFind() {
    m_core->endFind();
    requestFrame();
}

void TerminalView::jumpToPrompt(int direction) {
    m_core->scrollPrompts(direction);
    requestFrame();
}

QString TerminalView::visibleText() const { return m_core->visibleText(); }

void TerminalView::zoom(qreal delta) {
    m_font.setPointSizeF(std::clamp(m_font.pointSizeF() + delta, 5.0, 48.0));
    updateMetrics();
    relayout();
}

void TerminalView::resetZoom() {
    m_font.setPointSizeF(m_baseFontSize);
    updateMetrics();
    relayout();
}

// --- automation --------------------------------------------------------------------

QStringList TerminalView::paneEnvironment() const {
    const QString config = QDir::homePath() + QStringLiteral("/.config/cortland");
    QStringList env = m_environment;
    env << QStringLiteral("TERM_PROGRAM=Cortland")
        << QStringLiteral("TERM_PROGRAM_VERSION=") + QCoreApplication::applicationVersion()
        << QStringLiteral("CORTLAND_ENV=1")
        << QStringLiteral("CORTLAND_SOCKET_PATH=") + Automation::socketPath()
        << QStringLiteral("CORTLAND_APPROVAL_MODE=ask")
        << QStringLiteral("CORTLAND_APPROVAL_MODE_FILE=") + config + QStringLiteral("/approval-mode")
        << QStringLiteral("CORTLAND_SHIM_DIR=") + config + QStringLiteral("/shims");
    if (!m_paneId.isEmpty()) env << QStringLiteral("CORTLAND_PANE_ID=") + m_paneId;
    env << QStringLiteral("CORTLAND_PROOF_DIR=") + proofdir::ensure(m_paneId);
    return env;
}

void TerminalView::setPaneId(const QString& id) {
    if (id == m_paneId) return;
    m_paneId = id.toLower();
    if (Automation::instance()) Automation::instance()->registerPane(this);
    emit paneIdChanged();
}

void TerminalView::setTabId(const QString& id) {
    if (id == m_tabId) return;
    m_tabId = id.toLower();
    emit tabIdChanged();
}

qint64 TerminalView::processId() const { return m_pty && m_pty->pid() > 0 ? m_pty->pid() : 0; }

void TerminalView::handleOutput(const QByteArray& data) {
    // A selection is anchored to its text, so scrollback moving keeps it;
    // a program redrawing those cells in place (an agent's TUI) leaves it
    // over text it no longer matches, and it goes. It was copied to the
    // primary selection when the mouse let go.
    // The text is kept from the last check while the selection itself
    // hasn't changed, so each chunk formats it once, not twice.
    const bool hadSelection = !m_selecting && m_core->hasSelection();
    QString selectedBefore;
    if (hadSelection)
        selectedBefore = m_selectionCheckGeneration == m_core->selectionGeneration() && m_selectionCheckValid
                             ? m_selectionCheckText
                             : m_core->selectionText();
    // A switch to the alternate screen hides the main screen from the
    // engine's formatter, so its text is saved at the switch.
    qsizetype cut = -1;
    for (const char* seq : {"\x1b[?1049h", "\x1b[?1047h", "\x1b[?47h"}) {
        const qsizetype at = data.indexOf(seq);
        if (at >= 0 && (cut < 0 || at < cut)) cut = at;
    }
    if (cut >= 0 && !m_core->alternateScreen()) {
        m_core->feed(data.left(cut));
        m_mainHistory = m_core->screenText();
        m_core->feed(data.mid(cut));
    } else {
        m_core->feed(data);
    }
    if (m_scrollOnOutput && !m_scroll.atBottom()) m_core->scrollToBottom();
    m_selectionCheckValid = false;
    if (hadSelection) {
        const bool still = m_core->hasSelection();
        QString after = still ? m_core->selectionText() : QString();
        if (!still || after != selectedBefore) {
            m_core->selectionClear();
            m_frameDirty = true;
        } else {
            m_selectionCheckText = std::move(after);
            m_selectionCheckGeneration = m_core->selectionGeneration();
            m_selectionCheckValid = true;
        }
    }

    // Counted, not encoded: the chunk's UTF-8 length, and on a trim only the
    // dropped head's (cut between characters, never inside a pair).
    const QString text = m_decoder(data);
    m_raw += text;
    m_total += StreamScanner::utf8Length(text);
    if (m_raw.size() > 80000) {
        const qsizetype cut = StreamScanner::tailStart(m_raw, 64000);
        m_dropped += StreamScanner::utf8Length(QStringView(m_raw).left(cut));
        m_raw.remove(0, cut);
    }

    offerServer(text);

    // Walk the marks in order, so a command's output is exactly the bytes
    // between its C and D marks, even when both arrive in one chunk.
    qsizetype pos = 0;
    auto capture = [&](qsizetype upTo) {
        // A stateful decoder: a character split across two reads stays whole.
        if (m_recording && upTo > pos) {
            if (!m_core->alternateScreen() && m_current.output.size() < 256000)
                m_current.output += QString(m_outputDecoder(data.mid(pos, upTo - pos))).left(256000 - m_current.output.size());
            else
                m_outputDecoder.resetState();
        }
        pos = std::max(pos, upTo);
    };
    for (const StreamScanner::Event& ev : m_scanner.feed(data)) {
        capture(ev.start);
        pos = std::max(pos, ev.end);
        if (ev.kind == StreamScanner::Event::AgentToken) {
            m_agent->handleToken(ev.value);
        } else if (ev.value == "C") {
            m_recording = true;
            m_current = CommandRecord{};
            m_outputDecoder.resetState();
            m_current.command = QString::fromUtf8(QByteArray::fromBase64(ev.param.toLatin1())).trimmed();
            // Seen again as cortlandd replays the pane: when it really started
            // isn't known, so neither is how long it takes.
            if (replaying()) m_commandClock.invalidate();
            else m_commandClock.start();
        } else if (ev.value == "D") {
            bool ok = false;
            const int code = ev.param.section(';', 0, 0).toInt(&ok);
            finishRecord(ok ? code : 0);
        }
    }
    capture(data.size());

    // The screen-reading detector looks at what was printed last (its prompt
    // check keeps only a few thousand characters), so a flood is cut to its
    // tail before it is lowercased and scanned.
    if (!m_agent->hookAuthoritative())
        m_agent->handleOutput(StreamScanner::transcript(
            text.size() > 16384 ? text.sliced(StreamScanner::tailStart(text, 16384)) : text));
    // Only a pending wait_output listens; don't strip a flood for nobody.
    if (isSignalConnected(QMetaMethod::fromSignal(&TerminalView::matcherOutput)))
        emit matcherOutput(StreamScanner::stripCsi(text));
    emit outputReceived(data);
    requestOutputFrame();
}

void TerminalView::finishRecord(int exitCode) {
    const bool recorded = m_recording;
    if (m_recording) {
        m_recording = false;
        m_current.exitCode = exitCode;
        m_current.duration = m_commandClock.isValid() ? m_commandClock.elapsed() / 1000.0 : -1;
        m_current.output = StreamScanner::stripCsi(StreamScanner::stripOsc(m_current.output))
                               .replace(QStringLiteral("\r\n"), QStringLiteral("\n"))
                               .trimmed();
        m_records.append(m_current);
        while (m_records.size() > 100) m_records.removeFirst();
        // Past 2,000,000 characters in total, older outputs keep their tail.
        qsizetype total = 0;
        for (const auto& r : m_records) total += r.output.size();
        for (int i = 0; total > 2000000 && i < m_records.size() - 1; ++i) {
            if (m_records[i].output.size() <= 8000) continue;
            total -= m_records[i].output.size() - 8000;
            m_records[i].output = m_records[i].output.right(8000);
        }
    }
    const CommandRecord last = m_records.isEmpty() ? CommandRecord{} : m_records.last();
    emit commandCompleted(last.command, exitCode, recorded ? last.duration : -1, recorded);
    m_agent->commandFinished();
}

void TerminalView::userInput(const QByteArray& bytes) { m_agent->handleInput(bytes); }

QString TerminalView::readVisible(int lines) const {
    QStringList rows = m_core->visibleLines(true);
    // The bottom 12 rows, as on the Mac, where an agent's dialogs sit. Blank
    // rows below the last text don't count, so a screen that isn't full yet
    // reads as its text rather than as empty lines.
    while (!rows.isEmpty() && rows.last().trimmed().isEmpty()) rows.removeLast();
    if (rows.size() > 12) rows = rows.mid(rows.size() - 12);
    if (lines > 0 && rows.size() > lines) rows = rows.mid(rows.size() - lines);
    return rows.join('\n');
}

static QString lastLines(const QString& text, int lines) {
    if (lines <= 0) return text;
    QStringList rows = text.split('\n');
    if (rows.size() > lines) rows = rows.mid(rows.size() - lines);
    return rows.join('\n');
}

static QString dropTrailingBlank(QString s) {
    while (!s.isEmpty() && (s.endsWith('\n') || s.endsWith(' '))) s.chop(1);
    return s;
}

TerminalView::RecentRead TerminalView::readRecent(int lines, const QString& since) const {
    RecentRead out;
    const QString generation = QString::number(processId());
    out.cursor = generation + ':' + QString::number(m_total);

    // A cursor is valid only for this process and while its bytes are still
    // retained; anything else is a full re-read, flagged as truncated.
    bool valid = false;
    qint64 offset = 0;
    if (!since.isEmpty()) {
        const QString gen = since.section(':', 0, 0), off = since.section(':', 1);
        bool okGen = false, okOff = false;
        gen.toLongLong(&okGen);
        offset = off.toLongLong(&okOff);
        valid = okGen && okOff && gen == generation && offset >= m_dropped && offset <= m_total;
    }
    const bool alternate = m_core->alternateScreen();

    if (valid) {
        if (alternate) {
            // A full-screen program redraws in place: return its current
            // frame, or nothing if no output arrived since the cursor.
            out.text = offset >= m_total ? QString() : lastLines(dropTrailingBlank(m_core->screenText()), lines);
            return out;
        }
        const QByteArray bytes = m_raw.toUtf8().mid(offset - m_dropped);
        out.text = lastLines(StreamScanner::transcript(QString::fromUtf8(bytes)), lines);
        return out;
    }
    out.truncated = !since.isEmpty();
    if (alternate) {
        const QString main = dropTrailingBlank(m_mainHistory);
        const QString frame = dropTrailingBlank(m_core->screenText());
        out.text = lastLines(main.isEmpty() ? frame : main + '\n' + frame, lines);
    } else {
        out.text = lastLines(dropTrailingBlank(m_core->screenText()), lines);
    }
    return out;
}

QList<CommandRecord> TerminalView::commandRecords(int lines) const {
    if (lines <= 0 || lines >= m_records.size()) return m_records;
    return m_records.mid(m_records.size() - lines);
}

bool TerminalView::outputContains(const QString& match) const {
    return matcherText().contains(match) || readVisible().contains(match);
}

bool TerminalView::sendKeyName(const QString& key) {
    const QString k = key.toLower();
    const bool app = m_core->modeEnabled(GHOSTTY_MODE_CURSOR_KEYS);
    QByteArray bytes;
    if (k == "enter" || k == "return") bytes = "\r";
    else if (k == "tab") bytes = "\t";
    else if (k == "escape" || k == "esc") bytes = "\x1b";
    else if (k == "backspace") bytes = "\x7f";
    else if (k == "ctrl-c" || k == "control-c") bytes = "\x03";
    else if (k == "ctrl-d" || k == "control-d") bytes = "\x04";
    else if (k == "up") bytes = app ? "\x1bOA" : "\x1b[A";
    else if (k == "down") bytes = app ? "\x1bOB" : "\x1b[B";
    else if (k == "right") bytes = app ? "\x1bOC" : "\x1b[C";
    else if (k == "left") bytes = app ? "\x1bOD" : "\x1b[D";
    else return false;
    if (m_pty) m_pty->write(bytes);
    return true;
}

void TerminalView::reportAgentStatus(const QString& token, int protocolVersion) {
    if (protocolVersion < 2 && !m_staleWarned) {
        m_staleWarned = true;
        qWarning().noquote() << QStringLiteral(
            "Pane %1: agent-status hook reported wire protocol v%2, but this build speaks v2. The installed "
            "cortland-agent-status is stale; relaunch Cortland to refresh ~/.local/bin.")
                                    .arg(m_paneId).arg(protocolVersion);
        m_notice = tr("Agent status helper is out of date. Relaunch Cortland or re-run the installer.");
        emit noticeChanged();
    }
    m_agent->handleToken(token);
}

void TerminalView::setServerUrl(const QString& url) {
    if (url.isEmpty()) m_serverTimer.stop();
    else m_serverTimer.start();
    if (url == m_serverUrl) return;
    m_serverUrl = url;
    emit serverUrlChanged();
}

void TerminalView::offerServer(const QString& output) {
    // Old output says nothing about now, and in a remote window or a sandbox
    // without network, localhost isn't this computer's.
    if (replaying() || DaemonPty::isRemoteMode() || (m_sandboxed && !m_sandboxAllowNetwork)) return;
    if (const QString url = m_serverBanner.feed(output); !url.isEmpty()) setServerUrl(url);
}

void TerminalView::dismissNotice() {
    m_notice.clear();
    emit noticeChanged();
}

// `[behavior] audible_bell`: the sound theme's bell through libcanberra,
// else the freedesktop bell file through PipeWire or PulseAudio. At most a
// few a second, so a runaway program can't machine-gun it.
void TerminalView::ringBell() {
    if (!m_audibleBell) return;
    static QElapsedTimer last;
    if (last.isValid() && last.elapsed() < 250) return;
    last.start();
    // Which player (and its arguments) is looked up once: a PATH walk per
    // bell added up when a program rings it in a loop.
    static const QStringList player = [] {
        const QString file = QStringLiteral("/usr/share/sounds/freedesktop/stereo/bell.oga");
        const QString canberra = QStandardPaths::findExecutable("canberra-gtk-play");
        if (!canberra.isEmpty()) return QStringList{canberra, "-i", "bell", "-d", "Cortland"};
        if (!QFileInfo::exists(file)) return QStringList{};
        for (const char* name : {"pw-play", "paplay"}) {
            const QString exe = QStandardPaths::findExecutable(name);
            if (!exe.isEmpty()) return QStringList{exe, file};
        }
        return QStringList{};
    }();
    if (!player.isEmpty()) QProcess::startDetached(player.first(), player.mid(1));
}
