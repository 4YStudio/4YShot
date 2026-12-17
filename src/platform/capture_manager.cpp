#include "capture_manager.h"
#include <QGuiApplication>
#include <QProcess>
#include <QFile>
#include <QDebug>
#include <QDateTime>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QElapsedTimer>
#include <QPainter>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QThread>
#include <QDBusUnixFileDescriptor>
#include <QDBusArgument>
#include <QVariantMap>
#include <poll.h>
#include <unistd.h>
#include <sys/socket.h>
#include <cerrno>
#include <algorithm>
#include <cstring>

namespace fouryshot::platform {

CaptureManager::CaptureManager(QObject* parent) : QObject(parent) {
}

void CaptureManager::warmUp() {
    // Intentionally empty. This used to Ping org.kde.Spectacle to pre-spawn the
    // headless Spectacle service, but that shim is DBusActivatable, so the Ping
    // started a real `spectacle --dbus` process. Every later Spectacle call was
    // then routed to that live instance, which ignores -o and instead performs
    // its default action (full-screen screenshot into the clipboard). Since the
    // KWin fast path handles virtually all captures, paying that risk to save a
    // few ms on a rare fallback is not worth it.
}

bool CaptureManager::captureDesktop(
    QRect& outCombinedGeometry,
    QList<ScreenTarget>& outScreens
) {
    outScreens.clear();
    auto screens = QGuiApplication::screens();
    if (screens.isEmpty()) {
        qWarning() << "No screens detected!";
        return false;
    }

    QRect combined;
    for (auto* screen : screens) {
        ScreenTarget target;
        target.screen = screen;
        target.name = screen->name();
        target.logicalGeometry = screen->geometry();
        target.dpr = screen->devicePixelRatio() > 0 ? screen->devicePixelRatio() : 1.0;
        combined = combined.united(target.logicalGeometry);
        outScreens.append(target);
    }
    outCombinedGeometry = combined;

    // Fast path: raw per-screen pixels over the authorized KWin ScreenShot2
    // interface. Every screen keeps its own native resolution; consumers
    // compose logical regions from these images on demand.
    QElapsedTimer fastTimer;
    fastTimer.start();
    if (captureViaKWinScreens(combined, outScreens)) {
        qInfo() << "[4YShot Performance] KWin full-desktop capture:" << fastTimer.elapsed() << "ms"
                << "Screens:" << outScreens.size();
        return true;
    }

    // Fallback: spawn Spectacle (slower: process startup + PNG round-trip).
    if (captureViaSpectacle(combined, outScreens)) {
        qInfo() << "[4YShot Performance] Spectacle full-desktop capture:" << fastTimer.elapsed() << "ms"
                << "Screens:" << outScreens.size();
        return true;
    }
    return false;
}

bool CaptureManager::captureViaKWinScreens(
    const QRect& combinedGeometry,
    QList<ScreenTarget>& outScreens
) {
    if (outScreens.isEmpty() || combinedGeometry.isEmpty()) return false;

    for (auto& target : outScreens) {
        if (!target.screen || target.logicalGeometry.isEmpty()) return false;
        QImage image;
        QString error;
        if (!captureViaKWinArea(target.logicalGeometry, image, &error)) {
            qInfo() << "KWin fast capture unavailable on" << target.name << ":" << error
                    << "- falling back to Spectacle";
            return false;
        }
        const qreal scaleX = static_cast<qreal>(image.width()) / target.logicalGeometry.width();
        const qreal scaleY = static_cast<qreal>(image.height()) / target.logicalGeometry.height();
        if (scaleX <= 0.0 || std::abs(scaleX - scaleY) > 0.02) {
            qInfo() << "Anisotropic KWin area capture on" << target.name
                    << "(" << scaleX << "x" << scaleY << ") - falling back to Spectacle";
            return false;
        }
        // Mixed-DPI desktops: each screen keeps its own native image. Do not
        // flatten them into one canvas at per-screen offsets: logical offset
        // * own scale makes different-DPI neighbours overlap.
        target.dpr = scaleX;
        target.image = image;
    }

    // Diagnostics only: place native images on a non-overlapping grid using
    // the largest screen scale so their footprints never intersect.
    qreal layoutScale = 1.0;
    for (const auto& target : outScreens) layoutScale = std::max(layoutScale, target.dpr);
    for (auto& target : outScreens) {
        target.physicalGeometry = QRect(
            QPoint(
                std::round((target.logicalGeometry.x() - combinedGeometry.x()) * layoutScale),
                std::round((target.logicalGeometry.y() - combinedGeometry.y()) * layoutScale)
            ),
            target.image.size()
        );
    }
    return true;
}

bool CaptureManager::captureViaSpectacle(const QRect& combinedGeometry, QList<ScreenTarget>& outScreens) {
    QImage fullImage;
    if (!captureViaSpectacleImage(fullImage)) return false;
    if (fullImage.isNull() || combinedGeometry.isEmpty()) return false;

    // Spectacle renders the whole desktop at one uniform scale, so we can
    // split it into per-screen native images that fit the same model.
    const qreal scaleX = static_cast<qreal>(fullImage.width()) / combinedGeometry.width();
    const qreal scaleY = static_cast<qreal>(fullImage.height()) / combinedGeometry.height();
    if (scaleX <= 0.0 || scaleY <= 0.0) return false;

    for (auto& target : outScreens) {
        QRect physRect(
            std::round((target.logicalGeometry.x() - combinedGeometry.x()) * scaleX),
            std::round((target.logicalGeometry.y() - combinedGeometry.y()) * scaleY),
            std::round(target.logicalGeometry.width() * scaleX),
            std::round(target.logicalGeometry.height() * scaleY)
        );
        target.dpr = scaleX;
        target.physicalGeometry = physRect;
        target.image = fullImage.copy(physRect.intersected(fullImage.rect()));
        if (target.image.isNull()) return false;
    }
    return true;
}

bool CaptureManager::captureRegionImage(const QRect& logicalRegion, QImage& outImage, QString* error) {
    if (error) error->clear();
    return captureViaKWinArea(logicalRegion, outImage, error);
}

namespace {

qreal screenScaleX(const ScreenTarget& target) {
    return target.logicalGeometry.width() > 0
        ? static_cast<qreal>(target.image.width()) / target.logicalGeometry.width()
        : 1.0;
}

qreal screenScaleY(const ScreenTarget& target) {
    return target.logicalGeometry.height() > 0
        ? static_cast<qreal>(target.image.height()) / target.logicalGeometry.height()
        : 1.0;
}

} // namespace

QImage composeLogicalRegion(const QList<ScreenTarget>& screens, const QRect& globalLogical, qreal outDpr) {
    if (globalLogical.isEmpty()) return QImage();
    if (outDpr <= 0.0) outDpr = 1.0;

    const int outWidth = std::max(1, qRound(globalLogical.width() * outDpr));
    const int outHeight = std::max(1, qRound(globalLogical.height() * outDpr));
    QImage out(outWidth, outHeight, QImage::Format_ARGB32_Premultiplied);
    if (out.isNull()) return QImage();
    out.fill(Qt::transparent);

    QPainter painter(&out);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    for (const auto& target : screens) {
        if (target.image.isNull() || target.logicalGeometry.isEmpty()) continue;
        const QRect inter = globalLogical.intersected(target.logicalGeometry);
        if (inter.isEmpty()) continue;

        const qreal sx = screenScaleX(target);
        const qreal sy = screenScaleY(target);
        QRect srcRect(
            qRound((inter.x() - target.logicalGeometry.x()) * sx),
            qRound((inter.y() - target.logicalGeometry.y()) * sy),
            qRound(inter.width() * sx),
            qRound(inter.height() * sy)
        );
        srcRect = srcRect.intersected(target.image.rect());
        if (srcRect.isEmpty()) continue;

        const QRect dstRect(
            qRound((inter.x() - globalLogical.x()) * outDpr),
            qRound((inter.y() - globalLogical.y()) * outDpr),
            qRound(inter.width() * outDpr),
            qRound(inter.height() * outDpr)
        );
        if (dstRect.isEmpty()) continue;

        if (qAbs(sx - outDpr) < 0.005 && qAbs(sy - outDpr) < 0.005) {
            // Native scale: copy pixels 1:1 so screenshots stay crisp.
            painter.drawImage(dstRect.topLeft(), target.image, srcRect);
        } else {
            painter.drawImage(dstRect, target.image, srcRect);
        }
    }
    painter.end();
    return out;
}

qreal maxRegionDpr(const QList<ScreenTarget>& screens, const QRect& globalLogical) {
    qreal best = 0.0;
    for (const auto& target : screens) {
        if (target.image.isNull() || target.logicalGeometry.isEmpty()) continue;
        if (!globalLogical.intersects(target.logicalGeometry)) continue;
        best = std::max(best, std::max(screenScaleX(target), screenScaleY(target)));
    }
    return best;
}

bool CaptureManager::captureViaKWinArea(const QRect& logicalRegion, QImage& outImage, QString* error) {
    const auto reportFailure = [error](const QString& reason) {
        if (error) *error = reason;
        qWarning() << "KWin area capture failed:" << reason;
    };
    if (logicalRegion.isEmpty() || !QDBusUnixFileDescriptor::isSupported()) {
        reportFailure(QStringLiteral("选区无效，或 D-Bus 不支持文件描述符传递"));
        return false;
    }

    // NOTE: use a unix stream socket pair instead of ::pipe() on purpose.
    // A pipe has a *fixed* capacity (65536 bytes by default) and is only
    // resizable via fcntl(F_SETPIPE_SZ), which requires CAP_SYS_RESOURCE or
    // stays under fs.pipe-user-pages-soft. On systems where that sysctl is
    // exhausted (many long-lived pipe users), the kernel hands out the minimum
    // 8192-byte pipe and F_SETPIPE_SZ fails with EPERM. KWin then writes the
    // raw image into that tiny buffer, the writer cannot make progress on the
    // final partial block, and the transfer is truncated by a few KB (the
    // remainder of the last 8 KiB page chunk) while poll() reports POLLHUP.
    // A socket pair instead has no fixed capacity: data queues in the socket
    // receive buffer (auto-tuned, hundreds of KB) so the writer never blocks
    // on a full 8 KiB ring and the full frame arrives intact.
    int pipeFds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pipeFds) != 0) {
        reportFailure(QStringLiteral("无法创建 KWin 图像通道：%1").arg(QString::fromLocal8Bit(strerror(errno))));
        return false;
    }

    QDBusUnixFileDescriptor writer;
    writer.giveFileDescriptor(pipeFds[1]);
    pipeFds[1] = -1;
    const auto closeReader = [&pipeFds]() {
        if (pipeFds[0] >= 0) {
            ::close(pipeFds[0]);
            pipeFds[0] = -1;
        }
    };

    QVariantMap options;
    options.insert(QStringLiteral("include-cursor"), false);
    options.insert(QStringLiteral("native-resolution"), true);
    QDBusMessage request = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.KWin.ScreenShot2"),
        QStringLiteral("/org/kde/KWin/ScreenShot2"),
        QStringLiteral("org.kde.KWin.ScreenShot2"),
        QStringLiteral("CaptureArea"));
    request.setArguments({logicalRegion.x(), logicalRegion.y(),
                          static_cast<quint32>(logicalRegion.width()),
                          static_cast<quint32>(logicalRegion.height()),
                          options, QVariant::fromValue(writer)});

    QElapsedTimer timer;
    timer.start();
    const QDBusMessage reply = QDBusConnection::sessionBus().call(request, QDBus::Block, 5000);
    if (reply.type() == QDBusMessage::ErrorMessage || reply.arguments().isEmpty()) {
        if (reply.errorName() == QLatin1String("org.kde.KWin.ScreenShot2.Error.NoAuthorized")) {
            reportFailure(QStringLiteral(
                "KWin 未授权本进程截图：长截图依赖 KWin 受限接口，"
                "请安装 DEB 包或重新执行构建以注册授权，然后重启程序；"
                "可用 --probe-capture 自检"));
        } else {
            reportFailure(QStringLiteral("KWin D-Bus 请求被拒绝 [%1]：%2")
                              .arg(reply.errorName(), reply.errorMessage()));
        }
        closeReader();
        return false;
    }

    const QVariant metadataValue = reply.arguments().constFirst();
    QVariantMap metadata = metadataValue.toMap();
    QString metadataSignature;
    if (metadata.isEmpty() && metadataValue.metaType() == QMetaType::fromType<QDBusArgument>()) {
        const QDBusArgument mapArgument = metadataValue.value<QDBusArgument>();
        metadataSignature = mapArgument.currentSignature();
        metadata = qdbus_cast<QVariantMap>(mapArgument);
    }
    const QString type = metadata.value(QStringLiteral("type")).toString();
    const quint32 width = metadata.value(QStringLiteral("width")).toUInt();
    const quint32 height = metadata.value(QStringLiteral("height")).toUInt();
    const quint32 stride = metadata.value(QStringLiteral("stride")).toUInt();
    const quint32 formatValue = metadata.value(QStringLiteral("format")).toUInt();
    const quint64 dataSize = static_cast<quint64>(stride) * height;
    if (type != QStringLiteral("raw") || width == 0 || height == 0 || stride == 0 ||
        dataSize < stride || dataSize > 512ULL * 1024ULL * 1024ULL) {
        const QString details = metadata.isEmpty()
            ? QStringLiteral("空字典，Qt 类型 %1，D-Bus 签名 %2")
                  .arg(QString::fromLatin1(metadataValue.metaType().name()), metadataSignature)
            : QStringLiteral("%1（D-Bus 签名 %2）")
                  .arg(QString::fromUtf8(QJsonDocument::fromVariant(metadata).toJson(QJsonDocument::Compact)),
                       metadataSignature);
        reportFailure(QStringLiteral("KWin 返回了无效图像信息：%1").arg(details));
        closeReader();
        return false;
    }

    if (writer.isValid()) ::close(writer.takeFileDescriptor());
    QByteArray raw;
    raw.reserve(static_cast<qsizetype>(dataSize));
    QElapsedTimer readTimer;
    readTimer.start();
    while (static_cast<quint64>(raw.size()) < dataSize) {
        pollfd pollFd{pipeFds[0], POLLIN | POLLHUP, 0};
        const int remainingMs = std::max(1, 15000 - static_cast<int>(readTimer.elapsed()));
        const int ready = ::poll(&pollFd, 1, remainingMs);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0 || (pollFd.revents & (POLLERR | POLLNVAL))) {
            reportFailure(QStringLiteral("读取 KWin 图像超时或失败：已收 %1 / %2 字节")
                              .arg(raw.size()).arg(dataSize));
            closeReader();
            return false;
        }
        const qsizetype oldSize = raw.size();
        const qsizetype chunkSize = static_cast<qsizetype>(std::min<quint64>(
            dataSize - static_cast<quint64>(oldSize), 1024ULL * 1024ULL));
        raw.resize(oldSize + chunkSize);
        const ssize_t count = ::read(pipeFds[0], raw.data() + oldSize, static_cast<size_t>(chunkSize));
        if (count <= 0) {
            raw.resize(oldSize);
            reportFailure(QStringLiteral("KWin 图像通道提前关闭：只收到 %1 / %2 字节")
                              .arg(raw.size()).arg(dataSize));
            closeReader();
            return false;
        }
        raw.resize(oldSize + static_cast<qsizetype>(count));
    }
    closeReader();

    const auto format = static_cast<QImage::Format>(formatValue);
    const QImage rawImage(reinterpret_cast<const uchar*>(raw.constData()),
                          static_cast<int>(width), static_cast<int>(height),
                          static_cast<int>(stride), format);
    if (rawImage.isNull()) {
        reportFailure(QStringLiteral("KWin 返回不支持的图像格式 %1（%2×%3，stride %4）")
                          .arg(formatValue).arg(width).arg(height).arg(stride));
        return false;
    }
    outImage = rawImage.copy();
    if (outImage.isNull()) {
        reportFailure(QStringLiteral("复制 KWin 图像缓冲区失败"));
        return false;
    }
    qInfo() << "[4YShot Performance] KWin area capture:" << timer.elapsed() << "ms"
            << "Region:" << logicalRegion << "Image:" << outImage.size()
            << "Scale:" << metadata.value(QStringLiteral("scale")).toDouble();
    return true;
}

bool CaptureManager::captureViaSpectacleImage(QImage& outImage) {
    QElapsedTimer timer;
    timer.start();

    // Use lossless 32-bit RGBA PNG in RAM-disk (/dev/shm) for optimum fidelity and speed
    QString tmpPath = QString("/dev/shm/4yshot_cap_%1.png").arg(QDateTime::currentMSecsSinceEpoch());

    QProcess process;
    // -b: background mode, -n: no notification, -o: output file.
    // -i (new instance) is essential: without it the request is forwarded to an
    // already-running Spectacle (e.g. the --dbus service that warmUp() brings up
    // because org.kde.spectacle.desktop is DBusActivatable). A forwarded request
    // ignores -o and makes Spectacle run its own default action instead, i.e. a
    // full-screen screenshot dropped into the clipboard.
    process.start("spectacle", {"-b", "-n", "-i", "-o", tmpPath});
    if (!process.waitForStarted(1000)) {
        qWarning() << "Failed to start spectacle";
        return false;
    }

    if (!process.waitForFinished(8000) || process.exitCode() != 0) {
        qWarning() << "Spectacle failed or timed out. Exit code:" << process.exitCode()
                   << "Error:" << process.errorString()
                   << "Stderr:" << process.readAllStandardError();
        QFile::remove(tmpPath);
        return false;
    }
    qint64 snapMs = timer.elapsed();

    // Ensure the PNG file is completely flushed and the IEND trailer is written
    QElapsedTimer waitTimer;
    waitTimer.start();
    while (waitTimer.elapsed() < 3000) {
        QFile checkFile(tmpPath);
        if (checkFile.open(QIODevice::ReadOnly)) {
            if (checkFile.size() >= 12) {
                checkFile.seek(checkFile.size() - 12);
                QByteArray tail = checkFile.read(12);
                if (tail.contains("IEND")) {
                    checkFile.close();
                    break;
                }
            }
            checkFile.close();
        }
        QThread::msleep(10);
    }

    QImageReader reader(tmpPath);
    reader.setAutoTransform(true);
    if (!reader.read(&outImage)) {
        qWarning() << "Failed to load captured image from" << tmpPath << "Reason:" << reader.errorString() << "Format:" << reader.format();
        QFile::remove(tmpPath);
        return false;
    }
    QFile::remove(tmpPath);

    qInfo() << "[4YShot Performance] Spectacle capture:" << snapMs << "ms, Total capture & buffer processing:" << timer.elapsed() << "ms"
            << "Resolution:" << outImage.size();
    return !outImage.isNull();
}

} // namespace fouryshot::platform
