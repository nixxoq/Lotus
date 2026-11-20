#include "core/math_render.hpp"

#include <jkqtmathtext/jkqtmathtext.h>

#include <QCache>
#include <QPainter>
#include <QtMath>
#include <cmath>

namespace core {

std::optional<QImage> renderMath(QStringView latex, QColor foreground, int pixels) {
    latex = latex.trimmed();
    if (latex.isEmpty() || latex.size() > 4096 || pixels < 8 || pixels > 96) return std::nullopt;
    int depth = 0;
    int commands = 0;
    for (qsizetype i = 0; i < latex.size(); ++i) {
        if (latex[i] == u'\\') {
            if (++commands > 256) return std::nullopt;
            if (i + 1 < latex.size() && !latex[i + 1].isLetter()) ++i;
        } else if (latex[i] == u'{') {
            if (++depth > 32) return std::nullopt;
        } else if (latex[i] == u'}' && --depth < 0) {
            return std::nullopt;
        }
    }
    if (depth != 0) return std::nullopt;

    const auto key = QString::number(foreground.rgba(), 16) + u':' + QString::number(pixels) + u':' + latex;
    static thread_local QCache<QString, QImage> cache(8 * 1024 * 1024);
    if (const auto *cached = cache.object(key)) return *cached;

    JKQTMathText math;
    math.useXITS();
    math.setFontColor(foreground);
    math.setFontSizePixels(pixels);
    if (!math.parse(u'$' + latex.toString() + u'$') || math.hadErrors()) return std::nullopt;
    QImage probe(1, 1, QImage::Format_ARGB32_Premultiplied);
    QPainter measure(&probe);
    const auto size = math.getSize(measure);
    const auto ascent = math.getAscent(measure);
    measure.end();
    if (!std::isfinite(size.width()) || !std::isfinite(size.height()) || !std::isfinite(ascent)
        || size.width() <= 0 || size.height() <= 0 || size.width() > 4096 || size.height() > 1024)
        return std::nullopt;

    QImage image(qCeil(size.width()) + 4, qCeil(size.height()) + 4, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull()) return std::nullopt;
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::TextAntialiasing);
    math.draw(painter, 2, ascent + 2);
    painter.end();
    cache.insert(key, new QImage(image), image.sizeInBytes());
    return image;
}

} // namespace core
