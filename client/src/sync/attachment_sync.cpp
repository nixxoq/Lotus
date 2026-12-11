#include "sync/attachment_sync.hpp"
#include "sync/http_transport.hpp"
#include "core/atomic_file.hpp"
#include "core/byte_preservation.hpp"
#include "core/vault.hpp"
#include "index/markdown_parser.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QMap>
#include <QSet>
#include <QScopedValueRollback>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QThread>
#include <QUrl>
#include <QUuid>
#include <QVariant>
#include <algorithm>
#include <cerrno>
#include <cstring>
#ifdef Q_OS_WIN
#include "core/windows_file.hpp"
#else
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#endif

namespace lotus_sync {
namespace {
constexpr quint64 chunkSize = 1024 * 1024;
constexpr quint64 maximumSize = 256 * chunkSize;
enum class OpenMode { Read, ReadWrite, Create };
#ifdef Q_OS_WIN
using NativeFd = HANDLE;
using FileInfo = core::winfile::Info;
const NativeFd invalidFd = INVALID_HANDLE_VALUE;
#else
using NativeFd = int;
using FileInfo = struct stat;
constexpr NativeFd invalidFd = -1;
#endif
struct Descriptor {
    NativeFd fd{invalidFd};
#ifdef Q_OS_WIN
    core::winfile::PinnedDirectory parents;
    explicit Descriptor(core::winfile::PinnedDirectory value) : fd(value.get()), parents(std::move(value)) {}
#endif
    explicit Descriptor(NativeFd value = invalidFd) : fd(value) {}
    [[nodiscard]] bool valid() const { return fd != invalidFd; }
    ~Descriptor() {
#ifdef Q_OS_WIN
        if (valid() && !parents) CloseHandle(fd);
#else
        if (valid()) ::close(fd);
#endif
    }
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
};
bool fail(QString *error, const QString &message) { if (error) *error = message; return false; }
bool nativeFail(QString *error, const QString &operation) {
#ifdef Q_OS_WIN
    return core::winfile::nativeFail(error, operation);
#else
    return fail(error, operation + QStringLiteral(": ") + QString::fromLocal8Bit(std::strerror(errno)));
#endif
}
bool markdown(const QString &path) {
    return path.endsWith(QStringLiteral(".md"), Qt::CaseInsensitive)
        || path.endsWith(QStringLiteral(".markdown"), Qt::CaseInsensitive);
}
QString endpoint(const QUrl &url) {
    auto normalized = url.adjusted(QUrl::NormalizePathSegments | QUrl::RemoveFragment | QUrl::RemoveQuery | QUrl::RemoveUserInfo);
    normalized.setScheme(normalized.scheme().toLower());
    normalized.setHost(normalized.host().toLower());
    if ((normalized.scheme() == "http" && normalized.port() == 80)
        || (normalized.scheme() == "https" && normalized.port() == 443)) normalized.setPort(-1);
    normalized.setPath({}); // HTTP routes are rooted at /api/v1, like document sync.
    return normalized.toString(QUrl::FullyEncoded);
}
#ifdef Q_OS_WIN
core::winfile::PinnedDirectory directory(const QString &path, bool create, QString *error, bool writable = false) {
    return core::winfile::openDirectory(path, create, error, nullptr, writable);
}
NativeFd regular(const QString &path, OpenMode mode, bool createParents, QString *error) {
    auto file = core::winfile::openRegular(path,
        mode == OpenMode::Read ? GENERIC_READ | READ_CONTROL : GENERIC_READ | GENERIC_WRITE | READ_CONTROL,
        mode == OpenMode::Create ? OPEN_ALWAYS : OPEN_EXISTING,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, createParents, error);
    return file ? file.release() : invalidFd;
}
#else
// Walk every ancestor through no-follow descriptors, including the metadata directory.
int directory(const QString &absolute, bool create, QString *error) {
    Descriptor parent(::open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!parent.valid()) { nativeFail(error, "Cannot open filesystem root"); return -1; }
    for (const auto &part : absolute.split('/', Qt::SkipEmptyParts)) {
        if (part == "." || part == "..") { fail(error, "Unsafe directory path"); return -1; }
        auto name = QFile::encodeName(part);
        int next = ::openat(parent.fd, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT && create) {
            if (::mkdirat(parent.fd, name.constData(), 0700) != 0 && errno != EEXIST) {
                nativeFail(error, "Cannot create attachment directory"); return -1;
            }
            if (::fsync(parent.fd) != 0) { nativeFail(error, "Cannot sync attachment parent"); return -1; }
            next = ::openat(parent.fd, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        if (next < 0) { nativeFail(error, "Cannot safely open attachment directory"); return -1; }
        ::close(parent.fd);
        parent.fd = next;
    }
    const int result = parent.fd;
    parent.fd = -1;
    return result;
}
int regular(const QString &path, OpenMode mode, bool createParents, QString *error) {
    const int flags = mode == OpenMode::Create ? O_RDWR | O_CREAT : O_RDONLY;
    Descriptor parent(directory(QFileInfo(path).absolutePath(), createParents, error));
    if (!parent.valid()) return -1;
    const auto name = QFile::encodeName(QFileInfo(path).fileName());
    Descriptor file(::openat(parent.fd, name.constData(), flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600));
    if (!file.valid()) { nativeFail(error, "Cannot safely open attachment"); return -1; }
    FileInfo st{};
    if (::fstat(file.fd, &st) != 0) { nativeFail(error, "Cannot inspect attachment"); return -1; }
    if (!S_ISREG(st.st_mode)) { fail(error, "Attachment is not a regular file"); return -1; }
    if ((flags & O_CREAT) && ::fsync(parent.fd) != 0) { nativeFail(error, "Cannot sync attachment directory"); return -1; }
    const int result = file.fd;
    file.fd = -1;
    return result;
}
#endif
bool same(const FileInfo &a, const FileInfo &b) {
#ifdef Q_OS_WIN
    return a == b;
#else
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size
        && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
        && a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
#endif
}
bool readChunk(NativeFd fd, quint64 offset, qsizetype length, QByteArray *bytes, QString *error) {
    if (QThread::currentThread()->isInterruptionRequested()) return fail(error,"Attachment sync interrupted");
    bytes->resize(length);
    qsizetype done = 0;
    while (done < length) {
#ifdef Q_OS_WIN
        DWORD n{};
        if (!core::winfile::readAt(fd, offset + quint64(done), bytes->data() + done, DWORD(length - done), &n, error)) return false;
#else
        const auto n = ::pread(fd, bytes->data() + done, size_t(length - done), off_t(offset + quint64(done)));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return nativeFail(error, "Cannot read attachment");
#endif
        if (!n) return fail(error, "Attachment changed or was truncated");
        done += n;
    }
    return true;
}
bool inspectFile(NativeFd fd, FileInfo *info, QString *error) {
#ifdef Q_OS_WIN
    return core::winfile::inspect(fd, info, error);
#else
    return ::fstat(fd, info) == 0 || nativeFail(error, "Cannot inspect attachment");
#endif
}
quint64 fileSize(const FileInfo &info) {
#ifdef Q_OS_WIN
    return info.size;
#else
    return quint64(info.st_size);
#endif
}
quint64 fileLinks(const FileInfo &info) {
#ifdef Q_OS_WIN
    return info.links;
#else
    return quint64(info.st_nlink);
#endif
}
bool flushFile(NativeFd fd, QString *error) {
#ifdef Q_OS_WIN
    return core::winfile::flush(fd, error);
#else
    return ::fsync(fd) == 0 || nativeFail(error, "Cannot flush attachment");
#endif
}
bool makePrivate(NativeFd fd, QString *error) {
#ifdef Q_OS_WIN
    return core::winfile::ownedByCurrentUser(fd, error);
#else
    return ::fchmod(fd, 0600) == 0 || nativeFail(error, "Cannot make attachment private");
#endif
}
bool lockFile(NativeFd fd, QString *error) {
#ifdef Q_OS_WIN
    return core::winfile::lock(fd, true, true, error);
#else
    return ::flock(fd, LOCK_EX | LOCK_NB) == 0 || fail(error, "Attachment sync store is busy");
#endif
}
bool truncateFile(NativeFd fd, quint64 size, QString *error) {
#ifdef Q_OS_WIN
    return core::winfile::truncate(fd, size, error);
#else
    return ::ftruncate(fd, off_t(size)) == 0 || nativeFail(error, "Cannot recover partial attachment");
#endif
}
bool hashFile(NativeFd fd, quint64 *size, QString *hash, FileInfo *baseline, QString *error) {
    if (!inspectFile(fd, baseline, error)) return false;
    if (fileSize(*baseline) > maximumSize) return fail(error, "Attachment exceeds 256 MiB");
    *size = fileSize(*baseline);
    QCryptographicHash digest(QCryptographicHash::Sha256);
    for (quint64 offset = 0; offset < *size; offset += chunkSize) {
        QByteArray bytes;
        if (!readChunk(fd, offset, qsizetype(std::min(chunkSize, *size - offset)), &bytes, error)) return false;
        digest.addData(bytes);
    }
    FileInfo after{};
    if (!inspectFile(fd, &after, error)) return false;
    if (!same(*baseline, after)) return fail(error, "Attachment changed while hashing");
    *hash = QString::fromLatin1(digest.result().toHex());
    return true;
}
}

struct AttachmentSync::Impl {
    core::Vault vault;
    QString remote, boundEndpoint, connection, metadata;
    std::shared_ptr<HttpSyncTransport> transport;
    QSqlDatabase db;
    std::function<bool()> shouldStop;
    struct Row { AttachmentStatus status; QString direction; };
    Impl(const QString &root, QString id, std::shared_ptr<HttpSyncTransport> http)
        : vault(root), remote(std::move(id)), connection(QUuid::createUuid().toString()), transport(std::move(http)) {}
    ~Impl() { db.close(); db = {}; QSqlDatabase::removeDatabase(connection); }
    bool query(const QString &sql, const QVariantList &values, QString *error) {
        QSqlQuery q(db);
        if (!q.prepare(sql)) return fail(error, q.lastError().text());
        for (const auto &v : values) q.addBindValue(v);
        return q.exec() || fail(error, q.lastError().text());
    }
    bool load(QList<Row> *rows, QString *error) {
        QSqlQuery q(db);
        if (!q.exec("SELECT id,path,state,sha256,error,total_size,offset,reference_count,direction FROM attachments ORDER BY path"))
            return fail(error, q.lastError().text());
        while (q.next()) rows->append({{q.value(0).toString(), q.value(1).toString(), q.value(2).toString(),
            q.value(3).toString(), q.value(4).toString(), q.value(5).toULongLong(), q.value(6).toULongLong(), q.value(7).toInt()},
            q.value(8).toString()});
        return true;
    }
    bool save(const Row &r, QString *error) {
        const auto &s = r.status;
        const auto text = [](const QString &v) { return v.isNull() ? QStringLiteral("") : v; };
        return query("INSERT INTO attachments(id,path,state,sha256,error,total_size,offset,reference_count,direction) "
                     "VALUES(?,?,?,?,?,?,?,?,?) ON CONFLICT(path) DO UPDATE SET id=excluded.id,state=excluded.state,"
                     "sha256=excluded.sha256,error=excluded.error,total_size=excluded.total_size,offset=excluded.offset,"
                     "reference_count=excluded.reference_count,direction=excluded.direction",
                     {text(s.id),text(s.path),text(s.state),text(s.sha256),text(s.error),qulonglong(s.total_size),qulonglong(s.offset),s.reference_count,text(r.direction)}, error);
    }
    bool valid(const QString &path, QString *absolute, QString *error) {
        if (path != core::Vault::normalizePath(path) || markdown(path))
            return fail(error, "Attachment path is not canonical or targets a Markdown note");
        return vault.resolvePath(path, absolute, error);
    }
    bool binding(QString *error) {
        if (shouldStop && shouldStop()) return fail(error,"Attachment sync interrupted for pending cancellation");
        if (QThread::currentThread()->isInterruptionRequested()) return fail(error,"Attachment sync interrupted");
        return db.isOpen() && transport && endpoint(transport->baseUrl()) == boundEndpoint
            ? true : fail(error, "Attachment store is closed or its server endpoint changed");
    }
    QString part(const QString &id) const { return metadata + '/' + id + ".part"; }
    bool recordError(Row &r, const QString &message, QString *error) {
        r.status.error = message;
        QString databaseError;
        if (!save(r, &databaseError)) return fail(error, databaseError);
        return fail(error, message);
    }
    bool cancelRow(Row &r, const QString &token, QString *error, bool remote_allowed = true) {
        if (r.status.state == "cancelled") return true;
        if (r.status.state == "published") return recordError(r, "Published attachments are immutable; cancellation is unavailable", error);
        r.status.state = "cancel_pending";
        if (!save(r, error)) return false;
        if (!remote_allowed) return true;
        if ((r.direction == "upload" || r.direction == "restart_upload" || r.direction == "restore_upload")
            && !r.status.id.isEmpty()) {
            if (!binding(error)) return false;
            const auto response = transport->cancelAttachment(token, remote, r.status.id);
            if (!binding(error)) return false;
            // Cancellation can race the final publication after its HTTP acknowledgement was lost.
            if (!response.success && response.http_status == 409) {
                const auto current = transport->attachmentMetadata(token, remote, r.status.id);
                if (!binding(error)) return false;
                const auto &i = current.info;
                if (current.success && i.state == "published" && i.id == r.status.id && i.vault_id == remote
                    && i.path == r.status.path && i.total_size == r.status.total_size
                    && i.sha256 == r.status.sha256 && i.next_offset == i.total_size) {
                    r.status.state = "published"; r.status.offset = i.total_size; r.direction = "upload";
                    return recordError(r, "Attachment was already published; cancellation is unavailable", error);
                }
            }
            // A reservation may never have reached the server. 404 is safe after a durable local tombstone.
            if (!response.success && response.http_status != 404)
                return recordError(r, response.error_message, error);
        }
        if (r.direction == "restart_upload") {
            r.status.id.clear(); r.status.offset = 0;
            r.status.state = "pending"; r.direction = "upload";
        } else r.status.state = "cancelled";
        r.status.error.clear();
        return save(r, error);
    }
    bool discover(QMap<QString,int> *references, QSet<QString> *candidates, QString *error) {
        const auto paths = vault.scanAttachmentFiles();
        for (const auto &path : paths) if (path.startsWith("assets/")) candidates->insert(path);
        for (const auto &note : vault.scanMarkdownFiles()) {
            QByteArray bytes;
            if (!vault.readFile(note, &bytes, error)) return false;
            const auto encoding = core::BytePreservation::analyze(bytes);
            if (!encoding.is_valid_utf8) continue;
            const auto text = core::BytePreservation::decode(bytes,encoding);
            for (const auto &link : indexer::MarkdownParser::parse(text, note).links) {
                auto target = link.target;
                if (target.isEmpty() || target.startsWith('#') || target.contains(':')) continue;
                const bool rootWiki = link.is_wikilink && target.startsWith('/');
                if (rootWiki) target.remove(0,1);
                else if (target.startsWith('/')) continue;
                if (markdown(target)) continue;
                QString chosen = rootWiki ? target : QString();
                if (link.is_wikilink) {
                    if (paths.contains(target)) chosen = target;
                    if (chosen.isEmpty() && !target.contains('/')) {
                        QStringList matches;
                        for (const auto &path : paths) if (QFileInfo(path).fileName() == target) matches.append(path);
                        if (matches.size() == 1) chosen = matches.first();
                        else if (matches.size() > 1) continue;
                    }
                }
                if (chosen.isEmpty()) chosen = QDir::cleanPath(QFileInfo(note).path() + '/' + target);
                // Extensionless wiki links are notes unless an existing binary resolves unambiguously.
                if (link.is_wikilink && QFileInfo(target).suffix().isEmpty() && !paths.contains(chosen)) continue;
                QString absolute;
                if (!valid(chosen, &absolute, error)) return false;
                chosen = core::Vault::normalizePath(chosen);
                ++(*references)[chosen];
                candidates->insert(chosen);
            }
        }
        return true;
    }
    bool upload(Row &r, const QString &token,
                const std::function<void(const QString &,quint64,quint64)> &progress, QString *error) {
        QString absolute;
        if (!valid(r.status.path, &absolute, error)) return false;
        Descriptor source(regular(absolute, OpenMode::Read, false, error));
        if (!source.valid()) return false;
        quint64 size; QString hash; FileInfo original{};
        if (!hashFile(source.fd, &size, &hash, &original, error)) return false;
        const bool recovering = r.direction == "restore_upload";
        if (!r.status.id.isEmpty() && (r.status.total_size != size || r.status.sha256 != hash)) {
            if (r.status.state == "published" || recovering)
                return recordError(r, "Local bytes differ from an immutable published attachment; use a new path", error);
            r.direction = "restart_upload";
            if (!cancelRow(r, token, error)) return false;
            r.status.id.clear();
        }
        if (r.status.id.isEmpty()) {
            r.status.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            r.status.total_size = size; r.status.sha256 = hash; r.status.offset = 0;
            r.status.state = "uploading"; r.status.error.clear();
            if (!save(r, error)) return false;
        }
        if (r.status.state == "published") { r.status.error.clear(); return save(r,error); }
        if (!binding(error)) return false;
        auto response = transport->startAttachment(token, remote, r.status.id, r.status.path, size, hash);
        if (!binding(error)) return false;
        AttachmentResult expired;
        if (!response.success && response.http_status == 409
            && response.error_message.contains("UPLOAD_CANCELLED")) {
            expired = transport->attachmentMetadata(token, remote, r.status.id);
            if (!binding(error)) return false;
        }
        if (expired.success && expired.info.state == "cancelled" && expired.info.id == r.status.id
            && expired.info.vault_id == remote && expired.info.path == r.status.path
            && expired.info.total_size == size && expired.info.sha256 == hash) {
            // The server's expiry tombstone cannot be resurrected. Persist a fresh identity before retrying.
            r.status.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            r.status.offset = 0; r.status.state = "uploading";
            if (!save(r, error)) return false;
            response = transport->startAttachment(token, remote, r.status.id, r.status.path, size, hash);
        }
        const auto accept = [&](const AttachmentResult &result) {
            const auto &i = result.info;
            if (!binding(error)) return false;
            if (!result.success) return recordError(r, result.error_message, error);
            if (i.id != r.status.id || i.vault_id != remote || i.path != r.status.path || i.total_size != size
                || i.sha256 != hash || i.next_offset > size || (i.next_offset != size && i.next_offset % chunkSize)
                || (i.state != "uploading" && i.state != "published") || (i.state == "published" && i.next_offset != size))
                return recordError(r, "Server attachment identity or offset mismatch", error);
            r.status.offset = i.next_offset; r.status.state = i.state == "published" ? "published" : "uploading";
            if (i.state == "published" && recovering) r.direction = "upload";
            r.status.error.clear();
            return save(r, error);
        };
        if (!accept(response)) return false;
        if (progress) progress(r.status.path, r.status.offset, size);
        while (r.status.offset < size) {
            FileInfo current{};
            QByteArray bytes;
            const auto offset = r.status.offset;
            if (!inspectFile(source.fd, &current, error) || !same(original, current)
                || !readChunk(source.fd, offset, qsizetype(std::min(chunkSize,size-offset)), &bytes, error)) {
                if (recovering) return recordError(r, "Attachment changed during recovery", error);
                QString cancelError;
                r.direction = "restart_upload";
                if (!cancelRow(r, token, &cancelError)) return fail(error, cancelError);
                // A mutation invalidates this reservation, but a later scan may start a fresh immutable identity.
                r.status.state = "changed";
                r.status.id.clear();
                if (!save(r, error)) return false;
                return recordError(r, "Attachment changed during upload; retry sync", error);
            }
            if (!inspectFile(source.fd, &current, error) || !same(original, current)) {
                if (recovering) return recordError(r, "Attachment changed during recovery", error);
                QString cancelError; r.direction = "restart_upload";
                if (!cancelRow(r, token, &cancelError)) return fail(error, cancelError);
                return recordError(r, "Attachment changed during upload; retry sync", error);
            }
            if (!binding(error)) return false;
            response = transport->uploadAttachmentChunk(token, remote, r.status.id, offset, bytes);
            if (!accept(response)) return false;
            if (r.status.offset <= offset) return recordError(r, "Server did not advance attachment offset", error);
            if (progress) progress(r.status.path, r.status.offset, size);
        }
        return r.status.state == "published" || recordError(r, "Server did not publish complete attachment", error);
    }
    bool download(Row &r, const QString &token,
                  const std::function<void(const QString &,quint64,quint64)> &progress, QString *error) {
        QString absolute;
        if (!valid(r.status.path, &absolute, error)) return false;
        bool exists;
        if (!vault.fileExists(r.status.path, &exists, error)) return false;
        if (exists) {
            Descriptor destination(regular(absolute, OpenMode::ReadWrite, false, error));
            if (!destination.valid()) return false;
            quint64 size; QString hash; FileInfo st{};
            if (!hashFile(destination.fd, &size, &hash, &st, error)) return false;
            if (hash != r.status.sha256 || size != r.status.total_size)
                return recordError(r, "Local path has independent bytes; download is blocked", error);
            // Publication may have succeeded immediately before a failed local SQLite acknowledgement.
            if (!flushFile(destination.fd, error)) return false;
#ifdef Q_OS_WIN
            Descriptor parent(directory(QFileInfo(absolute).absolutePath(), false, error, true));
            if (!parent.valid() || !flushFile(parent.fd, error)) return false;
#else
            Descriptor parent(directory(QFileInfo(absolute).absolutePath(), false, error));
            if (!parent.valid() || !flushFile(parent.fd, error)) return nativeFail(error, "Cannot sync published directory");
#endif
            r.status.state = "published"; r.status.offset = size; r.status.error.clear();
            return save(r, error);
        }
        Descriptor staged(regular(part(r.status.id), OpenMode::Create, true, error));
        if (!staged.valid()) return false;
        FileInfo st{};
        if (!inspectFile(staged.fd, &st, error)) return false;
#ifdef Q_OS_WIN
        if (!core::winfile::ownedByCurrentUser(staged.fd, error)) return false;
#else
        if (st.st_uid != ::geteuid()) return fail(error,"Partial attachment belongs to another user");
#endif
        // Native publication may retain a hardlink before moving the source. Complete verified bytes can
        // still be moved without mutation, but never truncate or chmod an inode with independent aliases.
        const bool completeAlias = fileLinks(st) > 1 && r.status.offset == r.status.total_size
            && fileSize(st) == r.status.total_size;
        if (fileLinks(st) != 1 && !completeAlias) return fail(error,"Partial attachment has independent hardlinks");
        if (!completeAlias) {
            if (!makePrivate(staged.fd, error)) return false;
            if (fileSize(st) < r.status.offset) r.status.offset = 0;
            if (!truncateFile(staged.fd, r.status.offset, error) || !flushFile(staged.fd, error))
                return nativeFail(error, "Cannot recover partial attachment");
        }
        r.status.state = "downloading"; r.status.error.clear();
        if (!save(r, error)) return false;
        if (progress) progress(r.status.path, r.status.offset, r.status.total_size);
        while (r.status.offset < r.status.total_size) {
            const auto offset = r.status.offset;
            if (!binding(error)) return false;
            const auto chunk = transport->downloadAttachmentChunk(token, remote, r.status.id, offset);
            if (!binding(error)) return false;
            if (!chunk.success) return recordError(r, chunk.error_message, error);
            const auto expected = std::min(chunkSize, r.status.total_size-offset);
            if (chunk.offset != offset || chunk.next_offset != offset+expected || chunk.total_size != r.status.total_size
                || chunk.sha256 != r.status.sha256 || quint64(chunk.data.size()) != expected)
                return recordError(r, "Invalid attachment chunk identity, size or offset", error);
#ifdef Q_OS_WIN
            if (!core::winfile::writeAt(staged.fd, offset, chunk.data.constData(), DWORD(chunk.data.size()), error)) return false;
#else
            qsizetype done = 0;
            while (done < chunk.data.size()) {
                const auto n = ::pwrite(staged.fd, chunk.data.constData()+done, size_t(chunk.data.size()-done), off_t(offset+quint64(done)));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return nativeFail(error, "Cannot write partial attachment");
                done += n;
            }
#endif
            if (!flushFile(staged.fd, error)) return nativeFail(error, "Cannot sync partial attachment");
            r.status.offset = chunk.next_offset;
            if (!save(r, error)) return false;
            if (progress) progress(r.status.path, r.status.offset, r.status.total_size);
        }
        quint64 size; QString hash; FileInfo before{};
        if (!hashFile(staged.fd, &size, &hash, &before, error)) return false;
        if (size != r.status.total_size || hash != r.status.sha256) {
            // Never publish corrupt bytes. A persisted zero offset permits an explicit subsequent retry.
            r.status.offset = 0;
            return recordError(r, "Attachment SHA-256 mismatch; retry will download it again", error);
        }
        const auto moved = core::AtomicFile::movePreserving(part(r.status.id), absolute, vault.rootPath(),
                                                           vault.rootPath()+"/.lotus/recovery");
        if (!moved.success) return recordError(r, moved.error_message, error);
        // Reopen through no-follow descriptors: publication can race a same-user replacement.
        Descriptor published(regular(absolute, OpenMode::Read, false, error));
        if (!published.valid() || !hashFile(published.fd, &size, &hash, &before, error)) return false;
        if (size != r.status.total_size || hash != r.status.sha256)
            return recordError(r, "Published attachment changed; retained recovery data is preserved", error);
        r.status.state = "published"; r.status.error.clear();
        return save(r, error);
    }
};

AttachmentSync::AttachmentSync(const QString &root, const QString &id, std::shared_ptr<HttpSyncTransport> transport)
    : m(std::make_unique<Impl>(root,id,std::move(transport))) {}
AttachmentSync::~AttachmentSync() = default;

bool AttachmentSync::open(QString *error) {
    if (error) error->clear();
    if (m->db.isOpen()) return m->binding(error);
    if (!m->vault.isOpen() || QUuid(m->remote).isNull() || !m->transport) return fail(error, "Invalid attachment vault or transport");
    m->metadata = m->vault.rootPath()+"/.lotus/attachments";
#ifdef Q_OS_WIN
    Descriptor storage(directory(m->metadata, true, error, true));
#else
    Descriptor storage(directory(m->metadata, true, error));
#endif
    if (!storage.valid()) return false;
#ifdef Q_OS_WIN
    if (!core::winfile::ownedByCurrentUser(storage.fd, error) || !flushFile(storage.fd, error))
        return false;
#else
    if (::fchmod(storage.fd,0700) != 0 || ::fsync(storage.fd) != 0)
        return nativeFail(error,"Cannot make attachment staging private");
#endif
    const auto url = m->transport->baseUrl();
    if (!url.isValid() || url.host().isEmpty() || (url.scheme() != "http" && url.scheme() != "https")
        || !url.userInfo().isEmpty()) return fail(error,"Invalid attachment sync endpoint");
    Descriptor lock(regular(m->metadata+"/operation.lock",OpenMode::Create,false,error));
    if (!lock.valid()) return false;
    if (!lockFile(lock.fd, error)) return false;
    const auto database = m->metadata+"/transfers.sqlite";
    if (!core::AtomicFile::prepareDatabase(database, error)) return false;
    m->db = QSqlDatabase::addDatabase("QSQLITE",m->connection);
    m->db.setConnectOptions("QSQLITE_OPEN_NOFOLLOW"); m->db.setDatabaseName(database);
    if (!m->db.open()) return fail(error,m->db.lastError().text());
    for (const auto &statement : {"PRAGMA journal_mode=WAL", "PRAGMA synchronous=FULL", "PRAGMA busy_timeout=5000",
         "CREATE TABLE IF NOT EXISTS binding(endpoint TEXT NOT NULL,vault TEXT NOT NULL)",
         "CREATE TABLE IF NOT EXISTS attachments(path TEXT PRIMARY KEY,id TEXT NOT NULL,state TEXT NOT NULL,"
         "sha256 TEXT NOT NULL,error TEXT NOT NULL,total_size INTEGER NOT NULL,offset INTEGER NOT NULL,"
         "reference_count INTEGER NOT NULL,direction TEXT NOT NULL)"})
        if (!m->query(QString::fromLatin1(statement),{},error)) { m->db.close(); return false; }
    m->boundEndpoint = endpoint(m->transport->baseUrl());
    QSqlQuery binding(m->db);
    if (!binding.exec("SELECT endpoint,vault FROM binding")) { m->db.close(); return fail(error,binding.lastError().text()); }
    if (binding.next()) {
        if (binding.value(0).toString() != m->boundEndpoint || binding.value(1).toString() != m->remote) {
            m->db.close(); return fail(error,"Attachment store belongs to another server or remote vault");
        }
    } else if (!m->query("INSERT INTO binding(endpoint,vault) VALUES(?,?)",{m->boundEndpoint,m->remote},error)) {
        m->db.close(); return false;
    }
    return true;
}

QList<AttachmentStatus> AttachmentSync::statuses(QString *error) {
    if (error) error->clear();
    QList<Impl::Row> rows;
    if (!m->binding(error) || !m->load(&rows,error)) return {};
    QList<AttachmentStatus> result;
    for (const auto &r : rows) result.append(r.status);
    return result;
}

bool AttachmentSync::cancel(const QString &path, const QString &token, QString *error, bool remote_allowed) {
    if (error) error->clear();
    if (!m->binding(error)) return false;
    Descriptor lock(regular(m->metadata+"/operation.lock",OpenMode::Create,false,error));
    if (!lock.valid()) return false;
    if (!lockFile(lock.fd, error)) return false;
    QList<Impl::Row> rows;
    if (!m->load(&rows,error)) return false;
    for (auto &r : rows) if (r.status.path == path) {
        // Explicit cancellation supersedes an automatic restart after source mutation.
        if (r.direction == "restart_upload") r.direction = "upload";
        return m->cancelRow(r, token, error, remote_allowed);
    }
    return fail(error,"Unknown attachment path");
}

bool AttachmentSync::synchronize(const QString &token, QString *error,
                                 const std::function<void(const QString &,quint64,quint64)> &progress,
                                 const std::function<bool()> &should_stop, bool download_only) {
    QScopedValueRollback<std::function<bool()>> stop(m->shouldStop,should_stop);
    if (error) error->clear();
    if (!m->binding(error)) return false;
    Descriptor lock(regular(m->metadata+"/operation.lock",OpenMode::Create,false,error));
    if (!lock.valid()) return false;
    if (!lockFile(lock.fd, error)) return false;
    QList<Impl::Row> rows;
    if (!m->load(&rows,error)) return false;
    for (auto &r : rows) if (!download_only && r.status.state == "cancel_pending" && !m->cancelRow(r,token,error)) return false;
    const auto catalog = m->transport->listAttachments(token,m->remote);
    if (!m->binding(error)) return false;
    if (!catalog.success) return fail(error,catalog.error_message);
    QMap<QString,Impl::Row> known;
    for (const auto &r : rows) known.insert(r.status.path,r);
    QSet<QString> ids, paths;
    for (const auto &i : catalog.attachments) {
        QString absolute;
        if (QUuid(i.id).isNull() || i.vault_id != m->remote || i.state != "published" || i.next_offset != i.total_size
            || i.total_size > maximumSize || i.sha256.size() != 64 || i.sha256.toLatin1().size() != 64
            || std::any_of(i.sha256.begin(),i.sha256.end(),[](QChar c){return !(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f');})
            || ids.contains(i.id) || paths.contains(i.path) || !m->valid(i.path,&absolute,error))
            return fail(error,"Invalid or conflicting attachment catalog metadata");
        ids.insert(i.id); paths.insert(i.path);
        auto it = known.find(i.path);
        if (it != known.end() && !it->status.id.isEmpty() && it->status.id != i.id)
            return m->recordError(it.value(),"Remote attachment path has an independent transfer identity",error);
        if (it == known.end() || it->status.id.isEmpty()) {
            Impl::Row r{{i.id,i.path,"downloading",i.sha256,{},i.total_size,0,0},"download"};
            if (it != known.end()) r.status.reference_count = it->status.reference_count;
            known.insert(i.path,r);
        } else if (it->status.sha256 != i.sha256 || it->status.total_size != i.total_size)
            return m->recordError(it.value(),"Remote immutable attachment metadata changed",error);
    }
    QMap<QString,int> references;
    QSet<QString> candidates;
    if (!download_only && !m->discover(&references,&candidates,error)) return false;
    for (const auto &path : candidates) if (!known.contains(path))
        known.insert(path,{{{},path,"pending",{},{},0,0,0},"upload"});
    // Reference counts and catalog discovery commit as one local reconciliation boundary.
    if (!m->db.transaction()) return fail(error,m->db.lastError().text());
    for (auto &r : known) {
        if (!download_only && !m->transport->pinnedServerGeneration().isEmpty()
            && !r.status.id.isEmpty() && !ids.contains(r.status.id) && r.status.state == "published") {
            // A prior publication may have been lost in a server restore. The original
            // ID and the verified local bytes can publish it again.
            r.direction = "restore_upload";
            r.status.state = "uploading";
            r.status.offset = 0;
        }
        if (ids.contains(r.status.id) && (r.direction == "upload" || r.direction == "restore_upload")
            && r.status.state != "cancelled" && r.status.state != "cancel_pending") {
            r.direction = "upload";
            r.status.state = "published";
            r.status.offset = r.status.total_size;
        }
        r.status.reference_count = references.value(r.status.path);
        if (!m->save(r,error)) { m->db.rollback(); return false; }
    }
    if (!m->db.commit()) return fail(error,m->db.lastError().text());
    QString firstError;
    for (auto &r : known) {
        if (!m->binding(error)) return false;
        if (r.status.state == "cancelled" || r.status.state == "cancel_pending") continue;
        QString localError;
        bool ok;
        if (r.direction == "download") ok = m->download(r,token,progress,&localError);
        else if (download_only) continue;
        else {
            QString absolute; bool exists = false;
            ok = m->valid(r.status.path,&absolute,&localError) && m->vault.fileExists(r.status.path,&exists,&localError);
            if (ok && !exists) {
                r.status.state = r.status.id.isEmpty() ? "missing" : r.status.state;
                ok = m->recordError(r,"Referenced attachment is missing; local deletion does not delete remote bytes",&localError);
            } else if (ok) ok = m->upload(r,token,progress,&localError);
        }
        if (!ok) {
            if (firstError.isEmpty()) firstError = r.status.path+": "+localError;
            if (r.status.error != localError) { r.status.error = localError; if (!m->save(r,error)) return false; }
        }
    }
    return firstError.isEmpty() || fail(error,firstError);
}
} // namespace lotus_sync
