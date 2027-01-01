#include "queuepictures.h"

#include <QFileInfo>
#include <QImageReader>
#include <QUrl>
#include <cmath>

QImage QueuePictures::requestImage(const QString& id, QSize* size, const QSize&) {
    return read(QUrl::fromPercentEncoding(id.toUtf8()), size);
}

QImage QueuePictures::read(const QString& path, QSize* size, qint64 maxPixels) {
    // Only a file: reading a pipe would wait forever.
    if (!QFileInfo(path).isFile()) return {};
    QImageReader reader(path);
    reader.setDecideFormatFromContent(true);
    reader.setAutoTransform(true);
    QSize own = reader.size();
    const qint64 pixels = qint64(own.width()) * own.height();
    if (own.isValid() && pixels > maxPixels) {
        const double scale = std::sqrt(double(maxPixels) / double(pixels));
        reader.setScaledSize(QSize(std::max(1, int(own.width() * scale)), std::max(1, int(own.height() * scale))));
    }
    // The limit is the whole app's, so only for this read. QML's other pictures
    // are decoded on this same thread, so they keep the lower one.
    const int limit = QImageReader::allocationLimit();
    QImageReader::setAllocationLimit(kMaxDecodeMb);
    QImage image = reader.read();
    QImageReader::setAllocationLimit(limit);
    if (image.isNull()) return {};
    if (image.depth() > 32) image.convertTo(QImage::Format_ARGB32_Premultiplied);
    if (!own.isValid()) own = image.size();
    else if (reader.transformation() & QImageIOHandler::TransformationRotate90) own.transpose();
    if (size) *size = own;
    return image;
}
