#include "ui/main_window.hpp"
#include "loopback_sync_server.hpp"
#include "sync/http_transport.hpp"
#include "sync/sync_engine.hpp"
#include "sync/checkpoint_recovery.hpp"

#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QLabel>
#include <QProcess>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <cstdlib>
#include <cerrno>
#include <cstdio>
#include <sys/stat.h>

static bool failPublishedWrite = false;
static bool publicationObserved = false;
extern "C" int __real_renameat2(int, const char *, int, const char *, unsigned);
extern "C" int __wrap_renameat2(int from, const char *source, int to, const char *destination, unsigned flags) {
    const int result = __real_renameat2(from, source, to, destination, flags);
    if (result == 0 && failPublishedWrite && flags == RENAME_EXCHANGE) publicationObserved = true;
    return result;
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    struct stat info{};
    if (publicationObserved && ::fstat(fd, &info) == 0 && S_ISDIR(info.st_mode)) {
        publicationObserved = false;
        failPublishedWrite = false;
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

static bool writeFile(const QString &path, const QByteArray &bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

static QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

static QByteArray bytes(const std::vector<uint8_t> &data) {
    return {reinterpret_cast<const char *>(data.data()), qsizetype(data.size())};
}

static bool receive(ui::MainWindow &window, const QString &id, const QString &text, bool corrupt = false) {
    const auto baseline = window.changeQueue().getDocumentSnapshot(id);
    auto remote = lotus_sync::SynchronizedDocument::create(230);
    remote.applyUpdate({baseline.begin(), baseline.end()});
    const auto delta = remote.replaceText(text.toStdString());
    lotus_sync::test::LoopbackSyncServer server;
    auto transport = std::make_shared<lotus_sync::HttpSyncTransport>(server.url(), 5000);
    if (!window.changeQueue().confirmRemoteDocument(id, id, QStringLiteral("vault"), 1)) return false;
    server.addRemoteDelta(id, remote.clientId(), 1, bytes(delta));
    if (corrupt) server.addRemoteDelta(id, remote.clientId(), 2, QByteArray("invalid CRDT update"));
    auto target = lotus_sync::SynchronizedDocument::create(231);
    target.applyUpdate({baseline.begin(), baseline.end()});
    lotus_sync::SyncEngine engine(window.changeQueue(), transport);
    int applied = 0;
    const bool success = engine.pullAndApplyRemoteDeltas(id, target, &applied);
    return success == !corrupt && applied == 1;
}

class TestCheckpointRecovery : public QObject {
    Q_OBJECT
private slots:
    void cleanup() { failPublishedWrite = false; publicationObserved = false; }

    void restoredReplicaAndMissingEditsCommitTogether() {
        using namespace lotus_sync;
        QTemporaryDir directory;
        const auto path = directory.filePath("recovery.sqlite");
        const QString vault = QStringLiteral("11d685e9-aa89-4a4c-9ca2-beeb2b9d0f6e");
        const QString note = QStringLiteral("9f9862ec-8263-4398-8b01-babbdf139f61");
        const QString previous = QStringLiteral("3c7e0170-f996-45c6-abc7-1f89f00af5e2");
        const QString restored = QStringLiteral("3bd14514-5859-4ac4-89f0-f48ac163316d");
        auto serverDoc = SynchronizedDocument::create(391);
        (void)serverDoc.replaceText("keep-x");
        const auto backup = serverDoc.encodeUpdate();
        auto editor = SynchronizedDocument::create(392);
        editor.applyUpdate(backup);
        (void)editor.editText(5, 1, "Ω");
        auto restoredPeer = SynchronizedDocument::create(393);
        restoredPeer.applyUpdate(backup);
        const auto concurrent = restoredPeer.editText(0, 0, "peer-");
        test::LoopbackSyncServer server;
        server.addRemoteDelta(note, 391, 1, bytes(backup), 1);
        server.addRemoteDelta(note, 393, 2, bytes(concurrent), 2);

        ChangeQueue queue;
        QVERIFY(queue.open(path));
        QVERIFY(queue.ensureLocalDocument("restore.md", note, vault));
        QVERIFY(queue.confirmRemoteDocument(note, note, vault, 1));
        const auto localBefore = bytes(editor.encodeUpdate());
        QVERIFY(queue.commitRemoteCheckpoint(note, localBefore, 39));
        QString error;
        QVERIFY(queue.stageServerGeneration(previous, vault, false, true, {}, &error));
        QVERIFY(queue.stageServerGeneration(restored, vault, true, true,
            {{note, {false}}}, &error));
        QCOMPARE(queue.pendingReplicaRecovery(), QStringList{note});
        QCOMPARE(queue.getDocumentCursor(note), qint64(0));

        const auto name = QStringLiteral("restored_replica_failure_injection");
        {
            auto database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            database.setDatabaseName(path);
            QVERIFY(database.open());
            QSqlQuery query(database);
            QVERIFY(query.exec(QStringLiteral(
                "CREATE TRIGGER fail_outbox BEFORE INSERT ON sync_change_queue "
                "BEGIN SELECT RAISE(ABORT, 'recovery outbox failed'); END")));
            auto transport = std::make_shared<HttpSyncTransport>(server.url());
            SyncEngine engine(queue, transport);
            int pulled = 0;
            QVERIFY(!engine.recoverReplica(restored, note, note, editor, &pulled, &error));
            QVERIFY(error.contains(QStringLiteral("recovery outbox failed")));
            QCOMPARE(pulled, 0);
            QCOMPARE(editor.getText(), std::string("keep-Ω"));
            QCOMPARE(queue.getDocumentSnapshot(note), localBefore);
            QCOMPARE(queue.getDocumentCursor(note), qint64(0));
            QCOMPARE(queue.pendingReplicaRecovery(), QStringList{note});
            QCOMPARE(queue.pendingCount(), 0);
            QVERIFY(query.exec(QStringLiteral("DROP TRIGGER fail_outbox")));

            queue.close();
            QVERIFY(queue.open(path));
            QCOMPARE(queue.serverGeneration(), restored);
            QVERIFY2(engine.recoverReplica(restored, note, note, editor, &pulled, &error), qPrintable(error));
            QCOMPARE(pulled, 2);
        }
        QSqlDatabase::removeDatabase(name);
        QCOMPARE(queue.getDocumentCursor(note), qint64(2));
        QVERIFY(queue.pendingReplicaRecovery().isEmpty());
        QCOMPARE(editor.getText(), std::string("peer-keep-Ω"));
        const auto outbox = queue.peekPending();
        QCOMPARE(outbox.size(), 1);
        QVERIFY(outbox.first().change_id.startsWith(QStringLiteral("recovery:") + restored));
        restoredPeer.applyUpdate({outbox.first().delta_blob.begin(), outbox.first().delta_blob.end()});
        QCOMPARE(restoredPeer.getText(), editor.getText());
    }

    void metadataMoveSurvivesProcessCrash() {
        QTemporaryDir directory;
        const auto original = QByteArray::fromHex("efbbbf") + QByteArray("Metadataneedle\r\n");
        QVERIFY(writeFile(directory.filePath("old.md"), original));
        QString id;
        {
            ui::MainWindow window(directory.path());
            QVERIFY(window.openFile(directory.filePath("old.md")));
            id = window.changeQueue().getLocalDocumentId("old.md");
        }
        QProcess crashed;
        crashed.start(QCoreApplication::applicationFilePath(), {"--metadata-move-crash-child", directory.path()});
        QVERIFY(crashed.waitForFinished(10000));
        QCOMPARE(crashed.exitStatus(), QProcess::NormalExit);
        QCOMPARE(crashed.exitCode(), 77);
        QVERIFY(!QFile::exists(directory.filePath("old.md")));
        QCOMPARE(readFile(directory.filePath("new.md")), original);
        QProcess recovered;
        recovered.start(QCoreApplication::applicationFilePath(), {"--receive-recover-child", directory.path()});
        QVERIFY(recovered.waitForFinished(10000));
        QCOMPARE(recovered.exitStatus(), QProcess::NormalExit);
        QCOMPARE(recovered.exitCode(), 0);
        lotus_sync::ChangeQueue queue;
        QVERIFY(queue.open(directory.filePath(".lotus/sync_queue.sqlite")));
        QCOMPARE(queue.documents().size(), 1);
        QCOMPARE(queue.getLocalDocumentId("new.md"), id);
        QVERIFY(queue.pendingDocumentMoves().isEmpty());
        QVERIFY(!QFile::exists(directory.filePath("old.md")));
        QCOMPARE(readFile(directory.filePath("new.md")), original);
        indexer::Database index;
        QVERIFY(index.open(directory.filePath(".lotus/index.db")));
        const auto matches = index.search("Metadataneedle");
        QCOMPARE(matches.size(), 1);
        QCOMPARE(matches.front().path, QStringLiteral("new.md"));
    }

    void metadataIndexFailureRecovers_data() {
        QTest::addColumn<bool>("deleted");
        QTest::addColumn<bool>("restart");
        QTest::newRow("rename-retry") << false << false;
        QTest::newRow("delete-retry") << true << false;
        QTest::newRow("rename-restart") << false << true;
        QTest::newRow("delete-restart") << true << true;
    }

    void metadataIndexFailureRecovers() {
        QFETCH(bool, deleted);
        QFETCH(bool, restart);
        QTemporaryDir directory;
        QVERIFY(writeFile(directory.filePath("old.md"), "Metadataneedle"));
        auto window = std::make_unique<ui::MainWindow>(directory.path());
        QVERIFY(window->openFile(directory.filePath("old.md")));
        const auto id = window->changeQueue().getLocalDocumentId("old.md");
        QVERIFY(window->editor()->saveFile());
        indexer::Database index;
        QVERIFY(index.open(directory.filePath(".lotus/index.db")));
        QCOMPARE(index.search("Metadataneedle").size(), 1);
        const auto connection = QStringLiteral("metadata_index_failure");
        {
            auto database = QSqlDatabase::addDatabase("QSQLITE", connection);
            database.setDatabaseName(directory.filePath(".lotus/index.db"));
            QVERIFY(database.open());
            QSqlQuery query(database);
            QVERIFY(query.exec("CREATE TRIGGER fail_index_delete BEFORE DELETE ON notes BEGIN SELECT RAISE(ABORT, 'index removal failed'); END"));
            database.close();
        }
        QSqlDatabase::removeDatabase(connection);
        if (deleted) QVERIFY(QFile::remove(directory.filePath("old.md")));
        else QVERIFY(QFile::rename(directory.filePath("old.md"), directory.filePath("new.md")));
        const QString destination = deleted ? QStringLiteral("old.md") : QStringLiteral("new.md");
        QVERIFY(window->changeQueue().applyRemoteMetadata(id, destination, destination, 2, deleted));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "onDocumentMetadataChanged", Q_ARG(QString, id),
            Q_ARG(QString, QStringLiteral("old.md")), Q_ARG(QString, destination), Q_ARG(bool, deleted)));
        {
            auto database = QSqlDatabase::addDatabase("QSQLITE", connection);
            database.setDatabaseName(directory.filePath(".lotus/index.db"));
            QVERIFY(database.open());
            QSqlQuery query(database);
            QVERIFY(query.exec("DROP TRIGGER fail_index_delete"));
            database.close();
        }
        QSqlDatabase::removeDatabase(connection);
        if (restart) {
            window.reset();
            window = std::make_unique<ui::MainWindow>(directory.path());
        } else {
            QVERIFY(QMetaObject::invokeMethod(window.get(), "onSyncCompleted", Q_ARG(int, 0), Q_ARG(int, 0)));
            if (!deleted) QVERIFY(QMetaObject::invokeMethod(window.get(), "onRemoteDeltasApplied", Q_ARG(QString, id)));
        }
        const auto results = index.search("Metadataneedle");
        QCOMPARE(results.size(), deleted ? 0 : 1);
        if (!deleted) QCOMPARE(results.front().path, QStringLiteral("new.md"));
    }

    void publishedWriteFailureDoesNotAcknowledgeFile_data() {
        QTest::addColumn<bool>("active");
        QTest::newRow("editor-save") << true;
        QTest::newRow("inactive-materialization") << false;
    }

    void publishedWriteFailureDoesNotAcknowledgeFile() {
        QFETCH(bool, active);
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        const auto other = dir.filePath(QStringLiteral("other.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        QVERIFY(writeFile(other, "Other text"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        const auto baseline = window.changeQueue().getDocumentFileHash(id);
        if (!active) QVERIFY(window.openFile(other));
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        const int pending = window.changeQueue().pendingCount();
        failPublishedWrite = true;
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QVERIFY(!failPublishedWrite);
        QCOMPARE(readFile(path), QByteArray("Recoveredneedle"));
        QCOMPARE(window.changeQueue().getDocumentFileHash(id), baseline);
        QCOMPARE(window.changeQueue().getDocumentCursor(id), int64_t(101));
        indexer::Database index;
        QVERIFY(index.open(dir.filePath(QStringLiteral(".lotus/index.db"))));
        QVERIFY(index.search(QStringLiteral("Recoveredneedle")).isEmpty());
        if (active) {
            QVERIFY(window.editor()->document()->isModified());
            QCOMPARE(window.editor()->savedBytes(), QByteArray("Oldneedle"));
            QVERIFY(window.editor()->saveFile());
            QVERIFY(!window.editor()->document()->isModified());
        } else {
            QVERIFY(QMetaObject::invokeMethod(&window, "onSyncCompleted", Q_ARG(int, 0), Q_ARG(int, 0)));
        }
        QCOMPARE(window.changeQueue().getDocumentFileHash(id), QCryptographicHash::hash(readFile(path), QCryptographicHash::Sha256));
        QCOMPARE(index.search(QStringLiteral("Recoveredneedle")).size(), 1);
        QCOMPARE(window.changeQueue().pendingCount(), pending);
        QVERIFY(QDir(dir.filePath(QStringLiteral(".lotus/recovery/.pending"))).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    }

    void restartRestoresFileAndSearch_data() {
        QTest::addColumn<bool>("corrupt");
        QTest::addColumn<bool>("external");
        QTest::newRow("after-checkpoint") << false << false;
        QTest::newRow("valid-prefix-before-corruption") << true << false;
        QTest::newRow("external-edit-before-restart") << true << true;
    }

    void restartRestoresFileAndSearch() {
        QFETCH(bool, corrupt);
        QFETCH(bool, external);
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("note.md"));
        const QByteArray original = QByteArray::fromHex("efbbbf") + "Oldneedle\r\n";
        const QByteArray outside = QByteArray::fromHex("efbbbf") + "Externalneedle\r\n";
        QVERIFY(writeFile(path, original));
        QProcess writer;
        writer.start(QCoreApplication::applicationFilePath(), {"--receive-crash-child", dir.path(), corrupt ? "corrupt" : "valid"});
        QVERIFY(writer.waitForFinished(30000));
        QCOMPARE(writer.exitCode(), 73);
        QCOMPARE(readFile(path), original);
        if (external) QVERIFY(writeFile(path, outside));
        QProcess reader;
        reader.start(QCoreApplication::applicationFilePath(), {"--receive-recover-child", dir.path()});
        QVERIFY(reader.waitForFinished(30000));
        QCOMPARE(reader.exitCode(), 0);
        QCOMPARE(readFile(path), QByteArray::fromHex("efbbbf") + QString::fromUtf8("Recoveredneedle Привет 😀\r\n\r\n").toUtf8());
        indexer::Database index;
        QVERIFY(index.open(dir.filePath(QStringLiteral(".lotus/index.db"))));
        QCOMPARE(index.search(QStringLiteral("Recoveredneedle")).size(), 1);
        QVERIFY(index.search(QStringLiteral("Oldneedle")).isEmpty());
        lotus_sync::ChangeQueue queue;
        QVERIFY(queue.open(dir.filePath(QStringLiteral(".lotus/sync_queue.sqlite"))));
        const auto id = queue.getLocalDocumentId(QStringLiteral("note.md"));
        QCOMPARE(queue.getDocumentCursor(id), int64_t(101));
        QCOMPARE(queue.pendingCount(), 1);
        const QDir recovery(dir.filePath(QStringLiteral(".lotus/recovery")));
        const auto copies = recovery.entryList({QStringLiteral("*.md")}, QDir::Files);
        QCOMPARE(copies.size(), external ? 1 : 0);
        if (external) QCOMPARE(readFile(recovery.filePath(copies.first())), outside);
        // A second restart must not create another recovery copy or outgoing delta.
        reader.start(QCoreApplication::applicationFilePath(), {"--receive-recover-child", dir.path()});
        QVERIFY(reader.waitForFinished(30000));
        QCOMPARE(reader.exitCode(), 0);
        QCOMPARE(recovery.entryList({QStringLiteral("*.md")}, QDir::Files).size(), copies.size());
        QCOMPARE(queue.pendingCount(), 1);
    }

    void inactiveReceiveUpdatesFileAndSearch() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        const auto other = dir.filePath(QStringLiteral("other.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        QVERIFY(writeFile(other, "Active text"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(window.openFile(other));
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle"), true));
        const int pending = window.changeQueue().pendingCount();
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QCOMPARE(readFile(path), QByteArray("Recoveredneedle"));
        QCOMPARE(window.editor()->filePath(), other);
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("Active text"));
        QCOMPARE(window.changeQueue().pendingCount(), pending);
        indexer::Database index;
        QVERIFY(index.open(dir.filePath(QStringLiteral(".lotus/index.db"))));
        QCOMPARE(index.search(QStringLiteral("Recoveredneedle")).size(), 1);
        QVERIFY(index.search(QStringLiteral("Oldneedle")).isEmpty());
    }

    void openingRecoveredFileRefreshesSearch() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        QVERIFY(window.openFile(path));
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("Recoveredneedle"));
        indexer::Database index;
        QVERIFY(index.open(dir.filePath(QStringLiteral(".lotus/index.db"))));
        QCOMPARE(index.search(QStringLiteral("Recoveredneedle")).size(), 1);
        QVERIFY(index.search(QStringLiteral("Oldneedle")).isEmpty());
    }

    void identicalMixedEndingsAreNotRewritten() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        const QByteArray original = QByteArray::fromHex("efbbbf") + "One\r\nTwo\nThree\r";
        QVERIFY(writeFile(path, original));
        {
            ui::MainWindow window(dir.path());
            QVERIFY(window.openFile(path));
        }
        struct stat before{}, after{};
        QVERIFY(::stat(path.toLocal8Bit().constData(), &before) == 0);
        ui::MainWindow restarted(dir.path());
        QVERIFY(::stat(path.toLocal8Bit().constData(), &after) == 0);
        QCOMPARE(after.st_ino, before.st_ino);
        QCOMPARE(readFile(path), original);
    }

    void failedProjectionCanRetry_data() {
        QTest::addColumn<QString>("failure");
        QTest::newRow("file-write") << QStringLiteral("file");
        QTest::newRow("index-write") << QStringLiteral("index");
        QTest::newRow("file-hash-write") << QStringLiteral("hash");
    }

    void failedProjectionCanRetry() {
        QFETCH(QString, failure);
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        const auto backup = dir.filePath(QStringLiteral("old.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        const auto baseline = window.changeQueue().getDocumentFileHash(id);
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        const auto metadata = window.changeQueue().document(id);
        QVERIFY(metadata.has_value());
        const int pending = window.changeQueue().pendingCount();
        indexer::Database index;
        QVERIFY(index.open(dir.filePath(QStringLiteral(".lotus/index.db"))));
        const QString connection = QStringLiteral("recovery-injection");
        {
            auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(failure == "index" ? dir.filePath(QStringLiteral(".lotus/index.db")) : window.changeQueue().databasePath());
            QVERIFY(db.open());
            QSqlQuery query(db);
            if (failure == "file") {
                QVERIFY(QFile::rename(path, backup));
                QVERIFY(QDir().mkdir(path));
            } else {
                const auto table = failure == "index" ? "notes" : "sync_document_files";
                QVERIFY(query.exec(QStringLiteral("CREATE TRIGGER fail_projection BEFORE UPDATE ON %1 BEGIN SELECT RAISE(ABORT, 'projection failed'); END").arg(QLatin1String(table))));
            }
            core::Vault vault(dir.path());
            auto result = lotus_sync::materializeCheckpoint(window.changeQueue(), vault, index, *metadata);
            QVERIFY(!result.success);
            QVERIFY(!result.error.isEmpty());
            QCOMPARE(window.changeQueue().getDocumentFileHash(id), baseline);
            QCOMPARE(window.changeQueue().getDocumentCursor(id), int64_t(101));
            if (failure == "file") {
                QVERIFY(QDir().rmdir(path));
                QVERIFY(QFile::rename(backup, path));
            } else {
                QVERIFY(query.exec(QStringLiteral("DROP TRIGGER fail_projection")));
                QCOMPARE(readFile(path), QByteArray("Recoveredneedle"));
            }
            result = lotus_sync::materializeCheckpoint(window.changeQueue(), vault, index, *metadata);
            QVERIFY2(result.success, qPrintable(result.error));
            QCOMPARE(readFile(path), QByteArray("Recoveredneedle"));
            QCOMPARE(index.search(QStringLiteral("Recoveredneedle")).size(), 1);
            QCOMPARE(window.changeQueue().pendingCount(), pending);
            QCOMPARE(window.changeQueue().getDocumentFileHash(id), QCryptographicHash::hash(readFile(path), QCryptographicHash::Sha256));
            QVERIFY(QDir(dir.filePath(QStringLiteral(".lotus/recovery"))).entryList({QStringLiteral("*.md")}, QDir::Files).isEmpty());
        }
        QSqlDatabase::removeDatabase(connection);
    }

    void idleSyncRetriesFailedInactiveProjection_data() {
        QTest::addColumn<QString>("failure");
        QTest::newRow("file-write") << QStringLiteral("file");
        QTest::newRow("index-write") << QStringLiteral("index");
        QTest::newRow("file-hash-write") << QStringLiteral("hash");
    }

    void idleSyncRetriesFailedInactiveProjection() {
        QFETCH(QString, failure);
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        const auto backup = dir.filePath(QStringLiteral("old.md"));
        const auto active = dir.filePath(QStringLiteral("active.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        QVERIFY(writeFile(active, "Active text"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        const auto baseline = window.changeQueue().getDocumentFileHash(id);
        QVERIFY(window.openFile(active));
        window.editor()->moveCursor(QTextCursor::End);
        window.editor()->insertPlainText(QString::fromUtf8(" local 😀"));
        const auto activeText = window.editor()->toPlainText();
        QVERIFY(window.editor()->document()->isModified());
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        const int pending = window.changeQueue().pendingCount();
        const QString connection = QStringLiteral("idle-projection-injection");
        {
            auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(failure == "index" ? dir.filePath(QStringLiteral(".lotus/index.db")) : window.changeQueue().databasePath());
            QVERIFY(db.open());
            QSqlQuery query(db);
            if (failure == "file") {
                QVERIFY(QFile::rename(path, backup));
                QVERIFY(QDir().mkdir(path));
            } else {
                const auto table = failure == "index" ? "notes" : "sync_document_files";
                QVERIFY(query.exec(QStringLiteral("CREATE TRIGGER fail_projection BEFORE UPDATE ON %1 BEGIN SELECT RAISE(ABORT, 'projection failed'); END").arg(QLatin1String(table))));
            }
            QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
            QCOMPARE(window.changeQueue().getDocumentFileHash(id), baseline);
            QCOMPARE(window.changeQueue().getDocumentCursor(id), int64_t(101));
            if (failure == "file") {
                QVERIFY(QDir().rmdir(path));
                QVERIFY(QFile::rename(backup, path));
            } else {
                QVERIFY(query.exec(QStringLiteral("DROP TRIGGER fail_projection")));
            }
            QVERIFY(QMetaObject::invokeMethod(&window, "onSyncCompleted", Q_ARG(int, 0), Q_ARG(int, 0)));
            QCOMPARE(readFile(path), QByteArray("Recoveredneedle"));
            QCOMPARE(window.changeQueue().getDocumentFileHash(id), QCryptographicHash::hash(readFile(path), QCryptographicHash::Sha256));
            indexer::Database index;
            QVERIFY(index.open(dir.filePath(QStringLiteral(".lotus/index.db"))));
            QCOMPARE(index.search(QStringLiteral("Recoveredneedle")).size(), 1);
            QVERIFY(index.search(QStringLiteral("Oldneedle")).isEmpty());
            QCOMPARE(window.changeQueue().pendingCount(), pending);
            QCOMPARE(window.editor()->filePath(), active);
            QCOMPARE(window.editor()->toPlainText(), activeText);
            QVERIFY(window.editor()->document()->isModified());
            QCOMPARE(readFile(active), QByteArray("Active text"));
            for (const auto label : window.findChildren<QLabel *>()) {
                QVERIFY(label->isHidden() || (!label->text().startsWith(QStringLiteral("Changes are still in the editor:"))
                    && !label->text().startsWith(QStringLiteral("File recovery failed:"))));
            }
            QVERIFY(QDir(dir.filePath(QStringLiteral(".lotus/recovery"))).entryList({QStringLiteral("*.md")}, QDir::Files).isEmpty());

            // A successful projection leaves the retry set; later external edits stay untouched.
            QVERIFY(writeFile(path, "External after retry"));
            QVERIFY(QMetaObject::invokeMethod(&window, "onSyncCompleted", Q_ARG(int, 0), Q_ARG(int, 0)));
            QCOMPARE(readFile(path), QByteArray("External after retry"));
        }
        QSqlDatabase::removeDatabase(connection);
    }

    void vaultSwitchDropsFailedProjections() {
        QTemporaryDir first, second;
        const auto path = first.filePath(QStringLiteral("note.md"));
        const auto backup = first.filePath(QStringLiteral("old.md"));
        const auto active = first.filePath(QStringLiteral("active.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        QVERIFY(writeFile(active, "Active text"));
        ui::MainWindow window(first.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(window.openFile(active));
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        QVERIFY(QFile::rename(path, backup));
        QVERIFY(QDir().mkdir(path));
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QVERIFY(QDir().rmdir(path));
        QVERIFY(QFile::rename(backup, path));
        QVERIFY(window.openVault(second.path()));
        const auto secondPath = second.filePath(QStringLiteral("second.md"));
        QVERIFY(writeFile(secondPath, "Second vault external text"));
        QVERIFY(window.changeQueue().ensureLocalDocument(QStringLiteral("second.md"), id, QStringLiteral("second-vault")));
        auto replica = lotus_sync::SynchronizedDocument::create();
        (void)replica.replaceText("Should not be projected");
        QVERIFY(window.changeQueue().setDocumentSnapshot(id, bytes(replica.encodeUpdate())));
        QVERIFY(QMetaObject::invokeMethod(&window, "onSyncCompleted", Q_ARG(int, 0), Q_ARG(int, 0)));
        QCOMPARE(readFile(path), QByteArray("Oldneedle"));
        QCOMPARE(readFile(secondPath), QByteArray("Second vault external text"));
        QVERIFY(!QDir(second.filePath(QStringLiteral(".lotus/recovery"))).exists());
    }

    void editorSaveDropsFailedProjection() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        const auto backup = dir.filePath(QStringLiteral("old.md"));
        const auto active = dir.filePath(QStringLiteral("active.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        QVERIFY(writeFile(active, "Active text"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(window.openFile(active));
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        QVERIFY(QFile::rename(path, backup));
        QVERIFY(QDir().mkdir(path));
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QVERIFY(QDir().rmdir(path));
        QVERIFY(QFile::rename(backup, path));
        QVERIFY(window.openFile(path));
        QCOMPARE(readFile(path), QByteArray("Recoveredneedle"));
        QVERIFY(window.openFile(active));
        QVERIFY(writeFile(path, "External after editor save"));
        QVERIFY(QMetaObject::invokeMethod(&window, "onSyncCompleted", Q_ARG(int, 0), Q_ARG(int, 0)));
        QCOMPARE(readFile(path), QByteArray("External after editor save"));
    }

    void activeReceivePreservesExternalBytes() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        QVERIFY(writeFile(path, "Externalneedle\r\n"));
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QCOMPARE(readFile(path), QByteArray("Recoveredneedle"));
        QCOMPARE(window.editor()->toPlainText(), QStringLiteral("Recoveredneedle"));
        const QDir recovery(dir.filePath(QStringLiteral(".lotus/recovery")));
        const auto copies = recovery.entryList({QStringLiteral("*.md")}, QDir::Files);
        QCOMPARE(copies.size(), 1);
        QCOMPARE(readFile(recovery.filePath(copies.first())), QByteArray("Externalneedle\r\n"));
    }

    void invalidUtf8AndSymlinksStayUntouched() {
        QTemporaryDir dir, outside;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        const auto metadata = window.changeQueue().document(id);
        QVERIFY(metadata.has_value());
        indexer::Database index;
        QVERIFY(index.open(dir.filePath(QStringLiteral(".lotus/index.db"))));
        core::Vault vault(dir.path());
        const auto baseline = window.changeQueue().getDocumentFileHash(id);
        const auto invalid = QByteArray::fromHex("fffefd");
        QVERIFY(writeFile(path, invalid));
        QVERIFY(!lotus_sync::materializeCheckpoint(window.changeQueue(), vault, index, *metadata).success);
        QCOMPARE(readFile(path), invalid);
        const auto target = outside.filePath(QStringLiteral("outside.md"));
        QVERIFY(writeFile(target, "Do not touch"));
        QVERIFY(QFile::remove(path));
        QVERIFY(QFile::link(target, path));
        QVERIFY(!lotus_sync::materializeCheckpoint(window.changeQueue(), vault, index, *metadata).success);
        QCOMPARE(readFile(target), QByteArray("Do not touch"));
        QCOMPARE(window.changeQueue().getDocumentFileHash(id), baseline);
    }

    void directSaveCannotBypassFailedPreservation() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        const auto recovery = dir.filePath(QStringLiteral(".lotus/recovery"));
        QVERIFY(writeFile(path, "Oldneedle"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        QVERIFY(writeFile(path, "Externalneedle"));
        QVERIFY(writeFile(recovery, "blocks the recovery directory"));
        QVERIFY(QMetaObject::invokeMethod(&window, "onRemoteDeltasApplied", Q_ARG(QString, id)));
        QCOMPARE(readFile(path), QByteArray("Externalneedle"));
        QVERIFY(!window.editor()->saveFile());
        QCOMPARE(readFile(path), QByteArray("Externalneedle"));
        QVERIFY(QFile::remove(recovery));
        QVERIFY(window.editor()->saveFile());
        QCOMPARE(readFile(path), QByteArray("Recoveredneedle"));
        const auto copies = QDir(recovery).entryList({QStringLiteral("*.md")}, QDir::Files);
        QCOMPARE(copies.size(), 1);
        QCOMPARE(readFile(QDir(recovery).filePath(copies.first())), QByteArray("Externalneedle"));
    }

    void missingFileAndLegacyHash_data() {
        QTest::addColumn<bool>("missing");
        QTest::newRow("missing-file") << true;
        QTest::newRow("legacy-no-hash") << false;
    }

    void missingFileAndLegacyHash() {
        QFETCH(bool, missing);
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("note.md"));
        QVERIFY(writeFile(path, "Oldneedle"));
        ui::MainWindow window(dir.path());
        QVERIFY(window.openFile(path));
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        QVERIFY(receive(window, id, QStringLiteral("Recoveredneedle")));
        const auto metadata = window.changeQueue().document(id);
        QVERIFY(metadata.has_value());
        if (missing) {
            QVERIFY(QFile::remove(path));
        } else {
            const QString connection = QStringLiteral("legacy-hash-injection");
            {
                auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
                db.setDatabaseName(window.changeQueue().databasePath());
                QVERIFY(db.open());
                QVERIFY(QSqlQuery(db).exec(QStringLiteral("DELETE FROM sync_document_files")));
            }
            QSqlDatabase::removeDatabase(connection);
        }
        core::Vault vault(dir.path());
        indexer::Database index;
        QVERIFY(index.open(dir.filePath(QStringLiteral(".lotus/index.db"))));
        const auto result = lotus_sync::materializeCheckpoint(window.changeQueue(), vault, index, *metadata);
        QVERIFY2(result.success, qPrintable(result.error));
        QCOMPARE(readFile(path), QByteArray("Recoveredneedle"));
        QCOMPARE(result.preserved_path.isEmpty(), missing);
        if (!missing) QCOMPARE(readFile(result.preserved_path), QByteArray("Oldneedle"));
    }

    void partialSyncKeepsItsErrorVisible() {
        ui::MainWindow window;
        QVERIFY(QMetaObject::invokeMethod(&window, "onSyncStarted"));
        const QString error = QStringLiteral("damaged remote update");
        QVERIFY(QMetaObject::invokeMethod(&window, "onSyncFailed", Q_ARG(QString, error)));
        QVERIFY(QMetaObject::invokeMethod(&window, "onSyncCompleted", Q_ARG(int, 0), Q_ARG(int, 1)));
        bool visibleError = false;
        for (const auto label : window.findChildren<QLabel *>()) visibleError |= label->text().contains(error);
        QVERIFY(visibleError);
        QVERIFY(QMetaObject::invokeMethod(&window, "onSyncStarted"));
        QVERIFY(QMetaObject::invokeMethod(&window, "onSyncCompleted", Q_ARG(int, 0), Q_ARG(int, 0)));
        for (const auto label : window.findChildren<QLabel *>()) QVERIFY(!label->text().contains(error));
    }
};

int main(int argc, char **argv) {
    QApplication application(argc, argv);
    const auto args = application.arguments();
    if (args.size() == 3 && args[1] == "--metadata-move-crash-child") {
        ui::MainWindow window(args[2]);
        auto &queue = window.changeQueue();
        const auto id = queue.getLocalDocumentId("old.md");
        if (id.isEmpty() || !queue.stageDocumentMove(id, "old.md", "new.md")) std::_Exit(75);
        const auto moved = core::AtomicFile::movePreserving(QDir(args[2]).filePath("old.md"),
            QDir(args[2]).filePath("new.md"), args[2], QDir(args[2]).filePath(".lotus/recovery"));
        std::_Exit(moved.success ? 77 : 76);
    }
    if (args.size() == 4 && args[1] == "--receive-crash-child") {
        ui::MainWindow window(args[2]);
        if (!window.openFile(QDir(args[2]).filePath(QStringLiteral("note.md")))) std::_Exit(70);
        const auto id = window.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
        const bool committed = receive(window, id, QString::fromUtf8("Recoveredneedle Привет 😀\n\n"), args[3] == "corrupt");
        std::_Exit(committed ? 73 : 74);
    }
    if (args.size() == 3 && args[1] == "--receive-recover-child") {
        ui::MainWindow window(args[2]);
        return 0;
    }
    TestCheckpointRecovery test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_checkpoint_recovery.moc"
