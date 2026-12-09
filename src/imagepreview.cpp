#include "imagepreview.h"

#include <QFileInfo>
#include <QImageReader>
#include <QLocale>

namespace imagepreview {

const QSet<QString>& extensions() {
    static const QSet<QString> list{"png",  "jpg", "jpeg", "gif", "heic", "heif", "webp",
                                    "tiff", "tif", "bmp",  "ico", "icns", "svg"};
    return list;
}

std::optional<Info> read(const QString& path) {
    const QFileInfo info(path);
    const QString suffix = info.suffix().toLower();
    if (!extensions().contains(suffix) || !info.isFile()) return std::nullopt;
    QImageReader reader(info.filePath());
    const QSize size = reader.size();
    if (!reader.canRead() || !size.isValid() || size.isEmpty()) return std::nullopt;
    return Info{size.width(), size.height(), info.size(), suffix.toUpper()};
}

QString caption(const Info& info) {
    return QStringLiteral("%1 · %2×%3 · %4")
        .arg(info.format)
        .arg(info.width)
        .arg(info.height)
        .arg(QLocale().formattedDataSize(info.bytes, 1, QLocale::DataSizeSIFormat));
}

}  // namespace imagepreview
