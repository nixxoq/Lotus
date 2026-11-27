#include "ui/image_mime.hpp"
#include <QMimeData>
#include <QUrl>
#include <QFileInfo>

namespace ui {
bool isLocalImageUrl(const QUrl &url) {
    static const QStringList formats{"png", "jpg", "jpeg", "gif", "webp", "bmp"};
    return url.isLocalFile() && formats.contains(QFileInfo(url.toLocalFile()).suffix().toLower());
}
bool hasImageInput(const QMimeData *data) {
    if (!data) return false;
    if (data->hasImage()) return true;
    if (data->hasUrls())
        for (const auto &url : data->urls()) if (isLocalImageUrl(url)) return true;
    return false;
}
}
