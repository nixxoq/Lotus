#include "core/atomic_file.hpp"
#include "core/vault.hpp"
#include "core/windows_file.hpp"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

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
};

QTEST_GUILESS_MAIN(TestWindowsStorage)
#include "test_windows_storage.moc"
