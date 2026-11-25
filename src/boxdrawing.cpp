#include "boxdrawing.h"

#include <cmath>

namespace boxdrawing {
namespace {

// Line weights for U+2500..U+257F as four digits: up, right, down, left.
// 0 = none, 1 = light, 2 = heavy, 3 = double. Dashed lines draw solid and
// rounded corners draw square; the diagonals (U+2571..2573) are left to the
// font. An empty entry means "not drawn here".
const char* const kLines[128] = {
    "0101", "0202", "1010", "2020", "0101", "0202", "1010", "2020",  // 2500
    "0101", "0202", "1010", "2020", "0110", "0210", "0120", "0220",  // 2508
    "0011", "0012", "0021", "0022", "1100", "1200", "2100", "2200",  // 2510
    "1001", "1002", "2001", "2002", "1110", "1210", "2110", "1120",  // 2518
    "2120", "2210", "1220", "2220", "1011", "1012", "2011", "1021",  // 2520
    "2021", "2012", "1022", "2022", "0111", "0112", "0211", "0212",  // 2528
    "0121", "0122", "0221", "0222", "1101", "1102", "1201", "1202",  // 2530
    "2101", "2102", "2201", "2202", "1111", "1112", "1211", "1212",  // 2538
    "2111", "1121", "2121", "2112", "2211", "1122", "1221", "2212",  // 2540
    "1222", "2122", "2221", "2222", "0101", "0202", "1010", "2020",  // 2548
    "0303", "3030", "0310", "0130", "0330", "0013", "0031", "0033",  // 2550
    "1300", "3100", "3300", "1003", "3001", "3003", "1310", "3130",  // 2558
    "3330", "1013", "3031", "3033", "0313", "0131", "0333", "1303",  // 2560
    "3101", "3303", "1313", "3131", "3333", "0110", "0011", "1001",  // 2568
    "1100", "",     "",     "",     "0001", "1000", "0100", "0010",  // 2570
    "0002", "2000", "0200", "0020", "0201", "1020", "0102", "2010",  // 2578
};

qreal snap(qreal v) { return std::round(v); }

void addLines(const char* spec, qreal w, qreal h, qreal light, QVector<Piece>& out) {
    const qreal heavy = std::max(light + 1, std::round(light * 2));
    const qreal cx = snap(w / 2), cy = snap(h / 2);
    const int up = spec[0] - '0', right = spec[1] - '0', down = spec[2] - '0', left = spec[3] - '0';
    const qreal gap = light;  // space between the two strokes of a double line

    auto thickness = [&](int weight) { return weight == 2 ? heavy : light; };
    // Horizontal arms reach past the center by half the widest vertical stroke
    // so corners and tees close without a notch, and vice versa.
    const qreal vReach = std::max({up == 3 || down == 3 ? light * 1.5 + gap : 0.0,
                                   std::max(thickness(up), thickness(down)) / 2});
    const qreal hReach = std::max({left == 3 || right == 3 ? light * 1.5 + gap : 0.0,
                                   std::max(thickness(left), thickness(right)) / 2});

    auto hArm = [&](int weight, bool toLeft) {
        if (!weight) return;
        const qreal x0 = toLeft ? 0 : cx - vReach;
        const qreal x1 = toLeft ? cx + vReach : w;
        if (weight == 3) {
            out.append({QRectF(x0, cy - gap / 2 - light, x1 - x0, light)});
            out.append({QRectF(x0, cy + gap / 2, x1 - x0, light)});
        } else {
            const qreal t = thickness(weight);
            out.append({QRectF(x0, cy - snap(t / 2), x1 - x0, t)});
        }
    };
    auto vArm = [&](int weight, bool toTop) {
        if (!weight) return;
        const qreal y0 = toTop ? 0 : cy - hReach;
        const qreal y1 = toTop ? cy + hReach : h;
        if (weight == 3) {
            out.append({QRectF(cx - gap / 2 - light, y0, light, y1 - y0)});
            out.append({QRectF(cx + gap / 2, y0, light, y1 - y0)});
        } else {
            const qreal t = thickness(weight);
            out.append({QRectF(cx - snap(t / 2), y0, t, y1 - y0)});
        }
    };
    hArm(left, true);
    hArm(right, false);
    vArm(up, true);
    vArm(down, false);
}

bool addBlock(char32_t cp, qreal w, qreal h, QVector<Piece>& out) {
    auto rect = [&](qreal x0, qreal y0, qreal x1, qreal y1, qreal a = 1.0) {
        out.append({QRectF(snap(x0 * w), snap(y0 * h), snap(x1 * w) - snap(x0 * w),
                           snap(y1 * h) - snap(y0 * h)), a});
    };
    if (cp == 0x2580) { rect(0, 0, 1, 0.5); return true; }                       // ▀
    if (cp >= 0x2581 && cp <= 0x2588) {                                           // ▁..█
        rect(0, 1 - (cp - 0x2580) / 8.0, 1, 1);
        return true;
    }
    if (cp >= 0x2589 && cp <= 0x258F) {                                           // ▉..▏
        rect(0, 0, (0x2590 - cp) / 8.0, 1);
        return true;
    }
    switch (cp) {
    case 0x2590: rect(0.5, 0, 1, 1); return true;                                 // ▐
    case 0x2591: rect(0, 0, 1, 1, 0.25); return true;                             // ░
    case 0x2592: rect(0, 0, 1, 1, 0.5); return true;                              // ▒
    case 0x2593: rect(0, 0, 1, 1, 0.75); return true;                             // ▓
    case 0x2594: rect(0, 0, 1, 1 / 8.0); return true;                             // ▔
    case 0x2595: rect(7 / 8.0, 0, 1, 1); return true;                             // ▕
    default: break;
    }
    // Quadrants U+2596..U+259F: bits are upper-left, upper-right, lower-left,
    // lower-right.
    static const int quads[10] = {0b0010, 0b0001, 0b1000, 0b1011, 0b1001,
                                  0b1110, 0b1101, 0b0100, 0b0110, 0b0111};
    if (cp >= 0x2596 && cp <= 0x259F) {
        const int q = quads[cp - 0x2596];
        if (q & 0b1000) rect(0, 0, 0.5, 0.5);
        if (q & 0b0100) rect(0.5, 0, 1, 0.5);
        if (q & 0b0010) rect(0, 0.5, 0.5, 1);
        if (q & 0b0001) rect(0.5, 0.5, 1, 1);
        return true;
    }
    return false;
}

} // namespace

bool handles(char32_t cp) {
    if (cp >= 0x2500 && cp <= 0x257F) return kLines[cp - 0x2500][0] != '\0';
    return cp >= 0x2580 && cp <= 0x259F;
}

bool pieces(char32_t cp, qreal w, qreal h, qreal line, QVector<Piece>& out) {
    if (cp >= 0x2500 && cp <= 0x257F) {
        const char* spec = kLines[cp - 0x2500];
        if (!spec[0]) return false;
        addLines(spec, w, h, line, out);
        return true;
    }
    if (cp >= 0x2580 && cp <= 0x259F) return addBlock(cp, w, h, out);
    return false;
}

} // namespace boxdrawing
