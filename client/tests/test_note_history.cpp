#include "core/vault.hpp"
#include "sync/change_queue.hpp"
#include "sync/http_transport.hpp"
#include "sync/note_history.hpp"
#include "sync/sync_worker.hpp"

#include <QFile>
#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

using namespace lotus_sync;

namespace {

bool write(const QString &path, const QByteArray &content) {
    QFile out(path);
    return out.open(QIODevice::WriteOnly) && out.write(content) == content.size();
}

} // namespace

class TestNoteHistory final : public QObject {
    Q_OBJECT

private slots:
    void recoversOnlyTheFileActuallyWritten() {
        QTemporaryDir temporary;
        QVERIFY(temporary.isValid());
        core::Vault vault;
        QVERIFY(vault.open(temporary.path()));
        const auto database = temporary.filePath(".lotus/history-test.sqlite");
        const auto oldPath = temporary.filePath("Before.md");
        const auto newPath = temporary.filePath("After.md");
        const QByteArray changed = QByteArray::fromHex("efbbbf") + QStringLiteral("До 😀\r\n").toUtf8();
        QString saved, failed;
        {
            ChangeQueue queue;
            QVERIFY(queue.open(database));
            QVERIFY(queue.ensureLocalDocument("Before.md", "stable", "local"));
            QVERIFY(queue.ensureLocalDocument("Never.md", "absent", "local"));
            QVERIFY(queue.beginRevision("stable", RevisionKind::Autosave, changed, &saved));
            QVERIFY(queue.beginRevision("absent", RevisionKind::Save, QByteArray("unsaved"), &failed));
            QVERIFY(!saved.isEmpty() && !failed.isEmpty());
            QVERIFY(queue.listRevisions("stable").isEmpty());
            QVERIFY(!queue.revisionBody("stable", saved));
            QVERIFY(write(oldPath, changed));
            QVERIFY(QFile::rename(oldPath, newPath));
            QVERIFY(queue.updateDocumentMetadata("stable", "After.md", false, 0));
        }
        {
            ChangeQueue queue;
            QVERIFY(queue.open(database));
            QString error;
            QVERIFY2(recoverRevisionIntents(queue, vault, &error), qPrintable(error));
            const auto versions = queue.listRevisions("stable");
            QCOMPARE(versions.size(), 1);
            QCOMPARE(versions.first().id, saved);
            QCOMPARE(versions.first().kind, RevisionKind::Autosave);
            QVERIFY(versions.first().pending);
            const auto body = queue.revisionBody("stable", saved);
            QVERIFY(body);
            QCOMPARE(*body, changed);
            QVERIFY(queue.listRevisions("absent").isEmpty());
            QVERIFY(!queue.revisionBody("absent", failed));
            QVERIFY(!queue.revisionBody("absent", saved));
            QString duplicate;
            QVERIFY(queue.beginRevision("stable", RevisionKind::Save, changed, &duplicate));
            QVERIFY(duplicate.isEmpty());
            QVERIFY(queue.finishRevision(duplicate));
            QString empty;
            QVERIFY(queue.beginRevision("stable", RevisionKind::Save, {}, &empty));
            QVERIFY(!empty.isEmpty());
            QVERIFY(write(newPath, {}));
            QVERIFY(queue.finishRevision(empty));
            QCOMPARE(queue.listRevisions("stable").size(), 2);
            QVERIFY(queue.revisionBody("stable", empty).has_value());
            QVERIFY(queue.revisionBody("stable", empty)->isEmpty());
        }
    }

    void backgroundWorkerResumesOfflineRevisionAndReadsItBack() {
        QTemporaryDir temporary;
        QVERIFY(temporary.isValid());
        QTcpServer portProbe;
        QVERIFY(portProbe.listen(QHostAddress::LocalHost, 0));
        const auto port = portProbe.serverPort();
        portProbe.close();
        const auto url = QUrl(QStringLiteral("http://127.0.0.1:%1").arg(port));
        QProcess server;
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("LOTUS_BIND_ADDRESS", QStringLiteral("127.0.0.1:%1").arg(port));
        environment.insert("LOTUS_DATABASE_PATH", temporary.filePath("server.sqlite"));
        environment.insert("LOTUS_STORAGE_PATH", temporary.filePath("server-storage"));
        environment.insert("LOTUS_JWT_SECRET", QStringLiteral("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
        environment.insert("LOTUS_PBKDF2_ITERATIONS", "1000");
        environment.remove("LOTUS_SYNC_PRUNE");
        server.setProcessEnvironment(environment);
        server.start(QStringLiteral(LOTUS_SERVER_BIN), {});
        QVERIFY2(server.waitForStarted(5000), qPrintable(server.errorString()));
        const auto stop = qScopeGuard([&] {
            server.terminate();
            if (!server.waitForFinished(3000)) { server.kill(); server.waitForFinished(3000); }
        });
        const auto ready = [&] {
            QTcpSocket socket;
            socket.connectToHost(QHostAddress::LocalHost, port);
            return socket.waitForConnected(50);
        };
        QTRY_VERIFY_WITH_TIMEOUT(ready(), 8000);

        auto transport = std::make_shared<HttpSyncTransport>(url);
        const auto account = transport->registerUser("history_owner", "Password123!");
        QVERIFY2(account.success, qPrintable(account.error_message));
        const auto remoteVault = transport->createVault(account.token, "History fixture");
        QVERIFY2(remoteVault.success, qPrintable(remoteVault.error_message));
        const auto remoteNote = transport->upsertDocument(account.token, remoteVault.vault_id, "Offline.md");
        QVERIFY2(remoteNote.success, qPrintable(remoteNote.error_message));

        QTemporaryDir local;
        core::Vault vault;
        QVERIFY(vault.open(local.path()));
        const auto file = local.filePath("Offline.md");
        const auto database = local.filePath(".lotus/history.sqlite");
        ChangeQueue queue;
        QVERIFY(queue.open(database));
        QVERIFY(queue.bindRemoteVault(url.toString(), remoteVault.vault_id));
        QVERIFY(queue.ensureLocalDocument("Offline.md", "stable", remoteVault.vault_id));
        QVERIFY(queue.confirmRemoteDocument("stable", remoteNote.document_id, remoteVault.vault_id,
                                            remoteNote.info.version, "Offline.md"));
        const QByteArray bytes = QByteArray::fromHex("efbbbf") + QByteArray(revisionChunkSize, 'x') + "\r\n";
        const auto note = SynchronizedDocument::create();
        const auto snapshot = note.encodeUpdate();
        QVERIFY(queue.setDocumentSnapshot("stable", QByteArray(reinterpret_cast<const char *>(snapshot.data()), snapshot.size())));
        QString revisionId, emptyId;
        QVERIFY(queue.beginRevision("stable", RevisionKind::Save, bytes, &revisionId));
        QVERIFY(write(file, bytes));
        QVERIFY(queue.finishRevision(revisionId));
        QCOMPARE(queue.listRevisions("stable").size(), 1);
        auto staged = transport->startRevision(account.token, remoteNote.document_id, queue.listRevisions("stable").first());
        QVERIFY2(staged.success && staged.info.pending, qPrintable(staged.error));
        staged = transport->uploadRevisionChunk(account.token, remoteNote.document_id, revisionId, 0, bytes.left(revisionChunkSize));
        QVERIFY2(staged.success && staged.info.pending, qPrintable(staged.error));
        QCOMPARE(staged.next_offset, quint64(revisionChunkSize));
        QVERIFY(queue.beginRevision("stable", RevisionKind::Autosave, {}, &emptyId));
        QVERIFY(write(file, {}));
        QVERIFY(queue.finishRevision(emptyId));

        SyncWorker worker(database, transport);
        QSignalSpy published(&worker, &SyncWorker::revisionHistoryChanged);
        QSignalSpy catalog(&worker, &SyncWorker::revisionHistoryReady);
        QSignalSpy preview(&worker, &SyncWorker::revisionBodyReady);
        worker.setAuthToken(account.token);
        worker.configureVault(local.path(), remoteVault.vault_id);
        worker.triggerSync();
        QTRY_COMPARE_WITH_TIMEOUT(published.size(), 2, 10000);
        const auto localHistory = queue.listRevisions("stable");
        QCOMPARE(localHistory.size(), 2);
        for (const auto &revision : localHistory) {
            QVERIFY(!revision.pending);
            QCOMPARE(revision.author, account.username);
            QVERIFY(revision.sequence > 0);
        }

        worker.requestRevisionHistory("stable");
        QTRY_COMPARE_WITH_TIMEOUT(catalog.size(), 1, 5000);
        QCOMPARE(catalog.first().at(2).toString(), QString());
        const auto versions = qvariant_cast<QList<RevisionInfo>>(catalog.first().at(1));
        QCOMPARE(versions.size(), 2);
        QCOMPARE(versions.first().id, emptyId);
        QCOMPARE(versions.last().id, revisionId);
        worker.requestRevisionBody("stable", versions.last());
        QTRY_COMPARE_WITH_TIMEOUT(preview.size(), 1, 5000);
        QCOMPARE(preview.first().at(1).toString(), revisionId);
        QCOMPARE(preview.first().at(3).toString(), QString());
        QCOMPARE(preview.first().at(2).toByteArray(), bytes);
        worker.requestRevisionBody("stable", versions.first());
        QTRY_COMPARE_WITH_TIMEOUT(preview.size(), 2, 5000);
        QCOMPARE(preview.last().at(1).toString(), emptyId);
        QCOMPARE(preview.last().at(3).toString(), QString());
        QVERIFY(preview.last().at(2).toByteArray().isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestNoteHistory)
#include "test_note_history.moc"
