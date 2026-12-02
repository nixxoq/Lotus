#include "sync/credential_store.hpp"
#include "core/app_paths.hpp"
#include "core/windows_file.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QThread>
#include <QUrl>
#include <QUuid>
#include <wincrypt.h>

namespace lotus_sync {
namespace {

constexpr QStringView kHttpsScheme = u"https";
constexpr QStringView kHttpScheme = u"http";
constexpr int kHttpsDefaultPort = 443;
constexpr int kHttpDefaultPort = 80;
constexpr char kEntropyPrefix[] = "Lotus\n";
constexpr wchar_t kDpapiDescription[] = L"Lotus sync token";
constexpr qsizetype kMaxTokenBytes = 65536;
constexpr quint64 kMaxEncryptedFileBytes = 256 * 1024;
constexpr size_t kReadChunkBytes = 8192;
constexpr QStringView kDpapiFileExtension = u".dpapi";
constexpr QStringView kTempFileSuffix = u".tmp";
constexpr QStringView kCredentialsDirName = u"credentials";
constexpr DWORD kTempSharing = FILE_SHARE_READ | FILE_SHARE_WRITE;

QByteArray keyMaterial(const QString &serverUrl, const QString &vaultId, const QString &accountId) {
    const QUrl url(serverUrl, QUrl::StrictMode);
    if (!url.isValid()
        || (url.scheme() != kHttpsScheme && url.scheme() != kHttpScheme)
        || url.host().isEmpty() || !url.userInfo().isEmpty()
        || vaultId.isEmpty() || vaultId.contains(QChar::Null)
        || accountId.contains(QChar::Null)) {
        return {};
    }
    QUrl origin;
    origin.setScheme(url.scheme());
    origin.setHost(url.host());
    const int defaultPort = url.scheme() == kHttpsScheme ? kHttpsDefaultPort : kHttpDefaultPort;
    if (url.port(defaultPort) != defaultPort) origin.setPort(url.port());
    return QByteArray(kEntropyPrefix)
        + origin.toEncoded() + '\n'
        + vaultId.toUtf8() + '\n'
        + accountId.toUtf8();
}

bool validToken(const QString &token) {
    return !token.isEmpty() && token.toUtf8().size() <= kMaxTokenBytes && !token.contains(QChar::Null)
        && !token.contains(u'\r') && !token.contains(u'\n');
}

QString credentialFilename(const QByteArray &material) {
    return QString::fromLatin1(QCryptographicHash::hash(material, QCryptographicHash::Sha256).toHex())
        + kDpapiFileExtension;
}

QString credentialDirectory() {
    return QDir(core::appDataDirectory()).filePath(kCredentialsDirName.toString());
}

struct LocalMemory {
    BYTE *ptr{nullptr};
    ~LocalMemory() { if (ptr) LocalFree(ptr); }
};

bool protectBytes(const QByteArray &plain, const QByteArray &entropyBytes, QByteArray *encrypted) {
    DATA_BLOB in{DWORD(plain.size()), reinterpret_cast<BYTE *>(const_cast<char *>(plain.constData()))};
    DATA_BLOB entropy{DWORD(entropyBytes.size()), reinterpret_cast<BYTE *>(const_cast<char *>(entropyBytes.constData()))};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, kDpapiDescription, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return false;
    }
    const LocalMemory guard{out.pbData};
    *encrypted = QByteArray(reinterpret_cast<const char *>(out.pbData), int(out.cbData));
    return true;
}

bool unprotectBytes(const QByteArray &encrypted, const QByteArray &entropyBytes, QByteArray *plain) {
    if (encrypted.isEmpty()) return false;
    DATA_BLOB in{DWORD(encrypted.size()), reinterpret_cast<BYTE *>(const_cast<char *>(encrypted.constData()))};
    DATA_BLOB entropy{DWORD(entropyBytes.size()), reinterpret_cast<BYTE *>(const_cast<char *>(entropyBytes.constData()))};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return false;
    }
    const LocalMemory guard{out.pbData};
    *plain = QByteArray(reinterpret_cast<const char *>(out.pbData), int(out.cbData));
    return true;
}

} // namespace

bool CredentialStore::store(const QString &serverUrl, const QString &vaultId, const QString &token, const QString &accountId) {
    auto *app = QCoreApplication::instance();
    if (app && QThread::currentThread() == app->thread()) return false;
    const QByteArray material = keyMaterial(serverUrl, vaultId, accountId);
    if (material.isEmpty() || !validToken(token)) return false;

    QByteArray protectedBytes;
    if (!protectBytes(token.toUtf8(), material, &protectedBytes)) return false;

    QString error;
    const auto dir = core::winfile::openDirectory(credentialDirectory(), true, &error, nullptr, true);
    if (!dir) return false;

    const QString targetName = credentialFilename(material);
    const QString tempName = targetName + QLatin1Char('.') + QUuid::createUuid().toString(QUuid::WithoutBraces) + kTempFileSuffix;
    const QString tempPath = QDir(dir.path).filePath(tempName);
    auto temp = core::winfile::openAt(dir.get(), tempName, GENERIC_READ | GENERIC_WRITE | DELETE,
        core::winfile::OpenMode::createNew, kTempSharing, false, &error);
    if (!temp) return false;
    if (!core::winfile::ownedByCurrentUser(temp.get(), &error) ||
        !core::winfile::writeAt(temp.get(), 0, protectedBytes.constData(), DWORD(protectedBytes.size()), &error) ||
        !core::winfile::flush(temp.get(), &error)) {
        temp.reset();
        DeleteFileW(core::winfile::extendedPath(tempPath).toStdWString().c_str());
        return false;
    }
    DWORD replaceCode = 0;
    if (!core::winfile::replaceEx(temp.get(), dir.get(), targetName, &error, &replaceCode)) {
        if (replaceCode != ERROR_INVALID_PARAMETER && replaceCode != ERROR_NOT_SUPPORTED &&
            replaceCode != ERROR_CALL_NOT_IMPLEMENTED) {
            temp.reset();
            DeleteFileW(core::winfile::extendedPath(tempPath).toStdWString().c_str());
            return false;
        }
        temp.reset();
        const QString targetPath = QDir(dir.path).filePath(targetName);
        if (!core::winfile::replaceByPath(targetPath, tempPath, {}, &error)) {
            DWORD renameCode = 0;
            auto reopened = core::winfile::openAt(dir.get(), tempName, DELETE,
                core::winfile::OpenMode::openExisting, kTempSharing, false, &error);
            if (!reopened || !core::winfile::rename(reopened.get(), dir.get(), targetName, &error, &renameCode)) {
                reopened.reset();
                DeleteFileW(core::winfile::extendedPath(tempPath).toStdWString().c_str());
                return false;
            }
        }
    }
    return core::winfile::flush(dir.get(), &error);
}

QString CredentialStore::load(const QString &serverUrl, const QString &vaultId, const QString &accountId) {
    auto *app = QCoreApplication::instance();
    if (app && QThread::currentThread() == app->thread()) return {};
    const QByteArray material = keyMaterial(serverUrl, vaultId, accountId);
    if (material.isEmpty()) return {};

    QString error;
    const auto dir = core::winfile::openDirectory(credentialDirectory(), false, &error);
    if (!dir) return {};
    const auto file = core::winfile::openAt(dir.get(), credentialFilename(material), GENERIC_READ,
        core::winfile::OpenMode::openExisting, kTempSharing, false, &error);
    if (!file) return {};
    core::winfile::Info info;
    if (!core::winfile::inspect(file.get(), &info, &error) ||
        !core::winfile::ownedByCurrentUser(file.get(), &error) ||
        info.links != 1 || info.size == 0 || info.size > kMaxEncryptedFileBytes) {
        return {};
    }
    QByteArray encrypted;
    char buffer[kReadChunkBytes];
    for (quint64 offset = 0; ; ) {
        DWORD count{};
        if (!core::winfile::readAt(file.get(), offset, buffer, sizeof(buffer), &count, &error)) return {};
        if (!count) break;
        if (offset + count > kMaxEncryptedFileBytes) return {};
        encrypted.append(buffer, int(count));
        offset += count;
    }
    QByteArray plain;
    if (!unprotectBytes(encrypted, material, &plain)) return {};
    const QString token = QString::fromUtf8(plain);
    return validToken(token) && token.toUtf8() == plain ? token : QString();
}

} // namespace lotus_sync
