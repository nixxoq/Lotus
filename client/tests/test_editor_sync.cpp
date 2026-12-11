#include "ui/main_window.hpp"
#include "ui/live_preview.hpp"
#include "core/byte_preservation.hpp"
#include "loopback_sync_server.hpp"
#include "sync/http_transport.hpp"
#include "sync/sync_engine.hpp"

#include <QFile>
#include <QFileDialog>
#include <QDirIterator>
#include <QDesktopServices>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <sys/stat.h>
#include <sys/file.h>
#include <QElapsedTimer>
#include <thread>
#include <QAbstractButton>
#include <QAction>
#include <QComboBox>
#include <QPushButton>
#include <QPointer>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QScopeGuard>
#include <QScrollBar>
#include <QStatusBar>
#include <QTextBlock>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QTreeWidget>

namespace {
QByteArray swapTrigger, swapPath, swapTarget;
bool metadataSwapped = false;
bool denyLegacyInspection = false;
std::atomic<bool> failArchiveWrite{false};
}
extern "C" int link(const char *, const char *) noexcept;
extern "C" ssize_t __real_write(int, const void *, size_t);
extern "C" ssize_t __wrap_write(int fd, const void *data, size_t size) {
    if (size && failArchiveWrite.exchange(false)) { errno = ENOSPC; return -1; }
    return __real_write(fd, data, size);
}
extern "C" int __real_fstatat(int, const char *, struct stat *, int);
extern "C" int __wrap_fstatat(int fd, const char *name, struct stat *status, int flags) {
    if (denyLegacyInspection && QByteArray(name) == ".kb") { errno = EACCES; return -1; }
    const int result = __real_fstatat(fd, name, status, flags);
    const int previous_errno = errno;
    if (!swapTrigger.isEmpty() && swapTrigger == name) {
        swapTrigger.clear();
        const auto saved = swapPath + ".saved";
        const auto path = QFile::decodeName(swapPath);
        metadataSwapped = (!QFileInfo::exists(path) || QFile::rename(path, QFile::decodeName(saved)))
            && QFile::link(QFile::decodeName(swapTarget), path);
    }
    errno = previous_errno;
    return result;
}

class DesktopUrlProbe : public QObject {
    Q_OBJECT
public:
    QList<QUrl> opened;
public slots:
    void capture(const QUrl &url) { opened.append(url); }
};

class TestEditorSync : public QObject {
    Q_OBJECT

    static bool writeFile(const QString &path, const QByteArray &bytes) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    }
    static QByteArray readFile(const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }
    static QByteArray snapshot(lotus_sync::SynchronizedDocument &document) {
        const auto bytes = document.encodeUpdate();
        return QByteArray(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    }
    static QString storedText(lotus_sync::ChangeQueue &queue, const QString &id) {
        const auto bytes = queue.getDocumentSnapshot(id);
        auto document = lotus_sync::SynchronizedDocument::create();
        document.applyUpdate(std::vector<uint8_t>(bytes.begin(), bytes.end()));
        return QString::fromStdString(document.getText("default"));
    }
    static bool executeSql(const QString &path, const QString &statement) {
        const QString name = QStringLiteral("editor-test-injection");
        bool ok;
        {
            auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(path);
            ok = db.open() && QSqlQuery(db).exec(statement);
            db.close();
        }
        QSqlDatabase::removeDatabase(name);
        return ok;
    }

    static QMap<QString, QByteArray> recoveryFiles(const QString &directory) {
        QMap<QString, QByteArray> files;
        QDirIterator entries(directory, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot,
                             QDirIterator::Subdirectories);
        while (entries.hasNext()) {
            const auto path = entries.next();
            if (!entries.fileInfo().isSymLink()) files.insert(QDir(directory).relativeFilePath(path), readFile(path));
        }
        return files;
    }

    static QDialog *visibleDialog(const QString &name) {
        QElapsedTimer timeout;
        timeout.start();
        do {
            for (auto *widget : QApplication::topLevelWidgets()) {
                auto *dialog = qobject_cast<QDialog *>(widget);
                if (dialog && dialog->isVisible() && dialog->objectName() == name) return dialog;
            }
            QTest::qWait(10);
        } while (timeout.elapsed() < 5000);
        return nullptr;
    }
    static QDialog *reviewRecovery(ui::MainWindow &window, const QString &parent) {
        auto *action = window.findChild<QAction *>(QStringLiteral("recoveryStorageAction"));
        if (!action) return nullptr;
        action->trigger();
        auto *storage = visibleDialog(QStringLiteral("recoveryStorageDialog"));
        if (!storage) return nullptr;
        auto *choose = storage->findChild<QPushButton *>(QStringLiteral("chooseRecoveryArchiveButton"));
        if (!choose) { storage->reject(); return nullptr; }
        choose->click();
        auto *chooser = qobject_cast<QFileDialog *>(visibleDialog(QStringLiteral("recoveryArchiveDirectoryDialog")));
        if (!chooser) return nullptr;
        chooser->setDirectory(parent);
        chooser->selectFile(parent);
        static_cast<QDialog *>(chooser)->accept();
        return visibleDialog(QStringLiteral("recoveryArchiveReviewDialog"));
    }
    static bool replaceWithRecovery(const QString &root, const QByteArray &bytes) {
        const auto result = core::AtomicFile::writeAtomicPreserving(
            QDir(root).filePath(QStringLiteral("note.md")), bytes,
            QDir(root).filePath(QStringLiteral(".lotus/recovery")), {});
        return result.success;
    }

private slots:
    void legacyVaultIsRejectedBeforeSwitch_data() {
        QTest::addColumn<QString>("entry");
        for (const auto &kind : {"directory", "file", "broken-link", "mixed"})
            QTest::newRow(kind) << QString::fromLatin1(kind);
    }
    void legacyVaultIsRejectedBeforeSwitch() {
        QFETCH(QString, entry);
        QTemporaryDir current, legacy;
        const auto oldName = QStringLiteral(".") + QStringLiteral("kb");
        const auto oldPath = legacy.filePath(oldName);
        if (entry == u"file") QVERIFY(writeFile(oldPath, "legacy metadata"));
        else if (entry == u"broken-link") QVERIFY(QFile::link(legacy.filePath("missing"), oldPath));
        else {
            QVERIFY(QDir().mkpath(oldPath));
            QVERIFY(writeFile(oldPath + "/unsent.bin", "unsent edits"));
        }
        if (entry == u"mixed") QVERIFY(QDir().mkpath(legacy.filePath(".lotus")));
        QVERIFY(writeFile(legacy.filePath("note.md"), "legacy note"));
        const auto path = current.filePath("current.md");
        QVERIFY(writeFile(path, "current note"));
        ui::MainWindow window(current.path());
        QVERIFY(window.openFile(path));
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QStringLiteral(" local edit"));
        QVERIFY(!window.openVault(legacy.path()));
        QCOMPARE(window.editor()->filePath(), path);
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("current note local edit"));
        QVERIFY(window.editor()->document()->isModified());
        QCOMPARE(readFile(path), QByteArray("current note"));
        QCOMPARE(readFile(legacy.filePath("note.md")), QByteArray("legacy note"));
        if (entry == u"file") QCOMPARE(readFile(oldPath), QByteArray("legacy metadata"));
        else if (entry == u"broken-link") QVERIFY(QFileInfo(oldPath).isSymLink());
        else QCOMPARE(readFile(oldPath + "/unsent.bin"), QByteArray("unsent edits"));
        if (entry != u"mixed") QVERIFY(!QFileInfo::exists(legacy.filePath(".lotus")));
        else QVERIFY(QDir(legacy.filePath(".lotus")).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
    }
    void failedLegacyInspectionKeepsCurrentVault() {
        QTemporaryDir current, candidate;
        const auto path = current.filePath("current.md");
        QVERIFY(writeFile(path, "current"));
        ui::MainWindow window(current.path());
        QVERIFY(window.openFile(path));
        auto cursor = window.editor()->textCursor();
        cursor.insertText(QStringLiteral("unsaved "));
        const auto restore = qScopeGuard([] { denyLegacyInspection = false; });
        denyLegacyInspection = true;
        QVERIFY(!window.openVault(candidate.path()));
        QCOMPARE(window.editor()->filePath(), path);
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("unsaved current"));
        QVERIFY(window.editor()->document()->isModified());
        QVERIFY(QDir(candidate.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty());
    }
    void attachmentLinksStayInsideVaultAndDoNotExecuteBinaryFiles() {
        QTemporaryDir root, outside;
        QVERIFY(QDir().mkpath(root.filePath("assets")));
        QVERIFY(writeFile(root.filePath("note.md"), "# Note"));
        QVERIFY(writeFile(root.filePath("assets/script.sh"), "echo test"));
        QVERIFY(writeFile(outside.filePath("outside.txt"), "outside"));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("note.md")));
        DesktopUrlProbe probe;
        QDesktopServices::setUrlHandler("file", &probe, "capture");
        const auto reset = qScopeGuard([] { QDesktopServices::unsetUrlHandler("file"); });
        QVERIFY(QMetaObject::invokeMethod(&window, "onPreviewLinkClicked", Qt::DirectConnection,
            Q_ARG(QUrl, QUrl::fromLocalFile(outside.filePath("outside.txt")))));
        QVERIFY(probe.opened.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(&window, "onPreviewLinkClicked", Qt::DirectConnection,
            Q_ARG(QUrl, QUrl::fromLocalFile(root.filePath("assets/script.sh")))));
        QCOMPARE(probe.opened, QList<QUrl>{QUrl::fromLocalFile(root.filePath("assets"))});
    }

    void addAttachmentCopiesBinaryAndPersistsReference() {
        QTemporaryDir root, outside;
        QVERIFY(writeFile(root.filePath("note.md"), "# Note\n"));
        const auto bytes = QByteArray::fromHex("00ff0102030004");
        const auto source = outside.filePath(QString::fromUtf8("данные.bin"));
        QVERIFY(writeFile(source, bytes));
        ui::MainWindow window(root.path());
        QVERIFY(window.openFile(root.filePath("note.md")));
        const auto id = window.changeQueue().getLocalDocumentId("note.md");
        auto *action = window.findChild<QAction *>("addAttachmentAction");
        QVERIFY(action);
        action->trigger();
        auto *dialog = qobject_cast<QFileDialog *>(visibleDialog("addAttachmentDialog"));
        QVERIFY(dialog);
        dialog->selectFile(source);
        static_cast<QDialog *>(dialog)->accept();
        QTRY_VERIFY_WITH_TIMEOUT(window.editor()->toPlainText().contains("assets/"), 5000);
        QCOMPARE(readFile(root.filePath(QString::fromUtf8("assets/данные.bin"))), bytes);
        QCOMPARE(readFile(source), bytes);
        QVERIFY(storedText(window.changeQueue(), id).contains("assets/"));
    }

    void recoveryInventoryWaitDoesNotBlockGui() {
        QTemporaryDir vault;
        QVERIFY(writeFile(vault.filePath(QStringLiteral("note.md")), "original"));
        ui::MainWindow window(vault.path());
        QVERIFY(replaceWithRecovery(vault.path(), "current"));
        QFile lock(vault.filePath(QStringLiteral(".lotus/recovery/.lock")));
        QVERIFY(lock.open(QIODevice::ReadOnly));
        QVERIFY(::flock(lock.handle(), LOCK_EX) == 0);
        auto *action = window.findChild<QAction *>(QStringLiteral("recoveryStorageAction"));
        QVERIFY(action);
        std::thread release_lock([fd = lock.handle()] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            ::flock(fd, LOCK_UN);
        });
        int ticks = 0;
        QTimer responsive;
        connect(&responsive, &QTimer::timeout, [&] { ++ticks; });
        responsive.start(5);
        QElapsedTimer elapsed;
        elapsed.start();
        action->trigger();
        const auto trigger_time = elapsed.elapsed();
        QTest::qWait(50);
        const auto ticks_before_unlock = ticks;
        release_lock.join();
        QVERIFY2(trigger_time < 150, "Recovery inventory must wait for the journal outside the GUI thread");
        QVERIFY(ticks_before_unlock > 0);
        auto *storage = visibleDialog(QStringLiteral("recoveryStorageDialog"));
        QVERIFY(storage);
        storage->reject();
    }

    void cancelledRecoveryReviewLeavesStorageUntouched() {
        QTemporaryDir vault, archive;
        QVERIFY(writeFile(vault.filePath(QStringLiteral("note.md")), "old inode"));
        ui::MainWindow window(vault.path());
        QVERIFY(replaceWithRecovery(vault.path(), "current"));
        const auto recovery = vault.filePath(QStringLiteral(".lotus/recovery"));
        const auto before = recoveryFiles(recovery);
        QVERIFY(!before.isEmpty());
        auto *review = reviewRecovery(window, archive.path());
        QVERIFY(review);
        auto *entries = review->findChild<QTreeWidget *>(QStringLiteral("recoveryEntries"));
        QVERIFY(entries);
        QVERIFY(entries->topLevelItemCount() > 0);
        review->reject();
        QTest::qWait(50);
        QCOMPARE(recoveryFiles(recovery), before);
        QVERIFY(recoveryFiles(archive.path()).isEmpty());
        QCOMPARE(readFile(vault.filePath(QStringLiteral("note.md"))), QByteArray("current"));
    }

    void recoveryArchiveActionPreservesOldDescriptorWrites() {
        QTemporaryDir vault, archive;
        const auto note = vault.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(note, "old inode"));
        ui::MainWindow window(vault.path());
        QFile held(note);
        QVERIFY(held.open(QIODevice::ReadWrite));
        QVERIFY(replaceWithRecovery(vault.path(), "current"));
        const auto recovery = vault.filePath(QStringLiteral(".lotus/recovery"));
        const auto before = recoveryFiles(recovery);
        auto *review = reviewRecovery(window, archive.path());
        QVERIFY(review);
        auto *approve = review->findChild<QPushButton *>(QStringLiteral("archiveRecoveryButton"));
        QVERIFY(approve);
        approve->click();
        auto *result = qobject_cast<QMessageBox *>(visibleDialog(QStringLiteral("recoveryArchiveResultDialog")));
        QVERIFY(result);
        QCOMPARE(result->icon(), QMessageBox::Information);
        result->accept();
        QVERIFY(held.seek(0));
        QCOMPARE(held.write("late FD bytes"), qint64(13));
        QVERIFY(held.resize(13));
        QVERIFY(held.flush());
        held.close();
        const auto archived = recoveryFiles(archive.path());
        QVERIFY(std::any_of(archived.cbegin(), archived.cend(), [](const auto &bytes) {
            return bytes == QByteArray("late FD bytes");
        }));
        for (auto it = before.cbegin(); it != before.cend(); ++it) {
            if (it.key() == QStringLiteral(".lock")) continue;
            QVERIFY2(!QFileInfo::exists(QDir(recovery).filePath(it.key())), qPrintable(it.key()));
        }
        QCOMPARE(readFile(note), QByteArray("current"));
    }

    void closedRecoveryViewStillReportsArchiveResult_data() {
        QTest::addColumn<bool>("no_space");
        QTest::addColumn<bool>("close_storage");
        QTest::newRow("success-closed-review") << false << false;
        QTest::newRow("success-closed-storage") << false << true;
        QTest::newRow("no-space-closed-review") << true << false;
        QTest::newRow("no-space-closed-storage") << true << true;
    }

    void closedRecoveryViewStillReportsArchiveResult() {
        QFETCH(bool, no_space);
        QFETCH(bool, close_storage);
        QTemporaryDir vault, archive;
        const auto note = vault.filePath(QStringLiteral("note.md"));
        const auto recovery = vault.filePath(QStringLiteral(".lotus/recovery"));
        QVERIFY(writeFile(note, "original"));
        ui::MainWindow window(vault.path());
        QVERIFY(replaceWithRecovery(vault.path(), "current"));
        const auto before = recoveryFiles(recovery);
        auto *review = reviewRecovery(window, archive.path());
        QVERIFY(review);
        auto *storage = qobject_cast<QDialog *>(review->parentWidget());
        QVERIFY(storage);
        auto *approve = review->findChild<QPushButton *>(QStringLiteral("archiveRecoveryButton"));
        QVERIFY(approve);
        QFile lock(recovery + QStringLiteral("/.lock"));
        QVERIFY(lock.open(QIODevice::ReadOnly));
        QVERIFY(::flock(lock.handle(), LOCK_EX) == 0);
        const auto reset_failure = qScopeGuard([] { failArchiveWrite = false; });
        QPointer<QDialog> pending_review(review);
        approve->click();
        if (close_storage) storage->reject();
        else review->reject();
        QTRY_VERIFY(pending_review.isNull());
        failArchiveWrite = no_space;
        QVERIFY(::flock(lock.handle(), LOCK_UN) == 0);
        auto *result = qobject_cast<QMessageBox *>(visibleDialog(QStringLiteral("recoveryArchiveResultDialog")));
        QVERIFY(result);
        QVERIFY(!failArchiveWrite.load());
        const auto bundles = QDir(archive.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(bundles.size(), 1);
        const auto bundle = archive.filePath(bundles.first());
        QVERIFY(result->text().contains(bundle));
        if (no_space) {
            QCOMPARE(result->icon(), QMessageBox::Warning);
            QVERIFY(result->text().contains(QStringLiteral("write failed")));
            QVERIFY(!QFileInfo::exists(recovery + QStringLiteral("/.archive")));
            QCOMPARE(recoveryFiles(recovery), before);
        } else {
            QCOMPARE(result->icon(), QMessageBox::Information);
            const auto archived = recoveryFiles(bundle);
            QVERIFY(std::any_of(archived.cbegin(), archived.cend(), [](const auto &bytes) {
                return bytes == QByteArray("original");
            }));
            QCOMPARE(core::AtomicFile::retainedInventory(vault.path(), recovery).transaction_count, quint64(0));
        }
        QCOMPARE(readFile(note), QByteArray("current"));
        result->accept();
    }

    void recoveryArchiveRejectsChangedReview() {
        QTemporaryDir vault, archive;
        QVERIFY(writeFile(vault.filePath(QStringLiteral("note.md")), "original"));
        ui::MainWindow window(vault.path());
        QVERIFY(replaceWithRecovery(vault.path(), "first replacement"));
        auto *review = reviewRecovery(window, archive.path());
        QVERIFY(review);
        QVERIFY(replaceWithRecovery(vault.path(), "later replacement"));
        const auto recovery = vault.filePath(QStringLiteral(".lotus/recovery"));
        const auto after_write = recoveryFiles(recovery);
        auto *approve = review->findChild<QPushButton *>(QStringLiteral("archiveRecoveryButton"));
        QVERIFY(approve);
        approve->click();
        auto *result = qobject_cast<QMessageBox *>(visibleDialog(QStringLiteral("recoveryArchiveResultDialog")));
        QVERIFY(result);
        QVERIFY(result->icon() == QMessageBox::Warning || result->icon() == QMessageBox::Critical);
        result->accept();
        QCOMPARE(recoveryFiles(recovery), after_write);
        QVERIFY(recoveryFiles(archive.path()).isEmpty());
        QCOMPARE(readFile(vault.filePath(QStringLiteral("note.md"))), QByteArray("later replacement"));
    }

    void recoveryArchiveRejectsVaultDestination() {
        QTemporaryDir vault;
        QVERIFY(writeFile(vault.filePath(QStringLiteral("note.md")), "original"));
        ui::MainWindow window(vault.path());
        QVERIFY(replaceWithRecovery(vault.path(), "current"));
        const auto recovery = vault.filePath(QStringLiteral(".lotus/recovery"));
        const auto before = recoveryFiles(recovery);
        auto *action = window.findChild<QAction *>(QStringLiteral("recoveryStorageAction"));
        QVERIFY(action);
        action->trigger();
        auto *storage = visibleDialog(QStringLiteral("recoveryStorageDialog"));
        QVERIFY(storage);
        auto *choose = storage->findChild<QPushButton *>(QStringLiteral("chooseRecoveryArchiveButton"));
        QVERIFY(choose);
        choose->click();
        auto *chooser = qobject_cast<QFileDialog *>(visibleDialog(QStringLiteral("recoveryArchiveDirectoryDialog")));
        QVERIFY(chooser);
        chooser->setDirectory(vault.path());
        chooser->selectFile(vault.path());
        static_cast<QDialog *>(chooser)->accept();
        auto *result = qobject_cast<QMessageBox *>(visibleDialog(QStringLiteral("recoveryArchiveResultDialog")));
        QVERIFY(result);
        QVERIFY(result->icon() == QMessageBox::Warning || result->icon() == QMessageBox::Critical);
        result->accept();
        QCOMPARE(recoveryFiles(recovery), before);
        QCOMPARE(readFile(vault.filePath(QStringLiteral("note.md"))), QByteArray("current"));
    }

    void switchingVaultInvalidatesOpenRecoveryReview() {
        QTemporaryDir first, second, archive;
        QVERIFY(writeFile(first.filePath(QStringLiteral("note.md")), "first original"));
        QVERIFY(writeFile(second.filePath(QStringLiteral("note.md")), "second original"));
        ui::MainWindow window(first.path());
        QVERIFY(replaceWithRecovery(first.path(), "first current"));
        QVERIFY(replaceWithRecovery(second.path(), "second current"));
        const auto first_recovery = first.filePath(QStringLiteral(".lotus/recovery"));
        const auto second_recovery = second.filePath(QStringLiteral(".lotus/recovery"));
        const auto first_before = recoveryFiles(first_recovery), second_before = recoveryFiles(second_recovery);
        auto *review = reviewRecovery(window, archive.path());
        QVERIFY(review);
        QPointer<QDialog> pending_review(review);
        QVERIFY(window.openVault(second.path()));
        if (pending_review && pending_review->isVisible()) {
            auto *approve = pending_review->findChild<QPushButton *>(QStringLiteral("archiveRecoveryButton"));
            QVERIFY(approve);
            approve->click();
        }
        QTest::qWait(100);
        if (pending_review) pending_review->reject();
        QCOMPARE(recoveryFiles(first_recovery), first_before);
        QCOMPARE(recoveryFiles(second_recovery), second_before);
        QVERIFY(recoveryFiles(archive.path()).isEmpty());
        QCOMPARE(readFile(second.filePath(QStringLiteral("note.md"))), QByteArray("second current"));
    }

    void metadataSymlinksNeverEscapeVault_data() {
        QTest::addColumn<QString>("entry");
        for (const auto &entry : {QStringLiteral(".lotus"), QStringLiteral(".lotus/index.db"),
                QStringLiteral(".lotus/index.db-wal"), QStringLiteral(".lotus/index.db-shm"),
                QStringLiteral(".lotus/index.db-journal"), QStringLiteral(".lotus/sync_queue.sqlite"),
                QStringLiteral(".lotus/sync_queue.sqlite-wal"), QStringLiteral(".lotus/sync_queue.sqlite-shm"),
                QStringLiteral(".lotus/sync_queue.sqlite-journal")})
            QTest::newRow(qPrintable(entry)) << entry;
    }
    void metadataSymlinksNeverEscapeVault() {
        QFETCH(QString, entry);
        QTemporaryDir root, outside;
        QVERIFY(QDir().mkpath(root.filePath(QStringLiteral(".lotus"))));
        const auto target = outside.filePath(QStringLiteral("untouched"));
        const QByteArray original("outside data must survive");
        if (entry == QStringLiteral(".lotus")) {
            QVERIFY(QDir(root.filePath(entry)).removeRecursively());
            QVERIFY(QFile::link(outside.path(), root.filePath(entry)));
        } else {
            QVERIFY(writeFile(target, original));
            if (entry.endsWith(QStringLiteral(".db")) || entry.endsWith(QStringLiteral(".sqlite"))) {
                QVERIFY(QFile::remove(target));
                QVERIFY(executeSql(target, QStringLiteral("CREATE TABLE outside_data(value TEXT)")));
            }
            QVERIFY(QFile::link(target, root.filePath(entry)));
        }
        const auto previous = readFile(target);
        ui::MainWindow window;
        QVERIFY(!window.openVault(root.path()));
        QVERIFY(!window.changeQueue().isOpen());
        if (entry == QStringLiteral(".lotus"))
            QVERIFY(QDir(outside.path()).entryList(QDir::Files).isEmpty());
        else {
            QCOMPARE(readFile(target), previous);
            QVERIFY(QFileInfo(root.filePath(entry)).isSymLink());
        }
    }
    void hardLinkedDatabaseAndConfigAreRejected() {
        QTemporaryDir root, outside;
        const auto target = outside.filePath(QStringLiteral("outside.db"));
        QVERIFY(executeSql(target, QStringLiteral("CREATE TABLE outside_data(value TEXT)")));
        const auto path = root.filePath(QStringLiteral("linked.db"));
        QVERIFY(::link(QFile::encodeName(target).constData(), QFile::encodeName(path).constData()) == 0);
        const auto original = readFile(target);
        lotus_sync::ChangeQueue queue;
        indexer::Database index;
        QVERIFY(!queue.open(path));
        QVERIFY(!index.open(path));
        QByteArray bytes;
        QString error;
        QVERIFY(!core::AtomicFile::readMetadata(path, &bytes, &error));
        QVERIFY(bytes.isEmpty());
        QVERIFY(!error.isEmpty());
        QCOMPARE(readFile(target), original);
    }
    void lateDatabaseSymlinkIsRejectedBySqlite_data() {
        QTest::addColumn<bool>("queue");
        QTest::newRow("index") << false;
        QTest::newRow("sync") << true;
    }
    void lateDatabaseSymlinkIsRejectedBySqlite() {
        QFETCH(bool, queue);
        QTemporaryDir root, outside;
        const auto database = root.filePath(QStringLiteral("local.db"));
        const auto target = outside.filePath(QStringLiteral("outside.db"));
        QVERIFY(executeSql(database, QStringLiteral("CREATE TABLE local_data(value TEXT)")));
        QVERIFY(executeSql(target, QStringLiteral("CREATE TABLE outside_data(value TEXT)")));
        const auto original = readFile(target);
        metadataSwapped = false;
        swapPath = QFile::encodeName(database);
        swapTarget = QFile::encodeName(target);
        swapTrigger = QByteArray("local.db-journal");
        if (queue) {
            lotus_sync::ChangeQueue storage;
            QVERIFY(!storage.open(database));
        } else {
            indexer::Database storage;
            QVERIFY(!storage.open(database));
        }
        QVERIFY(metadataSwapped);
        QCOMPARE(readFile(target), original);
        QVERIFY(QFileInfo(database).isSymLink());
    }
    void lateConfigSymlinkCannotSupplyCredentials() {
        QTemporaryDir root, outside;
        QVERIFY(QDir().mkpath(root.filePath(QStringLiteral(".lotus"))));
        const auto config = root.filePath(QStringLiteral(".lotus/sync_config.json"));
        const auto target = outside.filePath(QStringLiteral("config.json"));
        QVERIFY(writeFile(config, "{}"));
        const auto original = QJsonDocument(QJsonObject{
            {QStringLiteral("server_url"), QStringLiteral("http://127.0.0.1:1")},
            {QStringLiteral("server_vault_id"), QStringLiteral("7acfd816-e42d-4ad2-a304-08f6b083de55")},
            {QStringLiteral("auth_token"), QStringLiteral("outside-secret")}}).toJson();
        QVERIFY(writeFile(target, original));
        metadataSwapped = false;
        swapPath = QFile::encodeName(config);
        swapTarget = QFile::encodeName(target);
        swapTrigger = QByteArray("sync_config.json");
        ui::MainWindow window(root.path());
        QVERIFY(metadataSwapped);
        QTest::qWait(150);
        QVERIFY(window.syncWorker() == nullptr);
        QCOMPARE(readFile(target), original);
        QVERIFY(QFileInfo(config).isSymLink());
    }
    void linkedSyncConfigNeverSuppliesCredentials() {
        QTemporaryDir root, outside;
        QVERIFY(QDir().mkpath(root.filePath(QStringLiteral(".lotus"))));
        const auto target = outside.filePath(QStringLiteral("config.json"));
        const auto original = QJsonDocument(QJsonObject{
            {QStringLiteral("server_url"), QStringLiteral("http://127.0.0.1:1")},
            {QStringLiteral("server_vault_id"), QStringLiteral("7acfd816-e42d-4ad2-a304-08f6b083de55")},
            {QStringLiteral("auth_token"), QStringLiteral("outside-secret")}}).toJson();
        QVERIFY(writeFile(target, original));
        const auto linked = root.filePath(QStringLiteral(".lotus/sync_config.json"));
        QVERIFY(QFile::link(target, linked));
        ui::MainWindow window(root.path());
        QTest::qWait(150);
        QVERIFY(window.syncWorker() == nullptr);
        QCOMPARE(readFile(target), original);
        QVERIFY(QFileInfo(linked).isSymLink());
        window.configureSync(QUrl(QStringLiteral("http://127.0.0.1:1")),
            QStringLiteral("session-secret"), QStringLiteral("7acfd816-e42d-4ad2-a304-08f6b083de55"));
        QCOMPARE(readFile(target), original);
        QVERIFY(QFileInfo(linked).isSymLink());
    }
    void failedNoOpWriteKeepsOriginalBytesOnRetry() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("mixed.md"));
        const auto original = QByteArray::fromHex("efbbbf") + "one\r\ntwo\nthree\r";
        QVERIFY(writeFile(path, original));
        editor::MarkdownEditor editor;
        QVERIFY(editor.openFile(path));
        bool fail = true;
        editor.setFileWriter([&](const QString &target, const QByteArray &bytes) -> core::SaveResult {
            if (fail) return {false, QStringLiteral("Injected write failure"), {}};
            return core::AtomicFile::writeAtomic(target, bytes);
        });
        QVERIFY(!editor.saveFile());
        QVERIFY(!editor.document()->isModified());
        fail = false;
        QVERIFY(editor.saveFile());
        QCOMPARE(readFile(path), original);
    }

    void repeatedTextEditsKeepTheirCrdtPosition_data() {
        QTest::addColumn<QString>("base");
        QTest::addColumn<int>("position");
        QTest::addColumn<int>("removed");
        QTest::addColumn<QString>("inserted");
        QTest::addColumn<int>("remotePosition");
        QTest::addColumn<QString>("expected");
        QTest::newRow("insert-at-start") << QStringLiteral("aaaa") << 0 << 0
            << QStringLiteral("a") << 1 << QStringLiteral("aaXaaa");
        QTest::newRow("delete-at-start") << QStringLiteral("aaaa") << 0 << 1
            << QString() << 1 << QStringLiteral("Xaaa");
        QTest::newRow("insert-after-emoji") << QString::fromUtf8("😀яяяя") << 2 << 0
            << QString::fromUtf8("я") << 3 << QString::fromUtf8("😀яяXяяя");
        QTest::newRow("replace-emoji") << QString::fromUtf8("я😀я") << 1 << 2
            << QString::fromUtf8("🚀") << 4 << QString::fromUtf8("я🚀яX");
        QTest::newRow("multiline") << QString::fromUtf8("я\n😀\nя") << 1 << 4
            << QString::fromUtf8("\n🚀\n\n") << 6 << QString::fromUtf8("я\n🚀\n\nяX");
    }

    void repeatedTextEditsKeepTheirCrdtPosition() {
        QFETCH(QString, base);
        QFETCH(int, position);
        QFETCH(int, removed);
        QFETCH(QString, inserted);
        QFETCH(int, remotePosition);
        QFETCH(QString, expected);
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, base.toUtf8()));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        auto remote = lotus_sync::SynchronizedDocument::create(903);
        const auto baseline = window.changeQueue().getDocumentSnapshot(id);
        remote.applyUpdate({baseline.begin(), baseline.end()});
        remote.insertText("default", remotePosition, "X");

        auto cursor = window.editor()->textCursor();
        cursor.setPosition(position);
        cursor.setPosition(position + removed, QTextCursor::KeepAnchor);
        cursor.insertText(inserted);
        QCOMPARE(storedText(window.changeQueue(), id), window.editor()->toPlainText());

        auto merged = lotus_sync::SynchronizedDocument::create(904);
        const auto local = window.changeQueue().getDocumentSnapshot(id);
        merged.applyUpdate({local.begin(), local.end()});
        lotus_sync::test::LoopbackSyncServer server;
        auto transport = std::make_shared<lotus_sync::HttpSyncTransport>(server.url(), 5000);
        QVERIFY(window.changeQueue().confirmRemoteDocument(id, id, QStringLiteral("vault"), 1));
        server.addRemoteDelta(id, remote.clientId(), 1, snapshot(remote));
        lotus_sync::SyncEngine engine(window.changeQueue(), transport);
        QVERIFY(engine.pullAndApplyRemoteDeltas(id, merged));
        const int pending = window.changeQueue().pendingCount();
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QCOMPARE(window.changeQueue().pendingCount(), pending);
        QCOMPARE(window.editor()->toPlainText(), expected);
        QCOMPARE(storedText(window.changeQueue(), id), expected);
        QVERIFY(window.editor()->document()->isModified());
        QCOMPARE(readFile(path), base.toUtf8());

        auto peer = lotus_sync::SynchronizedDocument::create(905);
        peer.applyUpdate({baseline.begin(), baseline.end()});
        for (const auto &change : window.changeQueue().peekPending(100)) {
            peer.applyUpdate({change.delta_blob.begin(), change.delta_blob.end()});
        }
        peer.applyUpdate(remote.encodeUpdate());
        QCOMPARE(QString::fromStdString(peer.getText()), expected);
        QVERIFY(window.editor()->saveFile());
        QCOMPARE(readFile(path), expected.toUtf8());
    }

    void externalReloadKeepsKnownCrdtCharacters() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        auto remote = lotus_sync::SynchronizedDocument::create(903);
        const auto baseline = window.changeQueue().getDocumentSnapshot(id);
        remote.applyUpdate({baseline.begin(), baseline.end()});
        remote.insertText("default", 4, " remote");
        QVERIFY(writeFile(path, "external base"));
        QVERIFY(window.editor()->reloadFromDisk());
        auto merged = lotus_sync::SynchronizedDocument::create(904);
        const auto local = window.changeQueue().getDocumentSnapshot(id);
        merged.applyUpdate({local.begin(), local.end()});
        lotus_sync::test::LoopbackSyncServer server;
        auto transport = std::make_shared<lotus_sync::HttpSyncTransport>(server.url(), 5000);
        QVERIFY(window.changeQueue().confirmRemoteDocument(id, id, QStringLiteral("vault"), 1));
        server.addRemoteDelta(id, remote.clientId(), 1, snapshot(remote));
        lotus_sync::SyncEngine engine(window.changeQueue(), transport);
        QVERIFY(engine.pullAndApplyRemoteDeltas(id, merged));
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("external base remote"));
        QCOMPARE(storedText(window.changeQueue(), id), window.editor()->toPlainText());
    }

    void unicodeUndoRedoKeepsCheckpointAndQueueConsistent() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        const QString base = QString::fromUtf8("я😀я");
        QVERIFY(writeFile(path, base.toUtf8()));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        auto cursor = window.editor()->textCursor();
        cursor.setPosition(1);
        cursor.setPosition(3, QTextCursor::KeepAnchor);
        cursor.insertText(QString::fromUtf8("🚀\n\n"));
        QCOMPARE(storedText(window.changeQueue(), id), QString::fromUtf8("я🚀\n\nя"));
        window.editor()->undo();
        QCOMPARE(window.editor()->toPlainText(), base);
        QCOMPARE(storedText(window.changeQueue(), id), base);
        window.editor()->redo();
        QCOMPARE(window.editor()->toPlainText(), QString::fromUtf8("я🚀\n\nя"));
        QCOMPARE(storedText(window.changeQueue(), id), window.editor()->toPlainText());
        auto peer = lotus_sync::SynchronizedDocument::create(906);
        for (const auto &change : window.changeQueue().peekPending(100)) {
            peer.applyUpdate({change.delta_blob.begin(), change.delta_blob.end()});
        }
        QCOMPARE(QString::fromStdString(peer.getText()), window.editor()->toPlainText());
    }

    void explicitTrailingNewlinesSurviveSave() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, QByteArray::fromHex("efbbbf") + "first\r\nsecond"));
        editor::MarkdownEditor editor;
        QVERIFY(editor.openFile(path));
        auto cursor = editor.textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QStringLiteral("\n\n"));
        QVERIFY(editor.saveFile());
        QCOMPARE(readFile(path), QByteArray::fromHex("efbbbf") + "first\r\nsecond\r\n\r\n");
    }

    void editsCheckpointBeforeExplicitSaveAndRecover() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "base"));
        {
            ui::MainWindow window(dir.path());
            QVERIFY(window.openFile(path));
            const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
            QVERIFY(!id.isEmpty());
            auto cursor = window.editor()->textCursor();
            cursor.movePosition(QTextCursor::End);
            cursor.insertText(QString::fromUtf8(" Привет 😀\n\n"));
            QCOMPARE(storedText(window.changeQueue(), id), window.editor()->toPlainText());
            QVERIFY(window.changeQueue().pendingCount() > 0);
        }
        ui::MainWindow restarted(dir.path());
        QVERIFY(restarted.openFile(path));
        QCOMPARE(restarted.editor()->toPlainText(), QString::fromUtf8("base Привет 😀\n\n"));
        QCOMPARE(readFile(path), QString::fromUtf8("base Привет 😀\n\n").toUtf8());
    }

    void incomingUpdateKeepsUnsavedUnicodeInput() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, QString::fromUtf8("Основа 😀").toUtf8()));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        const auto baseline = window.changeQueue().getDocumentSnapshot(id);
        auto remote = lotus_sync::SynchronizedDocument::create(903);
        remote.applyUpdate(std::vector<uint8_t>(baseline.begin(), baseline.end()));
        remote.insertText("default", 0, "Remote ");
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8(" локально 🚀"));
        lotus_sync::test::LoopbackSyncServer server;
        auto transport = std::make_shared<lotus_sync::HttpSyncTransport>(server.url(), 5000);
        QVERIFY(window.changeQueue().confirmRemoteDocument(id, id, QStringLiteral("vault"), 1));
        server.addRemoteDelta(id, remote.clientId(), 1, snapshot(remote));
        auto persisted = lotus_sync::SynchronizedDocument::create(904);
        const auto local = window.changeQueue().getDocumentSnapshot(id);
        persisted.applyUpdate(std::vector<uint8_t>(local.begin(), local.end()));
        lotus_sync::SyncEngine engine(window.changeQueue(), transport);
        QVERIFY(engine.pullAndApplyRemoteDeltas(id, persisted));
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QCOMPARE(window.editor()->toPlainText(), QString::fromUtf8("Remote Основа 😀 локально 🚀"));
        QCOMPARE(storedText(window.changeQueue(), id), window.editor()->toPlainText());
    }

    void initialRecordFailureCanRetryWithoutLosingInput() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "base"));
        ui::MainWindow window(dir.path());
        const QString database = window.changeQueue().databasePath();
        QVERIFY(executeSql(database, QStringLiteral("CREATE TRIGGER fail_record BEFORE INSERT ON sync_local_documents BEGIN SELECT RAISE(ABORT, 'record write failed'); END")));
        QVERIFY(window.openFile(path));
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8(" набрано 😀\n\n"));
        QString expected = window.editor()->toPlainText();
        QVERIFY(!window.editor()->saveFile());
        QCOMPARE(readFile(path), QByteArray("base"));
        QCOMPARE(window.changeQueue().pendingCount(), 0);
        QVERIFY(!window.editor()->isReadOnly());
        cursor.insertText(QString::fromUtf8(" ещё 🚀"));
        expected = window.editor()->toPlainText();
        QVERIFY(executeSql(database, QStringLiteral("DROP TRIGGER fail_record")));
        QVERIFY(window.editor()->saveFile());
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(!id.isEmpty());
        QCOMPARE(window.editor()->toPlainText(), expected);
        QCOMPARE(storedText(window.changeQueue(), id), expected);
        QCOMPARE(readFile(path), expected.toUtf8());
        QCOMPARE(window.changeQueue().pendingCount(), 1);
    }

    void unavailableSnapshotCanRecoverBeforeSaving_data() {
        QTest::addColumn<QString>("table");
        QTest::newRow("snapshot") << QStringLiteral("sync_document_snapshots");
        QTest::newRow("document-id") << QStringLiteral("sync_local_documents");
    }

    void unavailableSnapshotCanRecoverBeforeSaving() {
        QFETCH(QString, table);
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "base"));
        const QString expected = QString::fromUtf8("base durable 😀\n\n");
        {
            ui::MainWindow window(dir.path());
            QVERIFY(window.openFile(path));
            auto cursor = window.editor()->textCursor();
            cursor.movePosition(QTextCursor::End);
            cursor.insertText(expected.mid(4));
        }
        QCOMPARE(readFile(path), QByteArray("base"));
        ui::MainWindow window(dir.path());
        const QString database = window.changeQueue().databasePath();
        // Startup now projects checkpoints; simulate a stale file before the store becomes unavailable.
        QVERIFY(writeFile(path, "base"));
        QVERIFY(executeSql(database, QStringLiteral("ALTER TABLE %1 RENAME TO hidden_table").arg(table)));
        QVERIFY(window.openFile(path));
        QVERIFY(window.editor()->isReadOnly());
        QVERIFY(window.editor()->reloadFromDisk());
        QVERIFY(window.editor()->isReadOnly());
        QTest::keyClicks(window.editor(), "must not replace durable input");
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("base"));
        QVERIFY(!window.editor()->saveFile());
        QCOMPARE(readFile(path), QByteArray("base"));
        QVERIFY(executeSql(database, QStringLiteral("ALTER TABLE hidden_table RENAME TO %1").arg(table)));
        QVERIFY(window.editor()->saveFile());
        QVERIFY(!window.editor()->isReadOnly());
        QCOMPARE(window.editor()->toPlainText(), expected);
        QCOMPARE(readFile(path), expected.toUtf8());
    }

    void failedCheckpointKeepsInputAndCanRetry_data() {
        QTest::addColumn<QStringList>("setup");
        QTest::newRow("delta-insert") << QStringList{QStringLiteral("CREATE TRIGGER fail_editor_write BEFORE INSERT ON sync_change_queue BEGIN SELECT RAISE(ABORT, 'delta write failed'); END")};
        QTest::newRow("snapshot-insert") << QStringList{QStringLiteral("CREATE TRIGGER fail_editor_write BEFORE INSERT ON sync_document_snapshots BEGIN SELECT RAISE(ABORT, 'snapshot write failed'); END")};
        QTest::newRow("snapshot-update") << QStringList{QStringLiteral("CREATE TRIGGER fail_editor_write BEFORE UPDATE ON sync_document_snapshots BEGIN SELECT RAISE(ABORT, 'snapshot update failed'); END")};
        QTest::newRow("commit") << QStringList{
            QStringLiteral("CREATE TABLE injected_parent(id INTEGER PRIMARY KEY)"),
            QStringLiteral("CREATE TABLE injected_child(id INTEGER REFERENCES injected_parent(id) DEFERRABLE INITIALLY DEFERRED)"),
            QStringLiteral("CREATE TRIGGER fail_editor_write AFTER UPDATE ON sync_document_snapshots BEGIN INSERT INTO injected_child VALUES(1); END")};
    }

    void failedCheckpointKeepsInputAndCanRetry() {
        QFETCH(QStringList, setup);
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        const QString database = dir.filePath(QStringLiteral(".lotus/sync_queue.sqlite"));
        const auto before = window.changeQueue().getDocumentSnapshot(id);
        const int pending = window.changeQueue().pendingCount();
        for (const auto &statement : setup) QVERIFY(executeSql(database, statement));
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8(" набрано 😀"));
        QCOMPARE(window.editor()->toPlainText(), QString::fromUtf8("base набрано 😀"));
        QVERIFY(window.editor()->document()->isModified());
        QVERIFY(!window.editor()->saveFile());
        QCOMPARE(readFile(path), QByteArray("base"));
        QCOMPARE(window.changeQueue().getDocumentSnapshot(id), before);
        QCOMPARE(window.changeQueue().pendingCount(), pending);
        QVERIFY(executeSql(database, QStringLiteral("DROP TRIGGER fail_editor_write")));
        QVERIFY(window.editor()->saveFile());
        QCOMPARE(storedText(window.changeQueue(), id), window.editor()->toPlainText());
        QCOMPARE(readFile(path), window.editor()->toPlainText().toUtf8());
        QCOMPARE(window.changeQueue().pendingCount(), pending + 1);
        auto peer = lotus_sync::SynchronizedDocument::create(907);
        for (const auto &change : window.changeQueue().peekPending(100)) {
            peer.applyUpdate({change.delta_blob.begin(), change.delta_blob.end()});
        }
        QCOMPARE(QString::fromStdString(peer.getText()), window.editor()->toPlainText());
    }

    void markdownWriteFailureKeepsCheckpointAndCanRetry() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        const QString backup = dir.filePath(QStringLiteral("original.md"));
        QVERIFY(writeFile(path, "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8(" сохранено 😀\n\n"));
        const QString expected = window.editor()->toPlainText();
        const int pending = window.changeQueue().pendingCount();
        QVERIFY(QFile::rename(path, backup));
        QVERIFY(QDir().mkdir(path));
        QVERIFY(!window.editor()->saveFile());
        QVERIFY(window.editor()->document()->isModified());
        QCOMPARE(window.editor()->toPlainText(), expected);
        QCOMPARE(storedText(window.changeQueue(), id), expected);
        QCOMPARE(readFile(backup), QByteArray("base"));
        QVERIFY(QDir().rmdir(path));
        QVERIFY(QFile::rename(backup, path));
        QVERIFY(window.editor()->saveFile());
        QCOMPARE(readFile(path), expected.toUtf8());
        QCOMPARE(window.changeQueue().pendingCount(), pending);
    }

    void invalidUtf8NeverEntersSync() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("invalid.md"));
        const QByteArray bytes = QByteArray::fromHex("fffefd");
        QVERIFY(writeFile(path, bytes));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        QVERIFY(window.editor()->isReadOnly());
        QVERIFY(window.changeQueue().getLocalDocumentId(QStringLiteral("invalid.md")).isEmpty());
        QCOMPARE(window.changeQueue().pendingCount(), 0);
        QCOMPARE(readFile(path), bytes);
    }

    void failedLocalCommitAfterRemoteDeleteRepublishesOnRetry() {
        QTemporaryDir dir;
        const QString relative = QStringLiteral("note.md");
        const QString path = dir.filePath(relative);
        QVERIFY(writeFile(path, "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(relative);
        const QString vault = QStringLiteral("7acfd816-e42d-4ad2-a304-08f6b083de55");
        QVERIFY(window.changeQueue().confirmRemoteDocument(id, id, vault, 1));
        for (const auto &change : window.changeQueue().peekPending())
            QVERIFY(window.changeQueue().markAcknowledged(change.change_id));
        const QString database = window.changeQueue().databasePath();
        QVERIFY(executeSql(database, QStringLiteral("CREATE TRIGGER fail_editor_write BEFORE INSERT ON sync_change_queue BEGIN SELECT RAISE(ABORT, 'late commit failed'); END")));
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8(" поздний ввод 🚀"));
        const QString expected = window.editor()->toPlainText();
        QCOMPARE(storedText(window.changeQueue(), id), QStringLiteral("base"));
        QVERIFY(window.editor()->document()->isModified());
        // Model a tombstone committed by an already-running pull before this input could commit.
        QVERIFY(window.changeQueue().applyRemoteMetadata(id, relative, relative, 2, true));
        QVERIFY(QFile::remove(path));
        QVERIFY(QMetaObject::invokeMethod(&window, "onDocumentMetadataChanged", Qt::DirectConnection,
            Q_ARG(QString, id), Q_ARG(QString, relative), Q_ARG(QString, relative), Q_ARG(bool, true)));
        QCOMPARE(window.editor()->toPlainText(), expected);
        QVERIFY(window.editor()->document()->isModified());
        QVERIFY(!window.editor()->saveFile());
        QCOMPARE(storedText(window.changeQueue(), id), QStringLiteral("base"));
        QVERIFY(executeSql(database, QStringLiteral("DROP TRIGGER fail_editor_write")));
        const bool retried = window.editor()->saveFile();
        QStringList status;
        for (auto *label : window.findChildren<QLabel *>()) status.append(label->text());
        QVERIFY2(retried, qPrintable(status.join(QStringLiteral(" | "))));
        const QString conflict = QStringLiteral("note (conflict %1).md").arg(id);
        QCOMPARE(window.editor()->filePath(), dir.filePath(conflict));
        QCOMPARE(window.changeQueue().getLocalDocumentId(conflict), id);
        QVERIFY(window.changeQueue().getServerDocumentId(conflict).isEmpty());
        QVERIFY(!window.changeQueue().document(id)->deleted);
        QCOMPARE(storedText(window.changeQueue(), id), expected);
        QCOMPARE(readFile(dir.filePath(conflict)), expected.toUtf8());
        QVERIFY(!QFile::exists(path));
        QVERIFY(window.changeQueue().pendingCount() > 0);
    }

    void explicitRenamePreservesDirtyCandidateAndHistory() {
        QTemporaryDir dir;
        const QString before = QStringLiteral("note.md");
        const QString after = QString::fromUtf8("nested/После 😀.md");
        const QByteArray original = QByteArray::fromHex("efbbbf") + QByteArray("base\r\n");
        QVERIFY(writeFile(dir.filePath(before), original));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(dir.filePath(before)));
        const QString id = window.changeQueue().getLocalDocumentId(before);
        const auto baseline = window.changeQueue().getDocumentSnapshot(id);
        auto remote = lotus_sync::SynchronizedDocument::create(90333);
        remote.applyUpdate({baseline.begin(), baseline.end()});
        remote.insertText("default", 0, "remote ");
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8("Набрано 😀\n"));
        const QString expected = window.editor()->toPlainText();
        const auto pending = window.changeQueue().peekPending();
        QString error;
        QVERIFY2(window.renameDocument(id, after, &error), qPrintable(error));
        QCOMPARE(window.editor()->filePath(), dir.filePath(after));
        QCOMPARE(window.editor()->toPlainText(), expected);
        QCOMPARE(window.changeQueue().getLocalDocumentId(after), id);
        QVERIFY(window.changeQueue().getLocalDocumentId(before).isEmpty());
        QVERIFY(!QFile::exists(dir.filePath(before)));
        QCOMPARE(readFile(dir.filePath(after)), QByteArray::fromHex("efbbbf")
            + QString(expected).replace(QStringLiteral("\n"), QStringLiteral("\r\n")).toUtf8());
        const auto after_pending = window.changeQueue().peekPending();
        QCOMPARE(after_pending.size(), pending.size());
        for (int i = 0; i < pending.size(); ++i) {
            QCOMPARE(after_pending.at(i).change_id, pending.at(i).change_id);
            QCOMPARE(after_pending.at(i).document_id, id);
            QCOMPARE(after_pending.at(i).delta_blob, pending.at(i).delta_blob);
        }
        auto merged = lotus_sync::SynchronizedDocument::create();
        const auto local = window.changeQueue().getDocumentSnapshot(id);
        merged.applyUpdate({local.begin(), local.end()});
        merged.applyUpdate(remote.encodeUpdate());
        QCOMPARE(QString::fromStdString(merged.getText()), QStringLiteral("remote ") + expected);
    }

    void renameUpdatesIncomingLinksAndPreview() {
        QTemporaryDir dir;
        QVERIFY(writeFile(dir.filePath("02-rename-me.md"), "target"));
        QVERIFY(writeFile(dir.filePath("edit.md"), "[[02-rename-me]] [note](02-rename-me.md#heading)\n"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(dir.filePath("edit.md")));
        const auto reference_id = window.changeQueue().getLocalDocumentId("edit.md");
        QVERIFY(window.openFile(dir.filePath("02-rename-me.md")));
        const auto id = window.changeQueue().getLocalDocumentId("02-rename-me.md");
        QString error;
        QVERIFY2(window.renameDocument(id, "02-rename-m22e.md", &error), qPrintable(error));
        QCOMPARE(readFile(dir.filePath("edit.md")), QByteArray("[[02-rename-m22e]] [note](02-rename-m22e.md#heading)\n"));
        QCOMPARE(storedText(window.changeQueue(), reference_id), QStringLiteral("[[02-rename-m22e]] [note](02-rename-m22e.md#heading)\n"));
        indexer::Database index;
        QVERIFY(index.open(dir.filePath(".lotus/index.db")));
        QVERIFY(index.getBacklinks("02-rename-m22e").contains("edit.md"));
        QVERIFY(index.getBacklinks("02-rename-me").isEmpty());
        QVERIFY(window.openFile(dir.filePath("edit.md")));
        QVERIFY(QMetaObject::invokeMethod(&window, "onPreviewLinkClicked", Qt::DirectConnection,
                                         Q_ARG(QUrl, QUrl("lotus-note://02-rename-m22e"))));
        QCOMPARE(window.editor()->filePath(), dir.filePath("02-rename-m22e.md"));
    }

    void previewResolvesEncodedAndCaseSensitiveNotePaths() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("Folder")));
        QVERIFY(QDir().mkpath(dir.filePath("notes")));
        const auto target = dir.filePath("Folder/CaSe #name.md");
        QVERIFY(writeFile(target, "case-sensitive target"));
        QVERIFY(writeFile(dir.filePath("notes/source.md"), "[note](../Folder/CaSe%20%23name.md)"));
        ui::MainWindow window(dir.path());
        for (const auto &url : {QUrl("../Folder/CaSe%20%23name.md"), QUrl("lotus-note:///Folder%2FCaSe%20%23name")}) {
            QVERIFY(window.openFile(dir.filePath("notes/source.md")));
            QVERIFY(QMetaObject::invokeMethod(&window, "onPreviewLinkClicked", Qt::DirectConnection, Q_ARG(QUrl, url)));
            QCOMPARE(window.editor()->filePath(), target);
        }
    }

    void headingAndBlockLinksNavigateInEveryView() {
        QTemporaryDir dir;
        const auto sourcePath = dir.filePath("Source.md");
        const auto targetPath = dir.filePath("2.3.md");
        const QString source = QStringLiteral("# Source\n\n[Go to heading](2.3.md#%D1%80%D0%B0%D0%B7%D0%B4%D0%B5%D0%BB)");
        const QString target = QStringLiteral("# Target\n\n") + QStringLiteral("filler\n\n").repeated(100)
            + QString::fromUtf8("## Раздел\n\nBlock content. ^sample\n\n[[#^sample|Jump to block]]\n\n## Repeated\n\n## Repeated\n");
        QVERIFY(writeFile(sourcePath, source.toUtf8()));
        QVERIFY(writeFile(targetPath, target.toUtf8()));
        ui::MainWindow window(dir.path());
        window.resize(900, 650);
        window.show();
        QVERIFY(window.openFile(sourcePath));
        QVERIFY(window.openFile(targetPath));
        const auto triggerMode = [&](const QString &action) {
            auto *mode = window.findChild<QAction *>(action);
            QVERIFY(mode);
            mode->trigger();
        };
        const auto openLink = [&](const QUrl &url) {
            return QMetaObject::invokeMethod(&window, "onPreviewLinkClicked", Qt::DirectConnection, Q_ARG(QUrl, url));
        };
        const QUrl heading = QUrl::fromEncoded(QByteArray("lotus-note:///2.3#") + QUrl::toPercentEncoding(QString::fromUtf8("Раздел")));
        const auto headingStart = target.indexOf(QString::fromUtf8("Раздел"));
        const auto blockStart = target.indexOf(QStringLiteral("Block content."));
        const int pending = window.changeQueue().pendingCount();

        triggerMode("sourceModeAction");
        QVERIFY(window.openFile(sourcePath));
        triggerMode("sourceModeAction");
        auto *sourceEditor = window.editor();
        QTextCursor link(sourceEditor->document());
        link.setPosition(source.indexOf("Go to heading") + 3);
        QTRY_VERIFY(sourceEditor->viewport()->rect().contains(sourceEditor->cursorRect(link).center()));
        const auto click = sourceEditor->cursorRect(link).center();
        QTest::mouseClick(sourceEditor->viewport(), Qt::LeftButton, Qt::ControlModifier, click);
        QCOMPARE(window.editor()->filePath(), targetPath);
        QCOMPARE(window.editor()->textCursor().position(), headingStart);
        QVERIFY(window.editor()->verticalScrollBar()->value() > 0);
        QVERIFY(openLink(QUrl("lotus-note:///#%5Esample")));
        QCOMPARE(window.editor()->textCursor().position(), blockStart);

        triggerMode("readingModeAction");
        QVERIFY(window.openFile(sourcePath));
        triggerMode("readingModeAction");
        QTextBrowser *reading = nullptr;
        for (auto *view : window.findChildren<QTextBrowser *>("workspaceReading"))
            if (view->isVisible()) reading = view;
        QVERIFY(reading);
        const auto renderedLink = reading->document()->find("Go to heading");
        QVERIFY(!renderedLink.isNull());
        QTextCursor displayed(reading->document());
        displayed.setPosition(renderedLink.selectionStart() + 3);
        QTRY_VERIFY(reading->viewport()->rect().contains(reading->cursorRect(displayed).center()));
        QTest::mouseClick(reading->viewport(), Qt::LeftButton, Qt::NoModifier, reading->cursorRect(displayed).center());
        QCOMPARE(window.editor()->filePath(), targetPath);
        for (auto *view : window.findChildren<QTextBrowser *>("workspaceReading"))
            if (view->isVisible()) reading = view;
        QVERIFY(reading->isVisible());
        QCOMPARE(reading->textCursor().block().text(), QString::fromUtf8("Раздел"));
        QVERIFY(reading->verticalScrollBar()->value() > 0);

        triggerMode("livePreviewModeAction");
        QVERIFY(openLink(heading));
        ui::LivePreview *live = nullptr;
        for (auto *view : window.findChildren<ui::LivePreview *>())
            if (view->isVisible()) live = view;
        QVERIFY(live);
        QCOMPARE(live->sourcePosition(), headingStart);
        QVERIFY(live->verticalScrollBar()->value() > 0);
        QVERIFY(openLink(QUrl("lotus-note:///#Repeated")));
        QVERIFY(window.statusBar()->currentMessage().contains("Ambiguous"));
        QCOMPARE(live->sourcePosition(), headingStart);
        QVERIFY(openLink(QUrl("#missing")));
        QVERIFY(window.statusBar()->currentMessage().contains("not found"));
        QCOMPARE(window.editor()->filePath(), targetPath);
        QCOMPARE(readFile(targetPath), target.toUtf8());
        QCOMPARE(window.changeQueue().pendingCount(), pending);
    }

    void renamePreservesDirtyIncomingNote() {
        QTemporaryDir dir;
        QVERIFY(writeFile(dir.filePath("before.md"), "target"));
        QVERIFY(writeFile(dir.filePath("reference.md"), "[[before]]\n"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(dir.filePath("before.md")));
        const auto id = window.changeQueue().getLocalDocumentId("before.md");
        QVERIFY(window.openFile(dir.filePath("reference.md")));
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8("unsaved 😀"));
        QString error;
        QVERIFY2(window.renameDocument(id, "after.md", &error), qPrintable(error));
        QCOMPARE(window.editor()->toPlainText(), QString::fromUtf8("[[after]]\nunsaved 😀"));
        QCOMPARE(readFile(dir.filePath("reference.md")), QString::fromUtf8("[[after]]\nunsaved 😀").toUtf8());
    }

    void explicitRenameRejectsUnsafeDestination_data() {
        QTest::addColumn<QString>("kind");
        for (const QString &kind : {QStringLiteral("occupied"), QStringLiteral("unicode-equivalent"),
             QStringLiteral("symlink"), QStringLiteral("symlink-parent"), QStringLiteral("traversal"),
             QStringLiteral("metadata")}) QTest::newRow(qPrintable(kind)) << kind;
    }

    void explicitRenameRejectsUnsafeDestination() {
        QFETCH(QString, kind);
        QTemporaryDir dir, outside;
        const QString before = QStringLiteral("note.md");
        QVERIFY(writeFile(dir.filePath(before), "base"));
        QVERIFY(writeFile(outside.filePath(QStringLiteral("outside.md")), "outside"));
        QString destination = QStringLiteral("occupied.md");
        if (kind == QStringLiteral("occupied")) QVERIFY(writeFile(dir.filePath(destination), "occupied"));
        else if (kind == QStringLiteral("unicode-equivalent")) {
            QVERIFY(writeFile(dir.filePath(QString::fromUtf8("Café.md")), "occupied"));
            destination = QString::fromUtf8("Café.md");
        } else if (kind == QStringLiteral("symlink")) {
            QVERIFY(QFile::link(outside.filePath(QStringLiteral("outside.md")), dir.filePath(destination)));
        } else if (kind == QStringLiteral("symlink-parent")) {
            QVERIFY(QFile::link(outside.path(), dir.filePath(QStringLiteral("linked"))));
            destination = QStringLiteral("linked/new.md");
        } else if (kind == QStringLiteral("traversal")) destination = QStringLiteral("../escape.md");
        else destination = QStringLiteral(".lotus/secret.md");
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(dir.filePath(before)));
        const QString id = window.changeQueue().getLocalDocumentId(before);
        const auto snapshot_before = window.changeQueue().getDocumentSnapshot(id);
        const int pending = window.changeQueue().pendingCount();
        QString error;
        QVERIFY(!window.renameDocument(id, destination, &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(window.changeQueue().getLocalDocumentId(before), id);
        QCOMPARE(window.changeQueue().getDocumentSnapshot(id), snapshot_before);
        QCOMPARE(window.changeQueue().pendingCount(), pending);
        QVERIFY(window.changeQueue().pendingDocumentMoves().isEmpty());
        QCOMPARE(window.editor()->filePath(), dir.filePath(before));
        QCOMPARE(readFile(dir.filePath(before)), QByteArray("base"));
        QCOMPARE(readFile(outside.filePath(QStringLiteral("outside.md"))), QByteArray("outside"));
        QVERIFY(!QFile::exists(outside.filePath(QStringLiteral("new.md"))));
        if (kind == QStringLiteral("occupied")) QCOMPARE(readFile(dir.filePath(destination)), QByteArray("occupied"));
        if (kind == QStringLiteral("unicode-equivalent")) QCOMPARE(readFile(dir.filePath(QString::fromUtf8("Café.md"))), QByteArray("occupied"));
    }

    void cancelledRenameActionLeavesDirtyCandidateUntouched() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QStringLiteral(" unsaved"));
        const auto snapshot_before = window.changeQueue().getDocumentSnapshot(id);
        const int pending = window.changeQueue().pendingCount();
        auto *action = window.findChild<QAction *>(QStringLiteral("renameNoteAction"));
        QVERIFY(action);
        bool cancelled = false;
        QTimer::singleShot(0, [&] {
            for (auto *widget : QApplication::topLevelWidgets()) {
                if (auto *dialog = qobject_cast<QInputDialog *>(widget);
                    dialog && dialog->objectName() == QStringLiteral("renameNoteDialog")) {
                    dialog->setTextValue(QStringLiteral("different.md"));
                    cancelled = true;
                    dialog->reject();
                }
            }
        });
        action->trigger();
        QVERIFY(cancelled);
        QCOMPARE(window.editor()->filePath(), path);
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("base unsaved"));
        QVERIFY(window.editor()->document()->isModified());
        QCOMPARE(window.changeQueue().getLocalDocumentId(QStringLiteral("note.md")), id);
        QCOMPARE(window.changeQueue().getDocumentSnapshot(id), snapshot_before);
        QCOMPARE(window.changeQueue().pendingCount(), pending);
        QCOMPARE(readFile(path), QByteArray("base"));
        QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("different.md"))));
    }

    void renameActionAcceptsChosenUnicodePath() {
        QTemporaryDir dir;
        const QString before = QStringLiteral("before.md"), after = QString::fromUtf8("Переименовано 😀.md");
        QVERIFY(writeFile(dir.filePath(before), "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(dir.filePath(before)));
        const QString id = window.changeQueue().getLocalDocumentId(before);
        auto *action = window.findChild<QAction *>(QStringLiteral("renameNoteAction"));
        QVERIFY(action);
        bool accepted = false;
        QTimer::singleShot(0, [&] {
            for (auto *widget : QApplication::topLevelWidgets()) {
                if (auto *dialog = qobject_cast<QInputDialog *>(widget);
                    dialog && dialog->objectName() == QStringLiteral("renameNoteDialog")) {
                    dialog->setTextValue(after);
                    accepted = true;
                    dialog->accept();
                }
            }
        });
        bool warning_shown = false;
        QTimer dismiss_errors;
        connect(&dismiss_errors, &QTimer::timeout, [&] {
            for (auto *widget : QApplication::topLevelWidgets()) if (auto *box = qobject_cast<QMessageBox *>(widget)) {
                warning_shown = true;
                box->reject();
            }
        });
        dismiss_errors.start(25);
        action->trigger();
        dismiss_errors.stop();
        QVERIFY(accepted);
        QVERIFY(!warning_shown);
        QCOMPARE(window.changeQueue().getLocalDocumentId(after), id);
        QCOMPARE(window.editor()->filePath(), dir.filePath(after));
        QCOMPARE(readFile(dir.filePath(after)), QByteArray("base"));
        QVERIFY(!QFile::exists(dir.filePath(before)));
    }

    void cancelledExternalResolutionLeavesFilesAndHistoryUntouched() {
        QTemporaryDir dir;
        const QString before = QStringLiteral("before.md"), after = QStringLiteral("edited.md");
        QVERIFY(writeFile(dir.filePath(before), "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(dir.filePath(before)));
        const QString id = window.changeQueue().getLocalDocumentId(before);
        const auto baseline = window.changeQueue().getDocumentSnapshot(id);
        const int pending = window.changeQueue().pendingCount();
        QVERIFY(QFile::rename(dir.filePath(before), dir.filePath(after)));
        QVERIFY(writeFile(dir.filePath(after), "external base"));
        auto *action = window.findChild<QAction *>(QStringLiteral("resolveExternalMoveAction"));
        QVERIFY(action);
        bool cancelled = false;
        QTimer::singleShot(0, [&] {
            for (auto *widget : QApplication::topLevelWidgets()) {
                if (auto *dialog = qobject_cast<QDialog *>(widget);
                    dialog && dialog->objectName() == QStringLiteral("resolveExternalMoveDialog")) {
                    cancelled = true;
                    dialog->reject();
                }
            }
        });
        action->trigger();
        QVERIFY(cancelled);
        QCOMPARE(window.changeQueue().getLocalDocumentId(before), id);
        QCOMPARE(window.changeQueue().getDocumentSnapshot(id), baseline);
        QCOMPARE(window.changeQueue().pendingCount(), pending);
        QVERIFY(window.changeQueue().getLocalDocumentId(after).isEmpty());
        QVERIFY(!window.changeQueue().document(id)->deleted);
        QVERIFY(!QFile::exists(dir.filePath(before)));
        QCOMPARE(readFile(dir.filePath(after)), QByteArray("external base"));
    }

    void resolutionActionUsesSelectedFileAndRetainsOtherCandidates() {
        QTemporaryDir dir;
        const QString before = QStringLiteral("before.md"), after = QString::fromUtf8("Выбрано 😀.md");
        QVERIFY(writeFile(dir.filePath(before), "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(dir.filePath(before)));
        const QString id = window.changeQueue().getLocalDocumentId(before);
        QVERIFY(QFile::rename(dir.filePath(before), dir.filePath(after)));
        QVERIFY(writeFile(dir.filePath(after), "external base"));
        QVERIFY(writeFile(dir.filePath(QStringLiteral("other.md")), "unrelated candidate"));
        auto *action = window.findChild<QAction *>(QStringLiteral("resolveExternalMoveAction"));
        QVERIFY(action);
        bool selected = false, warning_shown = false;
        QTimer::singleShot(0, [&] {
            for (auto *widget : QApplication::topLevelWidgets()) {
                auto *dialog = qobject_cast<QDialog *>(widget);
                if (!dialog || dialog->objectName() != QStringLiteral("resolveExternalMoveDialog")) continue;
                auto *notes = dialog->findChild<QComboBox *>(QStringLiteral("missingNoteCombo"));
                auto *files = dialog->findChild<QComboBox *>(QStringLiteral("externalFileCombo"));
                if (!notes || !files || notes->findData(id) < 0 || files->findText(after) < 0) {
                    dialog->reject();
                    return;
                }
                notes->setCurrentIndex(notes->findData(id));
                files->setCurrentIndex(files->findText(after));
                for (auto *button : dialog->findChildren<QPushButton *>()) {
                    if (button->text() == QStringLiteral("Use Selected File")) {
                        selected = true;
                        button->click();
                        return;
                    }
                }
                dialog->reject();
            }
        });
        QTimer dismiss_errors;
        connect(&dismiss_errors, &QTimer::timeout, [&] {
            for (auto *widget : QApplication::topLevelWidgets()) if (auto *box = qobject_cast<QMessageBox *>(widget)) {
                warning_shown = true;
                box->reject();
            }
        });
        dismiss_errors.start(25);
        action->trigger();
        dismiss_errors.stop();
        QVERIFY(selected);
        QVERIFY(!warning_shown);
        QCOMPARE(window.changeQueue().getLocalDocumentId(after), id);
        QCOMPARE(storedText(window.changeQueue(), id), QStringLiteral("external base"));
        QCOMPARE(window.editor()->filePath(), dir.filePath(after));
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("external base"));
        QCOMPARE(readFile(dir.filePath(QStringLiteral("other.md"))), QByteArray("unrelated candidate"));
        QVERIFY(!QFile::exists(dir.filePath(before)));
    }

    void keepBothExternalVersionsPreservesIndependentHistories() {
        QTemporaryDir dir;
        const QString before = QStringLiteral("before.md"), after = QStringLiteral("edited.md");
        QVERIFY(writeFile(dir.filePath(before), "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(dir.filePath(before)));
        const QString id = window.changeQueue().getLocalDocumentId(before);
        const auto baseline = window.changeQueue().getDocumentSnapshot(id);
        QVERIFY(QFile::rename(dir.filePath(before), dir.filePath(after)));
        const QByteArray external = QByteArray::fromHex("efbbbf") + QByteArray("independent external\r\n");
        QVERIFY(writeFile(dir.filePath(after), external));
        QString error;
        QVERIFY2(window.keepExternalFilesSeparate(id, &error), qPrintable(error));
        const QString independent = window.changeQueue().getLocalDocumentId(after);
        QVERIFY(!independent.isEmpty());
        QVERIFY(independent != id);
        QCOMPARE(window.changeQueue().getLocalDocumentId(before), id);
        QCOMPARE(window.changeQueue().getDocumentSnapshot(id), baseline);
        QCOMPARE(storedText(window.changeQueue(), id), QStringLiteral("base"));
        QCOMPARE(storedText(window.changeQueue(), independent), QStringLiteral("independent external\n"));
        QCOMPARE(readFile(dir.filePath(before)), QByteArray("base"));
        QCOMPARE(readFile(dir.filePath(after)), external);
    }

    void failedExplicitRenameCompletesOnRestart_data() {
        QTest::addColumn<bool>("edited_pending");
        QTest::newRow("unchanged-target") << false;
        QTest::newRow("externally-edited-target") << true;
    }

    void failedExplicitRenameCompletesOnRestart() {
        QFETCH(bool, edited_pending);
        QTemporaryDir dir;
        const QString before = QStringLiteral("before.md"), after = QStringLiteral("after.md");
        QVERIFY(writeFile(dir.filePath(before), "recoverable"));
        QString id;
        {
            ui::MainWindow window(dir.path());
            QVERIFY(window.openFile(dir.filePath(before)));
            id = window.changeQueue().getLocalDocumentId(before);
            const QString database = window.changeQueue().databasePath();
            QVERIFY(executeSql(database, QStringLiteral("CREATE TRIGGER reject_explicit_move BEFORE UPDATE OF relative_path ON sync_local_documents BEGIN SELECT RAISE(ABORT, 'move completion failed'); END")));
            QString error;
            QVERIFY(!window.renameDocument(id, after, &error));
            QVERIFY(!error.isEmpty());
            QCOMPARE(readFile(dir.filePath(after)), QByteArray("recoverable"));
            QVERIFY(!QFile::exists(dir.filePath(before)));
            QCOMPARE(window.changeQueue().pendingDocumentMoves().size(), 1);
            QVERIFY(executeSql(database, QStringLiteral("DROP TRIGGER reject_explicit_move")));
            if (edited_pending) QVERIFY(writeFile(dir.filePath(after), QByteArray::fromHex("efbbbf")
                + QByteArray("external recoverable\r\n")));
        }
        ui::MainWindow restarted(dir.path());
        const QByteArray expected_bytes = edited_pending
            ? QByteArray::fromHex("efbbbf") + QByteArray("external recoverable\r\n") : QByteArray("recoverable");
        const QString expected_text = edited_pending ? QStringLiteral("external recoverable\n") : QStringLiteral("recoverable");
        if (edited_pending) {
            QCOMPARE(restarted.changeQueue().getLocalDocumentId(before), id);
            QCOMPARE(restarted.changeQueue().pendingDocumentMoves().size(), 1);
            QCOMPARE(readFile(dir.filePath(after)), expected_bytes);
            QVERIFY(!restarted.openFile(dir.filePath(after)));
            QString error;
            QVERIFY2(restarted.resolveExternalMove(id, after, &error), qPrintable(error));
        }
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(after), id);
        QVERIFY(restarted.changeQueue().pendingDocumentMoves().isEmpty());
        QVERIFY(restarted.openFile(dir.filePath(after)));
        QCOMPARE(restarted.editor()->toPlainText(), expected_text);
        QCOMPARE(storedText(restarted.changeQueue(), id), expected_text);
        QCOMPARE(readFile(dir.filePath(after)), expected_bytes);
        QVERIFY(!QFile::exists(dir.filePath(before)));
    }

    void multiplePendingEditedMovesResolveOneAtATime() {
        QTemporaryDir dir;
        const QString first = QStringLiteral("first.md"), second = QStringLiteral("second.md");
        const QString first_target = QStringLiteral("first moved.md"), second_target = QStringLiteral("second moved.md");
        QVERIFY(writeFile(dir.filePath(first), "first"));
        QVERIFY(writeFile(dir.filePath(second), "second"));
        QString first_id, second_id;
        QList<lotus_sync::QueuedChange> original_changes;
        {
            ui::MainWindow window(dir.path());
            QVERIFY(window.openFile(dir.filePath(first)));
            first_id = window.changeQueue().getLocalDocumentId(first);
            QVERIFY(window.openFile(dir.filePath(second)));
            second_id = window.changeQueue().getLocalDocumentId(second);
            original_changes = window.changeQueue().peekPending();
            const auto database = window.changeQueue().databasePath();
            QVERIFY(executeSql(database, QStringLiteral("CREATE TRIGGER reject_move_completion BEFORE UPDATE OF relative_path ON sync_local_documents BEGIN SELECT RAISE(ABORT, 'move completion failed'); END")));
            QString error;
            QVERIFY(!window.renameDocument(first_id, first_target, &error));
            // Reproduce a second durable intent published before either metadata commit recovered.
            QVERIFY(window.changeQueue().stageDocumentMove(second_id, second, second_target));
            const auto moved = core::AtomicFile::movePreserving(dir.filePath(second), dir.filePath(second_target),
                dir.path(), dir.filePath(QStringLiteral(".lotus/recovery")));
            QVERIFY2(moved.success, qPrintable(moved.error_message));
            QVERIFY(!window.changeQueue().completeDocumentMove(second_id, second_target));
            QCOMPARE(window.changeQueue().pendingDocumentMoves().size(), 2);
            QVERIFY(executeSql(database, QStringLiteral("DROP TRIGGER reject_move_completion")));
            QVERIFY(writeFile(dir.filePath(first_target), "external first"));
            QVERIFY(writeFile(dir.filePath(second_target), "external second"));
        }
        ui::MainWindow restarted(dir.path());
        QCOMPARE(restarted.changeQueue().pendingDocumentMoves().size(), 2);
        QString error;
        QVERIFY2(restarted.resolveExternalMove(first_id, first_target, &error), qPrintable(error));
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(first_target), first_id);
        QCOMPARE(storedText(restarted.changeQueue(), first_id), QStringLiteral("external first"));
        QCOMPARE(restarted.changeQueue().pendingDocumentMoves().size(), 1);
        QVERIFY(restarted.editor()->isReadOnly());
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(second), second_id);
        QCOMPARE(readFile(dir.filePath(second_target)), QByteArray("external second"));
        QVERIFY2(restarted.resolveExternalMove(second_id, second_target, &error), qPrintable(error));
        QVERIFY(restarted.changeQueue().pendingDocumentMoves().isEmpty());
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(second_target), second_id);
        QCOMPARE(storedText(restarted.changeQueue(), second_id), QStringLiteral("external second"));
        const auto pending = restarted.changeQueue().peekPending();
        for (const auto &original : original_changes) {
            const auto found = std::find_if(pending.begin(), pending.end(), [&](const auto &change) {
                return change.change_id == original.change_id;
            });
            QVERIFY(found != pending.end());
            QCOMPARE(found->document_id, original.document_id);
            QCOMPARE(found->delta_blob, original.delta_blob);
        }
        QVERIFY(restarted.openFile(dir.filePath(first_target)));
        QVERIFY(!restarted.editor()->isReadOnly());
        QCOMPARE(restarted.editor()->toPlainText(), QStringLiteral("external first"));
        QVERIFY(!QFile::exists(dir.filePath(first)));
        QVERIFY(!QFile::exists(dir.filePath(second)));
    }

    void keepBothAttachesPreviewBeforeAcceptingFirstKeystroke() {
        QTemporaryDir dir;
        const QString before = QStringLiteral("before.md"), candidate = QStringLiteral("candidate.md");
        QVERIFY(writeFile(dir.filePath(before), "base"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(dir.filePath(before)));
        const QString original_id = window.changeQueue().getLocalDocumentId(before);
        QVERIFY(QFile::rename(dir.filePath(before), dir.filePath(candidate)));
        QVERIFY(writeFile(dir.filePath(candidate), "independent external"));
        QVERIFY(window.openFile(dir.filePath(candidate)));
        QVERIFY(window.editor()->isReadOnly());
        QVERIFY(window.changeQueue().getLocalDocumentId(candidate).isEmpty());
        QString error;
        QVERIFY2(window.keepExternalFilesSeparate(original_id, &error), qPrintable(error));
        const QString candidate_id = window.changeQueue().getLocalDocumentId(candidate);
        QVERIFY(!candidate_id.isEmpty());
        QVERIFY(candidate_id != original_id);
        QVERIFY(!window.editor()->isReadOnly());
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        window.editor()->setTextCursor(cursor);
        QTest::keyClicks(window.editor(), "!");
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("independent external!"));
        QCOMPARE(storedText(window.changeQueue(), candidate_id), QStringLiteral("independent external!"));
        QCOMPARE(storedText(window.changeQueue(), original_id), QStringLiteral("base"));
        QVERIFY(window.editor()->saveFile());
        QCOMPARE(readFile(dir.filePath(candidate)), QByteArray("independent external!"));
        QCOMPARE(readFile(dir.filePath(before)), QByteArray("base"));
    }

    void failedExternalAssociationPreservesSelectionForRetry() {
        QTemporaryDir dir;
        const QString before = QStringLiteral("before.md"), after = QStringLiteral("edited.md");
        QVERIFY(writeFile(dir.filePath(before), "base"));
        QString id;
        QByteArray baseline;
        {
            ui::MainWindow window(dir.path());
            QVERIFY(window.openFile(dir.filePath(before)));
            id = window.changeQueue().getLocalDocumentId(before);
            baseline = window.changeQueue().getDocumentSnapshot(id);
            QVERIFY(QFile::rename(dir.filePath(before), dir.filePath(after)));
            QVERIFY(writeFile(dir.filePath(after), "external base"));
            const QString database = window.changeQueue().databasePath();
            QVERIFY(executeSql(database, QStringLiteral("CREATE TRIGGER reject_external_move BEFORE UPDATE ON sync_document_snapshots BEGIN SELECT RAISE(ABORT, 'association failed'); END")));
            QString error;
            QVERIFY(!window.resolveExternalMove(id, after, &error));
            QVERIFY(!error.isEmpty());
            QCOMPARE(window.changeQueue().getLocalDocumentId(before), id);
            QCOMPARE(window.changeQueue().getDocumentSnapshot(id), baseline);
            QCOMPARE(readFile(dir.filePath(after)), QByteArray("external base"));
            QVERIFY(!QFile::exists(dir.filePath(before)));
            QVERIFY(executeSql(database, QStringLiteral("DROP TRIGGER reject_external_move")));
        }
        ui::MainWindow restarted(dir.path());
        QString error;
        QVERIFY2(restarted.resolveExternalMove(id, after, &error), qPrintable(error));
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(after), id);
        QVERIFY(restarted.openFile(dir.filePath(after)));
        QCOMPARE(restarted.editor()->toPlainText(), QStringLiteral("external base"));
        QCOMPARE(storedText(restarted.changeQueue(), id), QStringLiteral("external base"));
    }

    void vaultSwitchFailureKeepsDirtyDocument_data() {
        QTest::addColumn<bool>("cancel");
        QTest::newRow("cancel") << true;
        QTest::newRow("save-fails") << false;
    }

    void vaultSwitchFailureKeepsDirtyDocument() {
        QFETCH(bool, cancel);
        QTemporaryDir first, second;
        const QString path = first.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "old"));
        ui::MainWindow window(first.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        const QString database = window.changeQueue().databasePath();
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QStringLiteral(" unsaved"));
        window.editor()->setFileWriter([](const QString &, const QByteArray &) -> core::SaveResult {
            return {false, QStringLiteral("Injected full disk"), {}};
        });
        QTimer::singleShot(0, [cancel] {
            for (auto *widget : QApplication::topLevelWidgets()) {
                if (auto *box = qobject_cast<QMessageBox *>(widget))
                    box->button(cancel ? QMessageBox::Cancel : QMessageBox::Save)->click();
            }
        });
        QVERIFY(!window.openVault(second.path()));
        QCOMPARE(window.editor()->filePath(), path);
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("old unsaved"));
        QVERIFY(window.editor()->document()->isModified());
        QCOMPARE(window.changeQueue().databasePath(), database);
        QCOMPARE(window.changeQueue().getLocalDocumentId(QStringLiteral("note.md")), id);
        QCOMPARE(storedText(window.changeQueue(), id), QStringLiteral("old unsaved"));
        QCOMPARE(readFile(path), QByteArray("old"));
        window.editor()->setFileWriter([](const QString &target, const QByteArray &bytes) {
            return core::AtomicFile::writeAtomic(target, bytes);
        });
        QVERIFY(window.editor()->saveFile());
        QCOMPARE(readFile(path), QByteArray("old unsaved"));
    }

    void vaultSwitchStopsOldSessionAndDoesNotPersistToken() {
        QTemporaryDir first;
        QTemporaryDir second;
        const QString path = first.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "old"));
        QTcpServer stalled;
        QVERIFY(stalled.listen(QHostAddress::LocalHost));
        ui::MainWindow window(first.path());
        QVERIFY(window.openFile(path));
        const QString id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(window.changeQueue().confirmRemoteDocument(id, id, QStringLiteral("7acfd816-e42d-4ad2-a304-08f6b083de55"), 1));
        window.configureSync(QUrl(QStringLiteral("http://127.0.0.1:%1").arg(stalled.serverPort())),
                             QStringLiteral("secret-token"), QStringLiteral("7acfd816-e42d-4ad2-a304-08f6b083de55"));
        const auto config = QJsonDocument::fromJson(readFile(first.filePath(QStringLiteral(".lotus/sync_config.json")))).object();
        QVERIFY(!config.contains(QStringLiteral("auth_token")));
        window.triggerSync();
        const auto status = [&] {
            QStringList labels;
            for (auto *label : window.findChildren<QLabel *>()) labels.append(label->text());
            return labels.join(QStringLiteral(" | "));
        };
        QTRY_VERIFY2_WITH_TIMEOUT(stalled.hasPendingConnections(), qPrintable(status()), 3000);
        auto *discovery = stalled.nextPendingConnection();
        QVERIFY(discovery);
        QTRY_VERIFY_WITH_TIMEOUT(discovery->peek(discovery->bytesAvailable()).contains("\r\n\r\n"), 3000);
        const auto state_request = discovery->readAll();
        QVERIFY(state_request.startsWith("GET /api/v1/server-state HTTP/"));
        QVERIFY(!state_request.toLower().contains("authorization:"));
        const QByteArray generation = "dfac9694-963a-4b4b-8e23-fb3fbfbdda65";
        const auto state = QJsonDocument(QJsonObject{{"generation", QString::fromLatin1(generation)},
            {"restore_protocol", 1}, {"restored", false}}).toJson(QJsonDocument::Compact);
        discovery->write("HTTP/1.1 200 OK\r\nConnection: close\r\nX-Lotus-Generation: " + generation
                         + "\r\nContent-Length: " + QByteArray::number(state.size()) + "\r\n\r\n" + state);
        discovery->disconnectFromHost();
        QTRY_VERIFY2_WITH_TIMEOUT(stalled.hasPendingConnections(), qPrintable(status()), 3000);
        auto *request = stalled.nextPendingConnection();
        QVERIFY(request);
        QTRY_VERIFY_WITH_TIMEOUT(request->peek(request->bytesAvailable()).contains("\r\n\r\n"), 3000);
        const QByteArray first_request = request->readAll();
        QVERIFY(first_request.startsWith("GET /api/v1/vaults/7acfd816-e42d-4ad2-a304-08f6b083de55/documents HTTP/"));
        QVERIFY(first_request.contains("Bearer secret-token"));
        QVERIFY(first_request.toLower().contains("x-lotus-generation: " + generation));
        auto cursor = window.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QStringLiteral(" saved"));
        QVERIFY(window.editor()->document()->isModified());
        QCOMPARE(storedText(window.changeQueue(), id), QStringLiteral("old saved"));
        auto *old_worker = window.syncWorker();
        QTimer::singleShot(0, [old_worker, id] {
            for (auto widget : QApplication::topLevelWidgets()) {
                if (auto box = qobject_cast<QMessageBox *>(widget)) box->button(QMessageBox::Save)->click();
            }
            // These queued deliveries outlive disconnect() and must be generation-guarded.
            bool failed_emitted = false, delta_emitted = false;
            std::thread late_signals([&] {
                failed_emitted = QMetaObject::invokeMethod(old_worker, "syncFailed", Qt::DirectConnection,
                    Q_ARG(QString, QStringLiteral("STALE OLD VAULT RESPONSE")));
                delta_emitted = QMetaObject::invokeMethod(old_worker, "remoteDeltasApplied", Qt::DirectConnection,
                    Q_ARG(QString, id));
            });
            late_signals.join();
            QVERIFY(failed_emitted);
            QVERIFY(delta_emitted);
        });
        QElapsedTimer switching;
        switching.start();
        QVERIFY(window.openVault(second.path()));
        QVERIFY2(switching.elapsed() < 2000, "Vault switch must cancel stalled HTTP instead of waiting for its timeout");
        QCoreApplication::processEvents();
        for (auto *label : window.findChildren<QLabel *>())
            QVERIFY(!label->text().contains(QStringLiteral("STALE OLD VAULT RESPONSE")));
        QCOMPARE(readFile(path), QByteArray("old saved"));
        QVERIFY(window.editor()->filePath().isEmpty());
        QVERIFY(window.editor()->toPlainText().isEmpty());
        QVERIFY(window.syncWorker() == nullptr);
        QVERIFY(window.changeQueue().allDocumentMappings().isEmpty());
        QVERIFY(!QFile::exists(second.filePath(QStringLiteral(".lotus/sync_config.json"))));
    }
};

int main(int argc, char **argv) {
    // Automated dialog acceptance has no desktop-portal response to complete a native request.
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication application(argc, argv);
    TestEditorSync tests;
    return QTest::qExec(&tests, argc, argv);
}
#include "test_editor_sync.moc"
