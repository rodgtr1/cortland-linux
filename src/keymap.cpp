#include "keymap.h"

#include <linux/input-event-codes.h>

namespace keymap {

GhosttyKey fromEvdev(quint32 code) {
    switch (code) {
    case KEY_ESC: return GHOSTTY_KEY_ESCAPE;
    case KEY_1: return GHOSTTY_KEY_DIGIT_1;
    case KEY_2: return GHOSTTY_KEY_DIGIT_2;
    case KEY_3: return GHOSTTY_KEY_DIGIT_3;
    case KEY_4: return GHOSTTY_KEY_DIGIT_4;
    case KEY_5: return GHOSTTY_KEY_DIGIT_5;
    case KEY_6: return GHOSTTY_KEY_DIGIT_6;
    case KEY_7: return GHOSTTY_KEY_DIGIT_7;
    case KEY_8: return GHOSTTY_KEY_DIGIT_8;
    case KEY_9: return GHOSTTY_KEY_DIGIT_9;
    case KEY_0: return GHOSTTY_KEY_DIGIT_0;
    case KEY_MINUS: return GHOSTTY_KEY_MINUS;
    case KEY_EQUAL: return GHOSTTY_KEY_EQUAL;
    case KEY_BACKSPACE: return GHOSTTY_KEY_BACKSPACE;
    case KEY_TAB: return GHOSTTY_KEY_TAB;
    case KEY_Q: return GHOSTTY_KEY_Q;
    case KEY_W: return GHOSTTY_KEY_W;
    case KEY_E: return GHOSTTY_KEY_E;
    case KEY_R: return GHOSTTY_KEY_R;
    case KEY_T: return GHOSTTY_KEY_T;
    case KEY_Y: return GHOSTTY_KEY_Y;
    case KEY_U: return GHOSTTY_KEY_U;
    case KEY_I: return GHOSTTY_KEY_I;
    case KEY_O: return GHOSTTY_KEY_O;
    case KEY_P: return GHOSTTY_KEY_P;
    case KEY_LEFTBRACE: return GHOSTTY_KEY_BRACKET_LEFT;
    case KEY_RIGHTBRACE: return GHOSTTY_KEY_BRACKET_RIGHT;
    case KEY_ENTER: return GHOSTTY_KEY_ENTER;
    case KEY_LEFTCTRL: return GHOSTTY_KEY_CONTROL_LEFT;
    case KEY_A: return GHOSTTY_KEY_A;
    case KEY_S: return GHOSTTY_KEY_S;
    case KEY_D: return GHOSTTY_KEY_D;
    case KEY_F: return GHOSTTY_KEY_F;
    case KEY_G: return GHOSTTY_KEY_G;
    case KEY_H: return GHOSTTY_KEY_H;
    case KEY_J: return GHOSTTY_KEY_J;
    case KEY_K: return GHOSTTY_KEY_K;
    case KEY_L: return GHOSTTY_KEY_L;
    case KEY_SEMICOLON: return GHOSTTY_KEY_SEMICOLON;
    case KEY_APOSTROPHE: return GHOSTTY_KEY_QUOTE;
    case KEY_GRAVE: return GHOSTTY_KEY_BACKQUOTE;
    case KEY_LEFTSHIFT: return GHOSTTY_KEY_SHIFT_LEFT;
    case KEY_BACKSLASH: return GHOSTTY_KEY_BACKSLASH;
    case KEY_Z: return GHOSTTY_KEY_Z;
    case KEY_X: return GHOSTTY_KEY_X;
    case KEY_C: return GHOSTTY_KEY_C;
    case KEY_V: return GHOSTTY_KEY_V;
    case KEY_B: return GHOSTTY_KEY_B;
    case KEY_N: return GHOSTTY_KEY_N;
    case KEY_M: return GHOSTTY_KEY_M;
    case KEY_COMMA: return GHOSTTY_KEY_COMMA;
    case KEY_DOT: return GHOSTTY_KEY_PERIOD;
    case KEY_SLASH: return GHOSTTY_KEY_SLASH;
    case KEY_RIGHTSHIFT: return GHOSTTY_KEY_SHIFT_RIGHT;
    case KEY_KPASTERISK: return GHOSTTY_KEY_NUMPAD_MULTIPLY;
    case KEY_LEFTALT: return GHOSTTY_KEY_ALT_LEFT;
    case KEY_SPACE: return GHOSTTY_KEY_SPACE;
    case KEY_CAPSLOCK: return GHOSTTY_KEY_CAPS_LOCK;
    case KEY_F1: return GHOSTTY_KEY_F1;
    case KEY_F2: return GHOSTTY_KEY_F2;
    case KEY_F3: return GHOSTTY_KEY_F3;
    case KEY_F4: return GHOSTTY_KEY_F4;
    case KEY_F5: return GHOSTTY_KEY_F5;
    case KEY_F6: return GHOSTTY_KEY_F6;
    case KEY_F7: return GHOSTTY_KEY_F7;
    case KEY_F8: return GHOSTTY_KEY_F8;
    case KEY_F9: return GHOSTTY_KEY_F9;
    case KEY_F10: return GHOSTTY_KEY_F10;
    case KEY_NUMLOCK: return GHOSTTY_KEY_NUM_LOCK;
    case KEY_SCROLLLOCK: return GHOSTTY_KEY_SCROLL_LOCK;
    case KEY_KP7: return GHOSTTY_KEY_NUMPAD_7;
    case KEY_KP8: return GHOSTTY_KEY_NUMPAD_8;
    case KEY_KP9: return GHOSTTY_KEY_NUMPAD_9;
    case KEY_KPMINUS: return GHOSTTY_KEY_NUMPAD_SUBTRACT;
    case KEY_KP4: return GHOSTTY_KEY_NUMPAD_4;
    case KEY_KP5: return GHOSTTY_KEY_NUMPAD_5;
    case KEY_KP6: return GHOSTTY_KEY_NUMPAD_6;
    case KEY_KPPLUS: return GHOSTTY_KEY_NUMPAD_ADD;
    case KEY_KP1: return GHOSTTY_KEY_NUMPAD_1;
    case KEY_KP2: return GHOSTTY_KEY_NUMPAD_2;
    case KEY_KP3: return GHOSTTY_KEY_NUMPAD_3;
    case KEY_KP0: return GHOSTTY_KEY_NUMPAD_0;
    case KEY_KPDOT: return GHOSTTY_KEY_NUMPAD_DECIMAL;
    case KEY_102ND: return GHOSTTY_KEY_INTL_BACKSLASH;
    case KEY_F11: return GHOSTTY_KEY_F11;
    case KEY_F12: return GHOSTTY_KEY_F12;
    case KEY_RO: return GHOSTTY_KEY_INTL_RO;
    case KEY_KPENTER: return GHOSTTY_KEY_NUMPAD_ENTER;
    case KEY_RIGHTCTRL: return GHOSTTY_KEY_CONTROL_RIGHT;
    case KEY_KPSLASH: return GHOSTTY_KEY_NUMPAD_DIVIDE;
    case KEY_SYSRQ: return GHOSTTY_KEY_PRINT_SCREEN;
    case KEY_RIGHTALT: return GHOSTTY_KEY_ALT_RIGHT;
    case KEY_HOME: return GHOSTTY_KEY_HOME;
    case KEY_UP: return GHOSTTY_KEY_ARROW_UP;
    case KEY_PAGEUP: return GHOSTTY_KEY_PAGE_UP;
    case KEY_LEFT: return GHOSTTY_KEY_ARROW_LEFT;
    case KEY_RIGHT: return GHOSTTY_KEY_ARROW_RIGHT;
    case KEY_END: return GHOSTTY_KEY_END;
    case KEY_DOWN: return GHOSTTY_KEY_ARROW_DOWN;
    case KEY_PAGEDOWN: return GHOSTTY_KEY_PAGE_DOWN;
    case KEY_INSERT: return GHOSTTY_KEY_INSERT;
    case KEY_DELETE: return GHOSTTY_KEY_DELETE;
    case KEY_KPEQUAL: return GHOSTTY_KEY_NUMPAD_EQUAL;
    case KEY_PAUSE: return GHOSTTY_KEY_PAUSE;
    case KEY_KPCOMMA: return GHOSTTY_KEY_NUMPAD_COMMA;
    case KEY_YEN: return GHOSTTY_KEY_INTL_YEN;
    case KEY_LEFTMETA: return GHOSTTY_KEY_META_LEFT;
    case KEY_RIGHTMETA: return GHOSTTY_KEY_META_RIGHT;
    case KEY_COMPOSE: return GHOSTTY_KEY_CONTEXT_MENU;
    case KEY_F13: return GHOSTTY_KEY_F13;
    case KEY_F14: return GHOSTTY_KEY_F14;
    case KEY_F15: return GHOSTTY_KEY_F15;
    case KEY_F16: return GHOSTTY_KEY_F16;
    case KEY_F17: return GHOSTTY_KEY_F17;
    case KEY_F18: return GHOSTTY_KEY_F18;
    case KEY_F19: return GHOSTTY_KEY_F19;
    case KEY_F20: return GHOSTTY_KEY_F20;
    case KEY_F21: return GHOSTTY_KEY_F21;
    case KEY_F22: return GHOSTTY_KEY_F22;
    case KEY_F23: return GHOSTTY_KEY_F23;
    case KEY_F24: return GHOSTTY_KEY_F24;
    default: return GHOSTTY_KEY_UNIDENTIFIED;
    }
}

GhosttyKey fromQtKey(int qtKey, bool keypad) {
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
    static const GhosttyKey numpad[] = {
        GHOSTTY_KEY_NUMPAD_0, GHOSTTY_KEY_NUMPAD_1, GHOSTTY_KEY_NUMPAD_2, GHOSTTY_KEY_NUMPAD_3,
        GHOSTTY_KEY_NUMPAD_4, GHOSTTY_KEY_NUMPAD_5, GHOSTTY_KEY_NUMPAD_6, GHOSTTY_KEY_NUMPAD_7,
        GHOSTTY_KEY_NUMPAD_8, GHOSTTY_KEY_NUMPAD_9};
    if (qtKey >= Qt::Key_A && qtKey <= Qt::Key_Z) return letters[qtKey - Qt::Key_A];
    if (qtKey >= Qt::Key_0 && qtKey <= Qt::Key_9)
        return keypad ? numpad[qtKey - Qt::Key_0] : digits[qtKey - Qt::Key_0];
    if (qtKey >= Qt::Key_F1 && qtKey <= Qt::Key_F24)
        return GhosttyKey(GHOSTTY_KEY_F1 + (qtKey - Qt::Key_F1));
    switch (qtKey) {
    case Qt::Key_Return: return GHOSTTY_KEY_ENTER;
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
    case Qt::Key_Minus: case Qt::Key_Underscore: return keypad ? GHOSTTY_KEY_NUMPAD_SUBTRACT : GHOSTTY_KEY_MINUS;
    case Qt::Key_Equal: return GHOSTTY_KEY_EQUAL;
    case Qt::Key_Plus: return keypad ? GHOSTTY_KEY_NUMPAD_ADD : GHOSTTY_KEY_EQUAL;
    case Qt::Key_Asterisk: return GHOSTTY_KEY_NUMPAD_MULTIPLY;
    case Qt::Key_BracketLeft: case Qt::Key_BraceLeft: return GHOSTTY_KEY_BRACKET_LEFT;
    case Qt::Key_BracketRight: case Qt::Key_BraceRight: return GHOSTTY_KEY_BRACKET_RIGHT;
    case Qt::Key_Backslash: case Qt::Key_Bar: return GHOSTTY_KEY_BACKSLASH;
    case Qt::Key_Semicolon: case Qt::Key_Colon: return GHOSTTY_KEY_SEMICOLON;
    case Qt::Key_Apostrophe: case Qt::Key_QuoteDbl: return GHOSTTY_KEY_QUOTE;
    case Qt::Key_Comma: case Qt::Key_Less: return GHOSTTY_KEY_COMMA;
    case Qt::Key_Period: case Qt::Key_Greater: return keypad ? GHOSTTY_KEY_NUMPAD_DECIMAL : GHOSTTY_KEY_PERIOD;
    case Qt::Key_Slash: case Qt::Key_Question: return keypad ? GHOSTTY_KEY_NUMPAD_DIVIDE : GHOSTTY_KEY_SLASH;
    case Qt::Key_QuoteLeft: case Qt::Key_AsciiTilde: return GHOSTTY_KEY_BACKQUOTE;
    case Qt::Key_Shift: return GHOSTTY_KEY_SHIFT_LEFT;
    case Qt::Key_Control: return GHOSTTY_KEY_CONTROL_LEFT;
    case Qt::Key_Alt: return GHOSTTY_KEY_ALT_LEFT;
    case Qt::Key_AltGr: return GHOSTTY_KEY_ALT_RIGHT;
    case Qt::Key_Meta: case Qt::Key_Super_L: return GHOSTTY_KEY_META_LEFT;
    case Qt::Key_Super_R: return GHOSTTY_KEY_META_RIGHT;
    case Qt::Key_CapsLock: return GHOSTTY_KEY_CAPS_LOCK;
    case Qt::Key_NumLock: return GHOSTTY_KEY_NUM_LOCK;
    case Qt::Key_ScrollLock: return GHOSTTY_KEY_SCROLL_LOCK;
    case Qt::Key_Pause: return GHOSTTY_KEY_PAUSE;
    case Qt::Key_Print: return GHOSTTY_KEY_PRINT_SCREEN;
    case Qt::Key_Menu: return GHOSTTY_KEY_CONTEXT_MENU;
    default: return GHOSTTY_KEY_UNIDENTIFIED;
    }
}

GhosttyKey physicalKey(const QKeyEvent* event) {
    const quint32 scan = event->nativeScanCode();
    if (scan > 8) {
        GhosttyKey k = fromEvdev(scan - 8);
        if (k != GHOSTTY_KEY_UNIDENTIFIED) return k;
    }
    return fromQtKey(event->key(), event->modifiers() & Qt::KeypadModifier);
}

uint32_t unshiftedCodepoint(const QKeyEvent* event) {
    const int k = event->key();
    // Qt's key is the layout's base symbol for letters and digits; for a
    // shifted symbol (Key_Exclam) fall back to the US position.
    if (k >= Qt::Key_A && k <= Qt::Key_Z) return uint32_t('a' + (k - Qt::Key_A));
    if (k >= Qt::Key_0 && k <= Qt::Key_9) return uint32_t(k);
    switch (fromQtKey(k, false)) {
    case GHOSTTY_KEY_SPACE: return ' ';
    case GHOSTTY_KEY_MINUS: return '-';
    case GHOSTTY_KEY_EQUAL: return '=';
    case GHOSTTY_KEY_BRACKET_LEFT: return '[';
    case GHOSTTY_KEY_BRACKET_RIGHT: return ']';
    case GHOSTTY_KEY_BACKSLASH: return '\\';
    case GHOSTTY_KEY_SEMICOLON: return ';';
    case GHOSTTY_KEY_QUOTE: return '\'';
    case GHOSTTY_KEY_COMMA: return ',';
    case GHOSTTY_KEY_PERIOD: return '.';
    case GHOSTTY_KEY_SLASH: return '/';
    case GHOSTTY_KEY_BACKQUOTE: return '`';
    default: break;
    }
    // Any other printable key (a non-Latin layout): its own text, lowercased.
    const QString text = event->text().toLower();
    if (text.size() == 1 && text[0].isPrint()) return text[0].unicode();
    return 0;
}

GhosttyMods mods(Qt::KeyboardModifiers m) {
    GhosttyMods out = 0;
    if (m & Qt::ShiftModifier) out |= GHOSTTY_MODS_SHIFT;
    if (m & Qt::ControlModifier) out |= GHOSTTY_MODS_CTRL;
    if (m & Qt::AltModifier) out |= GHOSTTY_MODS_ALT;
    if (m & Qt::MetaModifier) out |= GHOSTTY_MODS_SUPER;
    return out;
}

} // namespace keymap
