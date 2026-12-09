#pragma once

#include <QSet>
#include <QString>
#include <optional>

// A picture shown in place of text: by the Changes pane for a changed image,
// and by the editor for an image file it is asked to open.
namespace imagepreview {

// Extensions shown as pictures (the Mac pane's list).
const QSet<QString>& extensions();

struct Info {
    int width = 0;  // pixels
    int height = 0;
    qint64 bytes = 0;
    QString format;  // "PNG", "SVG", ...
    bool operator==(const Info&) const = default;
};

// The picture at `path`, when its extension is in extensions(), it is a
// file, and Qt can decode it. Reads the header only, but still blocks on
// the disk.
std::optional<Info> read(const QString& path);

// The line under the picture: "PNG · 640×480 · 12.3 kB".
QString caption(const Info& info);

}  // namespace imagepreview
