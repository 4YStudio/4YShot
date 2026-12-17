#pragma once

#include <QObject>
#include <QPixmap>
#include <QImage>
#include <QRect>
#include <QList>
#include <QScreen>
#include <memory>

namespace fouryshot::platform {

struct ScreenTarget {
    QScreen* screen = nullptr;
    QString name;
    QRect logicalGeometry;
    // Diagnostics only: native image placed on a non-overlapping layout.
    QRect physicalGeometry;
    qreal dpr = 1.0;
    // Native-resolution pixels captured from this screen.
    QImage image;
};

struct RegionCaptureResult {
    QImage image;
    QString error;
};

class CaptureManager : public QObject {
    Q_OBJECT
public:
    explicit CaptureManager(QObject* parent = nullptr);

    // Warm up background capture daemon (non-blocking D-Bus activation)
    void warmUp();

    // Capture a logical desktop region through KWin without encoding a full-screen image.
    // Safe to run outside the GUI thread.
    static bool captureRegionImage(const QRect& logicalRegion, QImage& outImage, QString* error = nullptr);

    // Fast capture of every screen at its own native resolution. The returned
    // ScreenTargets carry per-screen images; there is no shared desktop canvas
    // (mixed-DPI screens do not share a common pixel scale).
    bool captureDesktop(
        QRect& outCombinedGeometry,
        QList<ScreenTarget>& outScreens
    );

private:
    bool captureViaSpectacle(const QRect& combinedGeometry, QList<ScreenTarget>& outScreens);
    static bool captureViaSpectacleImage(QImage& outImage);
    static bool captureViaKWinArea(const QRect& logicalRegion, QImage& outImage, QString* error);
    static bool captureViaKWinScreens(
        const QRect& combinedGeometry,
        QList<ScreenTarget>& outScreens
    );
};

// Compose the given global logical region from per-screen native images into an
// image with `outDpr` pixels per logical pixel. Works with screens that have
// different scales and arbitrary logical layouts.
QImage composeLogicalRegion(const QList<ScreenTarget>& screens, const QRect& globalLogical, qreal outDpr);

// Highest native scale among screens intersecting the logical region (0 when
// nothing intersects).
qreal maxRegionDpr(const QList<ScreenTarget>& screens, const QRect& globalLogical);

} // namespace fouryshot::platform
