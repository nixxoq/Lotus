#include "core/atomic_file.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QUuid>
#include <QThread>
#include <cerrno>
#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace core {
namespace {

class Descriptor {
public:
    Descriptor() = default;
    explicit Descriptor(int value) : value(value) {}
    ~Descriptor() { if (value >= 0) ::close(value); }
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    Descriptor(Descriptor &&other) noexcept : value(other.value) { other.value = -1; }
    Descriptor &operator=(Descriptor &&other) noexcept {
        if (this != &other) {
            if (value >= 0) ::close(value);
            value = other.value;
            other.value = -1;
        }
        return *this;
    }
    int value{-1};
};

bool nativeError(QString *error, const QString &operation) {
    *error = operation + QStringLiteral(": ") + QString::fromLocal8Bit(std::strerror(errno));
    return false;
}

bool unsupportedRenameFlags() {
    return errno == EINVAL || errno == EOPNOTSUPP || errno == ENOSYS;
}

bool unsupportedHardLinks() {
    return errno == EOPNOTSUPP || errno == ENOSYS || errno == EPERM || errno == EXDEV;
}

bool hardLinkUnsupportedError(QString *error, const QString &operation) {
    *error = operation + QStringLiteral(": filesystem does not support renameat2 flags or hard links (")
        + QString::fromLocal8Bit(std::strerror(errno)) + QLatin1Char(')');
    return false;
}

int publishStagedFile(int transaction, int directory, const QByteArray &name, bool *used_fallback = nullptr) {
    if (used_fallback) *used_fallback = false;
    if (::renameat2(transaction, "data", directory, name.constData(), RENAME_NOREPLACE) == 0) return 0;
    if (!unsupportedRenameFlags()) return -1;
    if (used_fallback) *used_fallback = true;
    // linkat refuses even a racing destination. Keep the staged inode in the recovery journal.
    return ::linkat(transaction, "data", directory, name.constData(), 0);
}

bool closeChecked(Descriptor &descriptor, QString *error) {
    if (descriptor.value < 0) return true;
    const int fd = descriptor.value;
    descriptor.value = -1;
    // Linux releases the descriptor even when close reports a delayed I/O error.
    if (::close(fd) != 0) return nativeError(error, QStringLiteral("close failed"));
    return true;
}

bool syncChecked(int fd, QString *error) {
    int result;
    do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
    return result == 0 || nativeError(error, QStringLiteral("fsync failed"));
}

bool writeAll(int fd, const QByteArray &bytes, QString *error) {
    qsizetype offset = 0;
    while (offset < bytes.size()) {
        const ssize_t size = ::write(fd, bytes.constData() + offset, size_t(bytes.size() - offset));
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) {
            if (size == 0) errno = EIO;
            return nativeError(error, QStringLiteral("write failed"));
        }
        offset += size;
    }
    return true;
}

QString absolutePath(const QString &path) {
    return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

Descriptor openDirectory(const QString &path, bool create, QString *error) {
    if (path.contains(QChar::Null) || !QDir::isAbsolutePath(path)) {
        *error = QStringLiteral("Invalid absolute directory path");
        return {};
    }
    Descriptor current(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (current.value < 0) { nativeError(error, QStringLiteral("open root directory failed")); return {}; }
    const auto components = QDir::cleanPath(path).split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const auto &component : components) {
        const auto name = QFile::encodeName(component);
        int next = ::openat(current.value, name.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT && create) {
            if (::mkdirat(current.value, name.constData(), 0700) != 0 && errno != EEXIST) {
                nativeError(error, QStringLiteral("mkdir failed")); return {};
            }
            if (!syncChecked(current.value, error)) return {};
            next = ::openat(current.value, name.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (next < 0) { nativeError(error, QStringLiteral("open directory without symlinks failed")); return {}; }
        Descriptor child(next);
        if (!closeChecked(current, error)) return {};
        current = std::move(child);
    }
    return current;
}

struct Parent {
    Descriptor directory;
    QByteArray name;
    QString path;
};

Parent openParent(const QString &path, bool create, QString *error) {
    Parent result;
    if (path.isEmpty() || path.contains(QChar::Null)) {
        *error = QStringLiteral("Invalid destination path");
        return result;
    }
    result.path = absolutePath(path);
    const QFileInfo info(result.path);
    if (info.fileName().isEmpty()) { *error = QStringLiteral("Destination has no file name"); return result; }
    result.name = QFile::encodeName(info.fileName());
    result.directory = openDirectory(info.absolutePath(), create, error);
    return result;
}

Descriptor openExisting(const Parent &parent, struct stat *status, bool *exists, QString *error) {
    *exists = false;
    struct stat entry{};
    if (::fstatat(parent.directory.value, parent.name.constData(), &entry, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno != ENOENT) nativeError(error, QStringLiteral("inspect destination failed"));
        return {};
    }
    if (!S_ISREG(entry.st_mode)) { *error = QStringLiteral("Destination is not a regular file (symlinks are refused)"); return {}; }
    Descriptor file(::openat(parent.directory.value, parent.name.constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.value < 0) { nativeError(error, QStringLiteral("open destination failed")); return {}; }
    if (::fstat(file.value, status) != 0) { nativeError(error, QStringLiteral("inspect opened file failed")); return {}; }
    if (!S_ISREG(status->st_mode)) { *error = QStringLiteral("Opened destination is not a regular file"); return {}; }
    *exists = true;
    return file;
}

QByteArray fileHash(int fd, QString *error) {
    if (::lseek(fd, 0, SEEK_SET) < 0) { nativeError(error, QStringLiteral("seek failed")); return {}; }
    QCryptographicHash digest(QCryptographicHash::Sha256);
    char buffer[65536];
    for (;;) {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { nativeError(error, QStringLiteral("read failed")); return {}; }
        if (count == 0) return digest.result();
        digest.addData(QByteArrayView(buffer, count));
    }
}

Descriptor createFile(int directory, const QByteArray &name, const QByteArray &bytes, mode_t mode, QString *error) {
    Descriptor file(::openat(directory, name.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (file.value < 0) { nativeError(error, QStringLiteral("create staged file failed")); return {}; }
    if (!writeAll(file.value, bytes, error)) return {};
    if (::fchmod(file.value, mode) != 0) { nativeError(error, QStringLiteral("fchmod failed")); return {}; }
    if (!syncChecked(file.value, error)) return {};
    return file;
}

struct RecoveryDirectories {
    Descriptor recovery;
    Descriptor pending;
    Descriptor retained;
    Descriptor lock;
    QString path;
};

bool resumeArchive(RecoveryDirectories &dirs, QString *error);

Descriptor openChildDirectory(int parent, const char *name, bool create, QString *error) {
    if (create && ::mkdirat(parent, name, 0700) != 0 && errno != EEXIST) {
        nativeError(error, QStringLiteral("create recovery directory failed")); return {};
    }
    Descriptor directory(::openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (directory.value < 0) { nativeError(error, QStringLiteral("open recovery directory failed")); return {}; }
    if (::fchmod(directory.value, 0700) != 0) { nativeError(error, QStringLiteral("restrict recovery directory failed")); return {}; }
    return directory;
}

bool openRecovery(const QString &path, bool create, RecoveryDirectories *dirs, QString *error) {
    dirs->path = absolutePath(path);
    dirs->recovery = openDirectory(dirs->path, create, error);
    if (dirs->recovery.value < 0) return false;
    if (::fchmod(dirs->recovery.value, 0700) != 0) return nativeError(error, QStringLiteral("restrict recovery directory failed"));
    dirs->lock = Descriptor(::openat(dirs->recovery.value, ".lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (dirs->lock.value < 0) return nativeError(error, QStringLiteral("open recovery lock failed"));
    struct stat lock_status{};
    if (::fstat(dirs->lock.value, &lock_status) != 0 || !S_ISREG(lock_status.st_mode)) {
        *error = QStringLiteral("Recovery lock is not a regular file"); return false;
    }
    int locked;
    do { locked = ::flock(dirs->lock.value, LOCK_EX); } while (locked < 0 && errno == EINTR);
    if (locked != 0) return nativeError(error, QStringLiteral("lock recovery journal failed"));
    if (!resumeArchive(*dirs, error)) return false;
    dirs->pending = openChildDirectory(dirs->recovery.value, ".pending", true, error);
    if (dirs->pending.value < 0) return false;
    dirs->retained = openChildDirectory(dirs->recovery.value, ".retained", true, error);
    return dirs->retained.value >= 0 && syncChecked(dirs->recovery.value, error);
}

bool closeRecovery(RecoveryDirectories &dirs, QString *error) {
    return closeChecked(dirs.pending, error) && closeChecked(dirs.retained, error)
        && closeChecked(dirs.recovery, error) && closeChecked(dirs.lock, error);
}

bool syncRecovery(const RecoveryDirectories &dirs, QString *error) {
    return syncChecked(dirs.pending.value, error) && syncChecked(dirs.retained.value, error)
        && syncChecked(dirs.recovery.value, error);
}

bool readManifest(int directory, QJsonObject *manifest, QString *error) {
    Descriptor file(::openat(directory, "manifest.json", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (file.value < 0) {
        if (errno == ENOENT) return true; // A crash before intent publication cannot have replaced the destination.
        return nativeError(error, QStringLiteral("open pending manifest failed"));
    }
    struct stat status{};
    if (::fstat(file.value, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size > 65536) {
        *error = QStringLiteral("Invalid pending manifest file"); return false;
    }
    QByteArray bytes;
    char buffer[4096];
    for (;;) {
        const auto count = ::read(file.value, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return nativeError(error, QStringLiteral("read pending manifest failed"));
        if (count == 0) break;
        bytes.append(buffer, count);
        if (bytes.size() > 65536) { *error = QStringLiteral("Pending manifest is too large"); return false; }
    }
    if (!closeChecked(file, error)) return false;
    // A partial record only precedes publication; retain its bytes without touching any destination.
    *manifest = QJsonDocument::fromJson(bytes).object();
    return true;
}

bool replaceStagedFile(int transaction, int directory, const QByteArray &name, bool *missing, QString *error) {
    struct stat before{};
    if (::fstatat(directory, name.constData(), &before, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) { *missing = true; return false; }
        return nativeError(error, QStringLiteral("safe publication failed"));
    }
    if (!S_ISREG(before.st_mode)) {
        *error = QStringLiteral("Destination changed to a non-regular entry during publication; it was left unchanged");
        return false;
    }
    // Pin the existing destination inode inside the recovery transaction before replacing its directory entry.
    if (::linkat(directory, name.constData(), transaction, "displaced", 0) != 0) {
        if (errno == ENOENT) { *missing = true; return false; }
        const int link_errno = errno;
        if (link_errno == EPERM) {
            struct stat recheck{};
            if (::fstatat(directory, name.constData(), &recheck, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISREG(recheck.st_mode)) {
                *error = QStringLiteral("Destination changed to a non-regular entry during publication; it was left unchanged");
                return false;
            }
            errno = link_errno;
        }
        if (unsupportedHardLinks()) return hardLinkUnsupportedError(error, QStringLiteral("safe publication failed"));
        return nativeError(error, QStringLiteral("safe publication failed"));
    }
    struct stat linked{};
    if (::fstatat(transaction, "displaced", &linked, AT_SYMLINK_NOFOLLOW) != 0) {
        const int saved_errno = errno;
        ::unlinkat(transaction, "displaced", 0);
        errno = saved_errno;
        return nativeError(error, QStringLiteral("inspect displaced destination failed"));
    }
    if (!S_ISREG(linked.st_mode)) {
        ::unlinkat(transaction, "displaced", 0);
        *error = QStringLiteral("Destination changed to a non-regular entry during publication; it was left unchanged");
        return false;
    }
    Descriptor displaced_fd(::openat(transaction, "displaced", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (displaced_fd.value < 0) {
        const int saved_errno = errno;
        ::unlinkat(transaction, "displaced", 0);
        errno = saved_errno;
        return nativeError(error, QStringLiteral("open displaced destination failed"));
    }
    struct stat opened{};
    if (::fstat(displaced_fd.value, &opened) != 0 || !S_ISREG(opened.st_mode)) {
        ::unlinkat(transaction, "displaced", 0);
        *error = QStringLiteral("Destination changed to a non-regular entry during publication; it was left unchanged");
        return false;
    }
    if (!syncChecked(displaced_fd.value, error) || !closeChecked(displaced_fd, error)
        || !syncChecked(transaction, error)) {
        ::unlinkat(transaction, "displaced", 0);
        return false;
    }
    if (::renameat(transaction, "data", directory, name.constData()) != 0) {
        const int saved_errno = errno;
        ::unlinkat(transaction, "displaced", 0);
        errno = saved_errno;
        return nativeError(error, QStringLiteral("safe publication failed"));
    }
    if (::renameat(transaction, "displaced", transaction, "data") != 0) {
        return nativeError(error, QStringLiteral("finalize displaced recovery entry failed"));
    }
    return true;
}

bool finishPending(RecoveryDirectories &dirs, const QByteArray &name, int transaction,
                   const QJsonObject &manifest, QString *preserved, QString *error, bool *nonregular = nullptr) {
    struct stat entry{};
    int inspected = ::fstatat(transaction, "data", &entry, AT_SYMLINK_NOFOLLOW);
    if (inspected < 0 && errno == ENOENT) {
        struct stat fallback{};
        const int fallback_inspected = ::fstatat(transaction, "displaced", &fallback, AT_SYMLINK_NOFOLLOW);
        if (fallback_inspected < 0 && errno != ENOENT)
            return nativeError(error, QStringLiteral("inspect displaced pending entry failed"));
        if (fallback_inspected == 0) {
            // Crash occurred after fallback renameat(data -> dest) and before normalizing displaced -> data.
            if (::renameat(transaction, "displaced", transaction, "data") != 0)
                return nativeError(error, QStringLiteral("normalize displaced pending entry failed"));
            inspected = ::fstatat(transaction, "data", &entry, AT_SYMLINK_NOFOLLOW);
        }
    }
    if (inspected < 0 && errno != ENOENT) return nativeError(error, QStringLiteral("inspect pending entry failed"));
    const bool regular = inspected == 0 && S_ISREG(entry.st_mode);
    if (inspected == 0 && !regular) {
        // A late path substitution is quarantined as an entry, never opened or followed.
        if (nonregular) *nonregular = true;
        *preserved = QDir(dirs.path).filePath(QStringLiteral(".retained/%1").arg(QString::fromLatin1(name)));
    }
    Descriptor data;
    if (regular) {
        data = Descriptor(::openat(transaction, "data", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
        if (data.value < 0) return nativeError(error, QStringLiteral("open displaced file failed"));
        struct stat status{};
        if (::fstat(data.value, &status) != 0) return nativeError(error, QStringLiteral("inspect displaced file failed"));
        if (!S_ISREG(status.st_mode)) { *error = QStringLiteral("Displaced file is not regular; pending write retained"); return false; }
        if (!syncChecked(data.value, error)) return false;
        const bool displaced = !manifest.isEmpty()
            && (manifest.value("stage_device").toString() != QString::number(qulonglong(status.st_dev))
                || manifest.value("stage_inode").toString() != QString::number(qulonglong(status.st_ino)));
        if (displaced) {
            const auto current_hash = fileHash(data.value, error);
            if (!error->isEmpty()) return false;
            const auto expected = QByteArray::fromHex(manifest.value("expected_hash").toString().toLatin1());
            const auto replacement = QByteArray::fromHex(manifest.value("replacement_hash").toString().toLatin1());
            if (current_hash != expected && current_hash != replacement) {
                const auto visible = name + ".md";
                // Both names reference the displaced inode, including later writes through an old open descriptor.
                if (::linkat(transaction, "data", dirs.recovery.value, visible.constData(), 0) != 0) {
                    if (errno != EEXIST) return nativeError(error, QStringLiteral("expose recovery file failed"));
                    struct stat existing{};
                    if (::fstatat(dirs.recovery.value, visible.constData(), &existing, AT_SYMLINK_NOFOLLOW) != 0
                        || existing.st_dev != status.st_dev || existing.st_ino != status.st_ino) {
                        *error = QStringLiteral("Recovery file name collision; pending write retained"); return false;
                    }
                }
                *preserved = QDir(dirs.path).filePath(QString::fromLatin1(visible));
                if (!syncChecked(dirs.recovery.value, error)) return false;
            }
        } else {
            // Crash occurred before fallback publication replaced destination; drop any backup link to the live file.
            if (::unlinkat(transaction, "displaced", 0) != 0 && errno != ENOENT)
                return nativeError(error, QStringLiteral("clean up unlinked backup failed"));
        }
        if (!closeChecked(data, error)) return false;
    }
    if (!syncChecked(transaction, error)) return false;
    // Retention is intentional. Uncooperative writers may still hold the old inode open.
    if (::renameat2(dirs.pending.value, name.constData(), dirs.retained.value, name.constData(), RENAME_NOREPLACE) != 0) {
        if (!unsupportedRenameFlags()) return nativeError(error, QStringLiteral("retain completed write failed"));
        struct stat occupied{};
        if (::fstatat(dirs.retained.value, name.constData(), &occupied, AT_SYMLINK_NOFOLLOW) == 0) {
            *error = QStringLiteral("Retained transaction already exists; pending write left unchanged"); return false;
        }
        if (errno != ENOENT) return nativeError(error, QStringLiteral("inspect retained transaction failed"));
        // Only private journal directories use this fallback, under the exclusive recovery lock.
        // renameat cannot replace a nonempty directory containing an existing retained transaction.
        if (::renameat(dirs.pending.value, name.constData(), dirs.retained.value, name.constData()) != 0)
            return nativeError(error, QStringLiteral("retain completed write failed"));
    }
    return syncRecovery(dirs, error);
}

bool syncNearestParent(const QString &root, const QString &destination, QString *error) {
    auto directory = openDirectory(root, false, error);
    if (directory.value < 0) return false;
    const auto parent = QFileInfo(destination).absolutePath();
    const auto relative = QDir(root).relativeFilePath(parent);
    if (relative != ".") {
        for (const auto &component : relative.split('/', Qt::SkipEmptyParts)) {
            const auto encoded = QFile::encodeName(component);
            Descriptor next(::openat(directory.value, encoded.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (next.value < 0) {
                if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP || errno == EACCES) break;
                return nativeError(error, QStringLiteral("open pending destination ancestor failed"));
            }
            if (!closeChecked(directory, error)) return false;
            directory = std::move(next);
        }
    }
    return syncChecked(directory.value, error) && closeChecked(directory, error);
}

bool replayPending(const QString &allowed_root, RecoveryDirectories &dirs, QString *preserved, QString *error) {
    Descriptor listing_fd(::dup(dirs.pending.value));
    if (listing_fd.value < 0) return nativeError(error, QStringLiteral("duplicate pending directory failed"));
    DIR *listing = ::fdopendir(listing_fd.value);
    if (!listing) return nativeError(error, QStringLiteral("list pending writes failed"));
    listing_fd.value = -1;
    QStringList names;
    errno = 0;
    while (const auto *entry = ::readdir(listing)) {
        const QByteArray name(entry->d_name);
        if (name != "." && name != "..") names.push_back(QString::fromLocal8Bit(name));
    }
    const int listing_error = errno;
    if (::closedir(listing) != 0) return nativeError(error, QStringLiteral("close pending listing failed"));
    if (listing_error) { errno = listing_error; return nativeError(error, QStringLiteral("read pending directory failed")); }
    const QString root = absolutePath(allowed_root);
    for (const auto &name : names) {
        if (QUuid(name).isNull() || QUuid(name).toString(QUuid::WithoutBraces) != name) {
            *error = QStringLiteral("Unexpected pending write name"); return false;
        }
        const auto encoded = QFile::encodeName(name);
        Descriptor transaction = openChildDirectory(dirs.pending.value, encoded.constData(), false, error);
        if (transaction.value < 0) return false;
        QJsonObject manifest;
        if (!readManifest(transaction.value, &manifest, error)) return false;
        if (!manifest.isEmpty()) {
            const QString destination = manifest.value("destination").toString();
            if (!QDir::isAbsolutePath(destination) || absolutePath(destination) != destination
                || !destination.startsWith(root == "/" ? root : root + '/')) {
                *error = QStringLiteral("Pending destination is outside the allowed root"); return false;
            }
            // Parent directories may have moved since the crash. Retention does not need their old names.
            if (!syncNearestParent(root, destination, error)) return false;
            const QString source = manifest.value("source").toString();
            if (!source.isEmpty()) {
                if (!QDir::isAbsolutePath(source) || absolutePath(source) != source
                    || !source.startsWith(root == "/" ? root : root + '/')) {
                    *error = QStringLiteral("Pending source is outside the allowed root"); return false;
                }
                if (!syncNearestParent(root, source, error)) return false;
            }
        }
        if (!finishPending(dirs, encoded, transaction.value, manifest, preserved, error)
            || !closeChecked(transaction, error)) return false;
    }
    return syncRecovery(dirs, error);
}

SaveResult changePath(const QString &source_path, const QString &dest_path,
                      const QString &allowed_root, const QString &recovery_dir, bool remove) {
    SaveResult result;
    const QString root = absolutePath(allowed_root);
    const QString source = absolutePath(source_path);
    const QString destination = remove ? source : absolutePath(dest_path);
    const QString recovery = absolutePath(recovery_dir);
    const QString prefix = root == "/" ? root : root + '/';
    if (source_path.isEmpty() || (!remove && dest_path.isEmpty()) || recovery_dir.isEmpty()
        || !source.startsWith(prefix) || !destination.startsWith(prefix) || !recovery.startsWith(prefix)
        || source.startsWith(recovery + '/') || destination.startsWith(recovery + '/')) {
        result.error_message = QStringLiteral("File operation escapes the vault or targets its recovery journal");
        return result;
    }
    RecoveryDirectories dirs;
    if (!openRecovery(recovery, true, &dirs, &result.error_message)
        || !replayPending(root, dirs, &result.preserved_path, &result.error_message)) return result;
    auto from = openParent(source, false, &result.error_message);
    if (from.directory.value < 0) return result;
    struct stat original_status{};
    bool exists;
    auto original = openExisting(from, &original_status, &exists, &result.error_message);
    if (!result.error_message.isEmpty()) return result;
    if (!exists || (!remove && source == destination)) {
        if ((original.value >= 0 && !syncChecked(original.value, &result.error_message))
            || !syncChecked(from.directory.value, &result.error_message)
            || !closeChecked(original, &result.error_message) || !closeChecked(from.directory, &result.error_message)
            || !closeRecovery(dirs, &result.error_message)) return result;
        result.success = true;
        return result;
    }
    Parent to;
    if (!remove) {
        to = openParent(destination, true, &result.error_message);
        if (to.directory.value < 0) return result;
        struct stat target{};
        if (::fstatat(to.directory.value, to.name.constData(), &target, AT_SYMLINK_NOFOLLOW) == 0) {
            result.error_message = QStringLiteral("Rename destination already exists"); return result;
        }
        if (errno != ENOENT) { nativeError(&result.error_message, QStringLiteral("inspect rename destination failed")); return result; }
    }
    const auto name = QUuid::createUuid().toByteArray(QUuid::WithoutBraces);
    if (::mkdirat(dirs.pending.value, name.constData(), 0700) != 0) {
        nativeError(&result.error_message, QStringLiteral("create pending file operation failed")); return result;
    }
    auto transaction = openChildDirectory(dirs.pending.value, name.constData(), false, &result.error_message);
    if (transaction.value < 0) return result;
    const QJsonObject manifest{{"destination", destination}, {"source", source}};
    auto intent = createFile(transaction.value, "manifest.json", QJsonDocument(manifest).toJson(QJsonDocument::Compact),
                             0600, &result.error_message);
    if (intent.value < 0 || !closeChecked(intent, &result.error_message)) return result;
    {
        // Pin bytes before moving the name. A later replacement of that name must not discard this inode.
        const char *backup_name = remove ? "original" : "data";
        if (::linkat(from.directory.value, from.name.constData(), transaction.value, backup_name, 0) != 0) {
            nativeError(&result.error_message, QStringLiteral("retain file operation source failed")); return result;
        }
        struct stat linked{};
        if (::fstatat(transaction.value, backup_name, &linked, AT_SYMLINK_NOFOLLOW) != 0
            || !S_ISREG(linked.st_mode) || linked.st_dev != original_status.st_dev || linked.st_ino != original_status.st_ino) {
            result.error_message = QStringLiteral("Source changed while retaining its inode"); return result;
        }
    }
    if (!syncChecked(original.value, &result.error_message) || !syncChecked(transaction.value, &result.error_message)
        || !syncChecked(dirs.pending.value, &result.error_message)) return result;
    const int renamed = remove
        ? ::renameat2(from.directory.value, from.name.constData(), transaction.value, "data", RENAME_NOREPLACE)
        : ::renameat2(from.directory.value, from.name.constData(), to.directory.value, to.name.constData(), RENAME_NOREPLACE);
    if (renamed != 0) {
        if (!unsupportedRenameFlags()) {
            nativeError(&result.error_message, QStringLiteral("safe file operation failed")); return result;
        }
        if (remove) {
            struct stat occupied{};
            if (::fstatat(transaction.value, "data", &occupied, AT_SYMLINK_NOFOLLOW) == 0) {
                errno = EEXIST;
                nativeError(&result.error_message, QStringLiteral("safe file operation failed")); return result;
            }
            if (errno != ENOENT) {
                nativeError(&result.error_message, QStringLiteral("inspect pending file operation failed")); return result;
            }
            // Private transaction directory under exclusive recovery lock; preserves atomic quarantine of symlinks.
            if (::renameat(from.directory.value, from.name.constData(), transaction.value, "data") != 0) {
                nativeError(&result.error_message, QStringLiteral("safe file operation failed")); return result;
            }
        } else {
            // linkat refuses an existing or racing destination without following symlinks.
            if (::linkat(from.directory.value, from.name.constData(), to.directory.value, to.name.constData(), 0) != 0) {
                const int link_errno = errno;
                if (link_errno == EPERM) {
                    struct stat recheck{};
                    if (::fstatat(from.directory.value, from.name.constData(), &recheck, AT_SYMLINK_NOFOLLOW) == 0
                        && S_ISDIR(recheck.st_mode)) {
                        errno = EISDIR;
                        nativeError(&result.error_message, QStringLiteral("safe file operation failed")); return result;
                    }
                    errno = link_errno;
                }
                if (unsupportedHardLinks()) {
                    hardLinkUnsupportedError(&result.error_message, QStringLiteral("safe file operation failed")); return result;
                }
                nativeError(&result.error_message, QStringLiteral("safe file operation failed")); return result;
            }
            if (!syncChecked(to.directory.value, &result.error_message)) return result;
            if (::unlinkat(from.directory.value, from.name.constData(), 0) != 0 && errno != ENOENT) {
                nativeError(&result.error_message, QStringLiteral("remove original name after move failed")); return result;
            }
        }
    }
    struct stat moved{};
    const int inspected = ::fstatat(remove ? transaction.value : to.directory.value,
                                    remove ? "data" : to.name.constData(), &moved, AT_SYMLINK_NOFOLLOW);
    const bool changed = inspected != 0 || !S_ISREG(moved.st_mode)
        || moved.st_dev != original_status.st_dev || moved.st_ino != original_status.st_ino;
    if (!syncChecked(from.directory.value, &result.error_message)
        || (!remove && !syncChecked(to.directory.value, &result.error_message))
        || !syncChecked(transaction.value, &result.error_message)) return result;
    bool nonregular = false;
    if (!finishPending(dirs, name, transaction.value, manifest, &result.preserved_path, &result.error_message, &nonregular)
        || !closeChecked(original, &result.error_message) || !closeChecked(transaction, &result.error_message)
        || !closeChecked(from.directory, &result.error_message) || !closeChecked(to.directory, &result.error_message)
        || !closeRecovery(dirs, &result.error_message)) return result;
    if (changed || nonregular) {
        result.error_message = QStringLiteral("Source changed during file operation; captured entries are retained"); return result;
    }
    result.success = true;
    return result;
}

bool inventoryDirectory(int directory, unsigned depth, std::set<std::pair<quint64, quint64>> *seen,
                        RecoveryInventory *inventory) {
    if (depth > 128) { inventory->error_message = QStringLiteral("Retained directory nesting limit exceeded"); return false; }
    Descriptor listing_fd(::dup(directory));
    if (listing_fd.value < 0) return nativeError(&inventory->error_message, QStringLiteral("duplicate retained directory failed"));
    DIR *listing = ::fdopendir(listing_fd.value);
    if (!listing) return nativeError(&inventory->error_message, QStringLiteral("list retained files failed"));
    listing_fd.value = -1;
    QList<QByteArray> names;
    errno = 0;
    while (const auto *entry = ::readdir(listing)) {
        const QByteArray name(entry->d_name);
        if (name != "." && name != "..") names.push_back(name);
    }
    const int listing_error = errno;
    if (::closedir(listing) != 0) return nativeError(&inventory->error_message, QStringLiteral("close retained listing failed"));
    if (listing_error) { errno = listing_error; return nativeError(&inventory->error_message, QStringLiteral("read retained listing failed")); }
    for (const auto &name : names) {
        struct stat status{};
        if (::fstatat(directory, name.constData(), &status, AT_SYMLINK_NOFOLLOW) != 0) {
            return nativeError(&inventory->error_message, QStringLiteral("inspect retained entry failed"));
        }
        if (S_ISREG(status.st_mode)) {
            if (seen->emplace(quint64(status.st_dev), quint64(status.st_ino)).second) {
                ++inventory->file_count;
                inventory->logical_bytes += quint64(status.st_size);
            }
        } else if (S_ISDIR(status.st_mode)) {
            Descriptor child(::openat(directory, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (child.value < 0) return nativeError(&inventory->error_message, QStringLiteral("open retained directory failed"));
            if (depth == 0) ++inventory->transaction_count;
            if (!inventoryDirectory(child.value, depth + 1, seen, inventory)
                || !closeChecked(child, &inventory->error_message)) return false;
        }
    }
    return true;
}

bool archiveNames(int directory, QList<QByteArray> *names, QString *error) {
    Descriptor fd(::openat(directory, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (fd.value < 0) return nativeError(error, QStringLiteral("open archive listing failed"));
    DIR *listing = ::fdopendir(fd.value);
    if (!listing) return nativeError(error, QStringLiteral("list archive entries failed"));
    fd.value = -1;
    errno = 0;
    while (const auto *entry = ::readdir(listing)) {
        const QByteArray name(entry->d_name);
        if (name != "." && name != "..") names->push_back(name);
    }
    const int failure = errno;
    if (::closedir(listing) != 0) return nativeError(error, QStringLiteral("close archive listing failed"));
    if (failure) { errno = failure; return nativeError(error, QStringLiteral("read archive listing failed")); }
    std::sort(names->begin(), names->end());
    return true;
}

QJsonObject archiveIdentity(const QByteArray &name, const struct stat &status) {
    return {{"name", QString::fromLatin1(name.toHex())},
        {"device", QString::number(qulonglong(status.st_dev))},
        {"inode", QString::number(qulonglong(status.st_ino))}};
}

bool archiveTree(int directory, const QByteArray &prefix, unsigned depth, QJsonArray *records,
                 std::set<std::pair<quint64, quint64>> *seen, RecoveryArchiveReview *review) {
    if (depth > 128) { review->error_message = QStringLiteral("Recovery archive nesting limit exceeded"); return false; }
    QList<QByteArray> names;
    if (!archiveNames(directory, &names, &review->error_message)) return false;
    for (const auto &name : names) {
        struct stat status{};
        if (::fstatat(directory, name.constData(), &status, AT_SYMLINK_NOFOLLOW) != 0)
            return nativeError(&review->error_message, QStringLiteral("inspect reviewed entry failed"));
        const auto relative = prefix + name;
        auto record = archiveIdentity(relative, status);
        record.insert("type", QString::number(status.st_mode & S_IFMT));
        records->append(record);
        review->entries.append(QStringLiteral(".retained/") + QFile::decodeName(relative));
        if (S_ISREG(status.st_mode) && seen->emplace(quint64(status.st_dev), quint64(status.st_ino)).second) {
            ++review->file_count;
            review->logical_bytes += quint64(status.st_size);
        }
        if (S_ISDIR(status.st_mode)) {
            if (depth == 0) ++review->transaction_count;
            Descriptor child(::openat(directory, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (child.value < 0) return nativeError(&review->error_message, QStringLiteral("open reviewed directory failed"));
            if (depth == 0) {
                QJsonObject manifest;
                if (!readManifest(child.value, &manifest, &review->error_message)) return false;
                const auto destination = manifest.value("destination").toString();
                if (!destination.isEmpty()) review->entries.last().append(QStringLiteral(" — ") + destination);
            }
            if (child.value < 0 || !archiveTree(child.value, relative + '/', depth + 1, records, seen, review)
                || !closeChecked(child, &review->error_message)) return false;
        }
    }
    return true;
}

bool archiveDestination(const QString &root, const QString &recovery, const QString &bundle,
                        Parent *parent, QString *error) {
    if (root.isEmpty() || recovery.isEmpty() || bundle.isEmpty() || bundle.contains(QChar::Null)
        || !QDir::isAbsolutePath(bundle) || absolutePath(bundle) != bundle
        || !recovery.startsWith(root == "/" ? root : root + '/')
        || bundle == root || bundle.startsWith(root == "/" ? root : root + '/')
        || root.startsWith(bundle + '/')) {
        *error = QStringLiteral("Choose an archive bundle outside the vault with an existing parent"); return false;
    }
    *parent = openParent(bundle, false, error);
    return parent->directory.value >= 0;
}

bool snapshotArchive(RecoveryDirectories &dirs, const QString &root, const QString &bundle,
                     RecoveryArchiveReview *review, QJsonObject *intent) {
    review->source_path = dirs.path;
    review->destination_path = bundle;
    Parent parent;
    if (!archiveDestination(root, dirs.path, bundle, &parent, &review->error_message)) return false;
    struct stat destination{}, retained{}, recovery{};
    if (::fstat(dirs.recovery.value, &recovery) != 0 || ::fstat(dirs.retained.value, &retained) != 0
        || ::fstat(parent.directory.value, &destination) != 0)
        return nativeError(&review->error_message, QStringLiteral("inspect archive filesystem failed"));
    if (destination.st_dev != recovery.st_dev) {
        review->error_message = QStringLiteral("Archive must use the same filesystem to preserve future FD/mmap writes"); return false;
    }
    struct stat existing{};
    if (::fstatat(parent.directory.value, parent.name.constData(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        review->error_message = QStringLiteral("Archive bundle already exists; choose a new path"); return false;
    }
    if (errno != ENOENT) return nativeError(&review->error_message, QStringLiteral("inspect archive destination failed"));
    QJsonArray records, visible;
    std::set<std::pair<quint64, quint64>> seen;
    if (!archiveTree(dirs.retained.value, {}, 0, &records, &seen, review)) return false;
    QList<QByteArray> names;
    if (!archiveNames(dirs.recovery.value, &names, &review->error_message)) return false;
    for (const auto &name : names) {
        struct stat status{};
        if (::fstatat(dirs.recovery.value, name.constData(), &status, AT_SYMLINK_NOFOLLOW) != 0)
            return nativeError(&review->error_message, QStringLiteral("inspect visible recovery entry failed"));
        if (S_ISREG(status.st_mode) && seen.count({quint64(status.st_dev), quint64(status.st_ino)})) {
            if (name == ".lock" || name == ".archive") {
                review->error_message = QStringLiteral("Recovery metadata unexpectedly shares a retained inode"); return false;
            }
            visible.append(archiveIdentity(name, status));
            review->entries.append(QFile::decodeName(name));
        }
    }
    *intent = {{"root", root}, {"source", dirs.path}, {"bundle", bundle},
        {"retained", archiveIdentity(".retained", retained)}, {"visible", visible}, {"records", records}};
    const auto bytes = QJsonDocument(*intent).toJson(QJsonDocument::Compact);
    if (bytes.size() > 16 * 1024 * 1024 - 1024) {
        review->error_message = QStringLiteral("Recovery review exceeds the archive journal limit"); return false;
    }
    review->revision = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
    return closeChecked(parent.directory, &review->error_message);
}

bool sameArchiveEntry(const struct stat &status, const QJsonObject &entry) {
    return QString::number(qulonglong(status.st_dev)) == entry.value("device").toString()
        && QString::number(qulonglong(status.st_ino)) == entry.value("inode").toString();
}

bool relocateArchiveEntry(int from, const QByteArray &name, int to, const QByteArray &destination,
                          const QJsonObject &expected, QString *error) {
    struct stat source{}, target{};
    if (::fstatat(from, name.constData(), &source, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno != ENOENT) return nativeError(error, QStringLiteral("inspect archive source failed"));
        if (::fstatat(to, destination.constData(), &target, AT_SYMLINK_NOFOLLOW) == 0 && sameArchiveEntry(target, expected))
            return syncChecked(from, error) && syncChecked(to, error);
        *error = QStringLiteral("Archive entry is missing or changed; retained data left untouched"); return false;
    }
    if (!sameArchiveEntry(source, expected)) {
        *error = QStringLiteral("Archive source changed; retained data left untouched"); return false;
    }
    if (::renameat2(from, name.constData(), to, destination.constData(), RENAME_NOREPLACE) != 0) {
        if (!unsupportedRenameFlags()) return nativeError(error, QStringLiteral("relocate recovery inode failed"));
        if (S_ISDIR(source.st_mode)) {
            if (::fstatat(to, destination.constData(), &target, AT_SYMLINK_NOFOLLOW) == 0) {
                errno = EEXIST;
                return nativeError(error, QStringLiteral("relocate recovery inode failed"));
            }
            if (errno != ENOENT) return nativeError(error, QStringLiteral("inspect archive destination failed"));
            if (::renameat(from, name.constData(), to, destination.constData()) != 0)
                return nativeError(error, QStringLiteral("relocate recovery inode failed"));
        } else {
            if (::linkat(from, name.constData(), to, destination.constData(), 0) != 0) {
                if (errno == EEXIST && ::fstatat(to, destination.constData(), &target, AT_SYMLINK_NOFOLLOW) == 0
                    && sameArchiveEntry(target, expected)) {
                    // Interrupted resume after linkat and before unlinkat; finish removing the old name.
                } else if (unsupportedHardLinks()) {
                    return hardLinkUnsupportedError(error, QStringLiteral("relocate recovery inode failed"));
                } else {
                    return nativeError(error, QStringLiteral("relocate recovery inode failed"));
                }
            }
            if (!syncChecked(to, error)) return false;
            if (::unlinkat(from, name.constData(), 0) != 0 && errno != ENOENT)
                return nativeError(error, QStringLiteral("unlink relocated recovery entry failed"));
        }
    }
    if (::fstatat(to, destination.constData(), &target, AT_SYMLINK_NOFOLLOW) != 0 || !sameArchiveEntry(target, expected)) {
        *error = QStringLiteral("Archive entry changed during relocation; captured entry retained"); return false;
    }
    return syncChecked(from, error) && syncChecked(to, error);
}

bool resumeArchive(RecoveryDirectories &dirs, QString *error) {
    Descriptor file(::openat(dirs.recovery.value, ".archive", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (file.value < 0) return errno == ENOENT || nativeError(error, QStringLiteral("open archive intent failed"));
    struct stat status{};
    if (::fstat(file.value, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size > 16 * 1024 * 1024) {
        *error = QStringLiteral("Invalid recovery archive intent"); return false;
    }
    QByteArray bytes;
    char buffer[4096];
    for (;;) {
        const auto count = ::read(file.value, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return nativeError(error, QStringLiteral("read archive intent failed"));
        if (!count) break;
        bytes.append(buffer, count);
        if (bytes.size() > 16 * 1024 * 1024) { *error = QStringLiteral("Archive intent exceeds limit"); return false; }
    }
    if (!closeChecked(file, error)) return false;
    const auto intent = QJsonDocument::fromJson(bytes).object();
    const auto root = intent.value("root").toString(), bundle = intent.value("bundle").toString();
    Parent parent;
    if (intent.value("source").toString() != dirs.path || !archiveDestination(root, dirs.path, bundle, &parent, error)) return false;
    Descriptor destination(::openat(parent.directory.value, parent.name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (destination.value < 0 || ::fstat(destination.value, &status) != 0 || !sameArchiveEntry(status, intent.value("bundle_identity").toObject())) {
        if (error->isEmpty()) *error = QStringLiteral("Archive bundle identity changed");
        return false;
    }
    Descriptor visible(::openat(destination.value, "visible", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (visible.value < 0 || ::fstat(visible.value, &status) != 0 || !sameArchiveEntry(status, intent.value("visible_identity").toObject())) {
        *error = QStringLiteral("Archive visible directory identity changed"); return false;
    }
    if (!relocateArchiveEntry(dirs.recovery.value, ".retained", destination.value, ".retained", intent.value("retained").toObject(), error)) return false;
    for (const auto &value : intent.value("visible").toArray()) {
        const auto entry = value.toObject();
        const auto name = QByteArray::fromHex(entry.value("name").toString().toLatin1());
        if (name.isEmpty() || name.contains('/') || name.contains('\0') || name == "." || name == ".." || name == ".lock" || name == ".archive"
            || !relocateArchiveEntry(dirs.recovery.value, name, visible.value, name, entry, error)) {
            if (error->isEmpty()) *error = QStringLiteral("Invalid visible archive name");
            return false;
        }
    }
    if (!syncChecked(visible.value, error) || !syncChecked(destination.value, error)
        || !syncChecked(parent.directory.value, error)) return false;
    if (::unlinkat(dirs.recovery.value, ".archive", 0) != 0) return nativeError(error, QStringLiteral("finish archive intent failed"));
    return syncChecked(dirs.recovery.value, error) && closeChecked(visible, error)
        && closeChecked(destination, error) && closeChecked(parent.directory, error);
}

} // namespace

bool AtomicFile::prepareDatabase(const QString &path, QString *error) {
    QString failure;
    if (!error) error = &failure;
    error->clear();
    if (path == QStringLiteral(":memory:")) return true;
    auto parent = openParent(path, true, error);
    if (parent.directory.value < 0) return false;
    for (const auto &suffix : {QByteArray(), QByteArray("-wal"), QByteArray("-shm"), QByteArray("-journal")}) {
        struct stat status{};
        const auto name = parent.name + suffix;
        if (::fstatat(parent.directory.value, name.constData(), &status, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            return nativeError(error, QStringLiteral("inspect database file failed"));
        }
        if (!S_ISREG(status.st_mode) || status.st_nlink != 1) {
            *error = QStringLiteral("Database files and sidecars must be regular files without links: %1%2")
                .arg(path, QString::fromLocal8Bit(suffix));
            return false;
        }
    }
    return closeChecked(parent.directory, error);
}

bool AtomicFile::readMetadata(const QString &path, QByteArray *bytes, QString *error) {
    QString failure;
    if (!error) error = &failure;
    error->clear();
    bytes->clear();
    auto parent = openParent(path, false, error);
    if (parent.directory.value < 0) return false;
    struct stat status{};
    bool exists = false;
    auto file = openExisting(parent, &status, &exists, error);
    if (!error->isEmpty()) return false;
    if (exists) {
        if (status.st_nlink != 1 || status.st_uid != ::geteuid()) {
            *error = QStringLiteral("Metadata must be owned by this user and must not have hard links");
            return false;
        }
        char buffer[4096];
        for (;;) {
            const auto count = ::read(file.value, buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) return nativeError(error, QStringLiteral("read metadata failed"));
            if (count == 0) break;
            if (bytes->size() + count > 1024 * 1024) {
                bytes->clear();
                *error = QStringLiteral("Metadata exceeds the 1 MiB limit");
                return false;
            }
            bytes->append(buffer, count);
        }
    }
    return closeChecked(file, error) && closeChecked(parent.directory, error);
}

SaveResult AtomicFile::writeAtomic(const QString &dest_path, const QByteArray &data) {
    SaveResult result;
    auto parent = openParent(dest_path, true, &result.error_message);
    if (parent.directory.value < 0) return result;
    struct stat status{};
    bool exists;
    auto original = openExisting(parent, &status, &exists, &result.error_message);
    if (!result.error_message.isEmpty() || !closeChecked(original, &result.error_message)) return result;
    const auto stage_name = QByteArray(".lotus-write-") + QUuid::createUuid().toByteArray(QUuid::WithoutBraces);
    auto stage = createFile(parent.directory.value, stage_name, data, exists ? status.st_mode & 0777 : 0644, &result.error_message);
    if (stage.value < 0 || !closeChecked(stage, &result.error_message)) {
        ::unlinkat(parent.directory.value, stage_name.constData(), 0);
        return result;
    }
    struct stat current{};
    const int inspected = ::fstatat(parent.directory.value, parent.name.constData(), &current, AT_SYMLINK_NOFOLLOW);
    if (inspected < 0 && errno != ENOENT) {
        nativeError(&result.error_message, QStringLiteral("recheck destination failed"));
        ::unlinkat(parent.directory.value, stage_name.constData(), 0);
        return result;
    }
    if (inspected == 0 && !S_ISREG(current.st_mode)) {
        result.error_message = QStringLiteral("Destination became a non-regular file");
        ::unlinkat(parent.directory.value, stage_name.constData(), 0);
        return result;
    }
    if (::renameat(parent.directory.value, stage_name.constData(), parent.directory.value, parent.name.constData()) != 0) {
        nativeError(&result.error_message, QStringLiteral("rename failed"));
        ::unlinkat(parent.directory.value, stage_name.constData(), 0);
        return result;
    }
    if (!syncChecked(parent.directory.value, &result.error_message)
        || !closeChecked(parent.directory, &result.error_message)) return result;
    result.success = true;
    return result;
}

SaveResult AtomicFile::writeAtomicPreserving(const QString &dest_path, const QByteArray &data,
                                            const QString &recovery_dir, const QByteArray &expected_hash,
                                            bool overwrite_existing) {
    SaveResult result;
    RecoveryDirectories dirs;
    if (!openRecovery(recovery_dir, true, &dirs, &result.error_message)) return result;
    auto parent = openParent(dest_path, true, &result.error_message);
    if (parent.directory.value < 0) return result;
    struct stat status{};
    bool exists;
    auto original = openExisting(parent, &status, &exists, &result.error_message);
    if (!result.error_message.isEmpty()) return result;
    if (exists && !overwrite_existing) {
        result.error_message = QStringLiteral("Destination already exists; it was left unchanged");
        return result;
    }
    const auto replacement_hash = QCryptographicHash::hash(data, QCryptographicHash::Sha256);
    if (exists && status.st_size == data.size() && fileHash(original.value, &result.error_message) == replacement_hash) {
        if (!result.error_message.isEmpty() || !syncChecked(original.value, &result.error_message)
            || !syncChecked(parent.directory.value, &result.error_message)
            || !closeChecked(original, &result.error_message) || !closeChecked(parent.directory, &result.error_message)
            || !closeRecovery(dirs, &result.error_message)) return result;
        result.success = true;
        return result;
    }
    if (!result.error_message.isEmpty() || !closeChecked(original, &result.error_message)) return result;
    const auto name = QUuid::createUuid().toByteArray(QUuid::WithoutBraces);
    if (::mkdirat(dirs.pending.value, name.constData(), 0700) != 0) {
        nativeError(&result.error_message, QStringLiteral("create pending transaction failed")); return result;
    }
    auto transaction = openChildDirectory(dirs.pending.value, name.constData(), false, &result.error_message);
    if (transaction.value < 0) return result;
    // Publish private bytes first; permissions may have changed since destination preflight.
    auto stage = createFile(transaction.value, "data", data, 0600, &result.error_message);
    if (stage.value < 0) return result;
    struct stat staged{};
    if (::fstat(stage.value, &staged) != 0) { nativeError(&result.error_message, QStringLiteral("inspect staged file failed")); return result; }
    if (!closeChecked(stage, &result.error_message)) return result;
    Descriptor published_file(::openat(transaction.value, "data", O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (published_file.value < 0) { nativeError(&result.error_message, QStringLiteral("pin staged inode failed")); return result; }
    const QJsonObject manifest{
        {"destination", parent.path},
        {"stage_device", QString::number(qulonglong(staged.st_dev))},
        {"stage_inode", QString::number(qulonglong(staged.st_ino))},
        {"expected_hash", QString::fromLatin1(expected_hash.toHex())},
        {"replacement_hash", QString::fromLatin1(replacement_hash.toHex())}
    };
    auto intent = createFile(transaction.value, "manifest.json", QJsonDocument(manifest).toJson(QJsonDocument::Compact), 0600, &result.error_message);
    if (intent.value < 0 || !closeChecked(intent, &result.error_message)
        || !syncChecked(transaction.value, &result.error_message) || !syncChecked(dirs.pending.value, &result.error_message)) return result;
    bool published = false;
    bool exchange = exists;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (exchange) {
            if (::renameat2(transaction.value, "data", parent.directory.value, parent.name.constData(), RENAME_EXCHANGE) == 0) {
                published = true;
                break;
            }
            if (errno == ENOENT) { exchange = false; continue; }
            if (unsupportedRenameFlags()) {
                bool missing = false;
                if (replaceStagedFile(transaction.value, parent.directory.value, parent.name, &missing, &result.error_message)) {
                    published = true;
                    break;
                }
                if (missing) { exchange = false; continue; }
                return result;
            }
            nativeError(&result.error_message, QStringLiteral("safe publication failed")); return result;
        }
        bool used_fallback = false;
        if (publishStagedFile(transaction.value, parent.directory.value, parent.name, &used_fallback) == 0) {
            published = true;
            break;
        }
        if (errno == EEXIST && overwrite_existing) { exchange = true; continue; }
        if (used_fallback && unsupportedHardLinks()) {
            hardLinkUnsupportedError(&result.error_message, QStringLiteral("safe publication failed")); return result;
        }
        nativeError(&result.error_message, QStringLiteral("safe publication failed")); return result;
    }
    if (!published) { result.error_message = QStringLiteral("Destination kept changing during publication; pending write retained"); return result; }
    mode_t published_mode = 0644;
    if (exchange) {
        struct stat displaced{};
        if (::fstatat(transaction.value, "data", &displaced, AT_SYMLINK_NOFOLLOW) != 0) {
            nativeError(&result.error_message, QStringLiteral("inspect displaced permissions failed")); return result;
        }
        published_mode = S_ISREG(displaced.st_mode) ? displaced.st_mode & 0777 : 0600;
    }
    if (::fchmod(published_file.value, published_mode) != 0) {
        nativeError(&result.error_message, QStringLiteral("set published permissions failed")); return result;
    }
    if (!syncChecked(published_file.value, &result.error_message) || !closeChecked(published_file, &result.error_message)) return result;
    if (!syncChecked(parent.directory.value, &result.error_message) || !syncChecked(transaction.value, &result.error_message)) return result;
    bool nonregular = false;
    if (!finishPending(dirs, name, transaction.value, manifest, &result.preserved_path, &result.error_message, &nonregular)
        || !closeChecked(transaction, &result.error_message) || !closeChecked(parent.directory, &result.error_message)
        || !closeRecovery(dirs, &result.error_message)) return result;
    if (nonregular) {
        result.error_message = QStringLiteral("Destination changed to a non-regular entry during publication; entry quarantined");
        return result;
    }
    result.success = true;
    return result;
}

SaveResult AtomicFile::importFile(const QString &source_path, const QString &dest_path,
                                  const QString &allowed_root, const QString &recovery_dir) {
    SaveResult result;
    const auto root = absolutePath(allowed_root), destination = absolutePath(dest_path);
    const auto prefix = root == "/" ? root : root + '/';
    const auto recovery = absolutePath(recovery_dir);
    const auto destination_parts = QDir(root).relativeFilePath(destination).split('/');
    const bool metadata = std::any_of(destination_parts.cbegin(), destination_parts.cend(), [](const QString &part) {
        const auto folded = part.toCaseFolded();
        return folded == u".lotus" || folded == u".kb" || folded == u".obsidian";
    });
    if (allowed_root.isEmpty() || dest_path.isEmpty() || source_path.isEmpty()
        || recovery_dir.isEmpty() || !recovery.startsWith(prefix)
        || metadata
        || !destination.startsWith(prefix) || destination.startsWith(prefix + ".lotus/")
        || destination.startsWith(prefix + ".obsidian/") || destination == recovery || destination.startsWith(recovery + '/')) {
        result.error_message = QStringLiteral("Attachment destination escapes the vault or targets metadata"); return result;
    }
    auto source = openParent(source_path, false, &result.error_message);
    if (source.directory.value < 0) return result;
    struct stat before{};
    bool exists = false;
    auto input = openExisting(source, &before, &exists, &result.error_message);
    if (!exists || input.value < 0) {
        if (result.error_message.isEmpty()) result.error_message = QStringLiteral("Attachment source is missing");
        return result;
    }
    constexpr qint64 maximum = 256 * 1024 * 1024;
    if (before.st_size < 0 || before.st_size > maximum) {
        result.error_message = QStringLiteral("Attachment exceeds 256 MiB"); return result;
    }
    auto target = openParent(destination, true, &result.error_message);
    if (target.directory.value < 0) return result;
    struct stat occupied{};
    if (::fstatat(target.directory.value, target.name.constData(), &occupied, AT_SYMLINK_NOFOLLOW) == 0) {
        result.error_message = QStringLiteral("Attachment destination already exists; it was left unchanged"); return result;
    }
    if (errno != ENOENT) { nativeError(&result.error_message, QStringLiteral("inspect attachment destination failed")); return result; }
    RecoveryDirectories dirs;
    if (!openRecovery(recovery_dir, true, &dirs, &result.error_message)) return result;
    const auto name = QUuid::createUuid().toByteArray(QUuid::WithoutBraces);
    auto transaction = openChildDirectory(dirs.pending.value, name.constData(), true, &result.error_message);
    if (transaction.value < 0) return result;
    // Partial imports use the existing recovery journal, so restart retains them in visible inventory.
    result.preserved_path = QDir(dirs.path).filePath(QStringLiteral(".pending/%1/data").arg(QString::fromLatin1(name)));
    auto output = createFile(transaction.value, "data", {}, 0600, &result.error_message);
    if (output.value < 0 || !syncChecked(dirs.pending.value, &result.error_message)) return result;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray buffer(1024 * 1024, Qt::Uninitialized);
    qint64 total = 0;
    for (;;) {
        const auto count = ::read(input.value, buffer.data(), size_t(buffer.size()));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { nativeError(&result.error_message, QStringLiteral("read attachment source failed")); return result; }
        if (!count) break;
        total += count;
        if (total > maximum || QThread::currentThread()->isInterruptionRequested()) {
            result.error_message = QStringLiteral("Attachment import cancelled or source exceeded 256 MiB"); return result;
        }
        if (!writeAll(output.value, QByteArray::fromRawData(buffer.constData(), count), &result.error_message)) return result;
        hash.addData(QByteArrayView(buffer.constData(), count));
    }
    struct stat after{}, staged{};
    if (::fstat(input.value, &after) != 0 || before.st_size != total || before.st_dev != after.st_dev
        || before.st_ino != after.st_ino || before.st_size != after.st_size
        || before.st_mtim.tv_sec != after.st_mtim.tv_sec || before.st_mtim.tv_nsec != after.st_mtim.tv_nsec
        || before.st_ctim.tv_sec != after.st_ctim.tv_sec || before.st_ctim.tv_nsec != after.st_ctim.tv_nsec) {
        result.error_message = QStringLiteral("Attachment source changed during import; retry with a stable file"); return result;
    }
    if (::fstat(output.value, &staged) != 0) { nativeError(&result.error_message, QStringLiteral("inspect imported inode failed")); return result; }
    if (!syncChecked(output.value, &result.error_message) || !closeChecked(output, &result.error_message)
        || !closeChecked(input, &result.error_message) || !closeChecked(source.directory, &result.error_message)) return result;
    const QJsonObject record{{"destination", destination},
        {"stage_device", QString::number(qulonglong(staged.st_dev))}, {"stage_inode", QString::number(qulonglong(staged.st_ino))},
        {"expected_hash", QStringLiteral("")}, {"replacement_hash", QString::fromLatin1(hash.result().toHex())}};
    auto intent = createFile(transaction.value, "manifest.json", QJsonDocument(record).toJson(QJsonDocument::Compact), 0600, &result.error_message);
    if (intent.value < 0 || !closeChecked(intent, &result.error_message) || !syncChecked(transaction.value, &result.error_message)) return result;
    bool used_fallback = false;
    if (publishStagedFile(transaction.value, target.directory.value, target.name, &used_fallback) != 0) {
        if (used_fallback && unsupportedHardLinks()) {
            hardLinkUnsupportedError(&result.error_message, QStringLiteral("publish imported attachment failed")); return result;
        }
        nativeError(&result.error_message, QStringLiteral("publish imported attachment failed")); return result;
    }
    result.preserved_path = destination;
    struct stat published{};
    if (::fstatat(target.directory.value, target.name.constData(), &published, AT_SYMLINK_NOFOLLOW) != 0
        || !S_ISREG(published.st_mode) || published.st_ino != staged.st_ino || published.st_dev != staged.st_dev) {
        result.error_message = QStringLiteral("Imported attachment changed during publication; captured entries were preserved"); return result;
    }
    if (!syncChecked(target.directory.value, &result.error_message)
        || !finishPending(dirs, name, transaction.value, record, &result.preserved_path, &result.error_message)
        || !closeChecked(transaction, &result.error_message) || !closeChecked(target.directory, &result.error_message)
        || !closeRecovery(dirs, &result.error_message)) return result;
    result.success = true;
    result.preserved_path.clear();
    return result;
}

SaveResult AtomicFile::recoverPendingWrites(const QString &allowed_root, const QString &recovery_dir) {
    SaveResult result;
    if (!QFileInfo::exists(recovery_dir) && !QFileInfo(recovery_dir).isSymLink()) { result.success = true; return result; }
    const QString root = absolutePath(allowed_root);
    const QString recovery = absolutePath(recovery_dir);
    if (!recovery.startsWith(root == "/" ? root : root + '/')) {
        result.error_message = QStringLiteral("Recovery directory is outside the allowed root"); return result;
    }
    RecoveryDirectories dirs;
    if (!openRecovery(recovery_dir, false, &dirs, &result.error_message)
        || !replayPending(root, dirs, &result.preserved_path, &result.error_message)
        || !closeRecovery(dirs, &result.error_message)) return result;
    result.success = true;
    return result;
}

SaveResult AtomicFile::movePreserving(const QString &source_path, const QString &dest_path,
                                     const QString &allowed_root, const QString &recovery_dir) {
    return changePath(source_path, dest_path, allowed_root, recovery_dir, false);
}

SaveResult AtomicFile::removePreserving(const QString &source_path, const QString &allowed_root,
                                       const QString &recovery_dir) {
    return changePath(source_path, {}, allowed_root, recovery_dir, true);
}

RecoveryInventory AtomicFile::retainedInventory(const QString &allowed_root, const QString &recovery_dir) {
    RecoveryInventory inventory;
    const QString root = absolutePath(allowed_root);
    const QString recovery = absolutePath(recovery_dir);
    if (recovery_dir.isEmpty() || !recovery.startsWith(root == "/" ? root : root + '/')) {
        inventory.error_message = QStringLiteral("Recovery directory is outside the allowed root"); return inventory;
    }
    if (!QFileInfo::exists(recovery) && !QFileInfo(recovery).isSymLink()) { inventory.success = true; return inventory; }
    auto directory = openDirectory(recovery, false, &inventory.error_message);
    if (directory.value < 0) return inventory;
    Descriptor lock(::openat(directory.value, ".lock", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    struct stat lock_status{};
    if (lock.value < 0 || ::fstat(lock.value, &lock_status) != 0 || !S_ISREG(lock_status.st_mode)) {
        inventory.error_message = QStringLiteral("Recovery lock is missing or not a regular file"); return inventory;
    }
    int locked;
    do { locked = ::flock(lock.value, LOCK_SH); } while (locked < 0 && errno == EINTR);
    if (locked != 0) { nativeError(&inventory.error_message, QStringLiteral("lock recovery inventory failed")); return inventory; }
    Descriptor retained(::openat(directory.value, ".retained", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (retained.value < 0) { nativeError(&inventory.error_message, QStringLiteral("open retained inventory failed")); return inventory; }
    std::set<std::pair<quint64, quint64>> seen;
    if (!inventoryDirectory(retained.value, 0, &seen, &inventory)
        || !closeChecked(retained, &inventory.error_message) || !closeChecked(directory, &inventory.error_message)
        || !closeChecked(lock, &inventory.error_message)) return inventory;
    inventory.success = true;
    return inventory;
}

RecoveryArchiveReview AtomicFile::reviewArchive(const QString &allowed_root, const QString &recovery_dir,
                                               const QString &destination_bundle) {
    RecoveryArchiveReview review;
    const auto root = absolutePath(allowed_root), recovery = absolutePath(recovery_dir);
    Parent parent;
    if (!archiveDestination(root, recovery, destination_bundle, &parent, &review.error_message)
        || !closeChecked(parent.directory, &review.error_message)) return review;
    RecoveryDirectories dirs;
    QJsonObject intent;
    if (!openRecovery(recovery, false, &dirs, &review.error_message)
        || !snapshotArchive(dirs, root, destination_bundle, &review, &intent)
        || !closeRecovery(dirs, &review.error_message)) return review;
    review.success = true;
    return review;
}

SaveResult AtomicFile::archiveReviewed(const QString &allowed_root, const QString &recovery_dir,
                                      const QString &destination_bundle, const QByteArray &expected_revision) {
    SaveResult result;
    const auto root = absolutePath(allowed_root), recovery = absolutePath(recovery_dir);
    Parent parent;
    if (!archiveDestination(root, recovery, destination_bundle, &parent, &result.error_message)) return result;
    RecoveryDirectories dirs;
    RecoveryArchiveReview review;
    QJsonObject intent;
    if (!openRecovery(recovery, false, &dirs, &result.error_message)) return result;
    if (!snapshotArchive(dirs, root, destination_bundle, &review, &intent)) {
        result.error_message = review.error_message; return result;
    }
    if (expected_revision.isEmpty() || review.revision != expected_revision) {
        result.error_message = QStringLiteral("Recovery storage changed after review; review it again before archiving"); return result;
    }
    if (review.entries.isEmpty()) {
        result.error_message = QStringLiteral("No finalized recovery entries to archive"); return result;
    }
    // The bundle and journal hold the same reviewed identity list. No retained inode is copied or unlinked.
    if (::mkdirat(parent.directory.value, parent.name.constData(), 0700) != 0) {
        nativeError(&result.error_message, QStringLiteral("create private archive bundle failed")); return result;
    }
    result.preserved_path = destination_bundle;
    auto bundle = openChildDirectory(parent.directory.value, parent.name.constData(), false, &result.error_message);
    struct stat status{};
    if (bundle.value < 0 || ::fstat(bundle.value, &status) != 0) {
        if (result.error_message.isEmpty()) nativeError(&result.error_message, QStringLiteral("inspect private bundle failed"));
        return result;
    }
    intent.insert("bundle_identity", archiveIdentity(parent.name, status));
    auto visible = openChildDirectory(bundle.value, "visible", true, &result.error_message);
    if (visible.value < 0) return result;
    if (::fstat(visible.value, &status) != 0) {
        nativeError(&result.error_message, QStringLiteral("inspect private visible directory failed")); return result;
    }
    intent.insert("visible_identity", archiveIdentity("visible", status));
    const auto bytes = QJsonDocument(intent).toJson(QJsonDocument::Compact);
    if (bytes.size() > 16 * 1024 * 1024) {
        result.error_message = QStringLiteral("Recovery review exceeds the archive journal limit"); return result;
    }
    auto manifest = createFile(bundle.value, "manifest.json", bytes, 0600, &result.error_message);
    if (manifest.value < 0 || !closeChecked(manifest, &result.error_message)
        || !syncChecked(visible.value, &result.error_message) || !syncChecked(bundle.value, &result.error_message)
        || !syncChecked(parent.directory.value, &result.error_message)) return result;
    const auto stage_name = QByteArray(".archive-") + QUuid::createUuid().toByteArray(QUuid::WithoutBraces);
    auto stage = createFile(dirs.recovery.value, stage_name, bytes, 0600, &result.error_message);
    if (stage.value < 0 || !closeChecked(stage, &result.error_message)) return result;
    if (::renameat2(dirs.recovery.value, stage_name.constData(), dirs.recovery.value, ".archive", RENAME_NOREPLACE) != 0) {
        if (!unsupportedRenameFlags()) {
            nativeError(&result.error_message, QStringLiteral("publish archive intent failed")); return result;
        }
        if (::linkat(dirs.recovery.value, stage_name.constData(), dirs.recovery.value, ".archive", 0) != 0) {
            if (unsupportedHardLinks()) {
                hardLinkUnsupportedError(&result.error_message, QStringLiteral("publish archive intent failed")); return result;
            }
            nativeError(&result.error_message, QStringLiteral("publish archive intent failed")); return result;
        }
        if (!syncChecked(dirs.recovery.value, &result.error_message)) return result;
        if (::unlinkat(dirs.recovery.value, stage_name.constData(), 0) != 0 && errno != ENOENT) {
            nativeError(&result.error_message, QStringLiteral("clean up staged archive intent failed")); return result;
        }
    }
    if (!syncChecked(dirs.recovery.value, &result.error_message)
        || !resumeArchive(dirs, &result.error_message)) return result;
    result.preserved_path = destination_bundle;
    if (!closeChecked(dirs.retained, &result.error_message)) return result;
    dirs.retained = openChildDirectory(dirs.recovery.value, ".retained", true, &result.error_message);
    if (dirs.retained.value < 0 || !syncChecked(dirs.recovery.value, &result.error_message)) return result;
    if (!closeChecked(visible, &result.error_message) || !closeChecked(bundle, &result.error_message)
        || !closeChecked(parent.directory, &result.error_message) || !closeRecovery(dirs, &result.error_message)) return result;
    result.success = true;
    return result;
}

} // namespace core
