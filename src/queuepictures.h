#pragma once

#include <QQuickImageProvider>

// The queue's evidence pictures at full resolution, for the viewer
// (QueuePictureViewer.qml): image://queuepicture/<the path, percent-encoded>.
// A sandboxed worker wrote the files: they're only decoded here, and never on
// the main thread (QML's image reader thread does it, one at a time).
class QueuePictures : public QQuickImageProvider {
public:
    static constexpr const char* kName = "queuepicture";
    // One with more pixels than this is scaled down to that many (256 MB) once
    // it's decoded; the viewer still shows it at its own size.
    static constexpr qint64 kMaxPixels = 64'000'000;
    // What decoding one may take before that, in MB: 256 million pixels, as
    // most are. Qt's own limit, 256, would refuse what's to be scaled down.
    // One over this can't be shown.
    static constexpr int kMaxDecodeMb = 1024;

    QueuePictures() : QQuickImageProvider(Image, ForceAsynchronousImageLoading) {}
    // `size` is the picture's own, before any scaling down.
    QImage requestImage(const QString& id, QSize* size, const QSize& requestedSize) override;

    // The picture at `path`, turned as its file says; null if it can't be read.
    static QImage read(const QString& path, QSize* size, qint64 maxPixels = kMaxPixels);
};
