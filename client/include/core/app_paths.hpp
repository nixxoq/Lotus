#pragma once

#include <QString>

namespace core {

[[nodiscard]] bool isPortableMode();
[[nodiscard]] QString appDataDirectory();
[[nodiscard]] QString geoGebraDataDirectory();

} // namespace core
