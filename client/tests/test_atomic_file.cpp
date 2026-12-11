#include "core/atomic_file.hpp"
#include "core/vault.hpp"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {
std::function<void()> beforePublication;
std::function<void()> afterPublication;
std::function<void()> afterArchiveRetained;
std::function<void()> beforeArchiveVisible;
bool unsupportedRename = false;
int unsupportedRenameError = ENOSYS;
bool unsupportedLink = false;
bool failDirectorySync = false;
bool failClose = false;
bool zeroWrite = false;
bool noSpaceWrite = false;
bool failArchiveRename = false;
int archiveCrashPhase = 0;
QString archiveCrashRecovery;
int crashPublication = 0;
int crashReplacePhase = 0;
bool failDisplacedNormalize = false;
QByteArray digest(const QByteArray &bytes) { return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256); }
bool writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}
QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
QStringList retainedFiles(const QString &root) {
    QStringList paths;
    QDirIterator entries(root, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (entries.hasNext()) {
        const QString path = entries.next();
        if (QFileInfo(path).fileName() == QStringLiteral("data")) paths.push_back(path);
    }
    return paths;
}
}

extern "C" int __real_renameat2(int, const char *, int, const char *, unsigned);
extern "C" int __wrap_renameat2(int from, const char *source, int to, const char *destination, unsigned flags) {
    if (beforePublication) { auto callback = std::move(beforePublication); beforePublication = {}; callback(); }
    if (crashPublication == 1) std::_Exit(71);
    if (unsupportedRename) { errno = unsupportedRenameError; return -1; }
    if (failArchiveRename && QByteArray(source) == ".retained") { failArchiveRename = false; errno = ENOSPC; return -1; }
    if (QByteArray(source).endsWith(".md") && beforeArchiveVisible) {
        auto callback = std::move(beforeArchiveVisible); beforeArchiveVisible = {}; callback();
    }
    const int result = __real_renameat2(from, source, to, destination, flags);
    if (result == 0 && QByteArray(source) == ".retained" && afterArchiveRetained) {
        auto callback = std::move(afterArchiveRetained); afterArchiveRetained = {}; callback();
    }
    if (result == 0 && archiveCrashPhase &&
        ((archiveCrashPhase == 1 && QByteArray(destination) == ".archive")
         || (archiveCrashPhase == 2 && QByteArray(source) == ".retained")
         || (archiveCrashPhase == 3 && QByteArray(source).endsWith(".md")))) std::_Exit(80 + archiveCrashPhase);
    if (result == 0 && afterPublication) { auto callback = std::move(afterPublication); afterPublication = {}; callback(); }
    if (result == 0 && crashPublication == 2) std::_Exit(72);
    return result;
}
extern "C" int __real_renameat(int, const char *, int, const char *);
extern "C" int __wrap_renameat(int from, const char *source, int to, const char *destination) {
    if (failDisplacedNormalize && QByteArray(source) == "displaced" && QByteArray(destination) == "data") {
        failDisplacedNormalize = false;
        errno = EIO;
        return -1;
    }
    const int result = __real_renameat(from, source, to, destination);
    if (result == 0 && unsupportedRename) {
        if (crashReplacePhase == 3 && QByteArray(source) == "data") std::_Exit(73);
        if (crashReplacePhase == 4 && QByteArray(source) == "displaced" && QByteArray(destination) == "data") std::_Exit(74);
        if (afterPublication && QByteArray(source) == "displaced" && QByteArray(destination) == "data") {
            auto callback = std::move(afterPublication); afterPublication = {}; callback();
        }
    }
    return result;
}
extern "C" int __real_linkat(int, const char *, int, const char *, int);
extern "C" int __wrap_linkat(int from, const char *source, int to, const char *destination, int flags) {
    if (unsupportedLink) { errno = EOPNOTSUPP; return -1; }
    if (unsupportedRename && crashReplacePhase == 1 && QByteArray(destination) == "displaced") std::_Exit(71);
    const int result = __real_linkat(from, source, to, destination, flags);
    if (result == 0 && unsupportedRename && crashReplacePhase == 2 && QByteArray(destination) == "displaced") std::_Exit(72);
    if (result == 0 && unsupportedRename && afterPublication && QByteArray(destination) != "displaced") {
        auto callback = std::move(afterPublication); afterPublication = {}; callback();
    }
    if (result == 0 && unsupportedRename && crashPublication == 2) std::_Exit(72);
    return result;
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    struct stat status{};
    if (failDirectorySync && ::fstat(fd, &status) == 0 && S_ISDIR(status.st_mode)) {
        failDirectorySync = false;
        errno = EIO;
        return -1;
    }
    const int result = __real_fsync(fd);
    if (result == 0 && archiveCrashPhase == 4 && !archiveCrashRecovery.isEmpty()) {
        struct stat recovery{}, synced{};
        if (::stat(QFile::encodeName(archiveCrashRecovery).constData(), &recovery) == 0 && ::fstat(fd, &synced) == 0
            && recovery.st_dev == synced.st_dev && recovery.st_ino == synced.st_ino
            && !QFileInfo::exists(archiveCrashRecovery + "/.archive") && !QFileInfo::exists(archiveCrashRecovery + "/.retained")) std::_Exit(84);
    }
    return result;
}
extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd) {
    const int result = __real_close(fd);
    if (failClose) { failClose = false; errno = EIO; return -1; }
    return result;
}
extern "C" ssize_t __real_write(int, const void *, size_t);
extern "C" ssize_t __wrap_write(int fd, const void *data, size_t size) {
    if (noSpaceWrite && size) { noSpaceWrite = false; errno = ENOSPC; return -1; }
    if (zeroWrite && size) { zeroWrite = false; return 0; }
    return __real_write(fd, data, size);
}

class TestAtomicFile : public QObject {
    Q_OBJECT
private slots:
    void bothMetadataNamespacesStayPrivate() {
        QTemporaryDir root;
        QVERIFY(writeFile(root.filePath("note.md"), "visible"));
        const QStringList names{QStringLiteral(".lotus"), QStringLiteral(".") + QStringLiteral("kb"), QStringLiteral(".obsidian")};
        for (const auto &name : names) {
            QVERIFY(QDir().mkpath(root.filePath("nested/" + name)));
            QVERIFY(writeFile(root.filePath("nested/" + name + "/private.md"), "private note"));
            QVERIFY(writeFile(root.filePath("nested/" + name + "/private.bin"), "private attachment"));
        }
        core::Vault vault(root.path());
        QCOMPARE(vault.scanMarkdownFiles(), QStringList{"note.md"});
        QVERIFY(vault.scanAttachmentFiles().isEmpty());
        for (const auto &name : names) {
            QString resolved;
            QVERIFY(!vault.resolvePath("nested/" + name + "/private.md", &resolved));
            core::Vault nested(root.filePath("nested/" + name));
            QString error;
            QVERIFY(!nested.checkLegacyMetadata(&error));
            QVERIFY(!error.isEmpty());
        }
    }
    void publicationOnSelectedFilesystem() {
        const QString base = qEnvironmentVariable("LOTUS_TEST_FILESYSTEM_ROOT", QDir::tempPath());
        QTemporaryDir root(QDir(base).filePath("lotus-publish-XXXXXX"));
        QTemporaryDir outside(QDir(base).filePath("lotus-archive-XXXXXX"));
        QVERIFY(root.isValid());
        QVERIFY(outside.isValid());
        const auto target = root.filePath("assets/image.png"), recovery = root.filePath("recovery");
        const auto saved = core::AtomicFile::writeAtomicPreserving(target, "image bytes", recovery, {}, false);
        QVERIFY2(saved.success, qPrintable(saved.error_message));
        QCOMPARE(readFile(target), QByteArray("image bytes"));
        QVERIFY(!core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, {}, false).success);
        QCOMPARE(readFile(target), QByteArray("image bytes"));

        const auto note = root.filePath("notes/doc.md");
        const auto created = core::AtomicFile::writeAtomicPreserving(note, "v1", recovery, {}, true);
        QVERIFY2(created.success, qPrintable(created.error_message));
        QCOMPARE(readFile(note), QByteArray("v1"));
        const auto updated = core::AtomicFile::writeAtomicPreserving(note, "v2", recovery, digest("v1"), true);
        QVERIFY2(updated.success, qPrintable(updated.error_message));
        QCOMPARE(readFile(note), QByteArray("v2"));
        const auto displaced = core::AtomicFile::writeAtomicPreserving(note, "v3", recovery, digest("stale"), true);
        QVERIFY2(displaced.success, qPrintable(displaced.error_message));
        QCOMPARE(readFile(note), QByteArray("v3"));
        QVERIFY(!displaced.preserved_path.isEmpty());
        QCOMPARE(readFile(displaced.preserved_path), QByteArray("v2"));

        const auto renamed = root.filePath("notes/renamed.md");
        const auto moved = core::AtomicFile::movePreserving(note, renamed, root.path(), recovery);
        QVERIFY2(moved.success, qPrintable(moved.error_message));
        QVERIFY(!QFileInfo::exists(note));
        QCOMPARE(readFile(renamed), QByteArray("v3"));

        const auto removed = core::AtomicFile::removePreserving(renamed, root.path(), recovery);
        QVERIFY2(removed.success, qPrintable(removed.error_message));
        QVERIFY(!QFileInfo::exists(renamed));
        QVERIFY(!removed.preserved_path.isEmpty());
        QCOMPARE(readFile(removed.preserved_path), QByteArray("v3"));

        const auto bundle = outside.filePath("bundle");
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY2(review.success, qPrintable(review.error_message));
        const auto archived = core::AtomicFile::archiveReviewed(root.path(), recovery, bundle, review.revision);
        QVERIFY2(archived.success, qPrintable(archived.error_message));
        QVERIFY(!retainedFiles(bundle).isEmpty());

        const auto recovered = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(recovered.success, qPrintable(recovered.error_message));
    }
    void fallbackPublicationSurvivesCrash_data() {
        QTest::addColumn<int>("phase");
        QTest::newRow("before-link") << 1;
        QTest::newRow("after-link") << 2;
    }
    void fallbackPublicationSurvivesCrash() {
        QFETCH(int, phase);
        QTemporaryDir root;
        QProcess child;
        child.start(QCoreApplication::applicationFilePath(), {"--crash-link", root.path(), QString::number(phase)});
        QVERIFY(child.waitForFinished(10000));
        QCOMPARE(child.exitCode(), phase == 1 ? 71 : 72);
        const auto target = root.filePath("image.png"), recovery = root.filePath("recovery");
        if (phase == 2) { QCOMPARE(readFile(target), QByteArray("candidate")); QVERIFY(QFile::remove(target)); }
        else QVERIFY(!QFileInfo::exists(target));
        QVERIFY(writeFile(target, "external after crash"));
        unsupportedRename = true;
        unsupportedRenameError = EINVAL;
        const auto recovered = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(recovered.success, qPrintable(recovered.error_message));
        QCOMPARE(readFile(target), QByteArray("external after crash"));
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), QByteArray("candidate"));
        QVERIFY(QDir(recovery + "/.pending").entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    }
    void newFilePublicationWithoutRenameFlags_data() {
        QTest::addColumn<int>("failure");
        QTest::newRow("fuse-einval") << EINVAL;
        QTest::newRow("unsupported") << EOPNOTSUPP;
        QTest::newRow("no-syscall") << ENOSYS;
    }
    void newFilePublicationWithoutRenameFlags() {
        QFETCH(int, failure);
        QTemporaryDir root;
        const auto recovery = root.filePath("recovery");
        const auto target = root.filePath("assets/image.png");
        unsupportedRename = true;
        unsupportedRenameError = failure;
        const auto saved = core::AtomicFile::writeAtomicPreserving(target, "image bytes", recovery, {}, false);
        QVERIFY2(saved.success, qPrintable(saved.error_message));
        QCOMPARE(readFile(target), QByteArray("image bytes"));
        QVERIFY(!core::AtomicFile::writeAtomicPreserving(target, "other bytes", recovery, {}, false).success);
        QCOMPARE(readFile(target), QByteArray("image bytes"));
        QVERIFY2(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success, "Recovery must work without rename flags");
        const auto source = root.filePath("source.png"), imported = root.filePath("assets/imported.png");
        QVERIFY(writeFile(source, "imported bytes"));
        const auto result = core::AtomicFile::importFile(source, imported, root.path(), recovery);
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(imported), QByteArray("imported bytes"));
        QCOMPARE(readFile(source), QByteArray("imported bytes"));
    }
    void fallbackPublicationKeepsRacingFile() {
        QTemporaryDir root;
        const auto target = root.filePath("image.png"), recovery = root.filePath("recovery");
        unsupportedRename = true;
        unsupportedRenameError = EINVAL;
        beforePublication = [&] { QVERIFY(writeFile(target, "racing file")); };
        const auto saved = core::AtomicFile::writeAtomicPreserving(target, "candidate", recovery, {}, false);
        QVERIFY(!saved.success);
        QCOMPARE(readFile(target), QByteArray("racing file"));
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), QByteArray("candidate"));
    }
    void fallbackPublicationKeepsBytesAfterSyncFailure() {
        QTemporaryDir root;
        const auto target = root.filePath("image.png"), recovery = root.filePath("recovery");
        unsupportedRename = true;
        unsupportedRenameError = EINVAL;
        afterPublication = [&] { failDirectorySync = true; };
        const auto saved = core::AtomicFile::writeAtomicPreserving(target, "candidate", recovery, {}, false);
        QVERIFY(!saved.success);
        QCOMPARE(readFile(target), QByteArray("candidate"));
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        QCOMPARE(readFile(target), QByteArray("candidate"));
        QCOMPARE(retainedFiles(recovery + "/.retained").size(), 1);
    }
    void fallbackRetentionDoesNotReplaceAnotherTransaction() {
        QTemporaryDir root;
        const auto target = root.filePath("image.png"), recovery = root.filePath("recovery");
        unsupportedRename = true;
        unsupportedRenameError = EINVAL;
        QString occupied;
        afterPublication = [&] {
            const auto names = QDir(recovery + "/.pending").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            QCOMPARE(names.size(), 1);
            occupied = recovery + "/.retained/" + names.first();
            QVERIFY(QDir().mkpath(occupied));
            QVERIFY(writeFile(occupied + "/data", "previous transaction"));
        };
        const auto saved = core::AtomicFile::writeAtomicPreserving(target, "candidate", recovery, {}, false);
        QVERIFY(!saved.success);
        QCOMPARE(readFile(target), QByteArray("candidate"));
        QCOMPARE(readFile(occupied + "/data"), QByteArray("previous transaction"));
        QCOMPARE(retainedFiles(recovery + "/.pending").size(), 1);
    }
    void attachmentImportStreamsAndNeverOverwrites() {
        QTemporaryDir root, outside;
        const auto source = outside.filePath("source.bin"), destination = root.filePath("assets/import.bin");
        const auto recovery = root.filePath(".lotus/recovery");
        QByteArray bytes(2 * 1024 * 1024 + 31, Qt::Uninitialized);
        for (qsizetype i = 0; i < bytes.size(); ++i) bytes[i] = char(i % 251);
        QVERIFY(writeFile(source, bytes));
        const auto imported = core::AtomicFile::importFile(source, destination, root.path(), recovery);
        QVERIFY2(imported.success, qPrintable(imported.error_message));
        QCOMPARE(readFile(source), bytes);
        QCOMPARE(readFile(destination), bytes);
        QVERIFY(writeFile(source, "changed source"));
        QVERIFY(!core::AtomicFile::importFile(source, destination, root.path(), recovery).success);
        QCOMPARE(readFile(destination), bytes);
        for (const auto &metadata : {".obsidian", "nested/.lotus/file.bin", ".lotus/private.bin"})
            QVERIFY(!core::AtomicFile::importFile(source, root.filePath(metadata), root.path(), recovery).success);
    }
    void failedAttachmentImportUsesExistingRecoveryJournal() {
        QTemporaryDir root, outside;
        const auto source = outside.filePath("source.bin"), destination = root.filePath("assets/import.bin");
        const auto recovery = root.filePath(".lotus/recovery");
        const auto original = QByteArray::fromHex("62696e61727900ff64617461");
        QVERIFY(writeFile(source, original));
        unsupportedRename = true;
        unsupportedLink = true;
        const auto imported = core::AtomicFile::importFile(source, destination, root.path(), recovery);
        unsupportedRename = false;
        unsupportedLink = false;
        QVERIFY(!imported.success);
        QVERIFY(!imported.preserved_path.isEmpty());
        QCOMPARE(readFile(imported.preserved_path), original);
        QVERIFY(!QFileInfo::exists(destination));
        QCOMPARE(readFile(source), original);
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        const auto files = retainedFiles(recovery + "/.retained");
        QCOMPARE(files.size(), 1);
        QCOMPARE(readFile(files.first()), original);
        QVERIFY(!QFileInfo::exists(root.filePath(".lotus/attachment-import")));
    }
    void boundedVaultReadRejectsLargeAndLinkedFiles() {
        QTemporaryDir root, outside;
        QVERIFY(writeFile(root.filePath("file.bin"), QByteArray(100, 'x')));
        core::Vault vault(root.path());
        QByteArray bytes;
        QString error;
        QVERIFY(!vault.readFile("file.bin", &bytes, &error, 99));
        QVERIFY(bytes.isEmpty());
        QVERIFY(vault.readFile("file.bin", &bytes, &error, 100));
        QCOMPARE(bytes.size(), 100);
        QVERIFY(writeFile(outside.filePath("file.bin"), "outside"));
        QVERIFY(QFile::link(outside.filePath("file.bin"), root.filePath("linked.bin")));
        QVERIFY(!vault.readFile("linked.bin", &bytes, &error, 100));
        QVERIFY(bytes.isEmpty());
    }
    void cleanup() { beforePublication = {}; afterPublication = {}; afterArchiveRetained = {}; beforeArchiveVisible = {}; unsupportedRename = false; unsupportedRenameError = ENOSYS; unsupportedLink = false; failDirectorySync = false; failClose = false; zeroWrite = false; noSpaceWrite = false; failArchiveRename = false; archiveCrashPhase = 0; archiveCrashRecovery.clear(); crashReplacePhase = 0; failDisplacedNormalize = false; }
    void archivePreservesLateDescriptorAndMappedWrites() {
        QTemporaryDir root, outside;
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery");
        QVERIFY(writeFile(note, "original"));
        int fd = ::open(QFile::encodeName(note).constData(), O_RDWR);
        QVERIFY(fd >= 0);
        void *mapped = ::mmap(nullptr, 8, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        QVERIFY(mapped != MAP_FAILED);
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "current", recovery, {}).success);
        QVERIFY(::link(QFile::encodeName(retainedFiles(recovery + "/.retained").first()).constData(),
                       QFile::encodeName(recovery + "/.hidden-recovery.md").constData()) == 0);
        const auto bundle = outside.filePath("bundle");
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY2(review.success, qPrintable(review.error_message));
        QCOMPARE(review.transaction_count, quint64(1));
        QVERIFY(!review.entries.isEmpty());
        QVERIFY(::pwrite(fd, "oldwrite", 8, 0) == 8); // Mutable bytes do not invalidate reviewed inode ownership.
        const auto moved = core::AtomicFile::archiveReviewed(root.path(), recovery, bundle, review.revision);
        QVERIFY2(moved.success, qPrintable(moved.error_message));
        QVERIFY(::pwrite(fd, "FD", 2, 0) == 2);
        static_cast<char *>(mapped)[2] = 'M';
        QVERIFY(::msync(mapped, 8, MS_SYNC) == 0);
        QVERIFY(::munmap(mapped, 8) == 0);
        QVERIFY(::close(fd) == 0);
        const auto archived = retainedFiles(bundle);
        QCOMPARE(archived.size(), 1);
        QCOMPARE(readFile(archived.first()), QByteArray("FDMwrite"));
        QCOMPARE(readFile(note), QByteArray("current"));
        QCOMPARE(core::AtomicFile::retainedInventory(root.path(), recovery).transaction_count, quint64(0));
        QVERIFY(QDir(recovery).entryList({"*.md"}, QDir::Files).isEmpty());
        QVERIFY(!QFileInfo::exists(recovery + "/.hidden-recovery.md"));
        QCOMPARE(readFile(bundle + "/visible/.hidden-recovery.md"), QByteArray("FDMwrite"));
    }
    void archiveRejectsStaleReviewAndUnsafePaths() {
        QTemporaryDir root, outside;
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery");
        QVERIFY(writeFile(note, "one"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "two", recovery, {}).success);
        const auto bundle = outside.filePath("bundle");
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY2(review.success, qPrintable(review.error_message));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "three", recovery, {}).success);
        QVERIFY(!core::AtomicFile::archiveReviewed(root.path(), recovery, bundle, review.revision).success);
        QVERIFY(!QFileInfo::exists(bundle));
        QCOMPARE(core::AtomicFile::retainedInventory(root.path(), recovery).transaction_count, quint64(2));
        QVERIFY(!core::AtomicFile::reviewArchive(root.path(), recovery, root.filePath("bundle")).success);
        QVERIFY(QFile::link(outside.path(), outside.filePath("linked")));
        QVERIFY(!core::AtomicFile::reviewArchive(root.path(), recovery, outside.filePath("linked/bundle")).success);
        QCOMPARE(readFile(note), QByteArray("three"));
    }
    void archiveStorageFailurePreservesUnreviewedPending() {
        QTemporaryDir root, outside;
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery");
        QVERIFY(writeFile(note, "old"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "current", recovery, {}).success);
        const auto pending = recovery + "/.pending/" + QUuid::createUuid().toString(QUuid::WithoutBraces);
        QVERIFY(QDir().mkdir(pending));
        QVERIFY(writeFile(pending + "/data", "unreviewed pending"));
        auto review = core::AtomicFile::reviewArchive(root.path(), recovery, outside.filePath("full"));
        QVERIFY2(review.success, qPrintable(review.error_message));
        noSpaceWrite = true;
        const auto failed = core::AtomicFile::archiveReviewed(root.path(), recovery, outside.filePath("full"), review.revision);
        QVERIFY(!failed.success);
        QVERIFY(failed.error_message.contains("space", Qt::CaseInsensitive));
        QCOMPARE(readFile(pending + "/data"), QByteArray("unreviewed pending"));
        QCOMPARE(retainedFiles(recovery + "/.retained").size(), 1);
        review = core::AtomicFile::reviewArchive(root.path(), recovery, outside.filePath("retry"));
        QVERIFY2(review.success, qPrintable(review.error_message));
        QVERIFY(core::AtomicFile::archiveReviewed(root.path(), recovery, outside.filePath("retry"), review.revision).success);
        QCOMPARE(readFile(pending + "/data"), QByteArray("unreviewed pending"));
        QCOMPARE(readFile(note), QByteArray("current"));
    }
    void archiveInterruptedRenameResumesBeforeNewWrites() {
        QTemporaryDir root, outside;
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery"), bundle = outside.filePath("bundle");
        QVERIFY(writeFile(note, "old"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "current", recovery, {}).success);
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY2(review.success, qPrintable(review.error_message));
        failArchiveRename = true;
        QVERIFY(!core::AtomicFile::archiveReviewed(root.path(), recovery, bundle, review.revision).success);
        QVERIFY(QFileInfo::exists(recovery + "/.archive"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "new unreviewed", recovery, {}).success);
        QVERIFY(!QFileInfo::exists(recovery + "/.archive"));
        QCOMPARE(readFile(retainedFiles(bundle).first()), QByteArray("old"));
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), QByteArray("current"));
    }
    void archiveCrossFilesystemFailsBeforeMutation() {
        QTemporaryDir root;
        struct stat here{}, other{};
        QVERIFY(::stat(QFile::encodeName(root.path()).constData(), &here) == 0);
        if (::stat("/dev/shm", &other) != 0 || here.st_dev == other.st_dev) QSKIP("No distinct filesystem available");
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery");
        QVERIFY(writeFile(note, "old"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "current", recovery, {}).success);
        const auto bundle = QStringLiteral("/dev/shm/lotus-archive-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY(!review.success);
        QVERIFY(review.error_message.contains("same filesystem"));
        QVERIFY(!QFileInfo::exists(bundle));
        QCOMPARE(retainedFiles(recovery + "/.retained").size(), 1);
    }
    void archiveChecksDurabilityAfterRetainedMove_data() {
        QTest::addColumn<bool>("close_error");
        QTest::newRow("fsync") << false;
        QTest::newRow("close") << true;
    }
    void archiveChecksDurabilityAfterRetainedMove() {
        QFETCH(bool, close_error);
        QTemporaryDir root, outside;
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery"), bundle = outside.filePath("bundle");
        QVERIFY(writeFile(note, "old"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "current", recovery, {}).success);
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY2(review.success, qPrintable(review.error_message));
        afterArchiveRetained = [&] { if (close_error) failClose = true; else failDirectorySync = true; };
        const auto failed = core::AtomicFile::archiveReviewed(root.path(), recovery, bundle, review.revision);
        QVERIFY(!failed.success);
        QVERIFY(!failed.error_message.isEmpty());
        const auto recovered = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(recovered.success, qPrintable(recovered.error_message));
        QCOMPARE(readFile(retainedFiles(bundle).first()), QByteArray("old"));
        QCOMPARE(readFile(note), QByteArray("current"));
    }
    void archiveLateVisibleSubstitutionLeavesOutsideUntouched_data() {
        QTest::addColumn<bool>("during_rename");
        QTest::newRow("before-inspection") << false;
        QTest::newRow("after-inspection") << true;
    }
    void archiveLateVisibleSubstitutionLeavesOutsideUntouched() {
        QFETCH(bool, during_rename);
        QTemporaryDir root, outside;
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery"), bundle = outside.filePath("bundle");
        QVERIFY(writeFile(note, "old"));
        QVERIFY(writeFile(outside.filePath("untouched.md"), "outside"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "current", recovery, {}).success);
        const auto visible = QDir(recovery).entryList({"*.md"}, QDir::Files).first();
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY2(review.success, qPrintable(review.error_message));
        const auto substitute = [&] {
            QVERIFY(QFile::remove(recovery + '/' + visible));
            QVERIFY(QFile::link(outside.filePath("untouched.md"), recovery + '/' + visible));
        };
        if (during_rename) beforeArchiveVisible = substitute;
        else afterArchiveRetained = substitute;
        QVERIFY(!core::AtomicFile::archiveReviewed(root.path(), recovery, bundle, review.revision).success);
        QCOMPARE(readFile(outside.filePath("untouched.md")), QByteArray("outside"));
        const auto captured = during_rename ? bundle + "/visible/" + visible : recovery + '/' + visible;
        QVERIFY(QFileInfo(captured).isSymLink());
        QCOMPARE(readFile(retainedFiles(bundle).first()), QByteArray("old"));
        QVERIFY(QFile::remove(captured));
        QVERIFY(::link(QFile::encodeName(retainedFiles(bundle).first()).constData(), QFile::encodeName(recovery + '/' + visible).constData()) == 0);
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        QCOMPARE(readFile(bundle + "/visible/" + visible), QByteArray("old"));
    }
    void archiveResumeRefusesReplacementDirectoryWithoutChmod_data() {
        QTest::addColumn<bool>("replace_visible");
        QTest::newRow("bundle") << false;
        QTest::newRow("visible") << true;
    }
    void archiveResumeRefusesReplacementDirectoryWithoutChmod() {
        QFETCH(bool, replace_visible);
        QTemporaryDir root, outside;
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery"), bundle = outside.filePath("bundle");
        QVERIFY(writeFile(note, "old"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "current", recovery, {}).success);
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY2(review.success, qPrintable(review.error_message));
        failArchiveRename = true;
        QVERIFY(!core::AtomicFile::archiveReviewed(root.path(), recovery, bundle, review.revision).success);
        const auto substituted = replace_visible ? bundle + "/visible" : bundle;
        QVERIFY(QDir().rename(substituted, substituted + "-original"));
        QVERIFY(QDir().mkdir(substituted));
        QVERIFY(::chmod(QFile::encodeName(substituted).constData(), 0755) == 0);
        const auto failed = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY(!failed.success);
        struct stat status{};
        QVERIFY(::stat(QFile::encodeName(substituted).constData(), &status) == 0);
        QCOMPARE(status.st_mode & 0777, mode_t(0755));
        QVERIFY(QDir().rmdir(substituted));
        QVERIFY(QDir().rename(substituted + "-original", substituted));
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        QCOMPARE(readFile(retainedFiles(bundle).first()), QByteArray("old"));
    }
    void archiveCrashResumes_data() {
        QTest::addColumn<int>("phase");
        QTest::newRow("intent-published") << 1;
        QTest::newRow("retained-relocated") << 2;
        QTest::newRow("visible-relocated") << 3;
        QTest::newRow("before-empty-retained-recreation") << 4;
    }
    void archiveCrashResumes() {
        QFETCH(int, phase);
        QTemporaryDir root, outside;
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery"), bundle = outside.filePath("bundle");
        QVERIFY(writeFile(note, "old"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "current", recovery, {}).success);
        QProcess process;
        process.start(QCoreApplication::applicationFilePath(), {"--crash-archive", root.path(), bundle, QString::number(phase)});
        QVERIFY(process.waitForFinished(30000));
        QCOMPARE(process.exitCode(), 80 + phase);
        const auto recovered = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(recovered.success, qPrintable(recovered.error_message));
        QVERIFY(!QFileInfo::exists(recovery + "/.archive"));
        QCOMPARE(readFile(retainedFiles(bundle).first()), QByteArray("old"));
        QCOMPARE(readFile(note), QByteArray("current"));
        QCOMPARE(core::AtomicFile::retainedInventory(root.path(), recovery).transaction_count, quint64(0));
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
    }
    void archiveSerializesWithNativeRecovery() {
        QTemporaryDir root, outside;
        const auto note = root.filePath("note.md"), recovery = root.filePath("recovery"), bundle = outside.filePath("bundle");
        QVERIFY(writeFile(note, "old"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "current", recovery, {}).success);
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY2(review.success, qPrintable(review.error_message));
        QProcess reader;
        beforePublication = [&] {
            reader.start(QCoreApplication::applicationFilePath(), {"--recover", root.path()});
            QVERIFY(reader.waitForReadyRead(30000));
            QCOMPARE(reader.readAllStandardOutput(), QByteArray("ready"));
            QVERIFY(!reader.waitForFinished(50));
        };
        QVERIFY(core::AtomicFile::archiveReviewed(root.path(), recovery, bundle, review.revision).success);
        QVERIFY(reader.waitForFinished(30000));
        QCOMPARE(reader.exitCode(), 0);
    }
    void vaultExistenceProbeRequiresAccessibleRegularPath() {
        QTemporaryDir root, outside;
        core::Vault vault(root.path());
        QVERIFY(writeFile(root.filePath("note.md"), "regular"));
        bool exists = false;
        QString error;
        QVERIFY2(vault.fileExists("note.md", &exists, &error), qPrintable(error));
        QVERIFY(exists);
        QVERIFY2(vault.fileExists("missing.md", &exists, &error), qPrintable(error));
        QVERIFY(!exists);
        QVERIFY2(vault.fileExists("missing/child.md", &exists, &error), qPrintable(error));
        QVERIFY(!exists);
        QVERIFY(QFile::link(outside.path(), root.filePath("linked")));
        QVERIFY(!vault.fileExists("linked/child.md", &exists, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!vault.fileExists("note.md/child.md", &exists, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(QDir().mkdir(root.filePath("folder.md")));
        QVERIFY(!vault.fileExists("folder.md", &exists, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(QDir().mkdir(root.filePath("vanished-root")));
        core::Vault vanished(root.filePath("vanished-root"));
        QVERIFY(QDir().rmdir(root.filePath("vanished-root")));
        QVERIFY(!vanished.fileExists("missing.md", &exists, &error));
        QVERIFY(!error.isEmpty());
    }
    void rejectsSymlinkParentsAndDestinations() {
        QTemporaryDir root, outside;
        const auto target = outside.filePath("target.md");
        QVERIFY(writeFile(target, "outside"));
        QVERIFY(QFile::link(target, root.filePath("link.md")));
        QVERIFY(!core::AtomicFile::writeAtomic(root.filePath("link.md"), "new").success);
        QVERIFY(QFile::link(outside.path(), root.filePath("parent")));
        QVERIFY(!core::AtomicFile::writeAtomic(root.filePath("parent/target.md"), "new").success);
        QCOMPARE(readFile(target), QByteArray("outside"));
    }
    void checksNativeFailures_data() {
        QTest::addColumn<int>("failure");
        QTest::newRow("directory-fsync") << 1;
        QTest::newRow("close") << 2;
        QTest::newRow("write-zero") << 3;
    }
    void checksNativeFailures() {
        QFETCH(int, failure);
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        QVERIFY(writeFile(target, "old"));
        failDirectorySync = failure == 1;
        failClose = failure == 2;
        zeroWrite = failure == 3;
        auto result = core::AtomicFile::writeAtomic(target, "new");
        QVERIFY(!result.success);
        QVERIFY(!result.error_message.isEmpty());
        result = core::AtomicFile::writeAtomic(target, "new");
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(target), QByteArray("new"));
    }
    void publishedFailureRemainsRecoverable_data() {
        QTest::addColumn<bool>("directory_sync");
        QTest::newRow("directory-fsync-after-publication") << true;
        QTest::newRow("close-after-publication") << false;
    }
    void publishedFailureRemainsRecoverable() {
        QFETCH(bool, directory_sync);
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "external"));
        afterPublication = [&] { if (directory_sync) failDirectorySync = true; else failClose = true; };
        const auto failed = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, {});
        QVERIFY(!failed.success);
        QVERIFY(!failed.error_message.isEmpty());
        QCOMPARE(readFile(target), QByteArray("replacement"));
        const auto result = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(target), QByteArray("replacement"));
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), QByteArray("external"));
        QCOMPARE(QDir(recovery).entryList({"*.md"}, QDir::Files).size(), 1);
        QVERIFY(core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, {}).success);
    }
    void unsupportedPublicationFailsClosed() {
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "external"));
        unsupportedRename = true;
        unsupportedLink = true;
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, {});
        unsupportedRename = false;
        unsupportedLink = false;
        QVERIFY(!result.success);
        QVERIFY(result.error_message.contains("hard links", Qt::CaseInsensitive));
        QCOMPARE(readFile(target), QByteArray("external"));
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), QByteArray("replacement"));
    }
    void overwritePublicationWithoutRenameFlags_data() {
        QTest::addColumn<int>("failure");
        QTest::newRow("fuse-einval") << EINVAL;
        QTest::newRow("unsupported") << EOPNOTSUPP;
        QTest::newRow("no-syscall") << ENOSYS;
    }
    void overwritePublicationWithoutRenameFlags() {
        QFETCH(int, failure);
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "external"));
        QVERIFY(::chmod(QFile::encodeName(target), 0640) == 0);
        const int external_fd = ::open(QFile::encodeName(target), O_WRONLY);
        QVERIFY(external_fd >= 0);
        unsupportedRename = true;
        unsupportedRenameError = failure;
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, digest("stale"));
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(target), QByteArray("replacement"));
        QVERIFY(!result.preserved_path.isEmpty());
        QCOMPARE(readFile(result.preserved_path), QByteArray("external"));
        struct stat published_stat{};
        QVERIFY(::stat(QFile::encodeName(target), &published_stat) == 0);
        QCOMPARE(published_stat.st_mode & 0777, mode_t(0640));
        QCOMPARE(published_stat.st_nlink, nlink_t(1));
        QCOMPARE(::write(external_fd, "late", 4), ssize_t(4));
        QCOMPARE(::close(external_fd), 0);
        QCOMPARE(readFile(target), QByteArray("replacement"));
        QCOMPARE(readFile(result.preserved_path), QByteArray("laternal"));
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), QByteArray("laternal"));
        QVERIFY2(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success, "Replay must succeed without rename flags");
    }
    void overwriteFallbackSurvivesCrash_data() {
        QTest::addColumn<int>("phase");
        QTest::newRow("before-link") << 1;
        QTest::newRow("after-link-before-rename") << 2;
        QTest::newRow("after-rename-before-normalize") << 3;
        QTest::newRow("after-normalize") << 4;
    }
    void overwriteFallbackSurvivesCrash() {
        QFETCH(int, phase);
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "external-before-crash"));
        QProcess child;
        child.start(QCoreApplication::applicationFilePath(), {"--crash-replace", root.path(), QString::number(phase)});
        QVERIFY(child.waitForFinished(30000));
        QCOMPARE(child.exitCode(), 70 + phase);
        if (phase >= 3) {
            QCOMPARE(readFile(target), QByteArray("replacement"));
            QVERIFY(writeFile(target, "newer-external"));
        } else {
            QCOMPARE(readFile(target), QByteArray("external-before-crash"));
        }
        unsupportedRename = true;
        unsupportedRenameError = EINVAL;
        const auto recovered = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(recovered.success, qPrintable(recovered.error_message));
        QVERIFY(QDir(recovery + "/.pending").entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        if (phase >= 3) {
            QCOMPARE(readFile(target), QByteArray("newer-external"));
            QCOMPARE(readFile(retained.first()), QByteArray("external-before-crash"));
            QVERIFY(!recovered.preserved_path.isEmpty());
            QCOMPARE(readFile(recovered.preserved_path), QByteArray("external-before-crash"));
        } else {
            QCOMPARE(readFile(target), QByteArray("external-before-crash"));
            struct stat target_stat{};
            QVERIFY(::stat(QFile::encodeName(target), &target_stat) == 0);
            QCOMPARE(target_stat.st_nlink, nlink_t(1));
            QCOMPARE(readFile(retained.first()), QByteArray("replacement"));
            QVERIFY(QDir(recovery).entryList({"*.md"}, QDir::Files).isEmpty());
        }
    }
    void overwriteFallbackRejectsNonregularSubstitution_data() {
        QTest::addColumn<bool>("directory");
        QTest::newRow("late-symlink") << false;
        QTest::newRow("late-directory") << true;
    }
    void overwriteFallbackRejectsNonregularSubstitution() {
        QFETCH(bool, directory);
        QTemporaryDir root, outside;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        const auto untouched = outside.filePath("untouched.md");
        QVERIFY(writeFile(target, "baseline"));
        QVERIFY(writeFile(untouched, "outside"));
        unsupportedRename = true;
        unsupportedRenameError = EINVAL;
        beforePublication = [&] {
            QVERIFY(QFile::remove(target));
            if (directory) {
                QVERIFY(QDir().mkdir(target));
                QVERIFY(writeFile(target + "/nested.md", "directory-entry"));
            } else {
                QVERIFY(QFile::link(untouched, target));
            }
        };
        const auto failed = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, digest("baseline"));
        QVERIFY(!failed.success);
        QCOMPARE(readFile(untouched), QByteArray("outside"));
        if (directory) {
            QVERIFY(QFileInfo(target).isDir());
            QCOMPARE(readFile(target + "/nested.md"), QByteArray("directory-entry"));
        } else {
            QVERIFY(QFileInfo(target).isSymLink());
        }
        QVERIFY2(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success, "Recovery must succeed after rejected substitution");
        QCOMPARE(readFile(untouched), QByteArray("outside"));
    }
    void metadataAndArchiveWithoutRenameFlags_data() {
        QTest::addColumn<int>("failure");
        QTest::newRow("fuse-einval") << EINVAL;
        QTest::newRow("unsupported") << EOPNOTSUPP;
        QTest::newRow("no-syscall") << ENOSYS;
    }
    void metadataAndArchiveWithoutRenameFlags() {
        QFETCH(int, failure);
        QTemporaryDir root, outside;
        const auto recovery = root.filePath("recovery");
        const auto source = root.filePath("note.md");
        const auto renamed = root.filePath("nested/renamed.md");
        const auto colliding = root.filePath("existing.md");
        QVERIFY(writeFile(source, "baseline"));
        QVERIFY(writeFile(colliding, "other"));
        const int writer = ::open(QFile::encodeName(source), O_WRONLY);
        QVERIFY(writer >= 0);
        unsupportedRename = true;
        unsupportedRenameError = failure;

        // Racing collision on movePreserving must keep both files untouched.
        beforePublication = [&] { QVERIFY(writeFile(root.filePath("raced.md"), "raced-other")); };
        const auto collided = core::AtomicFile::movePreserving(source, root.filePath("raced.md"), root.path(), recovery);
        QVERIFY(!collided.success);
        QCOMPARE(readFile(source), QByteArray("baseline"));
        QCOMPARE(readFile(root.filePath("raced.md")), QByteArray("raced-other"));

        // Successful movePreserving retains open-FD writes.
        const auto moved = core::AtomicFile::movePreserving(source, renamed, root.path(), recovery);
        QVERIFY2(moved.success, qPrintable(moved.error_message));
        QVERIFY(!QFileInfo::exists(source));
        QCOMPARE(readFile(renamed), QByteArray("baseline"));
        QCOMPARE(::write(writer, "late", 4), ssize_t(4));
        QCOMPARE(::close(writer), 0);
        QCOMPARE(readFile(renamed), QByteArray("lateline"));

        // Late symlink substitution on removePreserving must never follow outside target.
        const auto external = outside.filePath("outside.md");
        const auto victim = root.filePath("victim.md");
        QVERIFY(writeFile(external, "outside"));
        QVERIFY(writeFile(victim, "victim"));
        beforePublication = [&] {
            QVERIFY(QFile::remove(victim));
            QVERIFY(QFile::link(external, victim));
        };
        const auto symlink_removed = core::AtomicFile::removePreserving(victim, root.path(), recovery);
        QVERIFY(!symlink_removed.success);
        QCOMPARE(readFile(external), QByteArray("outside"));
        QVERIFY(QFileInfo(symlink_removed.preserved_path + "/data").isSymLink());

        // Normal removePreserving and recovery archive without rename flags.
        const auto removed = core::AtomicFile::removePreserving(renamed, root.path(), recovery);
        QVERIFY2(removed.success, qPrintable(removed.error_message));
        QVERIFY(!QFileInfo::exists(renamed));
        QCOMPARE(readFile(removed.preserved_path), QByteArray("lateline"));

        const auto bundle = outside.filePath("bundle");
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, bundle);
        QVERIFY2(review.success, qPrintable(review.error_message));
        const auto archived = core::AtomicFile::archiveReviewed(root.path(), recovery, bundle, review.revision);
        QVERIFY2(archived.success, qPrintable(archived.error_message));
        QVERIFY(!QFileInfo::exists(recovery + "/.archive"));
        QCOMPARE(core::AtomicFile::retainedInventory(root.path(), recovery).transaction_count, quint64(0));
        QVERIFY(!retainedFiles(bundle).isEmpty());
        QVERIFY2(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success, "Post-archive replay must succeed");
    }
    void noopStillChecksDirectoryDurability() {
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "same"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(target, "same", recovery, {}).success);
        failDirectorySync = true;
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "same", recovery, {});
        QVERIFY(!result.success);
        QCOMPARE(readFile(target), QByteArray("same"));
    }
    void concurrentReplayWaitsForLiveWriter() {
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "baseline"));
        QProcess reader;
        beforePublication = [&] {
            reader.start(QCoreApplication::applicationFilePath(), {"--recover", root.path()});
            QVERIFY(reader.waitForReadyRead(30000));
            QCOMPARE(reader.readAllStandardOutput(), QByteArray("ready"));
            QVERIFY(!reader.waitForFinished(50));
        };
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, digest("baseline"));
        QVERIFY2(result.success, qPrintable(result.error_message));
        QVERIFY(reader.waitForFinished(30000));
        QCOMPARE(reader.exitCode(), 0);
        QCOMPARE(retainedFiles(recovery + "/.retained").size(), 1);
        QCOMPARE(readFile(target), QByteArray("replacement"));
    }
    void nonregularPublicationRaceDoesNotPoisonReplay_data() {
        QTest::addColumn<bool>("directory");
        QTest::newRow("late-symlink") << false;
        QTest::newRow("late-directory") << true;
    }
    void nonregularPublicationRaceDoesNotPoisonReplay() {
        QFETCH(bool, directory);
        QTemporaryDir root, outside;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        const auto untouched = outside.filePath("untouched.md");
        QVERIFY(writeFile(target, "baseline"));
        QVERIFY(writeFile(untouched, "outside"));
        beforePublication = [&] {
            QVERIFY(QFile::remove(target));
            if (directory) {
                QVERIFY(QDir().mkdir(target));
                QVERIFY(writeFile(target + "/nested.md", "directory-entry"));
            } else {
                QVERIFY(QFile::link(untouched, target));
            }
        };
        const auto failed = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, digest("baseline"));
        QVERIFY(!failed.success);
        QVERIFY(!failed.preserved_path.isEmpty());
        QCOMPARE(readFile(target), QByteArray("replacement"));
        QCOMPARE(readFile(untouched), QByteArray("outside"));
        const auto quarantined = failed.preserved_path + "/data";
        if (directory) QCOMPARE(readFile(quarantined + "/nested.md"), QByteArray("directory-entry"));
        else QVERIFY(QFileInfo(quarantined).isSymLink());
        const auto replayed = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(replayed.success, qPrintable(replayed.error_message));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(target, "next", recovery, digest("replacement")).success);
        QCOMPARE(readFile(untouched), QByteArray("outside"));
    }
    void crashReplaySurvivesMovedParent_data() {
        QTest::addColumn<bool>("remove");
        QTest::newRow("parent-moved") << false;
        QTest::newRow("parent-deleted") << true;
    }
    void crashReplaySurvivesMovedParent() {
        QFETCH(bool, remove);
        QTemporaryDir root;
        QVERIFY(QDir().mkdir(root.filePath("nested")));
        const auto target = root.filePath("nested/note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "external-before-crash"));
        QProcess process;
        process.start(QCoreApplication::applicationFilePath(), {"--crash-nested", root.path()});
        QVERIFY(process.waitForFinished(30000));
        QCOMPARE(process.exitCode(), 72);
        if (remove) QVERIFY(QDir(root.filePath("nested")).removeRecursively());
        else QVERIFY(QDir().rename(root.filePath("nested"), root.filePath("moved")));
        const auto result = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(result.success, qPrintable(result.error_message));
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), QByteArray("external-before-crash"));
        if (!remove) QCOMPARE(readFile(root.filePath("moved/note.md")), QByteArray("replacement"));
    }
    void publicationPreservesActualPermissions_data() {
        QTest::addColumn<bool>("late_private");
        QTest::newRow("existing-0640") << false;
        QTest::newRow("late-private-0600") << true;
    }
    void publicationPreservesActualPermissions() {
        QFETCH(bool, late_private);
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        QVERIFY(writeFile(target, "baseline"));
        QVERIFY(::chmod(QFile::encodeName(target), 0640) == 0);
        if (late_private) beforePublication = [&] { QVERIFY(::chmod(QFile::encodeName(target), 0600) == 0); };
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "replacement", root.filePath("recovery"), digest("baseline"));
        QVERIFY2(result.success, qPrintable(result.error_message));
        struct stat status{};
        QVERIFY(::stat(QFile::encodeName(target), &status) == 0);
        QCOMPARE(status.st_mode & 0777, late_private ? mode_t(0600) : mode_t(0640));
    }
    void restartQuarantinesLateNonregularEntry_data() {
        QTest::addColumn<bool>("directory");
        QTest::newRow("symlink-after-exchange-crash") << false;
        QTest::newRow("directory-after-exchange-crash") << true;
    }
    void restartQuarantinesLateNonregularEntry() {
        QFETCH(bool, directory);
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "baseline"));
        QVERIFY(writeFile(root.filePath("untouched.md"), "outside"));
        QProcess process;
        process.start(QCoreApplication::applicationFilePath(), {"--crash-nonregular", root.path(), directory ? "directory" : "symlink"});
        QVERIFY(process.waitForFinished(30000));
        QCOMPARE(process.exitCode(), 72);
        const auto result = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(target), QByteArray("replacement"));
        QCOMPARE(readFile(root.filePath("untouched.md")), QByteArray("outside"));
        QVERIFY(!result.preserved_path.isEmpty());
        if (directory) QCOMPARE(readFile(result.preserved_path + "/data/nested.md"), QByteArray("directory-entry"));
        else QVERIFY(QFileInfo(result.preserved_path + "/data").isSymLink());
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
    }
    void publicationRacePreservesActualInode() {
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "baseline"));
        beforePublication = [&] { QVERIFY(writeFile(target, "changed-at-publication")); };
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, digest("baseline"));
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(target), QByteArray("replacement"));
        QVERIFY(!result.preserved_path.isEmpty());
        QCOMPARE(readFile(result.preserved_path), QByteArray("changed-at-publication"));
        struct stat permissions{};
        QVERIFY(::stat(QFile::encodeName(recovery), &permissions) == 0);
        QCOMPARE(permissions.st_mode & 0777, mode_t(0700));
    }
    void missingDestinationAppearsBeforePublication() {
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        beforePublication = [&] { QVERIFY(writeFile(target, "late-external")); };
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, {});
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(target), QByteArray("replacement"));
        QCOMPARE(readFile(result.preserved_path), QByteArray("late-external"));
    }
    void restoreDoesNotReplaceLateDestination() {
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        beforePublication = [&] { QVERIFY(writeFile(target, "late-external")); };
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "restored-snapshot", recovery, {}, false);
        QVERIFY(!result.success);
        QVERIFY(!result.error_message.isEmpty());
        QCOMPARE(readFile(target), QByteArray("late-external"));
        bool retained_snapshot = false;
        for (const auto &path : retainedFiles(recovery))
            retained_snapshot |= readFile(path) == QByteArray("restored-snapshot");
        QVERIFY(retained_snapshot);
    }
    void displacedHardlinkKeepsOutsideBytesAndPermissions() {
        QTemporaryDir root, outside;
        const auto target = root.filePath("note.md");
        const auto linked = outside.filePath("linked.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "baseline"));
        QVERIFY(::chmod(QFile::encodeName(target), 0640) == 0);
        QVERIFY(::link(QFile::encodeName(target), QFile::encodeName(linked)) == 0);
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, {});
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(target), QByteArray("replacement"));
        QCOMPARE(readFile(linked), QByteArray("baseline"));
        struct stat linked_status{}, recovery_status{}, target_status{};
        QVERIFY(::stat(QFile::encodeName(linked), &linked_status) == 0);
        QVERIFY(::stat(QFile::encodeName(recovery), &recovery_status) == 0);
        QVERIFY(::stat(QFile::encodeName(target), &target_status) == 0);
        QCOMPARE(linked_status.st_mode & 0777, mode_t(0640));
        QCOMPARE(target_status.st_mode & 0777, mode_t(0640));
        QCOMPARE(recovery_status.st_mode & 0777, mode_t(0700));
    }
    void baselineInodeSurvivesLaterOpenDescriptorWrite() {
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "baseline"));
        const int external = ::open(QFile::encodeName(target), O_WRONLY);
        QVERIFY(external >= 0);
        const auto result = core::AtomicFile::writeAtomicPreserving(target, "replacement", recovery, digest("baseline"));
        QVERIFY2(result.success, qPrintable(result.error_message));
        QVERIFY(result.preserved_path.isEmpty());
        QCOMPARE(::write(external, "late", 4), ssize_t(4));
        QCOMPARE(::close(external), 0);
        QCOMPARE(readFile(target), QByteArray("replacement"));
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), QByteArray("lateline"));
    }
    void recoverableRenameKeepsInodeAndPermissions() {
        QTemporaryDir root;
        const auto source = root.filePath("note.md");
        const auto destination = root.filePath("nested/renamed.md");
        QVERIFY(writeFile(source, "baseline"));
        QVERIFY(::chmod(QFile::encodeName(source), 0640) == 0);
        const int writer = ::open(QFile::encodeName(source), O_WRONLY);
        QVERIFY(writer >= 0);
        const auto result = core::AtomicFile::movePreserving(source, destination, root.path(), root.filePath("recovery"));
        QVERIFY2(result.success, qPrintable(result.error_message));
        QVERIFY(!QFileInfo::exists(source));
        QCOMPARE(readFile(destination), QByteArray("baseline"));
        QCOMPARE(::write(writer, "late", 4), ssize_t(4));
        QCOMPARE(::close(writer), 0);
        QCOMPARE(readFile(destination), QByteArray("lateline"));
        QCOMPARE(readFile(result.preserved_path), QByteArray("lateline"));
        struct stat status{};
        QVERIFY(::stat(QFile::encodeName(destination), &status) == 0);
        QCOMPARE(status.st_mode & 0777, mode_t(0640));
        QVERIFY(core::AtomicFile::movePreserving(source, destination, root.path(), root.filePath("recovery")).success);
    }
    void recoverableRemoveRetainsLateDescriptorWrites() {
        QTemporaryDir root;
        const auto source = root.filePath("note.md");
        QVERIFY(writeFile(source, "baseline"));
        const int writer = ::open(QFile::encodeName(source), O_WRONLY);
        QVERIFY(writer >= 0);
        const auto result = core::AtomicFile::removePreserving(source, root.path(), root.filePath("recovery"));
        QVERIFY2(result.success, qPrintable(result.error_message));
        QVERIFY(!QFileInfo::exists(source));
        QCOMPARE(::write(writer, "late", 4), ssize_t(4));
        QCOMPARE(::close(writer), 0);
        QCOMPARE(readFile(result.preserved_path), QByteArray("lateline"));
        QVERIFY(core::AtomicFile::removePreserving(source, root.path(), root.filePath("recovery")).success);
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), root.filePath("recovery")).success);
        QCOMPARE(readFile(result.preserved_path), QByteArray("lateline"));
    }
    void retainedInventoryDeduplicatesInodesWithoutFollowingLinks() {
        QTemporaryDir root, outside;
        const auto recovery = root.filePath("recovery");
        const auto source = root.filePath("note.md");
        QVERIFY(writeFile(source, "retained-bytes"));
        const auto removed = core::AtomicFile::removePreserving(source, root.path(), recovery);
        QVERIFY2(removed.success, qPrintable(removed.error_message));
        const auto transactions = QDir(recovery + "/.retained").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(transactions.size(), 1);
        const auto transaction = recovery + "/.retained/" + transactions.first();
        QVERIFY(writeFile(outside.filePath("secret"), QByteArray(10000, 'x')));
        QVERIFY(QFile::link(outside.path(), transaction + "/outside"));
        QVERIFY(::chmod(QFile::encodeName(recovery + "/.retained"), 0500) == 0);
        const auto inventory = core::AtomicFile::retainedInventory(root.path(), recovery);
        QVERIFY2(inventory.success, qPrintable(inventory.error_message));
        QCOMPARE(inventory.transaction_count, quint64(1));
        QCOMPARE(inventory.file_count, quint64(2)); // One manifest plus data/original sharing an inode.
        QCOMPARE(inventory.logical_bytes, quint64(QByteArray("retained-bytes").size() + QFileInfo(transaction + "/manifest.json").size()));
        struct stat retained_status{};
        QVERIFY(::stat(QFile::encodeName(recovery + "/.retained"), &retained_status) == 0);
        QCOMPARE(retained_status.st_mode & 0777, mode_t(0500));
        QVERIFY(::chmod(QFile::encodeName(recovery + "/.retained"), 0700) == 0);
        QCOMPARE(readFile(removed.preserved_path), QByteArray("retained-bytes"));
        QVERIFY(!core::AtomicFile::retainedInventory(outside.path(), recovery).success);
        QVERIFY(QFile::link(outside.path(), root.filePath("linked-recovery")));
        QVERIFY(!core::AtomicFile::retainedInventory(root.path(), root.filePath("linked-recovery")).success);
    }
    void missingInventoryDoesNotCreateRecoveryFiles() {
        QTemporaryDir root;
        const auto recovery = root.filePath("missing/recovery");
        const auto inventory = core::AtomicFile::retainedInventory(root.path(), recovery);
        QVERIFY2(inventory.success, qPrintable(inventory.error_message));
        QCOMPARE(inventory.file_count, quint64(0));
        QCOMPARE(inventory.logical_bytes, quint64(0));
        QVERIFY(!QFileInfo::exists(root.filePath("missing")));
    }
    void fileMetadataRefusesCollisionsAndEscapes() {
        QTemporaryDir root, outside;
        const auto source = root.filePath("note.md");
        const auto destination = root.filePath("exists.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(source, "local"));
        QVERIFY(writeFile(destination, "other"));
        QVERIFY(!core::AtomicFile::movePreserving(source, destination, root.path(), recovery).success);
        QVERIFY(!core::AtomicFile::movePreserving(source, outside.filePath("note.md"), root.path(), recovery).success);
        QVERIFY(!core::AtomicFile::removePreserving(source, outside.path(), recovery).success);
        QVERIFY(QFile::link(outside.path(), root.filePath("link")));
        QVERIFY(!core::AtomicFile::movePreserving(source, root.filePath("link/note.md"), root.path(), recovery).success);
        QVERIFY(!core::AtomicFile::removePreserving(root.filePath("link"), root.path(), recovery).success);
        QCOMPARE(readFile(source), QByteArray("local"));
        QCOMPARE(readFile(destination), QByteArray("other"));
        QVERIFY(!QFileInfo::exists(outside.filePath("note.md")));
    }
    void lateRenameCollisionLeavesBothFiles() {
        QTemporaryDir root;
        const auto source = root.filePath("note.md");
        const auto destination = root.filePath("renamed.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(source, "local"));
        beforePublication = [&] { QVERIFY(writeFile(destination, "late-other")); };
        const auto result = core::AtomicFile::movePreserving(source, destination, root.path(), recovery);
        QVERIFY(!result.success);
        QCOMPARE(readFile(source), QByteArray("local"));
        QCOMPARE(readFile(destination), QByteArray("late-other"));
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        QCOMPARE(readFile(destination), QByteArray("late-other"));
    }
    void lateRemoveSubstitutionRetainsBothInodes() {
        QTemporaryDir root;
        const auto source = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(source, "baseline"));
        const int writer = ::open(QFile::encodeName(source), O_WRONLY);
        QVERIFY(writer >= 0);
        beforePublication = [&] {
            QVERIFY(QFile::remove(source));
            QVERIFY(writeFile(source, "replacement"));
        };
        const auto result = core::AtomicFile::removePreserving(source, root.path(), recovery);
        QVERIFY(!result.success);
        QCOMPARE(readFile(result.preserved_path), QByteArray("replacement"));
        QCOMPARE(::write(writer, "late", 4), ssize_t(4));
        QCOMPARE(::close(writer), 0);
        const QStringList transactions = QDir(recovery + "/.retained").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(transactions.size(), 1);
        QCOMPARE(readFile(recovery + "/.retained/" + transactions.first() + "/original"), QByteArray("lateline"));
    }
    void metadataLateSymlinkNeverFollowsOutsideFile_data() {
        QTest::addColumn<bool>("remove");
        QTest::newRow("rename") << false;
        QTest::newRow("delete") << true;
    }
    void metadataLateSymlinkNeverFollowsOutsideFile() {
        QFETCH(bool, remove);
        QTemporaryDir root, outside;
        const auto source = root.filePath("note.md");
        const auto destination = root.filePath("renamed.md");
        const auto external = outside.filePath("outside.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(source, "original"));
        QVERIFY(writeFile(external, "outside"));
        beforePublication = [&] {
            QVERIFY(QFile::remove(source));
            QVERIFY(QFile::link(external, source));
        };
        const auto result = remove
            ? core::AtomicFile::removePreserving(source, root.path(), recovery)
            : core::AtomicFile::movePreserving(source, destination, root.path(), recovery);
        QVERIFY(!result.success);
        QCOMPARE(readFile(external), QByteArray("outside"));
        if (remove) QVERIFY(QFileInfo(result.preserved_path + "/data").isSymLink());
        else QVERIFY(QFileInfo(destination).isSymLink());
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        QCOMPARE(readFile(external), QByteArray("outside"));
    }
    void metadataCrashReplay_data() {
        QTest::addColumn<bool>("remove");
        QTest::addColumn<int>("phase");
        QTest::newRow("rename-before") << false << 1;
        QTest::newRow("rename-after") << false << 2;
        QTest::newRow("delete-before") << true << 1;
        QTest::newRow("delete-after") << true << 2;
    }
    void metadataCrashReplay() {
        QFETCH(bool, remove);
        QFETCH(int, phase);
        QTemporaryDir root;
        const auto source = root.filePath("note.md");
        const auto destination = root.filePath("renamed.md");
        const auto recovery = root.filePath("recovery");
        const QByteArray original = QByteArray::fromHex("efbbbf") + "raw\r\nline\r\n";
        QVERIFY(writeFile(source, original));
        QProcess process;
        process.start(QCoreApplication::applicationFilePath(), {"--crash-metadata", root.path(),
                      remove ? "delete" : "rename", QString::number(phase)});
        QVERIFY(process.waitForFinished(30000));
        QCOMPARE(process.exitCode(), phase == 1 ? 71 : 72);
        QCOMPARE(QFileInfo::exists(source), phase == 1);
        if (phase == 1) QCOMPARE(readFile(source), original);
        if (!remove) {
            QVERIFY(QFileInfo::exists(source) || QFileInfo::exists(destination));
            if (phase == 2) QCOMPARE(readFile(destination), original);
        }
        QVERIFY(writeFile(source, "newer"));
        const auto result = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(source), QByteArray("newer"));
        if (!remove && phase == 2) QCOMPARE(readFile(destination), original);
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        QVERIFY(QDir(recovery + "/.pending").entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
        const auto directories = QDir(recovery + "/.retained").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(directories.size(), 1);
        const QString backup = recovery + "/.retained/" + directories.first() + (remove && phase == 1 ? "/original" : "/data");
        // Before publication the source is still a hardlink, so the external write also reaches its retained inode.
        QCOMPARE(readFile(backup), phase == 1 ? QByteArray("newer") : original);
    }
    void metadataPublicationChecksDurability_data() {
        QTest::addColumn<bool>("remove");
        QTest::newRow("rename") << false;
        QTest::newRow("delete") << true;
    }
    void metadataPublicationChecksDurability() {
        QFETCH(bool, remove);
        QTemporaryDir root;
        const auto source = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(source, "retained"));
        afterPublication = [] { failDirectorySync = true; };
        const auto result = remove
            ? core::AtomicFile::removePreserving(source, root.path(), recovery)
            : core::AtomicFile::movePreserving(source, root.filePath("renamed.md"), root.path(), recovery);
        QVERIFY(!result.success);
        QVERIFY(!result.error_message.isEmpty());
        const auto retried = remove
            ? core::AtomicFile::removePreserving(source, root.path(), recovery)
            : core::AtomicFile::movePreserving(source, root.filePath("renamed.md"), root.path(), recovery);
        QVERIFY2(retried.success, qPrintable(retried.error_message));
        QVERIFY(QDir(recovery + "/.pending").entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), QByteArray("retained"));
    }
    void restartRetainsPendingWithoutOverwritingNewerFile_data() {
        QTest::addColumn<int>("phase");
        QTest::newRow("before-publication") << 1;
        QTest::newRow("after-publication") << 2;
    }
    void restartRetainsPendingWithoutOverwritingNewerFile() {
        QFETCH(int, phase);
        QTemporaryDir root;
        const auto target = root.filePath("note.md");
        const auto recovery = root.filePath("recovery");
        QVERIFY(writeFile(target, "external-before-crash"));
        QProcess process;
        process.start(QCoreApplication::applicationFilePath(), {"--crash", root.path(), QString::number(phase)});
        QVERIFY(process.waitForFinished(30000));
        QCOMPARE(process.exitCode(), phase == 1 ? 71 : 72);
        QVERIFY(writeFile(target, "newer-external"));
        const auto result = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(target), QByteArray("newer-external"));
        const auto retained = retainedFiles(recovery + "/.retained");
        QCOMPARE(retained.size(), 1);
        QCOMPARE(readFile(retained.first()), phase == 1 ? QByteArray("replacement") : QByteArray("external-before-crash"));
        QVERIFY(QDir(recovery + "/.pending").entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
        QVERIFY(core::AtomicFile::recoverPendingWrites(root.path(), recovery).success);
        QCOMPARE(retainedFiles(recovery + "/.retained").size(), 1);
    }
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().size() == 4 && app.arguments().at(1) == "--crash-replace") {
        unsupportedRename = true;
        unsupportedRenameError = EINVAL;
        crashReplacePhase = app.arguments().at(3).toInt();
        const auto root = app.arguments().at(2);
        return core::AtomicFile::writeAtomicPreserving(root + "/note.md", "replacement", root + "/recovery", {}).success ? 90 : 91;
    }
    if (app.arguments().size() == 4 && app.arguments().at(1) == "--crash-link") {
        unsupportedRename = true;
        unsupportedRenameError = EINVAL;
        crashPublication = app.arguments().at(3).toInt();
        const auto root = app.arguments().at(2);
        return core::AtomicFile::writeAtomicPreserving(root + "/image.png", "candidate", root + "/recovery", {}, false).success ? 90 : 91;
    }
    if (app.arguments().size() == 5 && app.arguments().at(1) == "--crash-archive") {
        const QString root = app.arguments().at(2), bundle = app.arguments().at(3);
        const auto review = core::AtomicFile::reviewArchive(root, root + "/recovery", bundle);
        if (!review.success) return 94;
        archiveCrashPhase = app.arguments().at(4).toInt();
        archiveCrashRecovery = root + "/recovery";
        return core::AtomicFile::archiveReviewed(root, root + "/recovery", bundle, review.revision).success ? 90 : 91;
    }
    if (app.arguments().size() == 5 && app.arguments().at(1) == "--crash-metadata") {
        const QString root = app.arguments().at(2);
        crashPublication = app.arguments().at(4).toInt();
        const auto result = app.arguments().at(3) == "delete"
            ? core::AtomicFile::removePreserving(root + "/note.md", root, root + "/recovery")
            : core::AtomicFile::movePreserving(root + "/note.md", root + "/renamed.md", root, root + "/recovery");
        return result.success ? 90 : 91;
    }
    if (app.arguments().size() == 4 && app.arguments().at(1) == "--crash-nonregular") {
        const QString root = app.arguments().at(2);
        const bool directory = app.arguments().at(3) == "directory";
        const auto target = root + "/note.md";
        crashPublication = 2;
        beforePublication = [&] {
            if (!QFile::remove(target)) std::_Exit(94);
            if (directory) {
                if (!QDir().mkdir(target) || !writeFile(target + "/nested.md", "directory-entry")) std::_Exit(95);
            } else if (!QFile::link(root + "/untouched.md", target)) std::_Exit(96);
        };
        return core::AtomicFile::writeAtomicPreserving(target, "replacement", root + "/recovery", {}).success ? 90 : 91;
    }
    if (app.arguments().size() == 3 && app.arguments().at(1) == "--crash-nested") {
        const QString root = app.arguments().at(2);
        crashPublication = 2;
        return core::AtomicFile::writeAtomicPreserving(root + "/nested/note.md", "replacement", root + "/recovery", {}).success ? 90 : 91;
    }
    if (app.arguments().size() == 3 && app.arguments().at(1) == "--recover") {
        const QString root = app.arguments().at(2);
        if (::write(STDOUT_FILENO, "ready", 5) != 5) return 92;
        return core::AtomicFile::recoverPendingWrites(root, root + "/recovery").success ? 0 : 93;
    }
    if (app.arguments().size() == 4 && app.arguments().at(1) == "--crash") {
        const QString root = app.arguments().at(2);
        crashPublication = app.arguments().at(3).toInt();
        const auto result = core::AtomicFile::writeAtomicPreserving(root + "/note.md", "replacement", root + "/recovery", {});
        return result.success ? 90 : 91;
    }
    TestAtomicFile test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_atomic_file.moc"
