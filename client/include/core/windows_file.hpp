#pragma once

#include <QByteArray>
#include <QDir>
#include <QString>
#include <QStringList>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <winternl.h>

namespace core::winfile {

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE value) : m_value(value) {}
    ~Handle() { reset(); }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    Handle(Handle &&other) noexcept : m_value(std::exchange(other.m_value, INVALID_HANDLE_VALUE)) {}
    Handle &operator=(Handle &&other) noexcept {
        if (this != &other) {
            reset();
            m_value = std::exchange(other.m_value, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    [[nodiscard]] HANDLE get() const { return m_value; }
    [[nodiscard]] HANDLE release() noexcept { return std::exchange(m_value, INVALID_HANDLE_VALUE); }
    explicit operator bool() const { return m_value && m_value != INVALID_HANDLE_VALUE; }
    void reset() noexcept {
        if (*this) CloseHandle(m_value);
        m_value = INVALID_HANDLE_VALUE;
    }

private:
    HANDLE m_value = INVALID_HANDLE_VALUE;
};

inline bool fail(QString *error, const QString &message) {
    if (error) *error = message;
    return false;
}

inline bool nativeFail(QString *error, const QString &operation, DWORD code = GetLastError()) {
    wchar_t message[512]{};
    const auto length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, message, DWORD(std::size(message)), nullptr);
    return fail(error, operation + QStringLiteral(" (Windows error %1)").arg(code)
        + (length ? QStringLiteral(": ") + QString::fromWCharArray(message, length).trimmed() : QString{}));
}

inline bool absent(DWORD error) { return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND; }

enum class OpenMode : ULONG { createNew = 2, openExisting = 1, openOrCreate = 3 };

template <typename Procedure>
Procedure ntProcedure(const char *name) {
    const auto raw = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name);
    return raw ? std::bit_cast<Procedure>(raw) : nullptr;
}

inline bool metadataName(QStringView name) {
    const auto folded = name.toString().toCaseFolded();
    return folded == u".lotus" || folded == u".kb" || folded == u".obsidian";
}

inline bool validName(QStringView name) {
    if (name.isEmpty() || name.size() > 255 || name == u"." || name == u".." ||
        name.endsWith(u'.') || name.endsWith(u' ') || QString::fromUtf8(name.toUtf8()) != name) return false;
    for (const auto ch : name)
        if (ch.unicode() < 32 || QStringView(u"<>:\"/\\|?*").contains(ch)) return false;
    const auto stem = name.toString().section(u'.', 0, 0).trimmed().toUpper();
    if (stem == u"CON" || stem == u"PRN" || stem == u"AUX" || stem == u"NUL" ||
        stem == u"CONIN$" || stem == u"CONOUT$") return false;
    return !(stem.size() == 4 && (stem.startsWith(u"COM") || stem.startsWith(u"LPT"))
             && QStringView(u"123456789¹²³").contains(stem.back()));
}

inline QString extendedPath(const QString &path) {
    const auto native = QDir::toNativeSeparators(path);
    if (native.isEmpty() || native.startsWith(u"\\\\?\\")) return native;
    return QStringLiteral("\\\\?\\") + native;
}

inline QString canonicalizeExistingDirectoryPrefix(const QString &full) {
    // Expand existing 8.3 short directory ancestors (e.g. %TEMP% C:/Users/RUNNER~1/...)
    // while keeping non-directory leaf names untouched so file-alias checks remain strict.
    QString prefix = full;
    while (prefix.size() > 3) {
        const auto wide = extendedPath(prefix).toStdWString();
        const DWORD attrs = GetFileAttributesW(wide.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            const DWORD needed = GetLongPathNameW(wide.c_str(), nullptr, 0);
            if (needed > 0) {
                std::wstring resolved(needed, L'\0');
                const DWORD copied = GetLongPathNameW(wide.c_str(), resolved.data(), needed);
                if (copied > 0 && copied < needed) {
                    resolved.resize(copied);
                    QString longPrefix = QDir::fromNativeSeparators(QString::fromStdWString(resolved));
                    if (longPrefix.startsWith(u"//?/")) longPrefix.remove(0, 4);
                    return longPrefix + full.mid(prefix.size());
                }
            }
            break;
        }
        const auto slash = prefix.lastIndexOf(u'/');
        if (slash <= 2) break;
        prefix.truncate(slash);
    }
    return full;
}

inline QString absolutePath(const QString &path) {
    const auto native = QDir::fromNativeSeparators(path);
    if (native.isEmpty() || native.startsWith(u"//") || native.contains(QChar::Null)) return {};
    if (native.size() >= 2 && native[1] == u':' && (native.size() == 2 || native[2] != u'/')) return {};
    // Explicit traversal must remain invalid before QDir normalizes anything.
    for (const auto &part : native.split(u'/'))
        if (part == u"." || part == u"..") return {};
    const auto cleaned = QDir::cleanPath(QDir::current().absoluteFilePath(native));
    if (cleaned.size() < 3 || !QStringView(u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz").contains(cleaned.at(0)) ||
        cleaned[1] != u':' || cleaned[2] != u'/') return {};
    for (const auto &part : cleaned.mid(3).split(u'/', Qt::SkipEmptyParts))
        if (!validName(part)) return {};
    const auto full = canonicalizeExistingDirectoryPrefix(cleaned);
    for (const auto &part : full.mid(3).split(u'/', Qt::SkipEmptyParts))
        if (!validName(part)) return {};
    return full;
}

inline bool within(const QString &parent, const QString &child) {
    return !parent.isEmpty() && !child.isEmpty() && child.size() > parent.size() &&
        child.startsWith(parent.endsWith(u'/') ? parent : parent + u'/', Qt::CaseInsensitive);
}

struct Info {
    quint64 volume{};
    QByteArray id;
    quint64 size{};
    qint64 modified{}, changed{};
    DWORD links{};
    bool operator==(const Info &) const = default;
};

inline bool inspect(HANDLE handle, Info *info, QString *error) {
    FILE_ID_INFO identity{};
    FILE_STANDARD_INFO standard{};
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandleEx(handle, FileIdInfo, &identity, sizeof(identity)) ||
        !GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard)) ||
        !GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)))
        return nativeFail(error, QStringLiteral("Cannot inspect file handle"));
    *info = {identity.VolumeSerialNumber, QByteArray(reinterpret_cast<const char *>(identity.FileId.Identifier),
        sizeof(identity.FileId.Identifier)), quint64(standard.EndOfFile.QuadPart),
        basic.LastWriteTime.QuadPart, basic.ChangeTime.QuadPart, standard.NumberOfLinks};
    return true;
}

inline bool sameFile(const Info &first, const Info &second) {
    return first.volume == second.volume && first.id == second.id;
}

inline QString openedPath(HANDLE handle, QString *error) {
    alignas(FILE_NAME_INFO) std::array<std::byte, 65540> storage;
    if (!GetFileInformationByHandleEx(handle, FileNameInfo, storage.data(), DWORD(storage.size()))) {
        nativeFail(error, QStringLiteral("Cannot read the opened filename"));
        return {};
    }
    const auto *name = reinterpret_cast<const FILE_NAME_INFO *>(storage.data());
    return QString::fromWCharArray(name->FileName, name->FileNameLength / sizeof(wchar_t));
}

inline QString openedName(HANDLE handle, QString *error) {
    return openedPath(handle, error).section(u'\\', -1);
}

inline QString canonicalHandleName(HANDLE handle, QString *error) {
    const DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, VOLUME_NAME_DOS | FILE_NAME_NORMALIZED);
    if (needed > 0) {
        std::wstring buffer(needed, L'\0');
        const DWORD copied = GetFinalPathNameByHandleW(handle, buffer.data(), needed, VOLUME_NAME_DOS | FILE_NAME_NORMALIZED);
        if (copied > 0 && copied < needed) {
            buffer.resize(copied);
            return QString::fromStdWString(buffer).section(u'\\', -1);
        }
    }
    return openedName(handle, error);
}

inline bool plainEntry(HANDLE handle, bool directory, const QString &name, QString *error) {
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info, sizeof(info)))
        return nativeFail(error, QStringLiteral("Cannot inspect Windows file attributes"));
    if (GetFileType(handle) != FILE_TYPE_DISK || (info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) ||
        bool(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory)
        return fail(error, QStringLiteral("Unsupported file or reparse point: %1").arg(name));
    const auto actual = canonicalHandleName(handle, error);
    if (actual.isEmpty()) return false;
    if (actual.compare(name, Qt::CaseInsensitive) != 0)
        return fail(error, QStringLiteral("The path uses a filename alias: %1").arg(name));
    return true;
}

struct CurrentUser {
    alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> storage{};
    alignas(TOKEN_OWNER) std::array<std::byte, sizeof(TOKEN_OWNER) + SECURITY_MAX_SID_SIZE> defaultOwnerStorage{};
    bool hasDefaultOwner{false};

    bool load(QString *error) {
        HANDLE raw{};
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw))
            return nativeFail(error, QStringLiteral("Cannot identify the current Windows user"));
        const Handle token(raw);
        DWORD size{};
        if (!GetTokenInformation(token.get(), TokenUser, storage.data(), DWORD(storage.size()), &size))
            return nativeFail(error, QStringLiteral("Cannot read the user identity"));
        if (!IsValidSid(sid())) return fail(error, QStringLiteral("Windows returned an invalid user identity"));
        DWORD ownerSize{};
        if (GetTokenInformation(token.get(), TokenOwner, defaultOwnerStorage.data(), DWORD(defaultOwnerStorage.size()), &ownerSize)
            && IsValidSid(defaultOwnerSid())) {
            hasDefaultOwner = true;
        }
        return true;
    }

    [[nodiscard]] PSID sid() const {
        return reinterpret_cast<const TOKEN_USER *>(storage.data())->User.Sid;
    }

    [[nodiscard]] PSID defaultOwnerSid() const {
        return reinterpret_cast<const TOKEN_OWNER *>(defaultOwnerStorage.data())->Owner;
    }

    [[nodiscard]] bool matches(PSID owner) const {
        // Elevated tokens assign TokenOwner (e.g. BUILTIN\Administrators) to files created by SQLite/Qt.
        return owner && (EqualSid(owner, sid()) || (hasDefaultOwner && EqualSid(owner, defaultOwnerSid())));
    }
};

struct CreationSecurity {
    alignas(SECURITY_DESCRIPTOR_RELATIVE) std::array<std::byte, 512> storage{};

    bool prepare(bool privateEntry, bool directory, QString *error) {
        CurrentUser user;
        if (!user.load(error)) return false;
        SECURITY_DESCRIPTOR descriptor{};
        if (!InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
            !SetSecurityDescriptorOwner(&descriptor, user.sid(), FALSE))
            return nativeFail(error, QStringLiteral("Cannot assign the file to the current Windows user"));
        alignas(ACL) std::array<std::byte, sizeof(ACL) +
            2 * (offsetof(ACCESS_ALLOWED_ACE, SidStart) + SECURITY_MAX_SID_SIZE)> aclStorage{};
        alignas(DWORD) std::array<std::byte, SECURITY_MAX_SID_SIZE> system{};
        if (privateEntry) {
            const auto acl = reinterpret_cast<PACL>(aclStorage.data());
            const DWORD inheritance = directory ? OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE : 0;
            DWORD size = DWORD(system.size());
            if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, system.data(), &size) ||
                !InitializeAcl(acl, DWORD(aclStorage.size()), ACL_REVISION) ||
                !AddAccessAllowedAceEx(acl, ACL_REVISION, inheritance, FILE_ALL_ACCESS, user.sid()) ||
                (!EqualSid(user.sid(), system.data()) &&
                    !AddAccessAllowedAceEx(acl, ACL_REVISION, inheritance, FILE_ALL_ACCESS, system.data())) ||
                !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) ||
                !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
                return nativeFail(error, QStringLiteral("Cannot protect private Lotus metadata"));
        }
        DWORD size = DWORD(storage.size());
        return MakeSelfRelativeSD(&descriptor, storage.data(), &size) ||
            nativeFail(error, QStringLiteral("Cannot prepare Windows file security"));
    }
};

// A single component is opened relative to an existing handle. OPEN_REPARSE_POINT governs
// the last component and the object flag also disallows reparsing in the object manager.
inline Handle openAt(HANDLE parent, const QString &name, ACCESS_MASK access, OpenMode disposition, ULONG sharing,
                     bool directory, QString *error, bool *missing = nullptr) {
    if (missing) *missing = false;
    if (!validName(name)) {
        fail(error, QStringLiteral("Invalid Windows filename: %1").arg(name));
        return {};
    }
    using Create = NTSTATUS (NTAPI *)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
        PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
    using ConvertStatus = ULONG (WINAPI *)(NTSTATUS);
    static const auto create = ntProcedure<Create>("NtCreateFile");
    static const auto convertStatus = ntProcedure<ConvertStatus>("RtlNtStatusToDosError");
    if (!create || !convertStatus) {
        fail(error, QStringLiteral("Windows handle-relative file operations are unavailable"));
        return {};
    }
    auto length = USHORT(name.size() * sizeof(wchar_t));
    UNICODE_STRING unicode{length, length, reinterpret_cast<wchar_t *>(const_cast<ushort *>(name.utf16()))};
    constexpr ULONG caseInsensitive = 0x40, dontReparse = 0x1000;
    OBJECT_ATTRIBUTES attributes{};
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = parent;
    attributes.ObjectName = &unicode;
    attributes.Attributes = caseInsensitive | dontReparse;
    CreationSecurity security;
    if (disposition != OpenMode::openExisting) {
        const auto parentPath = openedPath(parent, error);
        if (parentPath.isEmpty()) return {};
        const bool privateEntry = name.compare(u".lotus", Qt::CaseInsensitive) == 0 ||
            parentPath.split(u'\\', Qt::SkipEmptyParts).contains(QStringLiteral(".lotus"), Qt::CaseInsensitive);
        // The token's default owner may be a group even when TokenUser is a specific account.
        if (!security.prepare(privateEntry, directory, error)) return {};
        attributes.SecurityDescriptor = security.storage.data();
    }
    IO_STATUS_BLOCK status{};
    HANDLE raw{};
    constexpr ULONG openReparsePoint = 0x00200000, synchronousIoNonAlert = 0x20;
    constexpr ULONG directoryFile = 0x1, nonDirectoryFile = 0x40, writeThrough = 0x2;
    const ULONG options = openReparsePoint | synchronousIoNonAlert |
        (directory ? directoryFile : nonDirectoryFile) | ((access & GENERIC_WRITE) ? writeThrough : 0);
    const ULONG fileAttributes = (directory && name.compare(u".lotus", Qt::CaseInsensitive) == 0)
        ? FILE_ATTRIBUTE_HIDDEN : FILE_ATTRIBUTE_NORMAL;
    const auto result = create(&raw, access | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attributes, &status, nullptr,
        fileAttributes, sharing, static_cast<ULONG>(disposition), options, nullptr, 0);
    if (result < 0) {
        const auto code = convertStatus(result);
        if (missing && absent(code)) *missing = true;
        else nativeFail(error, QStringLiteral("Cannot safely open %1").arg(name), code);
        return {};
    }
    Handle handle(raw);
    if (!plainEntry(handle.get(), directory, name, error)) return {};
    return handle;
}

struct PinnedDirectory {
    QString path;
    std::vector<Handle> ancestors;
    [[nodiscard]] HANDLE get() const { return ancestors.empty() ? INVALID_HANDLE_VALUE : ancestors.back().get(); }
    explicit operator bool() const { return !ancestors.empty(); }
};

inline PinnedDirectory openDirectory(const QString &path, bool create, QString *error, bool *missing = nullptr,
                                     bool writable = false) {
    if (missing) *missing = false;
    const auto full = absolutePath(path);
    if (full.isEmpty()) {
        fail(error, QStringLiteral("Lotus requires a local Windows drive path: %1").arg(path));
        return {};
    }
    const auto drive = QDir::toNativeSeparators(full.left(3)).toStdWString();
    if (GetDriveTypeW(drive.c_str()) != DRIVE_FIXED) {
        fail(error, QStringLiteral("Lotus requires a fixed local NTFS volume: %1").arg(path));
        return {};
    }
    const auto extended = std::wstring(L"\\\\?\\") + drive;
    constexpr auto sharing = FILE_SHARE_READ | FILE_SHARE_WRITE;
    const auto parts = full.mid(3).split(u'/', Qt::SkipEmptyParts);
    const DWORD rootAccess = FILE_LIST_DIRECTORY | FILE_TRAVERSE | (parts.isEmpty() ? READ_CONTROL : 0) |
        (writable && parts.isEmpty() ? (FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_WRITE_ATTRIBUTES) : 0);
    Handle root(CreateFileW(extended.c_str(), rootAccess,
        sharing, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!root) {
        nativeFail(error, QStringLiteral("Cannot open Windows volume root"));
        return {};
    }
    wchar_t filesystem[32]{};
    FILE_ATTRIBUTE_TAG_INFO rootInfo{};
    if (!GetVolumeInformationByHandleW(root.get(), nullptr, 0, nullptr, nullptr, nullptr, filesystem, DWORD(std::size(filesystem))) ||
        !GetFileInformationByHandleEx(root.get(), FileAttributeTagInfo, &rootInfo, sizeof(rootInfo))) {
        nativeFail(error, QStringLiteral("Cannot verify Windows volume"));
        return {};
    }
    if (QString::fromWCharArray(filesystem) != u"NTFS" || (rootInfo.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        fail(error, QStringLiteral("Lotus requires a fixed local NTFS volume: %1").arg(path));
        return {};
    }
    PinnedDirectory result{full, {}};
    result.ancestors.push_back(std::move(root));
    for (qsizetype i = 0; i < parts.size(); ++i) {
        const bool final = i + 1 == parts.size();
        const ACCESS_MASK access = FILE_LIST_DIRECTORY | FILE_TRAVERSE | (final ? READ_CONTROL : 0) |
            (writable && final ? (FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_WRITE_ATTRIBUTES) : 0);
        auto next = openAt(result.get(), parts.at(i), access,
            create ? OpenMode::openOrCreate : OpenMode::openExisting, sharing, true, error, missing);
        if (!next) return {};
        result.ancestors.push_back(std::move(next));
    }
    return result;
}

struct PinnedPath {
    PinnedDirectory parent;
    QString name;
    [[nodiscard]] QString path() const { return QDir(parent.path).filePath(name); }
    explicit operator bool() const { return bool(parent); }
};

inline PinnedPath openParent(const QString &path, bool create, QString *error, bool *missing = nullptr,
                             bool writable = false) {
    const auto full = absolutePath(path);
    if (full.size() <= 3) {
        fail(error, QStringLiteral("Invalid Windows file path: %1").arg(path));
        return {};
    }
    const auto slash = full.lastIndexOf(u'/');
    return {openDirectory(full.left(qMax<qsizetype>(slash, 3)), create, error, missing, writable), full.mid(slash + 1)};
}

inline Handle openRegular(const QString &path, DWORD access, DWORD disposition, DWORD share,
                          bool createParents, QString *error, bool *missing = nullptr) {
    const auto parent = openParent(path, createParents, error, missing);
    if (!parent) return {};
    OpenMode mode = OpenMode::openExisting;
    switch (disposition) {
    case OPEN_EXISTING: break;
    case OPEN_ALWAYS: mode = OpenMode::openOrCreate; break;
    case CREATE_NEW: mode = OpenMode::createNew; break;
    default:
        fail(error, QStringLiteral("Unsupported Windows open disposition"));
        return {};
    }
    return openAt(parent.parent.get(), parent.name, access, mode, share, false, error, missing);
}

inline bool seek(HANDLE file, quint64 offset, QString *error) {
    if (offset > quint64(std::numeric_limits<LONGLONG>::max()))
        return fail(error, QStringLiteral("File offset exceeds Windows range"));
    LARGE_INTEGER position{};
    position.QuadPart = LONGLONG(offset);
    return SetFilePointerEx(file, position, nullptr, FILE_BEGIN) || nativeFail(error, QStringLiteral("Cannot seek file"));
}

inline bool readAt(HANDLE file, quint64 offset, char *data, DWORD length, DWORD *read, QString *error) {
    return seek(file, offset, error) && (ReadFile(file, data, length, read, nullptr) || nativeFail(error, QStringLiteral("Cannot read file")));
}

inline bool writeAt(HANDLE file, quint64 offset, const char *data, DWORD length, QString *error) {
    if (!seek(file, offset, error)) return false;
    DWORD done = 0;
    while (done < length) {
        DWORD written{};
        if (!WriteFile(file, data + done, length - done, &written, nullptr))
            return nativeFail(error, QStringLiteral("Cannot write file"));
        if (!written) return fail(error, QStringLiteral("Windows reported a zero-byte write"));
        done += written;
    }
    return true;
}

inline bool truncate(HANDLE file, quint64 size, QString *error) {
    return seek(file, size, error) && (SetEndOfFile(file) || nativeFail(error, QStringLiteral("Cannot truncate file")));
}

inline bool flush(HANDLE file, QString *error) {
    return FlushFileBuffers(file) || nativeFail(error, QStringLiteral("Cannot flush file"));
}

inline bool lock(HANDLE file, bool exclusive, bool nonblocking, QString *error) {
    OVERLAPPED range{};
    const DWORD flags = (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0) | (nonblocking ? LOCKFILE_FAIL_IMMEDIATELY : 0);
    return LockFileEx(file, flags, 0, MAXDWORD, 0x7fffffff, &range) || nativeFail(error, QStringLiteral("Cannot lock file"));
}

inline bool ownedByCurrentUser(HANDLE file, QString *error) {
    CurrentUser user;
    if (!user.load(error)) return false;
    PSID owner{};
    PSECURITY_DESCRIPTOR security{};
    const auto status = GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
        &owner, nullptr, nullptr, nullptr, &security);
    if (status != ERROR_SUCCESS) return nativeFail(error, QStringLiteral("Cannot inspect file ownership"), status);
    const auto same = user.matches(owner);
    LocalFree(security);
    return same || fail(error, QStringLiteral("The file must be owned by the current user"));
}

inline bool setRelativeTarget(HANDLE file, HANDLE targetParent, const QString &name,
                              ULONG fileInformationClass, DWORD flags, const QString &operation,
                              QString *error, DWORD *failedCode = nullptr) {
    // Win32 SetFileInformationByHandle rejects non-NULL RootDirectory; NtSetInformationFile
    // executes handle-relative rename, replace, and hard-link operations natively.
    using Set = NTSTATUS (NTAPI *)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
    using ConvertStatus = ULONG (WINAPI *)(NTSTATUS);
    static const auto setInfo = ntProcedure<Set>("NtSetInformationFile");
    static const auto convertStatus = ntProcedure<ConvertStatus>("RtlNtStatusToDosError");
    if (!setInfo || !convertStatus) {
        return fail(error, QStringLiteral("Windows handle-relative file operation is unavailable"));
    }
    const auto length = ULONG(name.size() * sizeof(wchar_t));
    const auto size = ULONG(qMax(sizeof(FILE_RENAME_INFO), offsetof(FILE_RENAME_INFO, FileName) + length + sizeof(wchar_t)));
    // Use aligned storage since FILE_RENAME_INFO contains a handle.
    std::vector<quintptr> storage((size + sizeof(quintptr) - 1) / sizeof(quintptr), 0);
    auto *request = reinterpret_cast<FILE_RENAME_INFO *>(storage.data());
    std::memcpy(request, &flags, sizeof(flags));
    request->RootDirectory = targetParent;
    request->FileNameLength = length;
    std::memcpy(request->FileName, name.utf16(), length);
    IO_STATUS_BLOCK status{};
    const auto result = setInfo(file, &status, request, size, static_cast<FILE_INFORMATION_CLASS>(fileInformationClass));
    if (result >= 0) return true;
    const auto code = convertStatus(result);
    if (failedCode) *failedCode = code;
    return nativeFail(error, operation, code);
}

inline bool rename(HANDLE file, HANDLE targetParent, const QString &name, QString *error, DWORD *failedCode = nullptr) {
    if (!validName(name)) return fail(error, QStringLiteral("Invalid rename target"));
    constexpr ULONG fileRenameInformation = 10;
    return setRelativeTarget(file, targetParent, name, fileRenameInformation, 0,
        QStringLiteral("Cannot publish %1 without replacing an existing file").arg(name), error, failedCode);
}

inline bool replaceEx(HANDLE file, HANDLE targetParent, const QString &name, QString *error, DWORD *failedCode = nullptr) {
    if (!validName(name)) return fail(error, QStringLiteral("Invalid replacement target"));
    constexpr ULONG fileRenameInformationEx = 65;
    constexpr DWORD flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    return setRelativeTarget(file, targetParent, name, fileRenameInformationEx, flags,
        QStringLiteral("Cannot atomically replace %1").arg(name), error, failedCode);
}

inline bool replaceByPath(const QString &destination, const QString &replacement, const QString &backup, QString *error) {
    const auto destW = extendedPath(destination).toStdWString();
    const auto replW = extendedPath(replacement).toStdWString();
    const auto backW = backup.isEmpty() ? std::wstring{} : extendedPath(backup).toStdWString();
    if (ReplaceFileW(destW.c_str(), replW.c_str(), backW.empty() ? nullptr : backW.c_str(),
                     REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) {
        return true;
    }
    return nativeFail(error, QStringLiteral("Cannot replace %1").arg(destination));
}

#ifdef LOTUS_TEST_FAULT_INJECTION
enum class FaultPoint {
    AfterStageBeforeIntent,
    AfterIntentBeforeLink,
    AfterLinkBeforeReplace,
    AfterReplaceBeforeFinish,
    BeforeDirectoryFlush
};
using FaultHook = bool (*)(FaultPoint, QString *);
void setFaultHook(FaultHook hook);
#endif

inline bool link(HANDLE file, HANDLE targetParent, const QString &name, QString *error) {
    if (!validName(name)) return fail(error, QStringLiteral("Invalid hard link target"));
    constexpr ULONG fileLinkInformation = 11;
    return setRelativeTarget(file, targetParent, name, fileLinkInformation, 0,
        QStringLiteral("Cannot retain file via hard link"), error);
}

inline bool entries(HANDLE directory, QStringList *names, QString *error) {
    names->clear();
    alignas(FILE_ID_BOTH_DIR_INFO) std::array<std::byte, 65536> storage;
    auto type = FileIdBothDirectoryRestartInfo;
    for (;;) {
        if (!GetFileInformationByHandleEx(directory, type, storage.data(), DWORD(storage.size()))) {
            const auto code = GetLastError();
            return code == ERROR_NO_MORE_FILES || nativeFail(error, QStringLiteral("Cannot list directory"), code);
        }
        type = FileIdBothDirectoryInfo;
        auto *entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(storage.data());
        for (;;) {
            const auto name = QString::fromWCharArray(entry->FileName, entry->FileNameLength / sizeof(wchar_t));
            if (name != u"." && name != u"..") names->append(name);
            if (!entry->NextEntryOffset) break;
            entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(
                reinterpret_cast<const char *>(entry) + entry->NextEntryOffset);
        }
    }
}

} // namespace core::winfile
