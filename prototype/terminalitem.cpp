#include "terminalitem.h"
#include "ptyprocess.h"

#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QPainter>
#include <QTimer>
#include <cmath>

namespace {

GhosttyKey mapKey(int qtKey, bool keypad) {
    static const GhosttyKey letters[] = {
        GHOSTTY_KEY_A, GHOSTTY_KEY_B, GHOSTTY_KEY_C, GHOSTTY_KEY_D, GHOSTTY_KEY_E, GHOSTTY_KEY_F,
        GHOSTTY_KEY_G, GHOSTTY_KEY_H, GHOSTTY_KEY_I, GHOSTTY_KEY_J, GHOSTTY_KEY_K, GHOSTTY_KEY_L,
        GHOSTTY_KEY_M, GHOSTTY_KEY_N, GHOSTTY_KEY_O, GHOSTTY_KEY_P, GHOSTTY_KEY_Q, GHOSTTY_KEY_R,
        GHOSTTY_KEY_S, GHOSTTY_KEY_T, GHOSTTY_KEY_U, GHOSTTY_KEY_V, GHOSTTY_KEY_W, GHOSTTY_KEY_X,
        GHOSTTY_KEY_Y, GHOSTTY_KEY_Z};
    static const GhosttyKey digits[] = {
        GHOSTTY_KEY_DIGIT_0, GHOSTTY_KEY_DIGIT_1, GHOSTTY_KEY_DIGIT_2, GHOSTTY_KEY_DIGIT_3,
        GHOSTTY_KEY_DIGIT_4, GHOSTTY_KEY_DIGIT_5, GHOSTTY_KEY_DIGIT_6, GHOSTTY_KEY_DIGIT_7,
        GHOSTTY_KEY_DIGIT_8, GHOSTTY_KEY_DIGIT_9};
    if (qtKey >= Qt::Key_A && qtKey <= Qt::Key_Z) return letters[qtKey - Qt::Key_A];
    if (qtKey >= Qt::Key_0 && qtKey <= Qt::Key_9 && !keypad) return digits[qtKey - Qt::Key_0];
    if (qtKey >= Qt::Key_F1 && qtKey <= Qt::Key_F12) return GhosttyKey(GHOSTTY_KEY_F1 + (qtKey - Qt::Key_F1));
    switch (qtKey) {
    case Qt::Key_Return: return keypad ? GHOSTTY_KEY_NUMPAD_ENTER : GHOSTTY_KEY_ENTER;
    case Qt::Key_Enter: return GHOSTTY_KEY_NUMPAD_ENTER;
    case Qt::Key_Tab: case Qt::Key_Backtab: return GHOSTTY_KEY_TAB;
    case Qt::Key_Backspace: return GHOSTTY_KEY_BACKSPACE;
    case Qt::Key_Escape: return GHOSTTY_KEY_ESCAPE;
    case Qt::Key_Space: return GHOSTTY_KEY_SPACE;
    case Qt::Key_Delete: return GHOSTTY_KEY_DELETE;
    case Qt::Key_Insert: return GHOSTTY_KEY_INSERT;
    case Qt::Key_Home: return GHOSTTY_KEY_HOME;
    case Qt::Key_End: return GHOSTTY_KEY_END;
    case Qt::Key_PageUp: return GHOSTTY_KEY_PAGE_UP;
    case Qt::Key_PageDown: return GHOSTTY_KEY_PAGE_DOWN;
    case Qt::Key_Up: return GHOSTTY_KEY_ARROW_UP;
    case Qt::Key_Down: return GHOSTTY_KEY_ARROW_DOWN;
    case Qt::Key_Left: return GHOSTTY_KEY_ARROW_LEFT;
    case Qt::Key_Right: return GHOSTTY_KEY_ARROW_RIGHT;
    case Qt::Key_Minus: case Qt::Key_Underscore: return GHOSTTY_KEY_MINUS;
    case Qt::Key_Equal: case Qt::Key_Plus: return GHOSTTY_KEY_EQUAL;
    case Qt::Key_BracketLeft: case Qt::Key_BraceLeft: return GHOSTTY_KEY_BRACKET_LEFT;
    case Qt::Key_BracketRight: case Qt::Key_BraceRight: return GHOSTTY_KEY_BRACKET_RIGHT;
    case Qt::Key_Backslash: case Qt::Key_Bar: return GHOSTTY_KEY_BACKSLASH;
    case Qt::Key_Semicolon: case Qt::Key_Colon: return GHOSTTY_KEY_SEMICOLON;
    case Qt::Key_Apostrophe: case Qt::Key_QuoteDbl: return GHOSTTY_KEY_QUOTE;
    case Qt::Key_Comma: case Qt::Key_Less: return GHOSTTY_KEY_COMMA;
    case Qt::Key_Period: case Qt::Key_Greater: return GHOSTTY_KEY_PERIOD;
    case Qt::Key_Slash: case Qt::Key_Question: return GHOSTTY_KEY_SLASH;
    case Qt::Key_QuoteLeft: case Qt::Key_AsciiTilde: return GHOSTTY_KEY_BACKQUOTE;
    case Qt::Key_Shift: return GHOSTTY_KEY_SHIFT_LEFT;
    case Qt::Key_Control: return GHOSTTY_KEY_CONTROL_LEFT;
    case Qt::Key_Alt: return GHOSTTY_KEY_ALT_LEFT;
    case Qt::Key_Meta: case Qt::Key_Super_L: return GHOSTTY_KEY_META_LEFT;
    default: return GHOSTTY_KEY_UNIDENTIFIED;
    }
}

// The codepoint the key makes with no modifiers, which the kitty protocol
// reports alongside the key. Only the US-layout keys matter for the prototype.
uint32_t unshiftedFor(int qtKey) {
    if (qtKey >= Qt::Key_A && qtKey <= Qt::Key_Z) return uint32_t('a' + (qtKey - Qt::Key_A));
    if (qtKey >= Qt::Key_0 && qtKey <= Qt::Key_9) return uint32_t('0' + (qtKey - Qt::Key_0));
    switch (qtKey) {
    case Qt::Key_Space: return ' ';
    case Qt::Key_Minus: case Qt::Key_Underscore: return '-';
    case Qt::Key_Equal: case Qt::Key_Plus: return '=';
    case Qt::Key_BracketLeft: case Qt::Key_BraceLeft: return '[';
    case Qt::Key_BracketRight: case Qt::Key_BraceRight: return ']';
    case Qt::Key_Backslash: case Qt::Key_Bar: return '\\';
    case Qt::Key_Semicolon: case Qt::Key_Colon: return ';';
    case Qt::Key_Apostrophe: case Qt::Key_QuoteDbl: return '\'';
    case Qt::Key_Comma: case Qt::Key_Less: return ',';
    case Qt::Key_Period: case Qt::Key_Greater: return '.';
    case Qt::Key_Slash: case Qt::Key_Question: return '/';
    case Qt::Key_QuoteLeft: case Qt::Key_AsciiTilde: return '`';
    default: return 0;
    }
}

GhosttyMods modsFor(Qt::KeyboardModifiers m) {
    GhosttyMods out = 0;
    if (m & Qt::ShiftModifier) out |= GHOSTTY_MODS_SHIFT;
    if (m & Qt::ControlModifier) out |= GHOSTTY_MODS_CTRL;
    if (m & Qt::AltModifier) out |= GHOSTTY_MODS_ALT;
    if (m & Qt::MetaModifier) out |= GHOSTTY_MODS_SUPER;
    return out;
}

QRgb parseHex(const QString& s, QRgb fallback) {
    bool ok = false;
    uint v = QString(s).remove('#').trimmed().toUInt(&ok, 16);
    return ok ? QRgb(0xff000000u | v) : fallback;
}

} // namespace

TerminalItem::TerminalItem(QQuickItem* parent) : QQuickPaintedItem(parent) {
    setFlag(ItemAcceptsInputMethod, false);
    setFlag(ItemIsFocusScope, true);
    setAcceptedMouseButtons(Qt::AllButtons);
    setActiveFocusOnTab(true);
    setOpaquePainting(true);
    m_font = QFont(QStringLiteral("monospace"), 11);
    m_font.setStyleHint(QFont::Monospace);
    m_font.setKerning(false);
    updateMetrics();
}

void TerminalItem::setFontFamily(const QString& f) {
    m_font.setFamily(f);
    updateMetrics();
    relayout();
}

void TerminalItem::setFontSize(qreal s) {
    m_font.setPointSizeF(s);
    updateMetrics();
    relayout();
}

void TerminalItem::updateMetrics() {
    m_boldFont = m_font;
    m_boldFont.setBold(true);
    QFontMetricsF fm(m_font);
    // Whole-pixel cells keep backgrounds seamless and glyphs on a fixed grid.
    m_cellW = std::ceil(fm.horizontalAdvance(QLatin1Char('M')));
    m_cellH = std::ceil(fm.height());
    m_ascent = std::round(fm.ascent());
}

void TerminalItem::loadTheme() {
    // Omarchy writes a foot.ini for the current theme with the full 16-color
    // palette; reading it keeps the prototype on the user's colors.
    QString dir = m_themeDir.isEmpty()
                      ? QDir::homePath() + QStringLiteral("/.local/state/omarchy/current/theme")
                      : m_themeDir;
    QFile f(dir + QStringLiteral("/foot.ini"));
    if (!f.open(QIODevice::ReadOnly)) return;
    QRgb fg = qRgb(0xc0, 0xca, 0xf5), bg = qRgb(0x1a, 0x1b, 0x26), cursor = fg;
    QVector<QRgb> sixteen(16, 0);
    for (const QByteArray& raw : f.readAll().split('\n')) {
        QString line = QString::fromUtf8(raw).trimmed();
        int eq = line.indexOf('=');
        if (eq < 0) continue;
        QString key = line.left(eq).trimmed(), val = line.mid(eq + 1).trimmed();
        if (key == "foreground") fg = parseHex(val, fg);
        else if (key == "background") bg = parseHex(val, bg);
        else if (key == "cursor") cursor = parseHex(val.section(' ', 1, 1), fg);
        else if (key.startsWith("regular") && key.size() == 8) sixteen[key.right(1).toInt()] = parseHex(val, 0);
        else if (key.startsWith("bright") && key.size() == 7) sixteen[8 + key.right(1).toInt()] = parseHex(val, 0);
    }
    m_core->setPalette(fg, bg, cursor, sixteen);
}

void TerminalItem::componentComplete() {
    QQuickPaintedItem::componentComplete();
    m_core = new TerminalCore(m_cols, m_rows, this);
    m_pty = new Pty(this);
    loadTheme();

    connect(m_pty, &Pty::output, this, [this](const QByteArray& data) {
        m_bytes += data.size();
        m_core->feed(data);
        scheduleFrame();
    });
    connect(m_pty, &Pty::finished, this, &TerminalItem::finished);
    connect(m_core, &TerminalCore::writeToPty, this, [this](const QByteArray& d) { m_pty->write(d); });
    connect(m_core, &TerminalCore::titleChanged, this, [this](const QString& t) {
        m_title = t;
        emit titleChanged();
    });
    connect(m_core, &TerminalCore::clipboardWrite, this,
            [](const QString& t) { QGuiApplication::clipboard()->setText(t); });
    connect(m_core, &TerminalCore::unknownOsc, this, [this](const QByteArray& c) {
        qInfo().noquote() << "unknown OSC:" << c.left(200);
        emit unknownOsc(QString::fromUtf8(c));
    });
    connect(m_core, &TerminalCore::semanticPrompt, this,
            [](int kind) { qInfo() << "semantic prompt event, kind" << kind; });
    connect(m_core, &TerminalCore::pwdChanged, this,
            [](const QString& pwd) { qInfo().noquote() << "pwd changed:" << pwd; });
    connect(m_core, &TerminalCore::renderHoldChanged, this, [this](bool held) {
        if (!held) scheduleFrame();
    });

    relayout();
    QStringList args;
    QString program;
    if (!m_command.isEmpty()) {
        program = QStringLiteral("/bin/sh");
        args << QStringLiteral("-c") << m_command;
    }
    m_pty->start(program, args, m_cols, m_rows, int(m_cols * m_cellW), int(m_rows * m_cellH));
}

void TerminalItem::geometryChange(const QRectF& g, const QRectF& old) {
    QQuickPaintedItem::geometryChange(g, old);
    if (g.size() != old.size()) relayout();
}

void TerminalItem::relayout() {
    if (!m_core || width() <= 0 || height() <= 0) return;
    int cols = std::max(2, int((width() - 2 * m_padding) / m_cellW));
    int rows = std::max(1, int((height() - 2 * m_padding) / m_cellH));
    if (cols == m_cols && rows == m_rows && m_frame.cols == cols) return;
    m_cols = cols;
    m_rows = rows;
    m_core->resize(cols, rows, int(m_cellW), int(m_cellH));
    if (m_pty) m_pty->resize(cols, rows, int(cols * m_cellW), int(rows * m_cellH));
    scheduleFrame();
}

void TerminalItem::scheduleFrame() {
    // Coalesce: many pty reads between two event-loop turns produce one frame.
    if (m_framePending) return;
    m_framePending = true;
    QTimer::singleShot(0, this, [this] {
        m_framePending = false;
        if (m_core->snapshot(m_frame)) update();
    });
}

void TerminalItem::paint(QPainter* p) {
    ++m_frames;
    const Frame& f = m_frame;
    p->fillRect(boundingRect(), QColor(f.background));
    p->setRenderHint(QPainter::TextAntialiasing, true);
    const qreal ox = m_padding, oy = m_padding;

    for (int y = 0; y < f.cells.size(); ++y) {
        const auto& row = f.cells[y];
        const qreal top = oy + y * m_cellH;
        // Backgrounds first, merged into runs of one color.
        for (int x = 0; x < row.size();) {
            const FrameCell& c = row[x];
            bool sel = c.selected;
            if (!c.hasBg && !sel) { ++x; continue; }
            QRgb color = sel ? qRgb(0x29, 0x2e, 0x42) : c.bg;
            int start = x;
            while (x < row.size() && (row[x].hasBg || row[x].selected) &&
                   (row[x].selected ? qRgb(0x29, 0x2e, 0x42) : row[x].bg) == color) ++x;
            p->fillRect(QRectF(ox + start * m_cellW, top, (x - start) * m_cellW, m_cellH), QColor(color));
        }
        // Then text. ASCII runs with one style are drawn as one string; any
        // other character is drawn alone in its cell, so a fallback font with
        // a different advance can't shift the rest of the row.
        for (int x = 0; x < row.size();) {
            const FrameCell& c = row[x];
            if (c.spacer || c.text.isEmpty() || (c.flags & GHOSTTY_STYLE_FLAG_INVISIBLE)) { ++x; continue; }
            bool ascii = c.text.size() == 1 && c.text[0].unicode() < 0x80 && !c.wide;
            QString run = c.text;
            int start = x++;
            if (ascii) {
                while (x < row.size()) {
                    const FrameCell& n = row[x];
                    if (n.spacer || n.wide || n.text.size() != 1 || n.text[0].unicode() >= 0x80 ||
                        n.fg != c.fg || n.flags != c.flags || n.underline != c.underline)
                        break;
                    run += n.text;
                    ++x;
                }
            }
            QColor fg(c.fg);
            if (c.flags & GHOSTTY_STYLE_FLAG_FAINT) fg.setAlphaF(0.6);
            QFont font = (c.flags & GHOSTTY_STYLE_FLAG_BOLD) ? m_boldFont : m_font;
            font.setItalic(c.flags & GHOSTTY_STYLE_FLAG_ITALIC);
            font.setUnderline(c.underline);
            font.setStrikeOut(c.flags & GHOSTTY_STYLE_FLAG_STRIKETHROUGH);
            p->setFont(font);
            p->setPen(fg);
            p->drawText(QPointF(ox + start * m_cellW, top + m_ascent), run);
        }
    }

    if (f.cursorVisible && f.cursorY < f.cells.size()) {
        QRectF cell(ox + f.cursorX * m_cellW, oy + f.cursorY * m_cellH, m_cellW, m_cellH);
        QColor cc(f.cursorColor);
        bool focused = hasActiveFocus();
        switch (f.cursorStyle) {
        case GHOSTTY_CURSOR_STYLE_BAR: p->fillRect(QRectF(cell.left(), cell.top(), 2, cell.height()), cc); break;
        case GHOSTTY_CURSOR_STYLE_UNDERLINE: p->fillRect(QRectF(cell.left(), cell.bottom() - 2, cell.width(), 2), cc); break;
        default:
            if (focused) {
                p->fillRect(cell, cc);
                const FrameCell& under = f.cells[f.cursorY].value(f.cursorX);
                if (!under.text.isEmpty()) {
                    p->setFont(m_font);
                    p->setPen(QColor(f.background));
                    p->drawText(QPointF(cell.left(), cell.top() + m_ascent), under.text);
                }
            } else {
                p->setPen(cc);
                p->drawRect(cell.adjusted(0.5, 0.5, -0.5, -0.5));
            }
        }
    }
}

bool TerminalItem::sendKey(QKeyEvent* e, GhosttyKeyAction action) {
    bool keypad = e->modifiers() & Qt::KeypadModifier;
    GhosttyKey key = mapKey(e->key(), keypad);
    QString text = e->text();
    if (key == GHOSTTY_KEY_UNIDENTIFIED && text.isEmpty()) return false;
    QByteArray bytes = m_core->encodeKey(key, modsFor(e->modifiers()), action, text, unshiftedFor(e->key()));
    if (bytes.isEmpty()) return action == GHOSTTY_KEY_ACTION_RELEASE;
    if (action != GHOSTTY_KEY_ACTION_RELEASE) m_core->scrollToBottom();
    m_pty->write(bytes);
    return true;
}

void TerminalItem::keyPressEvent(QKeyEvent* e) {
    const auto mods = e->modifiers() & ~Qt::KeypadModifier;
    // Terminal-level shortcuts the prototype needs for testing.
    if (mods == (Qt::ControlModifier | Qt::ShiftModifier)) {
        switch (e->key()) {
        case Qt::Key_V: {
            QByteArray b = m_core->encodePaste(QGuiApplication::clipboard()->text());
            m_pty->write(b);
            return;
        }
        case Qt::Key_C:
            QGuiApplication::clipboard()->setText(m_core->visibleText());
            return;
        case Qt::Key_Up: m_core->scrollPrompts(-1); scheduleFrame(); return;
        case Qt::Key_Down: m_core->scrollPrompts(1); scheduleFrame(); return;
        default: break;
        }
    }
    if (mods == Qt::ShiftModifier && (e->key() == Qt::Key_PageUp || e->key() == Qt::Key_PageDown)) {
        m_core->scrollRows(e->key() == Qt::Key_PageUp ? -m_rows / 2 : m_rows / 2);
        scheduleFrame();
        return;
    }
    if (!sendKey(e, e->isAutoRepeat() ? GHOSTTY_KEY_ACTION_REPEAT : GHOSTTY_KEY_ACTION_PRESS))
        QQuickPaintedItem::keyPressEvent(e);
}

void TerminalItem::keyReleaseEvent(QKeyEvent* e) {
    if (e->isAutoRepeat()) return;
    sendKey(e, GHOSTTY_KEY_ACTION_RELEASE);
}

void TerminalItem::wheelEvent(QWheelEvent* e) {
    int lines = -e->angleDelta().y() / 40;
    if (lines == 0) return;
    if (m_core->alternateScreen() && !m_core->mouseTracking()) {
        // Full-screen programs without mouse support get arrow keys, as in
        // most terminals' alternate-scroll behavior.
        QKeyEvent k(QEvent::KeyPress, lines < 0 ? Qt::Key_Up : Qt::Key_Down, Qt::NoModifier);
        for (int i = 0; i < std::abs(lines); ++i) sendKey(&k, GHOSTTY_KEY_ACTION_PRESS);
        return;
    }
    m_core->scrollRows(lines);
    scheduleFrame();
}

void TerminalItem::mousePressEvent(QMouseEvent* e) {
    forceActiveFocus();
    e->accept();
}

void TerminalItem::focusInEvent(QFocusEvent* e) {
    QQuickPaintedItem::focusInEvent(e);
    update();
}

void TerminalItem::typeText(const QString& text) {
    m_pty->write(text.toUtf8());
}

QString TerminalItem::visibleText() { return m_core->visibleText(); }
