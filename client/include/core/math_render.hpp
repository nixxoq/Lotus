#pragma once

#include <QColor>
#include <QImage>
#include <QStringView>
#include <optional>

namespace core {

[[nodiscard]] std::optional<QImage> renderMath(QStringView latex, QColor foreground, int pixels);

} // namespace core
