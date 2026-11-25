#pragma once

#include <QKeyEvent>
#include <ghostty/vt.h>

// Translates Qt key events into libghostty-vt key events.
namespace keymap {

// The physical key. Wayland and X11 report the xkb keycode (evdev + 8) as the
// native scan code, which names the key's position regardless of layout, so
// the kitty protocol reports the right key on any layout. Synthesized events
// carry no scan code and fall back to Qt's layout-dependent key.
GhosttyKey physicalKey(const QKeyEvent* event);

GhosttyKey fromQtKey(int qtKey, bool keypad);
GhosttyKey fromEvdev(quint32 evdev);

// The codepoint the key produces with no modifiers, reported by the kitty
// protocol alongside the key.
uint32_t unshiftedCodepoint(const QKeyEvent* event);

GhosttyMods mods(Qt::KeyboardModifiers modifiers);

} // namespace keymap
