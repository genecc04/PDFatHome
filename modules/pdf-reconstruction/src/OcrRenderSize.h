#pragma once

#include <QSize>
#include <QSizeF>
#include <QtGlobal>

#include <cmath>

namespace Reconstruction {
namespace Detail {

inline constexpr int kMaxOcrSide = 20000;
inline constexpr qint64 kMaxOcrPixels = 24000000;

inline QSize ocrRenderSize(const QSizeF &pageSize, int dpi, int maxSide, qint64 maxPixels)
{
    const double widthPoints = pageSize.width();
    const double heightPoints = pageSize.height();
    const double longestPoints = qMax(widthPoints, heightPoints);

    if (!std::isfinite(widthPoints) || !std::isfinite(heightPoints)
        || widthPoints <= 0.0 || heightPoints <= 0.0
        || dpi <= 0 || maxSide <= 0 || maxPixels <= 0)
        return {};

    const int sideLimit = qMin(maxSide, kMaxOcrSide);
    const double scale = qMin(double(dpi) / 72.0, double(sideLimit) / longestPoints);
    double widthPixels = widthPoints * scale;
    double heightPixels = heightPoints * scale;
    const double pixelCount = widthPixels * heightPixels;

    if (!std::isfinite(pixelCount) || pixelCount <= 0.0)
        return {};

    const qint64 pixelLimit = qMin(maxPixels, kMaxOcrPixels);
    if (pixelCount > double(pixelLimit)) {
        const double pixelScale = std::sqrt(double(pixelLimit) / pixelCount);
        widthPixels *= pixelScale;
        heightPixels *= pixelScale;
    }

    int width = qMax(1, qRound(widthPixels));
    int height = qMax(1, qRound(heightPixels));

    if (qint64(width) * height > pixelLimit) {
        width = qMax(1, int(widthPixels));
        height = qMax(1, int(heightPixels));
    }

    return QSize(width, height);
}

} // namespace Detail
} // namespace Reconstruction
