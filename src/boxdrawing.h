#pragma once

#include <QRectF>
#include <QVector>

// Box-drawing lines (U+2500–U+257F) and block elements (U+2580–U+259F) drawn
// as rectangles that fill the cell exactly, the way most modern terminals do
// it, so borders join across cells and rows whatever the font's metrics.
namespace boxdrawing {

struct Piece {
    QRectF rect;        // in pixels, relative to the cell's top-left corner
    qreal alpha = 1.0;  // shades (░▒▓) are partial fills
};

// True when `cp` is drawn procedurally; `out` receives the pieces. `line` is
// the light line thickness in pixels.
bool pieces(char32_t cp, qreal cellWidth, qreal cellHeight, qreal line, QVector<Piece>& out);

bool handles(char32_t cp);

} // namespace boxdrawing
