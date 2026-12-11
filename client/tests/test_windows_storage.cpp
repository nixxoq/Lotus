#include "core/app_paths.hpp"
#include "core/atomic_file.hpp"
#include "core/vault.hpp"
#include "core/windows_file.hpp"
#include "sync/attachment_sync.hpp"
#include "sync/credential_store.hpp"
#include "sync/http_transport.hpp"
#include "sync/uri_handler_windows.hpp"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <future>

namespace {
using namespace core::winfile;

bool writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return false;
    return file.write(bytes) == bytes.size() && file.flush();
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

QJsonObject identity(const Info &info) {
    return {{"volume", QString::number(info.volume)}, {"file", QString::fromLatin1(info.id.toHex())}};
}
}

class TestWindowsStorage : public QObject {
    Q_OBJECT
private slots:
    void localVaultRejectsUnsafeNamesAndLegacyMetadata() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVERIFY(writeFile(root.filePath(QStringLiteral("note.md")), "ordinary"));
        QVERIFY(QDir().mkpath(root.filePath(QStringLiteral("assets/.kb"))));
        QVERIFY(writeFile(root.filePath(QStringLiteral("assets/.kb/private.bin")), "private"));
        core::Vault vault(root.path());
        QVERIFY(vault.isOpen());
        QString error;
        QVERIFY2(vault.checkLegacyMetadata(&error), qPrintable(error));
        QCOMPARE(vault.scanMarkdownFiles(), QStringList{QStringLiteral("note.md")});
        QVERIFY(vault.scanAttachmentFiles().isEmpty());
        for (const auto &name : {"../note.md", "assets/.KB/private.bin", "note.md:private", "CON.txt", "name.", "name "})
            QVERIFY2(!vault.resolvePath(QString::fromLatin1(name), nullptr, &error), name);
        QVERIFY(QDir().mkpath(root.filePath(QStringLiteral(".KB"))));
        QVERIFY(!vault.checkLegacyMetadata(&error));
        QVERIFY(error.contains(u".kb"));
        QVERIFY(!QFileInfo::exists(root.filePath(QStringLiteral(".lotus"))));
    }

    void noReplaceAndRetainedOriginal() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto note = root.filePath(QStringLiteral("note.md"));
        const auto recovery = root.filePath(QStringLiteral(".lotus/recovery"));
        const QByteArray original("\xEF\xBB\xBFold\r\n");
        auto result = core::AtomicFile::writeAtomicPreserving(note, original, recovery, {}, false);
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(note), original);
        result = core::AtomicFile::writeAtomicPreserving(note, "new", recovery, {}, false);
        QVERIFY(!result.success);
        QCOMPARE(readFile(note), original);

        QString error;
        constexpr auto shared = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        auto writer = openRegular(note, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, shared, false, &error);
        QVERIFY2(writer, qPrintable(error));
        result = core::AtomicFile::writeAtomicPreserving(note, "new", recovery, {});
        QVERIFY2(result.success, qPrintable(result.error_message));
        QCOMPARE(readFile(note), QByteArray("new"));
        QCOMPARE(readFile(result.preserved_path), original);
        const auto late = QByteArray("late edit");
        QVERIFY(writeAt(writer.get(), original.size(), late.constData(), DWORD(late.size()), &error));
        QVERIFY(flush(writer.get(), &error));
        QCOMPARE(readFile(result.preserved_path), original + late);
        QCOMPARE(readFile(note), QByteArray("new"));
    }

    void lockedDestinationIsUntouched() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto note = root.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(note, "external"));
        QString error;
        const auto reader = openRegular(note, GENERIC_READ, OPEN_EXISTING, FILE_SHARE_READ, false, &error);
        QVERIFY2(reader, qPrintable(error));
        const auto result = core::AtomicFile::writeAtomicPreserving(note, "replacement", root.filePath(QStringLiteral(".lotus/recovery")), {});
        QVERIFY(!result.success);
        QCOMPARE(readFile(note), QByteArray("external"));
    }

    void caseOnlyRenameUpdatesDirectorySpelling() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QByteArray bytes("\xEF\xBB\xBFHello\r\n");
        QVERIFY(writeFile(root.filePath(QStringLiteral("Note.md")), bytes));
        core::Vault vault(root.path());
        QVERIFY(vault.isOpen());
        QString from, to, error;
        QVERIFY2(vault.resolvePath(QStringLiteral("Note.md"), &from, &error), qPrintable(error));
        QVERIFY2(vault.resolvePath(QStringLiteral("note.md"), &to, &error), qPrintable(error));
        QVERIFY(from != to);
        const auto moved = core::AtomicFile::movePreserving(from, to, root.path(), root.filePath(QStringLiteral(".lotus/recovery")));
        QVERIFY2(moved.success, qPrintable(moved.error_message));
        QCOMPARE(vault.scanMarkdownFiles(), QStringList{QStringLiteral("note.md")});
        QByteArray actual;
        QVERIFY2(vault.readFile(QStringLiteral("note.md"), &actual, &error), qPrintable(error));
        QCOMPARE(actual, bytes);
    }

    void longPathsWorkEndToEnd() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QString rel;
        for (int i = 0; i < 10; ++i) rel += QStringLiteral("segment_%1_with_longer_name/").arg(i);
        rel += QStringLiteral("deep_note.md");
        const auto full = QDir(root.path()).filePath(rel);
        QVERIFY(full.size() > 280);
        const auto recovery = root.filePath(QStringLiteral(".lotus/recovery"));
        const QByteArray content("deep content");
        const auto saved = core::AtomicFile::writeAtomicPreserving(full, content, recovery, {});
        QVERIFY2(saved.success, qPrintable(saved.error_message));
        core::Vault vault(root.path());
        QVERIFY(vault.isOpen());
        QByteArray readBack;
        QString error;
        QVERIFY2(vault.readFile(rel, &readBack, &error), qPrintable(error));
        QCOMPARE(readBack, content);
        const auto dbPath = QDir(root.path()).filePath(rel.left(rel.lastIndexOf(u'/')) + QStringLiteral("/index.sqlite"));
        QVERIFY2(core::AtomicFile::prepareDatabase(dbPath, &error), qPrintable(error));
    }

    void junctionAncestorSubstitutionRejected() {
        QTemporaryDir root, outside;
        QVERIFY(root.isValid() && outside.isValid());
        QVERIFY(writeFile(outside.filePath(QStringLiteral("secret.md")), "outside"));
        const QString junction = root.filePath(QStringLiteral("linked"));
        QProcess mklink;
        mklink.start(QStringLiteral("cmd.exe"), {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
            QDir::toNativeSeparators(junction), QDir::toNativeSeparators(outside.path())});
        QVERIFY(mklink.waitForFinished(5000));
        QCOMPARE(mklink.exitCode(), 0);
        core::Vault vault(root.path());
        QString error;
        QByteArray bytes;
        QVERIFY(!vault.readFile(QStringLiteral("linked/secret.md"), &bytes, &error));
        const auto writeResult = core::AtomicFile::writeAtomicPreserving(
            QDir(junction).filePath(QStringLiteral("secret.md")), "overwrite",
            root.filePath(QStringLiteral(".lotus/recovery")), {});
        QVERIFY(!writeResult.success);
        QCOMPARE(readFile(outside.filePath(QStringLiteral("secret.md"))), QByteArray("outside"));
        QVERIFY(!core::AtomicFile::prepareDatabase(QDir(junction).filePath(QStringLiteral("db.sqlite")), &error));
    }

    void shortDirectoryPrefixSupportedFileAliasRejected() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QString nestedDir = root.filePath(QStringLiteral("very_long_directory_prefix"));
        QVERIFY(QDir().mkpath(nestedDir));
        const auto nativeNested = extendedPath(nestedDir).toStdWString();
        const DWORD needed = GetShortPathNameW(nativeNested.c_str(), nullptr, 0);
        QVERIFY(needed > 0);
        std::wstring shortBuf(needed, L'\0');
        const DWORD copied = GetShortPathNameW(nativeNested.c_str(), shortBuf.data(), needed);
        QVERIFY(copied > 0 && copied < needed);
        shortBuf.resize(copied);
        QString shortVault = QDir::fromNativeSeparators(QString::fromStdWString(shortBuf));
        if (shortVault.startsWith(u"//?/")) shortVault.remove(0, 4);

        const QString notePath = QDir(shortVault).filePath(QStringLiteral("very_long_note_filename.md"));
        const QString recovery = QDir(shortVault).filePath(QStringLiteral(".lotus/recovery"));
        const auto saved = core::AtomicFile::writeAtomicPreserving(notePath, "short-prefix", recovery, {});
        QVERIFY2(saved.success, qPrintable(saved.error_message));

        core::Vault vault(shortVault);
        QVERIFY(vault.isOpen());
        QCOMPARE(vault.relativePath(notePath), QStringLiteral("very_long_note_filename.md"));

        // 8.3 short filename aliases inside an open vault must still be rejected.
        const auto nativeNote = extendedPath(QDir(nestedDir).filePath(QStringLiteral("very_long_note_filename.md"))).toStdWString();
        const DWORD noteNeeded = GetShortPathNameW(nativeNote.c_str(), nullptr, 0);
        if (noteNeeded > 0) {
            std::wstring shortNoteBuf(noteNeeded, L'\0');
            if (GetShortPathNameW(nativeNote.c_str(), shortNoteBuf.data(), noteNeeded) > 0) {
                const QString shortLeaf = QDir::fromNativeSeparators(QString::fromStdWString(shortNoteBuf.c_str())).section(u'/', -1);
                if (shortLeaf.compare(QStringLiteral("very_long_note_filename.md"), Qt::CaseInsensitive) != 0) {
                    QByteArray ignored;
                    QString aliasErr;
                    QVERIFY(!vault.readFile(shortLeaf, &ignored, &aliasErr));
                    QVERIFY(!core::AtomicFile::writeAtomicPreserving(
                        QDir(shortVault).filePath(shortLeaf), "alias-write", recovery, {}).success);
                }
            }
        }
    }

    void faultInjectionInterruptedReplacementAndFlush() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto note = root.filePath(QStringLiteral("note.md"));
        const auto recovery = root.filePath(QStringLiteral(".lotus/recovery"));
        QVERIFY(core::AtomicFile::writeAtomicPreserving(note, "original", recovery, {}, false).success);

        static FaultPoint targetFault = FaultPoint::AfterLinkBeforeReplace;
        const auto resetHook = qScopeGuard([] { setFaultHook(nullptr); });
        setFaultHook([](FaultPoint point, QString *err) -> bool {
            if (point == targetFault) return fail(err, QStringLiteral("injected fault"));
            return true;
        });

        targetFault = FaultPoint::AfterLinkBeforeReplace;
        auto failed = core::AtomicFile::writeAtomicPreserving(note, "candidate", recovery, {});
        QVERIFY(!failed.success);
        QCOMPARE(readFile(note), QByteArray("original"));
        auto recovered = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(recovered.success, qPrintable(recovered.error_message));
        QCOMPARE(readFile(note), QByteArray("original"));

        targetFault = FaultPoint::AfterReplaceBeforeFinish;
        failed = core::AtomicFile::writeAtomicPreserving(note, "committed", recovery, {});
        QVERIFY(!failed.success);
        QCOMPARE(readFile(note), QByteArray("committed"));
        recovered = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(recovered.success, qPrintable(recovered.error_message));
        QCOMPARE(readFile(note), QByteArray("committed"));

        targetFault = FaultPoint::BeforeDirectoryFlush;
        failed = core::AtomicFile::writeAtomicPreserving(note, "flush-fail", recovery, {});
        QVERIFY(!failed.success);
    }

    void sqliteSidecarHardlinkAndUncRejected() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto db = root.filePath(QStringLiteral(".lotus/index.sqlite"));
        const auto wal = db + QStringLiteral("-wal");
        QString error;
        QVERIFY2(core::AtomicFile::prepareDatabase(db, &error), qPrintable(error));
        QVERIFY(writeFile(db, "sqlite"));
        QVERIFY(writeFile(wal, "wal"));
        const auto walHandle = openRegular(wal, FILE_READ_ATTRIBUTES | DELETE, OPEN_EXISTING,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, false, &error);
        QVERIFY2(walHandle, qPrintable(error));
        const auto parent = openParent(root.filePath(QStringLiteral(".lotus/wal-alias")), false, &error);
        QVERIFY2(parent, qPrintable(error));
        QVERIFY2(core::winfile::link(walHandle.get(), parent.parent.get(), QStringLiteral("wal-alias"), &error), qPrintable(error));
        QVERIFY(!core::AtomicFile::prepareDatabase(db, &error));
        QVERIFY(!openDirectory(QStringLiteral("\\\\localhost\\C$\\temp"), false, &error));
    }

    void dpapiAndUriHandlerAndPortablePaths() {
        QTemporaryDir dataDir;
        QVERIFY(dataDir.isValid());
        const auto oldData = qgetenv("LOTUS_DATA_DIR");
        const auto restoreEnv = qScopeGuard([&] {
            if (oldData.isNull()) qunsetenv("LOTUS_DATA_DIR");
            else qputenv("LOTUS_DATA_DIR", oldData);
        });
        qputenv("LOTUS_DATA_DIR", dataDir.path().toUtf8());
        QCOMPARE(core::appDataDirectory(), QDir::cleanPath(dataDir.path()));

        QVERIFY(std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::store(QStringLiteral("https://example.com"), QStringLiteral("v1"),
                QStringLiteral("tok-alice"), QStringLiteral("alice"))
                && lotus_sync::CredentialStore::store(QStringLiteral("https://example.com"), QStringLiteral("v1"),
                QStringLiteral("tok-bob"), QStringLiteral("bob"))
                && lotus_sync::CredentialStore::load(QStringLiteral("https://example.com"), QStringLiteral("v1"),
                QStringLiteral("alice")) == QStringLiteral("tok-alice")
                && lotus_sync::CredentialStore::load(QStringLiteral("https://example.com"), QStringLiteral("v1"),
                QStringLiteral("bob")) == QStringLiteral("tok-bob");
        }).get());

        // Corrupt the stored DPAPI file and verify clean empty fallback.
        const QDir credDir(dataDir.filePath(QStringLiteral("credentials")));
        const auto files = credDir.entryList({QStringLiteral("*.dpapi")}, QDir::Files);
        QCOMPARE(files.size(), 2);
        {
            QFile corrupt(credDir.filePath(files.first()));
            QVERIFY(corrupt.open(QIODevice::WriteOnly | QIODevice::Truncate));
            corrupt.write("corrupted-dpapi");
        }
        const auto loadedAfterCorrupt = std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::load(QStringLiteral("https://example.com"), QStringLiteral("v1"),
                QStringLiteral("alice"));
        }).get();
        const auto bobAfterCorrupt = std::async(std::launch::async, [] {
            return lotus_sync::CredentialStore::load(QStringLiteral("https://example.com"), QStringLiteral("v1"),
                QStringLiteral("bob"));
        }).get();
        QVERIFY(loadedAfterCorrupt.isEmpty() || bobAfterCorrupt.isEmpty());

        const QString previous = lotus_sync::registeredJoinUriCommand();
        QString err;
        const QString exe = QCoreApplication::applicationFilePath();
        QVERIFY2(lotus_sync::registerJoinUriHandler(exe, &err), qPrintable(err));
        const QString cmd = lotus_sync::registeredJoinUriCommand(&err);
        QVERIFY2(cmd.contains(QDir::toNativeSeparators(exe)) && cmd.contains(u"--join-url"), qPrintable(cmd));
        QVERIFY2(lotus_sync::unregisterJoinUriHandler(&err), qPrintable(err));
        QVERIFY(lotus_sync::registeredJoinUriCommand(&err).isEmpty());
        if (!previous.isEmpty()) {
            const int endQuote = previous.indexOf(u'"', 1);
            if (endQuote > 1) lotus_sync::registerJoinUriHandler(previous.mid(1, endQuote - 1));
        }
    }

    void replayRetainsCandidates_data() {
        QTest::addColumn<bool>("newerFile");
        QTest::newRow("missing-target") << false;
        QTest::newRow("keep-newer-target") << true;
    }
    void replayRetainsCandidates() {
        QFETCH(bool, newerFile);
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto note = root.filePath(QStringLiteral("note.md"));
        const auto recovery = root.filePath(QStringLiteral(".lotus/recovery"));
        auto first = core::AtomicFile::writeAtomicPreserving(note, "original", recovery, {}, false);
        QVERIFY2(first.success, qPrintable(first.error_message));
        const auto transaction = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const auto held = QDir(recovery).filePath(QStringLiteral(".retained/") + transaction);
        const auto marker = QDir(recovery).filePath(QStringLiteral(".pending/") + transaction);
        QString error;
        {
            const auto target = openParent(note, false, &error);
            QVERIFY2(target, qPrintable(error));
            const auto retained = openDirectory(held, true, &error);
            QVERIFY2(retained, qPrintable(error));
            constexpr auto writable = GENERIC_READ | GENERIC_WRITE | DELETE;
            constexpr auto pinned = FILE_SHARE_READ | FILE_SHARE_WRITE;
            const auto oldFile = openAt(target.parent.get(), target.name, writable, OpenMode::openExisting, pinned, false, &error);
            QVERIFY2(oldFile, qPrintable(error));
            const auto stage = openAt(retained.get(), QStringLiteral("stage"), writable, OpenMode::createNew, pinned, false, &error);
            QVERIFY2(stage, qPrintable(error));
            QVERIFY2(writeAt(stage.get(), 0, "candidate", 9, &error) && flush(stage.get(), &error), qPrintable(error));
            Info parentInfo, oldInfo, stageInfo;
            QVERIFY(inspect(target.parent.get(), &parentInfo, &error));
            QVERIFY(inspect(oldFile.get(), &oldInfo, &error));
            QVERIFY(inspect(stage.get(), &stageInfo, &error));
            const auto intent = QJsonDocument(QJsonObject{{"kind", "replace"}, {"destination", target.path()},
                {"parent", identity(parentInfo)}, {"original", identity(oldInfo)}, {"stage", identity(stageInfo)}});
            QVERIFY(writeFile(marker, intent.toJson(QJsonDocument::Compact)));
            QVERIFY2(core::winfile::rename(oldFile.get(), retained.get(), QStringLiteral("original.md"), &error), qPrintable(error));
        }
        if (newerFile) QVERIFY(writeFile(note, "newer"));
        const auto recovered = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(recovered.success, qPrintable(recovered.error_message));
        QCOMPARE(readFile(note), newerFile ? QByteArray("newer") : QByteArray("original"));
        QCOMPARE(readFile(QDir(held).filePath(QStringLiteral("stage"))), QByteArray("candidate"));
        if (newerFile) QCOMPARE(readFile(QDir(held).filePath(QStringLiteral("original.md"))), QByteArray("original"));
        QVERIFY(!QFileInfo::exists(marker));
    }

    void movesPreserveBytesAndArchiveReview() {
        QTemporaryDir root, outside;
        QVERIFY(root.isValid() && outside.isValid());
        const auto recovery = root.filePath(QStringLiteral(".lotus/recovery"));
        const auto note = root.filePath(QStringLiteral("note.md"));
        const auto renamed = root.filePath(QStringLiteral("moved.md"));
        QVERIFY(writeFile(note, "source"));
        QVERIFY(writeFile(renamed, "occupied"));
        const auto conflict = core::AtomicFile::movePreserving(note, renamed, root.path(), recovery);
        QVERIFY(!conflict.success);
        QCOMPARE(readFile(note), QByteArray("source"));
        QCOMPARE(readFile(renamed), QByteArray("occupied"));
        const auto recovered = core::AtomicFile::recoverPendingWrites(root.path(), recovery);
        QVERIFY2(recovered.success, qPrintable(recovered.error_message));
        QVERIFY(QFile::remove(renamed));
        const auto moved = core::AtomicFile::movePreserving(note, renamed, root.path(), recovery);
        QVERIFY2(moved.success, qPrintable(moved.error_message));
        QVERIFY(!QFileInfo::exists(note));
        QCOMPARE(readFile(renamed), QByteArray("source"));
        const auto removed = core::AtomicFile::removePreserving(renamed, root.path(), recovery);
        QVERIFY2(removed.success, qPrintable(removed.error_message));
        QVERIFY(!QFileInfo::exists(renamed));
        const auto archive = outside.filePath(QStringLiteral("archive"));
        const auto review = core::AtomicFile::reviewArchive(root.path(), recovery, archive);
        QVERIFY2(review.success, qPrintable(review.error_message));
        QVERIFY(review.transaction_count > 0);
        QVERIFY(!core::AtomicFile::archiveReviewed(root.path(), recovery, archive, QByteArray(32, 'x')).success);
        const auto archived = core::AtomicFile::archiveReviewed(root.path(), recovery, archive, review.revision);
        QVERIFY2(archived.success, qPrintable(archived.error_message));
        QVERIFY(QFileInfo::exists(QDir(archive).filePath(QStringLiteral(".retained"))));
        const auto current = core::AtomicFile::retainedInventory(root.path(), recovery);
        QVERIFY2(current.success, qPrintable(current.error_message));
        QCOMPARE(current.transaction_count, quint64(0));
    }

    void attachmentSyncOpensOnWindows() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        auto transport = std::make_shared<lotus_sync::HttpSyncTransport>(QUrl(QStringLiteral("http://127.0.0.1:8080")));
        lotus_sync::AttachmentSync attachments(root.path(), QUuid::createUuid().toString(QUuid::WithoutBraces), transport);
        QString error;
        QVERIFY2(attachments.open(&error), qPrintable(error));
        const auto statuses = attachments.statuses(&error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(statuses.isEmpty());
        const DWORD attrs = GetFileAttributesW(QDir::toNativeSeparators(root.filePath(QStringLiteral(".lotus"))).toStdWString().c_str());
        QVERIFY(attrs != INVALID_FILE_ATTRIBUTES);
        QVERIFY((attrs & FILE_ATTRIBUTE_HIDDEN) != 0);
    }
};

QTEST_GUILESS_MAIN(TestWindowsStorage)
#include "test_windows_storage.moc"
