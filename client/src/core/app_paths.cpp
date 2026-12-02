#include "core/app_paths.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

namespace core {
namespace {
constexpr QStringView kPortableMarkerFile = u"lotus.portable";
constexpr char kEnvDataDir[] = "LOTUS_DATA_DIR";
constexpr QStringView kPortableDataDirName = u"LotusData";
constexpr QStringView kFallbackDataRelativePath = u".local/share/Lotus";
constexpr char kEnvGeoGebraDir[] = "LOTUS_GEOGEBRA_DIR";
constexpr QStringView kGeoGebraDirName = u"geogebra";
constexpr QStringView kGeoGebraGenericRelativePath = u"Lotus/geogebra";
constexpr QStringView kGeoGebraFallbackRelativePath = u".local/share/Lotus/geogebra";
} // namespace

bool isPortableMode() {
#ifdef Q_OS_WIN
    if (QCoreApplication::instance()) {
        const QString marker = QDir(QCoreApplication::applicationDirPath()).filePath(kPortableMarkerFile.toString());
        return QFileInfo::exists(marker);
    }
#endif
    return false;
}

QString appDataDirectory() {
    const QString overrideDir = qEnvironmentVariable(kEnvDataDir);
    if (!overrideDir.isEmpty()) return QDir::cleanPath(overrideDir);
    if (isPortableMode()) {
        return QDir(QCoreApplication::applicationDirPath()).filePath(kPortableDataDirName.toString());
    }
    const QString standard = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (!standard.isEmpty()) return standard;
    return QDir::home().filePath(kFallbackDataRelativePath.toString());
}

QString geoGebraDataDirectory() {
    const QString env = qEnvironmentVariable(kEnvGeoGebraDir);
    if (!env.isEmpty()) return QDir::cleanPath(env);
    if (isPortableMode()) {
        return QDir(appDataDirectory()).filePath(kGeoGebraDirName.toString());
    }
    const QString genericData = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (!genericData.isEmpty()) return QDir(genericData).filePath(kGeoGebraGenericRelativePath.toString());
    return QDir::home().filePath(kGeoGebraFallbackRelativePath.toString());
}

} // namespace core
