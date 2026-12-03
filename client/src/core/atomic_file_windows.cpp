#include "core/atomic_file.hpp"
#include "core/windows_file.hpp"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QThread>
#include <QUuid>
#include <algorithm>

namespace core {
namespace {
using namespace winfile;
constexpr auto shared = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr auto pinned = FILE_SHARE_READ | FILE_SHARE_WRITE;
constexpr auto traverse = FILE_LIST_DIRECTORY | FILE_TRAVERSE;
constexpr auto traverseWrite = FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
constexpr auto editable = GENERIC_READ | GENERIC_WRITE | DELETE;
constexpr quint64 maximumAttachmentSize = 256 * 1024 * 1024;
constexpr qsizetype kDigestChunkBytes = 65536;
constexpr qsizetype kImportBufferBytes = 1024 * 1024;
constexpr quint64 kMaxIntentBytes = 128 * 1024;
constexpr quint64 kMaxMetadataBytes = 1024 * 1024;
constexpr unsigned kMaxRetainedDepth = 128;
constexpr int kDrivePrefixLength = 3;
constexpr QStringView kLockFileName = u".lock";
constexpr QStringView kPendingDirName = u".pending";
constexpr QStringView kRetainedDirName = u".retained";
constexpr QStringView kRetainedPrefix = u".retained/";
constexpr QStringView kManifestFileName = u"manifest.json";
constexpr QStringView kStageFileName = u"stage";
constexpr QStringView kFallbackBackupSuffix = u".rf";
constexpr QStringView kMarkdownExt = u"md";
constexpr QStringView kMarkdownLongExt = u"markdown";
constexpr QStringView kOriginalMarkdownName = u"original.md";
constexpr QStringView kOriginalBinaryName = u"original.bin";
constexpr QStringView kLotusDirName = u".lotus";
constexpr QStringView kLotusSubpathNeedle = u"/.lotus/";
constexpr QStringView kLotusSubpathTrim = u"/.lotus";
constexpr QStringView kRecoveryDirName = u"recovery";
constexpr QStringView kAttachmentStageRelPath = u".lotus/attachments";
constexpr QStringView kAttachmentPartSuffix = u".part";
constexpr QStringView kLegacyKbDirName = u".kb";
constexpr QStringView kLegacyObsidianDirName = u".obsidian";
constexpr QStringView kDatabaseMemoryPath = u":memory:";
constexpr QStringView kDatabaseSuffixes[] = {u"", u"-wal", u"-shm", u"-journal"};

#ifdef LOTUS_TEST_FAULT_INJECTION
FaultHook g_faultHook = nullptr;

bool checkFault(FaultPoint point, QString *error) {
    return !g_faultHook || g_faultHook(point, error);
}
#endif

QString uniqueName() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }

bool sameVolume(HANDLE file, HANDLE other, QString *error) {
    Info first, second;
    if (!inspect(file, &first, error) || !inspect(other, &second, error)) return false;
    return first.volume == second.volume || fail(error, QStringLiteral("File operation crosses NTFS volumes"));
}

bool readAll(HANDLE file, quint64 limit, QByteArray *bytes, QString *error) {
    bytes->clear();
    Info fileInfo;
    if (!inspect(file, &fileInfo, error)) return false;
    if (fileInfo.size > limit) return fail(error, QStringLiteral("File exceeds the read limit"));
    char buffer[65536];
    for (quint64 offset = 0; ; ) {
        DWORD count{};
        if (!readAt(file, offset, buffer, sizeof(buffer), &count, error)) return false;
        if (!count) return true;
        if (offset + count > limit) return fail(error, QStringLiteral("File grew past the read limit"));
        bytes->append(buffer, count);
        offset += count;
    }
}

bool writeAll(HANDLE file, QByteArrayView bytes, QString *error) {
    constexpr qsizetype chunk = 1024 * 1024;
    for (qsizetype offset = 0; offset < bytes.size(); offset += chunk) {
        const auto length = std::min(chunk, bytes.size() - offset);
        if (!writeAt(file, quint64(offset), bytes.data() + offset, DWORD(length), error)) return false;
    }
    return flush(file, error);
}

QByteArray digest(HANDLE file, QString *error) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    char buffer[kDigestChunkBytes];
    for (quint64 offset = 0; ; ) {
        DWORD size{};
        if (!readAt(file, offset, buffer, sizeof(buffer), &size, error)) return {};
        if (!size) return hash.result();
        hash.addData(QByteArrayView(buffer, size));
        offset += size;
    }
}

struct Journal {
    PinnedDirectory root;
    Handle lockFile, pending, retained;
};

struct Transaction {
    QString name;
    Handle directory;
};

bool openJournal(const QString &directory, bool create, bool exclusive, Journal *out, QString *error,
                 bool *missing = nullptr) {
    out->root = openDirectory(directory, create, error, missing);
    if (!out->root) return false;
    out->lockFile = openAt(out->root.get(), kLockFileName.toString(), GENERIC_READ | GENERIC_WRITE,
        create ? OpenMode::openOrCreate : OpenMode::openExisting, pinned, false, error);
    Info lockInfo;
    if (!out->lockFile || !inspect(out->lockFile.get(), &lockInfo, error) ||
        !ownedByCurrentUser(out->lockFile.get(), error)) return false;
    if (lockInfo.links != 1) return fail(error, QStringLiteral("The recovery lock has multiple names"));
    if (!lock(out->lockFile.get(), exclusive, false, error)) return false;
    const auto disposition = create || exclusive ? OpenMode::openOrCreate : OpenMode::openExisting;
    out->pending = openAt(out->root.get(), kPendingDirName.toString(), traverseWrite, disposition, pinned, true, error);
    if (!out->pending) return false;
    // An archive can complete its last rename before recreating an empty retained directory.
    out->retained = openAt(out->root.get(), kRetainedDirName.toString(), traverseWrite, disposition, pinned, true, error);
    return bool(out->retained);
}

Transaction begin(const Journal &journal, QString *error) {
    auto name = uniqueName();
    auto directory = openAt(journal.retained.get(), name, traverseWrite, OpenMode::createNew, pinned, true, error);
    return {std::move(name), std::move(directory)};
}

QString transactionPath(const Journal &journal, const Transaction &transaction) {
    return QDir(journal.root.path).filePath(kRetainedPrefix + transaction.name);
}

bool finish(const Journal &journal, const Transaction &transaction, QString *error) {
    // The retained directory remains stationary while a previous editor holds its files open.
    const auto marker = openAt(journal.pending.get(), transaction.name, editable, OpenMode::openExisting, pinned, false, error);
    return marker && winfile::rename(marker.get(), transaction.directory.get(), kManifestFileName.toString(), error)
        && flush(marker.get(), error)
        && flush(transaction.directory.get(), error)
        && flush(journal.pending.get(), error);
}

bool transactionName(const QString &name) {
    return !QUuid(name).isNull() && QUuid(name).toString(QUuid::WithoutBraces) == name;
}

QJsonObject fileId(const Info &info) {
    return {{QStringLiteral("volume"), QString::number(info.volume)},
            {QStringLiteral("file"), QString::fromLatin1(info.id.toHex())}};
}

bool writeIntent(const Journal &journal, const Transaction &transaction, const QJsonObject &intent, QString *error) {
    auto file = openAt(journal.pending.get(), transaction.name, GENERIC_WRITE,
        OpenMode::createNew, pinned, false, error);
    return file && writeAll(file.get(), QJsonDocument(intent).toJson(QJsonDocument::Compact), error);
}

bool readIntent(const Journal &journal, const Transaction &transaction, QJsonObject *intent, QString *error) {
    const auto file = openAt(journal.pending.get(), transaction.name, GENERIC_READ, OpenMode::openExisting, pinned, false, error);
    if (!file) return false;
    QByteArray bytes;
    if (!readAll(file.get(), kMaxIntentBytes, &bytes, error)) return false;
    *intent = QJsonDocument::fromJson(bytes).object();
    return true;
}

QString retainedName(const QString &path) {
    const auto extension = QFileInfo(path).suffix();
    return extension.compare(kMarkdownExt, Qt::CaseInsensitive) == 0
        || extension.compare(kMarkdownLongExt, Qt::CaseInsensitive) == 0
        ? kOriginalMarkdownName.toString() : kOriginalBinaryName.toString();
}

bool isPrivateBelow(const QString &root, const QString &path) {
    if (!within(root, path)) return true;
    const auto components = path.mid(root.size()).split(u'/', Qt::SkipEmptyParts);
    return std::any_of(components.cbegin(), components.cend(), [](const QString &part) { return metadataName(part); });
}

bool allowRecovery(const QString &root, const QString &recovery, QString *error) {
    return within(root, recovery) || fail(error, QStringLiteral("Recovery directory is outside the vault"));
}

bool containsForeignMetadata(const QString &path) {
    for (const auto &part : path.split(u'/', Qt::SkipEmptyParts)) {
        const auto folded = part.toCaseFolded();
        if (folded == kLegacyKbDirName || folded == kLegacyObsidianDirName) return true;
    }
    return false;
}

bool replay(const QString &root, const Journal &journal, QString *preserved, QString *error) {
    QStringList names;
    if (!entries(journal.pending.get(), &names, error)) return false;
    for (const auto &name : names) {
        if (!transactionName(name)) return fail(error, QStringLiteral("Unexpected pending recovery transaction"));
        Transaction transaction{name, openAt(journal.retained.get(), name, traverseWrite, OpenMode::openExisting, pinned, true, error)};
        if (!transaction.directory) return false;
        QJsonObject intent;
        if (!readIntent(journal, transaction, &intent, error)) return false;
        const auto destination = intent.value(QStringLiteral("destination")).toString();
        // Restore the original only while the new stage still exists and the original parent is
        // still identifiable. A no-replace publication protects any newer file at the destination.
        if (intent.value(QStringLiteral("kind")).toString() == u"replace" && within(root, destination) &&
            !within(journal.root.path, destination) && !containsForeignMetadata(destination)) {
            QString localError;
            const auto originalName = retainedName(destination);
            auto stage = openAt(transaction.directory.get(), kStageFileName.toString(), FILE_READ_ATTRIBUTES,
                OpenMode::openExisting, shared, false, &localError);
            auto original = openAt(transaction.directory.get(), originalName, editable, OpenMode::openExisting, pinned, false, &localError);
            const auto parent = openParent(destination, false, &localError);
            Info parentInfo, originalInfo, stageInfo;
            if (stage && original && parent && inspect(parent.parent.get(), &parentInfo, &localError) &&
                inspect(original.get(), &originalInfo, &localError) && inspect(stage.get(), &stageInfo, &localError) &&
                fileId(parentInfo) == intent.value(QStringLiteral("parent")).toObject() &&
                fileId(originalInfo) == intent.value(QStringLiteral("original")).toObject() &&
                fileId(stageInfo) == intent.value(QStringLiteral("stage")).toObject()) {
                if (winfile::rename(original.get(), parent.parent.get(), parent.name, &localError) &&
                    !flush(original.get(), error)) return false;
            }
        }
        if (!finish(journal, transaction, error)) return false;
        if (preserved) *preserved = transactionPath(journal, transaction);
    }
    return true;
}

SaveResult publish(const QString &destination, const QString &recovery, bool overwrite,
                   const QByteArray &expectedHash, const QByteArray *bytes, HANDLE source = INVALID_HANDLE_VALUE) {
    SaveResult result;
    auto *error = &result.error_message;
    const auto full = absolutePath(destination);
    const auto recoveryFull = absolutePath(recovery);
    if (full.isEmpty() || recoveryFull.isEmpty() || within(recoveryFull, full) ||
        containsForeignMetadata(full) || containsForeignMetadata(recoveryFull) ||
        full.compare(recoveryFull, Qt::CaseInsensitive) == 0) {
        fail(error, QStringLiteral("Invalid file publication path"));
        return result;
    }
    Journal journal;
    if (!openJournal(recoveryFull, true, true, &journal, error)) return result;
    const auto target = openParent(full, true, error, nullptr, true);
    if (!target || !sameVolume(journal.root.get(), target.parent.get(), error)) return result;
    bool missing = false;
    auto original = openAt(target.parent.get(), target.name, overwrite ? editable : FILE_READ_ATTRIBUTES,
        OpenMode::openExisting, shared, false, error, &missing);
    if (!original && !missing) return result;
    if (original && !overwrite) {
        fail(error, QStringLiteral("Destination already exists"));
        return result;
    }
    QByteArray currentHash;
    if (original) {
        currentHash = digest(original.get(), error);
        if (currentHash.isEmpty()) return result;
        if (bytes && currentHash == QCryptographicHash::hash(*bytes, QCryptographicHash::Sha256)) {
            result.success = flush(original.get(), error);
            return result;
        }
    }
    auto transaction = begin(journal, error);
    if (!transaction.directory) return result;
    result.preserved_path = transactionPath(journal, transaction);
    auto stage = openAt(transaction.directory.get(), kStageFileName.toString(), editable, OpenMode::createNew, shared, false, error);
    if (!stage) return result;
    if (bytes) {
        if (!writeAll(stage.get(), *bytes, error)) return result;
    } else {
        Info before, after;
        if (!inspect(source, &before, error)) return result;
        if (before.size > maximumAttachmentSize) {
            fail(error, QStringLiteral("Attachment exceeds 256 MiB"));
            return result;
        }
        QByteArray buffer(kImportBufferBytes, Qt::Uninitialized);
        quint64 offset = 0;
        while (offset < before.size) {
            if (QThread::currentThread()->isInterruptionRequested()) {
                fail(error, QStringLiteral("Attachment import was cancelled"));
                return result;
            }
            DWORD count{};
            const auto wanted = std::min<quint64>(before.size - offset, buffer.size());
            if (!readAt(source, offset, buffer.data(), DWORD(wanted), &count, error)) return result;
            if (!count) {
                fail(error, QStringLiteral("Attachment source was truncated"));
                return result;
            }
            if (!writeAt(stage.get(), offset, buffer.constData(), count, error)) return result;
            offset += count;
        }
        if (!inspect(source, &after, error)) return result;
        if (before != after) {
            fail(error, QStringLiteral("Attachment source changed during import"));
            return result;
        }
        if (!flush(stage.get(), error)) return result;
    }
#ifdef LOTUS_TEST_FAULT_INJECTION
    if (!checkFault(FaultPoint::AfterStageBeforeIntent, error)) return result;
#endif
    Info parentInfo, stageInfo, originalInfo;
    if (!inspect(target.parent.get(), &parentInfo, error) || !inspect(stage.get(), &stageInfo, error) ||
        (original && !inspect(original.get(), &originalInfo, error))) return result;
    const QJsonObject intent{{QStringLiteral("kind"), original ? QStringLiteral("replace") : QStringLiteral("create")},
        {QStringLiteral("destination"), full}, {QStringLiteral("parent"), fileId(parentInfo)},
        {QStringLiteral("stage"), fileId(stageInfo)}, {QStringLiteral("original"), fileId(originalInfo)}};
    if (!writeIntent(journal, transaction, intent, error)) return result;
#ifdef LOTUS_TEST_FAULT_INJECTION
    if (!checkFault(FaultPoint::AfterIntentBeforeLink, error)) return result;
#endif
    const auto backup = retainedName(full);
    if (original && (!flush(original.get(), error) ||
        !winfile::link(original.get(), transaction.directory.get(), backup, error))) return result;
#ifdef LOTUS_TEST_FAULT_INJECTION
    if (!checkFault(FaultPoint::AfterLinkBeforeReplace, error)) return result;
#endif
    if (!original) {
        if (!winfile::rename(stage.get(), target.parent.get(), target.name, error)) return result;
    } else {
        DWORD replaceCode = 0;
        if (!winfile::replaceEx(stage.get(), target.parent.get(), target.name, error, &replaceCode)) {
            if (replaceCode != ERROR_INVALID_PARAMETER && replaceCode != ERROR_NOT_SUPPORTED &&
                replaceCode != ERROR_CALL_NOT_IMPLEMENTED) {
                return result;
            }
            // Fallback for older NTFS/filter drivers that lack FileRenameInfoEx.
            stage.reset();
            original.reset();
            const auto stagePath = QDir(transactionPath(journal, transaction)).filePath(kStageFileName.toString());
            const auto fallbackBackup = QDir(transactionPath(journal, transaction)).filePath(backup + kFallbackBackupSuffix);
            if (!winfile::replaceByPath(target.path(), stagePath, fallbackBackup, error)) return result;
            stage = openAt(target.parent.get(), target.name, GENERIC_READ | GENERIC_WRITE,
                OpenMode::openExisting, shared, false, error);
            original = openAt(transaction.directory.get(), backup, GENERIC_READ,
                OpenMode::openExisting, shared, false, error);
            if (!stage || !original) return result;
        }
    }
#ifdef LOTUS_TEST_FAULT_INJECTION
    if (!checkFault(FaultPoint::AfterReplaceBeforeFinish, error)) return result;
#endif
    if (!flush(stage.get(), error)) return result;
#ifdef LOTUS_TEST_FAULT_INJECTION
    if (!checkFault(FaultPoint::BeforeDirectoryFlush, error)) return result;
#endif
    if (!flush(target.parent.get(), error)) return result;
    if (original) {
        const auto retainedHash = digest(original.get(), error);
        if (retainedHash.isEmpty()) return result;
        currentHash = retainedHash;
    }
    stage.reset();
    original.reset();
    if (!finish(journal, transaction, error)) return result;
    result.success = true;
    result.preserved_path = currentHash.isEmpty() || currentHash == expectedHash ? QString{}
        : QDir(transactionPath(journal, transaction)).filePath(backup);
    return result;
}

SaveResult changePath(const QString &sourcePath, const QString &destinationPath, const QString &rootPath,
                      const QString &recoveryPath, bool remove) {
    SaveResult result;
    auto *error = &result.error_message;
    const auto root = absolutePath(rootPath);
    const auto source = absolutePath(sourcePath);
    const auto destination = remove ? source : absolutePath(destinationPath);
    const auto recovery = absolutePath(recoveryPath);
    if (!allowRecovery(root, recovery, error)) return result;
    const auto attachmentStage = QDir(root).filePath(kAttachmentStageRelPath.toString());
    const bool staged = !remove && within(attachmentStage, source)
        && source.endsWith(kAttachmentPartSuffix, Qt::CaseInsensitive);
    if ((!staged && isPrivateBelow(root, source)) || isPrivateBelow(root, destination) ||
        within(recovery, source) || within(recovery, destination)) {
        fail(error, QStringLiteral("File operation escapes the vault or targets private metadata"));
        return result;
    }
    Journal journal;
    if (!openJournal(recovery, true, true, &journal, error) || !replay(root, journal, &result.preserved_path, error)) return result;
    bool missing = false;
    const auto from = openParent(source, false, error, &missing, true);
    if (!from) { result.success = missing; return result; }
    auto original = openAt(from.parent.get(), from.name, editable, OpenMode::openExisting, shared, false, error, &missing);
    if (!original) { result.success = missing; return result; }
    if (!remove && source == destination) { result.success = flush(original.get(), error); return result; }
    const bool caseOnly = !remove && source.compare(destination, Qt::CaseInsensitive) == 0;
    PinnedPath target;
    if (!remove) {
        target = openParent(destination, true, error, nullptr, true);
        if (!target || !sameVolume(original.get(), target.parent.get(), error)) return result;
    }
    if (!sameVolume(original.get(), journal.root.get(), error)) return result;
    auto transaction = begin(journal, error);
    if (!transaction.directory) return result;
    const auto backup = retainedName(source);
    const QJsonObject intent{{QStringLiteral("kind"), remove ? QStringLiteral("remove") : QStringLiteral("move")},
        {QStringLiteral("source"), source}, {QStringLiteral("destination"), destination}};
    if (!writeIntent(journal, transaction, intent, error) || !flush(original.get(), error)) return result;
    result.preserved_path = transactionPath(journal, transaction);
    if (remove) {
        if (!winfile::rename(original.get(), transaction.directory.get(), backup, error)) return result;
    } else if (!winfile::link(original.get(), transaction.directory.get(), backup, error) ||
        !(caseOnly ? winfile::replaceEx(original.get(), target.parent.get(), target.name, error)
                   : winfile::rename(original.get(), target.parent.get(), target.name, error))) {
        return result;
    }
    if (!flush(original.get(), error)) return result;
    if (remove ? !flush(from.parent.get(), error) : !flush(target.parent.get(), error)) return result;
    original.reset();
    if (!finish(journal, transaction, error)) return result;
    result.preserved_path.clear();
    result.success = true;
    return result;
}

struct Inventory {
    QSet<QByteArray> seen;
    QCryptographicHash revision{QCryptographicHash::Sha256};
    QStringList paths;
    quint64 count{}, bytes{};
};

bool inspectRecords(HANDLE directory, const QString &prefix, Inventory *inventory, unsigned depth, QString *error) {
    if (depth > kMaxRetainedDepth) return fail(error, QStringLiteral("Retained directory nesting limit exceeded"));
    QStringList names;
    if (!entries(directory, &names, error)) return false;
    names.sort();
    for (const auto &name : names) {
        const auto path = prefix + name;
        auto child = openAt(directory, name, traverse, OpenMode::openExisting, pinned, true, nullptr);
        if (child) {
            Info info;
            if (!inspect(child.get(), &info, error)) return false;
            inventory->revision.addData(QJsonDocument(QJsonObject{{"directory", path}, {"identity", fileId(info)}}).toJson(QJsonDocument::Compact));
            if (!inspectRecords(child.get(), path + u'/', inventory, depth + 1, error)) return false;
            continue;
        }
        const auto file = openAt(directory, name, FILE_READ_ATTRIBUTES, OpenMode::openExisting, shared, false, error);
        if (!file) return false;
        Info info;
        if (!inspect(file.get(), &info, error)) return false;
        const auto key = QByteArray::number(info.volume) + ':' + info.id;
        inventory->revision.addData(QJsonDocument(QJsonObject{{"file", path}, {"identity", fileId(info)}}).toJson(QJsonDocument::Compact));
        inventory->paths.append(path);
        if (inventory->seen.contains(key)) continue;
        inventory->seen.insert(key);
        ++inventory->count;
        if (info.size > std::numeric_limits<quint64>::max() - inventory->bytes)
            return fail(error, QStringLiteral("Recovery inventory size overflows"));
        inventory->bytes += info.size;
    }
    return true;
}

RecoveryArchiveReview review(const Journal &journal, const QString &root, const QString &destination,
                             const PinnedPath &to) {
    RecoveryArchiveReview review;
    review.source_path = journal.root.path;
    review.destination_path = destination;
    auto *error = &review.error_message;
    if (destination.compare(root, Qt::CaseInsensitive) == 0 || within(root, destination)) {
        fail(error, QStringLiteral("Archive destination must be outside the vault"));
        return review;
    }
    if (isPrivateBelow(destination.left(kDrivePrefixLength), destination)) {
        fail(error, QStringLiteral("Archive destination targets private metadata"));
        return review;
    }
    if (!sameVolume(journal.root.get(), to.parent.get(), error)) return review;
    QStringList siblings;
    if (!entries(to.parent.get(), &siblings, error)) return review;
    for (const auto &sibling : siblings) {
        if (sibling.compare(to.name, Qt::CaseInsensitive) == 0) {
            fail(error, QStringLiteral("Archive destination already exists"));
            return review;
        }
    }
    QStringList names;
    if (!entries(journal.pending.get(), &names, error)) return review;
    if (!names.isEmpty()) {
        fail(error, QStringLiteral("Complete pending recovery before archiving retained files"));
        return review;
    }
    if (!entries(journal.retained.get(), &names, error)) return review;
    Inventory inventory;
    if (!inspectRecords(journal.retained.get(), {}, &inventory, 0, error)) return review;
    Info parent;
    if (!inspect(to.parent.get(), &parent, error)) return review;
    inventory.revision.addData(QJsonDocument(QJsonObject{{"destination", destination}, {"parent", fileId(parent)}}).toJson(QJsonDocument::Compact));
    review.revision = inventory.revision.result();
    review.entries = std::move(inventory.paths);
    review.file_count = inventory.count;
    review.logical_bytes = inventory.bytes;
    review.transaction_count = names.size();
    review.success = true;
    return review;
}
} // namespace

#ifdef LOTUS_TEST_FAULT_INJECTION
namespace winfile {
void setFaultHook(FaultHook hook) { g_faultHook = hook; }
} // namespace winfile
#endif

bool AtomicFile::prepareDatabase(const QString &path, QString *error) {
    if (error) error->clear();
    if (path == kDatabaseMemoryPath) return true;
    const auto parent = openParent(path, true, error);
    if (!parent) return false;
    for (const auto suffix : kDatabaseSuffixes) {
        bool missing = false;
        const auto file = openAt(parent.parent.get(), parent.name + suffix, FILE_READ_ATTRIBUTES | READ_CONTROL,
            OpenMode::openExisting, shared, false, error, &missing);
        if (!file) {
            if (missing) continue;
            return false;
        }
        Info info;
        if (!inspect(file.get(), &info, error) || !ownedByCurrentUser(file.get(), error)) return false;
        if (info.links != 1) return fail(error, QStringLiteral("SQLite database or sidecar has multiple names"));
    }
    return true;
}

bool AtomicFile::readMetadata(const QString &path, QByteArray *bytes, QString *error) {
    if (error) error->clear();
    bytes->clear();
    bool missing = false;
    const auto file = openRegular(path, GENERIC_READ, OPEN_EXISTING, pinned, false, error, &missing);
    if (!file) return missing;
    Info info;
    if (!inspect(file.get(), &info, error) || !ownedByCurrentUser(file.get(), error)) return false;
    if (info.links != 1) return fail(error, QStringLiteral("Metadata file has multiple names"));
    QByteArray data;
    if (!readAll(file.get(), kMaxMetadataBytes, &data, error)) return false;
    *bytes = std::move(data);
    return true;
}

SaveResult AtomicFile::writeAtomic(const QString &dest_path, const QByteArray &data) {
    const auto path = absolutePath(dest_path);
    if (path.isEmpty()) return {false, QStringLiteral("Invalid Windows file path"), {}};
    const auto metadata = path.indexOf(kLotusSubpathNeedle, 0, Qt::CaseInsensitive);
    const auto root = metadata >= 0 ? path.left(metadata + kLotusSubpathTrim.size())
                                    : QDir(QFileInfo(path).path()).filePath(kLotusDirName.toString());
    return publish(path, QDir(root).filePath(kRecoveryDirName.toString()), true, {}, &data);
}

SaveResult AtomicFile::writeAtomicPreserving(const QString &dest_path, const QByteArray &data,
    const QString &recovery_dir, const QByteArray &expected_hash, bool overwrite_existing) {
    return publish(dest_path, recovery_dir, overwrite_existing, expected_hash, &data);
}

SaveResult AtomicFile::importFile(const QString &source_path, const QString &dest_path,
                                  const QString &allowed_root, const QString &recovery_dir) {
    SaveResult result;
    const auto root = absolutePath(allowed_root);
    const auto destination = absolutePath(dest_path);
    const auto recovery = absolutePath(recovery_dir);
    if (isPrivateBelow(root, destination) || !allowRecovery(root, recovery, &result.error_message)) {
        if (result.error_message.isEmpty()) result.error_message = QStringLiteral("Attachment destination is outside the vault or targets private metadata");
        return result;
    }
    const auto source = openRegular(source_path, GENERIC_READ, OPEN_EXISTING, FILE_SHARE_READ, false, &result.error_message);
    if (!source) return result;
    return publish(destination, recovery, false, {}, nullptr, source.get());
}

SaveResult AtomicFile::recoverPendingWrites(const QString &allowed_root, const QString &recovery_dir) {
    SaveResult result;
    const auto root = absolutePath(allowed_root);
    const auto recovery = absolutePath(recovery_dir);
    if (!allowRecovery(root, recovery, &result.error_message)) return result;
    Journal journal;
    bool missing = false;
    if (!openJournal(recovery, false, true, &journal, &result.error_message, &missing)) {
        result.success = missing;
        return result;
    }
    result.success = replay(root, journal, &result.preserved_path, &result.error_message);
    return result;
}

SaveResult AtomicFile::movePreserving(const QString &source, const QString &destination,
    const QString &root, const QString &recovery) {
    return changePath(source, destination, root, recovery, false);
}

SaveResult AtomicFile::removePreserving(const QString &source, const QString &root, const QString &recovery) {
    return changePath(source, {}, root, recovery, true);
}

RecoveryInventory AtomicFile::retainedInventory(const QString &allowed_root, const QString &recovery_dir) {
    RecoveryInventory result;
    const auto root = absolutePath(allowed_root);
    const auto recovery = absolutePath(recovery_dir);
    if (!allowRecovery(root, recovery, &result.error_message)) return result;
    Journal journal;
    bool missing = false;
    if (!openJournal(recovery, false, false, &journal, &result.error_message, &missing)) {
        result.success = missing;
        return result;
    }
    Inventory inventory;
    QStringList names;
    if (!entries(journal.retained.get(), &names, &result.error_message) ||
        !inspectRecords(journal.retained.get(), {}, &inventory, 0, &result.error_message)) return result;
    result.success = true;
    result.transaction_count = names.size();
    result.file_count = inventory.count;
    result.logical_bytes = inventory.bytes;
    return result;
}

RecoveryArchiveReview AtomicFile::reviewArchive(const QString &allowed_root, const QString &recovery_dir,
                                                 const QString &destination_bundle) {
    RecoveryArchiveReview result;
    const auto root = absolutePath(allowed_root);
    const auto recovery = absolutePath(recovery_dir);
    const auto destination = absolutePath(destination_bundle);
    if (!allowRecovery(root, recovery, &result.error_message)) return result;
    const auto to = openParent(destination, false, &result.error_message);
    if (!to) return result;
    Journal journal;
    if (!openJournal(recovery, false, false, &journal, &result.error_message)) return result;
    return review(journal, root, destination, to);
}

SaveResult AtomicFile::archiveReviewed(const QString &allowed_root, const QString &recovery_dir,
                                      const QString &destination_bundle, const QByteArray &expected_revision) {
    SaveResult result;
    const auto root = absolutePath(allowed_root);
    const auto recovery = absolutePath(recovery_dir);
    const auto destination = absolutePath(destination_bundle);
    if (!allowRecovery(root, recovery, &result.error_message)) return result;
    const auto to = openParent(destination, false, &result.error_message);
    if (!to) return result;
    Journal journal;
    if (!openJournal(recovery, false, true, &journal, &result.error_message)) return result;
    const auto current = review(journal, root, destination, to);
    if (!current.success) return {false, current.error_message, {}};
    if (current.revision != expected_revision) return {false, QStringLiteral("Recovery archive review is stale"), {}};
    if (!current.transaction_count) return {true, {}, {}};
    const auto bundle = openAt(to.parent.get(), to.name, traverse, OpenMode::createNew, pinned, true, &result.error_message);
    if (!bundle) return result;
    journal.retained.reset();
    const auto retainedName = kRetainedDirName.toString();
    auto retained = openAt(journal.root.get(), retainedName, traverse | DELETE,
        OpenMode::openExisting, pinned, true, &result.error_message);
    if (!retained || !winfile::rename(retained.get(), bundle.get(), retainedName, &result.error_message)) return result;
    result.preserved_path = destination;
    retained.reset();
    journal.retained = openAt(journal.root.get(), retainedName, traverse, OpenMode::openOrCreate,
        pinned, true, &result.error_message);
    result.success = bool(journal.retained);
    return result;
}

} // namespace core
