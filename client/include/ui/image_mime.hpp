#pragma once

class QMimeData;
class QUrl;

namespace ui {
inline constexpr auto imageReferenceMime = "application/x-lotus-image";
bool isLocalImageUrl(const QUrl &url);
bool hasImageInput(const QMimeData *data);
}
