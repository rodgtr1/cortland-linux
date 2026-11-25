#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "boxdrawing.h"
#include "keymap.h"
#include "terminalcore.h"
#include "theme.h"
#include "translator.h"

class CortlandTests : public QObject {
    Q_OBJECT

private slots:
    // --- theme -------------------------------------------------------------------

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QString("#FFD60A"));
        QCOMPARE(theme.palette().ansi.size(), 16);
    }

    void themeReadsAccentAndPalette() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        write(dir.path() + "/theme/colors.toml",
              "accent = \"#112233\"\nbackground = \"#000001\"\nforeground = \"#fffffe\"\n"
              "red = \"#ff0000\"\nbright_cyan = \"#00ffee\"\nmuted = \"#444444\"\nselection = \"#333333\"\n");
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QString("#112233"));
        const TerminalPalette& p = theme.palette();
        QCOMPARE(p.background, QColor("#000001"));
        QCOMPARE(p.foreground, QColor("#fffffe"));
        QCOMPARE(p.selection, QColor("#333333"));
        QCOMPARE(p.ansi[0], QColor("#000001"));  // black is the background
        QCOMPARE(p.ansi[1], QColor("#ff0000"));
        QCOMPARE(p.ansi[7], QColor("#fffffe"));  // white is the foreground
        QCOMPARE(p.ansi[8], QColor("#444444"));  // bright black is muted
        QCOMPARE(p.ansi[14], QColor("#00ffee"));
    }

    void themeFollowsChanges() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        write(dir.path() + "/theme/colors.toml", "accent = \"#112233\"\n");
        Theme theme(dir.path());
        write(dir.path() + "/theme/colors.toml", "accent = \"#445566\"\nbackground = \"#010203\"\n");
        QTRY_COMPARE(theme.accent(), QString("#445566"));
        QCOMPARE(theme.palette().background, QColor("#010203"));
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    // --- box drawing ---------------------------------------------------------------

    void boxDrawingFillsTheCell() {
        QVector<boxdrawing::Piece> pieces;
        // A horizontal line spans the full width so neighbors join.
        // (drawn as two arms that meet in the middle).
        QVERIFY(boxdrawing::pieces(0x2500, 10, 20, 1, pieces));
        QRectF span;
        for (const auto& p : pieces) span |= p.rect;
        QCOMPARE(span.left(), 0.0);
        QCOMPARE(span.right(), 10.0);
        QCOMPARE(span.height(), 1.0);
        // A vertical line spans the full height so rows join.
        pieces.clear();
        QVERIFY(boxdrawing::pieces(0x2502, 10, 20, 1, pieces));
        span = QRectF();
        for (const auto& p : pieces) span |= p.rect;
        QCOMPARE(span.top(), 0.0);
        QCOMPARE(span.bottom(), 20.0);
        // The full block is the whole cell; a shade is a partial fill.
        pieces.clear();
        QVERIFY(boxdrawing::pieces(0x2588, 10, 20, 1, pieces));
        QCOMPARE(pieces[0].rect, QRectF(0, 0, 10, 20));
        pieces.clear();
        QVERIFY(boxdrawing::pieces(0x2592, 10, 20, 1, pieces));
        QCOMPARE(pieces[0].alpha, 0.5);
        // Diagonals and ordinary text are left to the font.
        QVERIFY(!boxdrawing::handles(0x2571));
        QVERIFY(!boxdrawing::handles('A'));
        QVERIFY(boxdrawing::handles(0x256D));  // rounded corner
    }

    // --- keymap ---------------------------------------------------------------------

    void keymapUsesPhysicalKeys() {
        // xkb keycode 38 is evdev 30, the key in the A position on any layout.
        QKeyEvent e(QEvent::KeyPress, Qt::Key_Q, Qt::NoModifier, 38, 0, 0, "q");
        QCOMPARE(keymap::physicalKey(&e), GHOSTTY_KEY_A);
        // Without a scan code, Qt's key is used.
        QKeyEvent synthetic(QEvent::KeyPress, Qt::Key_Return, Qt::ShiftModifier);
        QCOMPARE(keymap::physicalKey(&synthetic), GHOSTTY_KEY_ENTER);
        QCOMPARE(keymap::mods(Qt::ShiftModifier | Qt::ControlModifier),
                 GhosttyMods(GHOSTTY_MODS_SHIFT | GHOSTTY_MODS_CTRL));
    }

    // --- terminal core ----------------------------------------------------------------

    void coreRendersText() {
        TerminalCore core(20, 4);
        core.feed("hello\r\n\x1b[1;31mred\x1b[0m");
        QCOMPARE(core.visibleText(), QString("hello\nred"));
        Frame f;
        QVERIFY(core.snapshot(f));
        QCOMPARE(f.cols, 20);
        QCOMPARE(f.rows, 4);
        QVERIFY(f.rows_[1].cells[0].flags & GHOSTTY_STYLE_FLAG_BOLD);
        QVERIFY(f.rows_[0].hash != f.rows_[1].hash);
    }

    void coreClustersEmoji() {
        TerminalCore core(20, 2);
        core.feed("\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD!");  // thumbs up + skin tone, then "!"
        Frame f;
        QVERIFY(core.snapshot(f));
        QVERIFY(f.rows_[0].cells[0].wide);
        QVERIFY(f.rows_[0].cells[1].spacer);
        QCOMPARE(f.rows_[0].cells[0].text, QString::fromUtf8("\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD"));
        QCOMPARE(f.rows_[0].cells[2].text, QString("!"));
    }

    void coreReportsEscapes() {
        TerminalCore core(40, 4);
        QSignalSpy title(&core, &TerminalCore::titleChanged);
        QSignalSpy pwd(&core, &TerminalCore::pwdChanged);
        QSignalSpy clip(&core, &TerminalCore::clipboardWrite);
        QSignalSpy osc(&core, &TerminalCore::unknownOsc);
        QSignalSpy prompt(&core, &TerminalCore::semanticPrompt);
        core.feed("\x1b]2;my title\x07");
        core.feed("\x1b]7;file://host/tmp/x\x07");
        core.feed("\x1b]52;c;aGVsbG8=\x07");
        core.feed("\x1b]666;state=busy\x07");
        core.feed("\x1b]133;A\x07$ \x1b]133;C\x07out\r\n\x1b]133;D;0\x07");
        QCOMPARE(title.count(), 1);
        QCOMPARE(core.title(), QString("my title"));
        QCOMPARE(pwd.count(), 1);
        QCOMPARE(clip.first().first().toString(), QString("hello"));
        QCOMPARE(osc.first().first().toByteArray(), QByteArray("666;state=busy"));
        QVERIFY(prompt.count() >= 3);
    }

    void coreEncodesKittyKeys() {
        TerminalCore core(20, 2);
        // Legacy mode follows Ghostty: Enter is a carriage return, and
        // Shift+Enter is xterm's modifyOtherKeys form so programs can tell it
        // apart even before they ask for the kitty protocol.
        QCOMPARE(core.encodeKey(GHOSTTY_KEY_ENTER, 0, GHOSTTY_KEY_ACTION_PRESS, "\r", 0), QByteArray("\r"));
        QCOMPARE(core.encodeKey(GHOSTTY_KEY_ENTER, GHOSTTY_MODS_SHIFT, GHOSTTY_KEY_ACTION_PRESS, "\r", 0),
                 QByteArray("\x1b[27;2;13~"));
        // Alt sends an escape prefix, so readline's Alt+b and Alt+f work.
        QCOMPARE(core.encodeKey(GHOSTTY_KEY_B, GHOSTTY_MODS_ALT, GHOSTTY_KEY_ACTION_PRESS, "b", 'b'),
                 QByteArray("\x1b" "b"));
        // After a program enables the kitty protocol (CSI > 1 u), Shift+Enter
        // is distinguishable, which is how agent CLIs insert a newline.
        core.feed("\x1b[>1u");
        const QByteArray shiftEnter =
            core.encodeKey(GHOSTTY_KEY_ENTER, GHOSTTY_MODS_SHIFT, GHOSTTY_KEY_ACTION_PRESS, "\r", 0);
        QCOMPARE(shiftEnter, QByteArray("\x1b[13;2u"));
    }

    void coreBracketsPastes() {
        TerminalCore core(20, 2);
        QCOMPARE(core.encodePaste("ls"), QByteArray("ls"));
        core.feed("\x1b[?2004h");
        QCOMPARE(core.encodePaste("ls"), QByteArray("\x1b[200~ls\x1b[201~"));
    }

    void coreSelectsAndCopies() {
        TerminalCore core(20, 3);
        core.feed("hello world\r\nsecond line");
        core.resize(20, 3, 10, 20, 0);
        core.selectionPress(QPoint(0, 0), QPointF(2, 8), 1000);
        core.selectionDrag(QPoint(4, 0), QPointF(46, 8), 10, 0, 60);
        core.selectionRelease(QPoint(4, 0));
        QVERIFY(core.hasSelection());
        QCOMPARE(core.selectionText(), QString("hello"));
        core.selectionClear();
        QVERIFY(!core.hasSelection());
    }

    void coreRewrapsOnResize() {
        TerminalCore core(10, 4);
        core.feed("abcdefghijkl");  // wraps after 10
        QCOMPARE(core.visibleText(), QString("abcdefghij\nkl"));
        core.resize(20, 4, 10, 20, 0);
        QCOMPARE(core.visibleText(), QString("abcdefghijkl"));
    }

    void coreFindsHyperlinks() {
        TerminalCore core(40, 2);
        core.feed("\x1b]8;;https://example.com\x1b\\link\x1b]8;;\x1b\\ plain");
        QCOMPARE(core.hyperlinkAt(QPoint(1, 0)), QString("https://example.com"));
        QVERIFY(core.hyperlinkAt(QPoint(6, 0)).isEmpty());
    }

private:
    static void write(const QString& path, const QByteArray& contents) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(contents);
    }
};

QTEST_MAIN(CortlandTests)
#include "cortland_tests.moc"
