#include "sync/uri_handler_windows.hpp"

#include <QDir>
#include <QFileInfo>
#include <windows.h>

namespace lotus_sync {
namespace {
constexpr wchar_t kProtocolKey[] = L"Software\\Classes\\lotus";
constexpr wchar_t kCommandSubkey[] = L"shell\\open\\command";
constexpr wchar_t kCommandFullKey[] = L"Software\\Classes\\lotus\\shell\\open\\command";
constexpr wchar_t kDefaultIconSubkey[] = L"DefaultIcon";
constexpr wchar_t kUrlProtocolValueName[] = L"URL Protocol";
constexpr QStringView kProtocolDescription = u"URL:Lotus Protocol";
constexpr QStringView kIconTemplate = u"\"%1\",0";
constexpr QStringView kCommandTemplate = u"\"%1\" --join-url \"%2\"";
constexpr QStringView kCommandUriPlaceholder = u"%1";
constexpr size_t kRegistryCommandBufferChars = 4096;

bool regFail(QString *error, const QString &operation, LONG status) {
    if (error) *error = operation + QStringLiteral(" (Windows registry error %1)").arg(status);
    return false;
}

bool setStringValue(HKEY key, const wchar_t *name, const QString &value, QString *error) {
    const auto wide = value.toStdWString();
    const DWORD bytes = DWORD((wide.size() + 1) * sizeof(wchar_t));
    const LONG status = RegSetValueExW(key, name, 0, REG_SZ,
        reinterpret_cast<const BYTE *>(wide.c_str()), bytes);
    return status == ERROR_SUCCESS || regFail(error, QStringLiteral("Cannot write URI handler value"), status);
}
} // namespace

bool registerJoinUriHandler(const QString &executablePath, QString *error) {
    if (error) error->clear();
    const QString clean = QDir::toNativeSeparators(QDir::cleanPath(executablePath));
    if (clean.isEmpty() || !QFileInfo(clean).isAbsolute() || clean.contains(u'"') || clean.contains(QChar::Null)) {
        if (error) *error = QStringLiteral("Invalid executable path for URI handler registration.");
        return false;
    }

    HKEY rootKey{};
    LONG status = RegCreateKeyExW(HKEY_CURRENT_USER, kProtocolKey, 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE | KEY_CREATE_SUB_KEY, nullptr, &rootKey, nullptr);
    if (status != ERROR_SUCCESS) return regFail(error, QStringLiteral("Cannot create HKCU lotus URI key"), status);

    const bool okRoot = setStringValue(rootKey, nullptr, kProtocolDescription.toString(), error)
        && setStringValue(rootKey, kUrlProtocolValueName, QString{}, error);
    if (!okRoot) {
        RegCloseKey(rootKey);
        return false;
    }

    HKEY iconKey{};
    status = RegCreateKeyExW(rootKey, kDefaultIconSubkey, 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &iconKey, nullptr);
    if (status != ERROR_SUCCESS) {
        RegCloseKey(rootKey);
        return regFail(error, QStringLiteral("Cannot create DefaultIcon key"), status);
    }
    const bool okIcon = setStringValue(iconKey, nullptr, kIconTemplate.toString().arg(clean), error);
    RegCloseKey(iconKey);
    if (!okIcon) {
        RegCloseKey(rootKey);
        return false;
    }

    HKEY commandKey{};
    status = RegCreateKeyExW(rootKey, kCommandSubkey, 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &commandKey, nullptr);
    RegCloseKey(rootKey);
    if (status != ERROR_SUCCESS) return regFail(error, QStringLiteral("Cannot create shell\\open\\command key"), status);
    const QString command = kCommandTemplate.toString().arg(clean, kCommandUriPlaceholder.toString());
    const bool okCmd = setStringValue(commandKey, nullptr, command, error);
    RegCloseKey(commandKey);
    return okCmd;
}

bool unregisterJoinUriHandler(QString *error) {
    if (error) error->clear();
    const LONG status = RegDeleteTreeW(HKEY_CURRENT_USER, kProtocolKey);
    if (status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND) return true;
    return regFail(error, QStringLiteral("Cannot remove HKCU lotus URI key"), status);
}

QString registeredJoinUriCommand(QString *error) {
    if (error) error->clear();
    HKEY commandKey{};
    LONG status = RegOpenKeyExW(HKEY_CURRENT_USER, kCommandFullKey,
        0, KEY_QUERY_VALUE, &commandKey);
    if (status == ERROR_FILE_NOT_FOUND) return {};
    if (status != ERROR_SUCCESS) {
        regFail(error, QStringLiteral("Cannot open URI handler command key"), status);
        return {};
    }
    wchar_t buffer[kRegistryCommandBufferChars]{};
    DWORD type = 0;
    DWORD size = sizeof(buffer);
    status = RegQueryValueExW(commandKey, nullptr, nullptr, &type, reinterpret_cast<BYTE *>(buffer), &size);
    RegCloseKey(commandKey);
    if (status == ERROR_FILE_NOT_FOUND) return {};
    if (status != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || size < sizeof(wchar_t)) {
        regFail(error, QStringLiteral("Cannot read URI handler command"), status);
        return {};
    }
    QString value = QString::fromWCharArray(buffer, int(size / sizeof(wchar_t)));
    while (value.endsWith(QChar::Null)) value.chop(1);
    return value;
}

} // namespace lotus_sync
