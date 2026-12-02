#include "loopback_sync_server.hpp"
#include "sync/change_queue.hpp"
#include "sync/document_handle.hpp"
#include "sync/http_transport.hpp"
#include "sync/sync_engine.hpp"
#include "sync/sync_worker.hpp"

#include <QDir>
#include <QProcess>
#include <QSqlQuery>
#include <QSqlError>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QApplication>
#include <atomic>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace lotus_sync;

class TestSync : public QObject {
    Q_OBJECT

private slots:
    void test_concurrent_ui_sync_activity();
    void test_application_restart_with_queued_changes();
    void test_remote_checkpoint_contains_snapshot();
    void test_bootstrap_merges_and_checkpoints_atomically_data();
    void test_bootstrap_merges_and_checkpoints_atomically();
    void test_checkpoint_failure_preserves_document_data();
    void test_checkpoint_failure_preserves_document();
    void test_worker_reports_committed_prefix_data();
    void test_worker_reports_committed_prefix();
    void test_worker_does_not_notify_rolled_back_checkpoint();
    void test_valid_prefix_survives_process_exit();
    void test_positioned_edit_is_atomic();
    void batchEditTracksAnUnmovedParagraphAndUndoesOnce();
    void test_local_checkpoint_failure_preserves_all_state_data();
    void test_local_checkpoint_failure_preserves_all_state();
    void test_local_checkpoint_survives_process_exit();
};

namespace {
constexpr QStringView kSyncTestDocId = u"11111111-1111-4111-8111-111111111111";
} // namespace

static QByteArray bytes(const std::vector<uint8_t> &data) {
    return QByteArray(reinterpret_cast<const char *>(data.data()), data.size());
}

static std::vector<uint8_t> update(const QByteArray &data) {
    return {data.begin(), data.end()};
}

void TestSync::batchEditTracksAnUnmovedParagraphAndUndoesOnce() {
    auto doc = SynchronizedDocument::create();
    doc.insertText("default", 0, "table\nanchor 😀");
    const auto anchor = doc.createTextAnchor(8);
    const auto original = doc.getTextLength();
    QVERIFY_EXCEPTION_THROWN(doc.applyLocalEdits({{0, 6, nullptr, 0}, {original - 1, 0, "x", 1}}),
                             std::exception);
    QCOMPARE(doc.getText(), std::string("table\nanchor 😀"));
    doc.applyLocalEdits({{0, 6, nullptr, 0}, {original, 0, "\ntable", 6}});
    QCOMPARE(doc.getText(), std::string("anchor 😀\ntable"));
    QCOMPARE(doc.resolveTextAnchor(anchor).value(), 2u);
    QVERIFY(doc.undoLocal());
    QCOMPARE(doc.getText(), std::string("table\nanchor 😀"));
    QCOMPARE(doc.resolveTextAnchor(anchor).value(), 8u);
    QVERIFY(!doc.undoLocal());
}

void TestSync::test_bootstrap_merges_and_checkpoints_atomically_data() {
    QTest::addColumn<QString>("failure");
    QTest::newRow("retry-prune-race-and-merge") << QString();
    QTest::newRow("corrupt") << QStringLiteral("corrupt");
    QTest::newRow("missing-dependency") << QStringLiteral("dependent");
    QTest::newRow("cursor-rollback") << QStringLiteral("sqlite");
}

void TestSync::test_bootstrap_merges_and_checkpoints_atomically() {
    QFETCH(QString, failure);
    const QString docId = kSyncTestDocId.toString();
    lotus_sync::test::LoopbackSyncServer server;
    QByteArray checkpoint;
    QByteArray tail;
    int firstCall = 0;
    server.setPullHandler([&](const QString &, int64_t cursor) -> lotus_sync::test::LoopbackSyncServer::PullReply {
        if (++firstCall == 1) return {409, QStringLiteral("SNAPSHOT_REQUIRED"), {}, false, {}, 0, false};
        if (cursor != 20) return {200, {}, {}, false, checkpoint, 20, false};
        return {200, {}, {{21, 1, 0, tail, 1700000000}}, false, {}, 0, false};
    });
    auto transport = std::make_shared<HttpSyncTransport>(server.url(), 5000);
    QTemporaryDir dir;
    ChangeQueue queue("snapshot_bootstrap");
    QVERIFY(queue.open(dir.filePath("queue.sqlite")));
    auto remote = SynchronizedDocument::create(1001);
    remote.insertText("default", 0, "base");
    const auto baseline = remote.encodeUpdate();
    const auto vector = remote.stateVector();
    auto local = SynchronizedDocument::create(1002);
    local.applyUpdate(baseline);
    QVERIFY(queue.commitRemoteCheckpoint(docId, bytes(baseline), 10));
    auto offline = SynchronizedDocument::create(1003);
    offline.applyUpdate(baseline);
    offline.insertText("default", 0, "offline ");
    SyncEngine engine(queue, transport);
    QVERIFY(engine.persistLocalUpdate("vault", docId, local, bytes(offline.encodeUpdate(vector)), offline.clientId()));
    const auto old = queue.getDocumentSnapshot(docId);
    const auto key = queue.peekPending(1).first().change_id;
    remote.insertText("default", 4, " snapshot");
    checkpoint = failure == "corrupt" ? QByteArray::fromHex("ff")
        : bytes(failure == "dependent" ? remote.encodeUpdate(vector) : remote.encodeUpdate());
    const auto cut = remote.stateVector();
    remote.insertText("default", remote.getTextLength(), " tail");
    tail = bytes(remote.encodeUpdate(cut));
    if (failure == "sqlite") {
        QSqlQuery sql(QSqlDatabase::database("snapshot_bootstrap"));
        QVERIFY(sql.exec("CREATE TRIGGER reject_snapshot BEFORE UPDATE ON sync_document_cursors "
                         "BEGIN SELECT RAISE(ABORT,'injected rollback'); END"));
    }
    int applied = -1;
    QString error;
    if (failure.isEmpty()) {
        QVERIFY2(engine.pullAndApplyRemoteDeltas(docId, local, &applied, &error), qPrintable(error));
        QCOMPARE(applied, 2);
        QCOMPARE(server.pullCursors(), (QList<int64_t>{10, 10, 20}));
        QCOMPARE(queue.getDocumentCursor(docId), 21);
        QCOMPARE(local.getText(), std::string("offline base snapshot tail"));
        auto reopened = SynchronizedDocument::create();
        reopened.applyUpdate(update(queue.getDocumentSnapshot(docId)));
        QCOMPARE(reopened.getText(), local.getText());
    } else {
        QVERIFY(!engine.pullAndApplyRemoteDeltas(docId, local, &applied, &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(applied, 0);
        QCOMPARE(queue.getDocumentCursor(docId), 10);
        QCOMPARE(queue.getDocumentSnapshot(docId), old);
        QCOMPARE(local.getText(), std::string("offline base"));
    }
    QCOMPARE(queue.peekPending(1).first().change_id, key);
}

void TestSync::test_local_checkpoint_failure_preserves_all_state_data() {
    QTest::addColumn<QStringList>("setup");
    QTest::newRow("snapshot-write") << QStringList{QStringLiteral(
        "CREATE TRIGGER fail_local BEFORE UPDATE ON sync_document_snapshots BEGIN SELECT RAISE(ABORT, 'snapshot write failed'); END")};
    QTest::newRow("commit") << QStringList{
        QStringLiteral("CREATE TABLE injected_parent(id INTEGER PRIMARY KEY)"),
        QStringLiteral("CREATE TABLE injected_child(id INTEGER REFERENCES injected_parent(id) DEFERRABLE INITIALLY DEFERRED)"),
        QStringLiteral("CREATE TRIGGER fail_local AFTER UPDATE ON sync_document_snapshots BEGIN INSERT INTO injected_child VALUES(1); END")};
    QTest::newRow("sqlite-full") << QStringList{};
}

void TestSync::test_local_checkpoint_failure_preserves_all_state() {
    QFETCH(QStringList, setup);
    QTemporaryDir dir;
    const QString connection = QStringLiteral("local_checkpoint_failure");
    ChangeQueue queue(connection);
    QVERIFY(queue.open(dir.filePath(QStringLiteral("queue.sqlite"))));
    auto document = SynchronizedDocument::create(212);
    auto editor = SynchronizedDocument::create(213);
    editor.insertText("default", 0, "base");
    SyncEngine engine(queue, {});
    QVERIFY(engine.persistLocalUpdate("vault", "doc", document, bytes(editor.encodeUpdate()), editor.clientId()));
    const auto before = document.encodeUpdate();
    const auto stored = queue.getDocumentSnapshot("doc");
    const int pending = queue.pendingCount();
    QSqlQuery query(QSqlDatabase::database(connection));
    for (const auto &statement : setup) QVERIFY2(query.exec(statement), qPrintable(query.lastError().text()));
    if (setup.isEmpty()) {
        QVERIFY(query.exec("PRAGMA page_count"));
        QVERIFY(query.next());
        const int pages = query.value(0).toInt();
        QVERIFY(query.exec(QStringLiteral("PRAGMA max_page_count = %1").arg(pages)));
    }
    query.finish();
    const auto delta = bytes(editor.editText(4, 0, std::string(600000, 'x') + " Привет 😀\n\n"));
    QString error;
    QVERIFY(!engine.persistLocalUpdate("vault", "doc", document, delta, editor.clientId(), &error));
    QVERIFY2(!error.isEmpty(), "Persistence failure must reach the caller");
    if (setup.isEmpty()) QVERIFY2(error.contains("full", Qt::CaseInsensitive), qPrintable(error));
    QCOMPARE(document.encodeUpdate(), before);
    QCOMPARE(queue.getDocumentSnapshot("doc"), stored);
    QCOMPARE(queue.pendingCount(), pending);
    if (setup.isEmpty()) {
        QVERIFY(query.exec("PRAGMA max_page_count = 1073741823"));
    } else {
        QVERIFY(query.exec("DROP TRIGGER fail_local"));
    }
    query.finish();
    QVERIFY2(engine.persistLocalUpdate("vault", "doc", document, delta, editor.clientId(), &error), qPrintable(error));
    QCOMPARE(queue.pendingCount(), pending + 1);
    auto restored = SynchronizedDocument::create(214);
    restored.applyUpdate(update(queue.getDocumentSnapshot("doc")));
    auto peer = SynchronizedDocument::create(215);
    for (const auto &change : queue.peekPending(100)) peer.applyUpdate(update(change.delta_blob));
    QCOMPARE(document.getText(), editor.getText());
    QCOMPARE(restored.getText(), editor.getText());
    QCOMPARE(peer.getText(), editor.getText());
}

void TestSync::test_local_checkpoint_survives_process_exit() {
    QTemporaryDir dir;
    const QString database = dir.filePath(QStringLiteral("local-crash.sqlite"));
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), {"--durable-local-child", database});
    QVERIFY(child.waitForFinished(30000));
    QCOMPARE(child.exitCode(), 73);
    ChangeQueue queue(QStringLiteral("local_crash_reopened"));
    QVERIFY(queue.open(database));
    QCOMPARE(queue.pendingCount(), 1);
    auto restored = SynchronizedDocument::create(216);
    restored.applyUpdate(update(queue.getDocumentSnapshot("doc")));
    auto peer = SynchronizedDocument::create(217);
    for (const auto &change : queue.peekPending(100)) peer.applyUpdate(update(change.delta_blob));
    QCOMPARE(restored.getText(), std::string("Локально 😀\n\n"));
    QCOMPARE(peer.getText(), restored.getText());
}

void TestSync::test_positioned_edit_is_atomic() {
    auto document = SynchronizedDocument::create(210);
    document.insertText("default", 0, "я😀я");
    const auto original = document.encodeUpdate();
    // Insertion can fail after deletion; the published replica must retain both.
    QVERIFY_EXCEPTION_THROWN((void)document.editText(1, 2, std::string_view("\xFF", 1)), LotusCoreException);
    QCOMPARE(document.encodeUpdate(), original);
    QVERIFY_EXCEPTION_THROWN((void)document.editText(2, 1, "x"), LotusCoreException);
    QCOMPARE(document.encodeUpdate(), original);
    auto peer = SynchronizedDocument::create(211);
    peer.applyUpdate(original);
    const auto delta = document.editText(1, 2, "🚀\n\n");
    peer.applyUpdate(delta);
    QCOMPARE(document.getText(), std::string("я🚀\n\nя"));
    QCOMPARE(peer.getText(), document.getText());
}

void TestSync::test_remote_checkpoint_contains_snapshot() {
    const QString docId = kSyncTestDocId.toString();
    ChangeQueue queue(QStringLiteral("remote_checkpoint"));
    QVERIFY(queue.open(QStringLiteral(":memory:")));
    auto source = SynchronizedDocument::create(1);
    source.insertText("default", 0, "durable remote text");
    lotus_sync::test::LoopbackSyncServer server;
    server.addRemoteDelta(docId, 1, 0, bytes(source.encodeUpdate()));
    auto transport = std::make_shared<HttpSyncTransport>(server.url(), 5000);
    SyncEngine engine(queue, transport);
    auto target = SynchronizedDocument::create(2);
    QVERIFY(engine.pullAndApplyRemoteDeltas(docId, target));
    QCOMPARE(queue.getDocumentCursor(docId), int64_t(101));
    auto restored = SynchronizedDocument::create(3);
    restored.applyUpdate(update(queue.getDocumentSnapshot(docId)));
    QCOMPARE(restored.getText(), source.getText());
}

void TestSync::test_checkpoint_failure_preserves_document_data() {
    QTest::addColumn<QStringList>("setup");
    QTest::newRow("snapshot-write") << QStringList{QStringLiteral(
        "CREATE TRIGGER fail_remote BEFORE UPDATE ON sync_document_snapshots BEGIN SELECT RAISE(ABORT, 'remote snapshot write failed'); END")};
    QTest::newRow("cursor-write") << QStringList{QStringLiteral(
        "CREATE TRIGGER fail_remote BEFORE UPDATE ON sync_document_cursors BEGIN SELECT RAISE(ABORT, 'remote cursor write failed'); END")};
    QTest::newRow("commit") << QStringList{
        QStringLiteral("CREATE TABLE injected_parent(id INTEGER PRIMARY KEY)"),
        QStringLiteral("CREATE TABLE injected_child(id INTEGER REFERENCES injected_parent(id) DEFERRABLE INITIALLY DEFERRED)"),
        QStringLiteral("CREATE TRIGGER fail_remote AFTER UPDATE ON sync_document_cursors BEGIN INSERT INTO injected_child VALUES(1); END")};
    QTest::newRow("sqlite-full") << QStringList{};
}

void TestSync::test_checkpoint_failure_preserves_document() {
    QFETCH(QStringList, setup);
    const QString docId = kSyncTestDocId.toString();
    QTemporaryDir dir;
    const QString connection = QStringLiteral("checkpoint_failure");
    ChangeQueue queue(connection);
    QVERIFY(queue.open(dir.filePath(QStringLiteral("queue.sqlite"))));
    auto target = SynchronizedDocument::create(2);
    target.insertText("default", 0, "original");
    const auto original = bytes(target.encodeUpdate());
    QVERIFY(queue.commitRemoteCheckpoint(docId, original, 50));
    auto source = SynchronizedDocument::create(1);
    source.applyUpdate(target.encodeUpdate());
    source.insertText("default", source.getTextLength(), setup.isEmpty() ? std::string(600000, 'x') : " remote");
    lotus_sync::test::LoopbackSyncServer server;
    server.addRemoteDelta(docId, 1, 0, bytes(source.encodeUpdate()));
    auto transport = std::make_shared<HttpSyncTransport>(server.url(), 5000);
    QSqlQuery query(QSqlDatabase::database(connection));
    for (const auto &statement : setup) QVERIFY2(query.exec(statement), qPrintable(query.lastError().text()));
    if (setup.isEmpty()) {
        QVERIFY(query.exec("PRAGMA page_count"));
        QVERIFY(query.next());
        const int pages = query.value(0).toInt();
        QVERIFY(query.exec(QStringLiteral("PRAGMA max_page_count = %1").arg(pages)));
    }
    query.finish();
    SyncEngine engine(queue, transport);
    int applied = 17;
    QString error;
    QVERIFY(!engine.pullAndApplyRemoteDeltas(docId, target, &applied, &error));
    QCOMPARE(applied, 0);
    QVERIFY2(!error.isEmpty(), "Checkpoint failure must reach the caller");
    if (setup.isEmpty()) QVERIFY2(error.contains("full", Qt::CaseInsensitive), qPrintable(error));
    QCOMPARE(target.getText(), std::string("original"));
    QCOMPARE(queue.getDocumentCursor(docId), int64_t(50));
    QCOMPARE(queue.getDocumentSnapshot(docId), original);
    if (setup.isEmpty()) {
        QVERIFY(query.exec("PRAGMA max_page_count = 1073741823"));
    } else {
        QVERIFY(query.exec("DROP TRIGGER fail_remote"));
    }
    query.finish();
    QVERIFY2(engine.pullAndApplyRemoteDeltas(docId, target, &applied, &error), qPrintable(error));
    QCOMPARE(applied, 1);
    QCOMPARE(queue.getDocumentCursor(docId), int64_t(101));
    auto restored = SynchronizedDocument::create(3);
    restored.applyUpdate(update(queue.getDocumentSnapshot(docId)));
    QCOMPARE(restored.getText(), source.getText());
    QCOMPARE(target.getText(), source.getText());
}

void TestSync::test_worker_reports_committed_prefix_data() {
    QTest::addColumn<bool>("corrupt");
    QTest::newRow("corrupt-next-delta") << true;
    QTest::newRow("network-next-page") << false;
}

void TestSync::test_worker_reports_committed_prefix() {
    QFETCH(bool, corrupt);
    const QString docId = kSyncTestDocId.toString();
    QTemporaryDir dir;
    const QString database = dir.filePath(QStringLiteral("worker.sqlite"));
    ChangeQueue observer(QStringLiteral("worker_prefix_observer"));
    QVERIFY(observer.open(database));
    auto source = SynchronizedDocument::create(230);
    source.insertText("default", 0, "Получено 😀");
    const auto first = bytes(source.encodeUpdate());
    const auto state = source.stateVector();
    source.insertText("default", source.getTextLength(), " и сохранено");
    const auto second = bytes(source.encodeUpdate(state));

    std::atomic<bool> repaired{false};
    lotus_sync::test::LoopbackSyncServer server;
    server.setPullHandler([&](const QString &, int64_t after) -> lotus_sync::test::LoopbackSyncServer::PullReply {
        if (after == 0) {
            QList<DeltaRecord> deltas{{101, 1, 0, first, 1700000000}};
            if (corrupt && !repaired.load()) {
                deltas.append({102, 1, 1, QByteArray("invalid CRDT update"), 1700000000});
            }
            return {200, {}, deltas, !corrupt, {}, 0, false};
        }
        if (after == 101 && !repaired.load()) {
            return {0, {}, {}, false, {}, 0, true};
        }
        if (after == 101) return {200, {}, {{102, 1, 1, second, 1700000000}}, false, {}, 0, false};
        return {200, {}, {}, false, {}, 0, false};
    });
    auto transport = std::make_shared<HttpSyncTransport>(server.url(), 5000);
    auto document = std::make_shared<SynchronizedDocument>(SynchronizedDocument::create(231));
    SyncWorker worker(database, transport);
    QSignalSpy completed(&worker, &SyncWorker::syncCompleted);
    QSignalSpy failed(&worker, &SyncWorker::syncFailed);
    QSignalSpy applied(&worker, &SyncWorker::remoteDeltasApplied);
    QList<int64_t> notifiedCursors;
    QStringList notifiedTexts;
    connect(&worker, &SyncWorker::remoteDeltasApplied, this, [&](const QString &id) {
        notifiedCursors.append(observer.getDocumentCursor(id));
        auto durable = SynchronizedDocument::create(232);
        durable.applyUpdate(update(observer.getDocumentSnapshot(id)));
        notifiedTexts.append(QString::fromStdString(durable.getText()));
    });
    worker.registerDocument(docId, document);
    worker.triggerSync();
    QTRY_COMPARE(completed.count(), 1);
    QCOMPARE(failed.count(), 1);
    QCOMPARE(applied.count(), 1);
    QCOMPARE(applied.at(0).at(0).toString(), docId);
    QCOMPARE(completed.at(0).at(1).toInt(), 1);
    QCOMPARE(notifiedCursors, QList<int64_t>{101});
    QCOMPARE(notifiedTexts, QStringList{QStringLiteral("Получено 😀")});
    QCOMPARE(document->getText(), std::string("Получено 😀"));
    QCOMPARE(observer.getDocumentCursor(docId), int64_t(101));
    const auto previousRequests = server.pullCursors();
    QCOMPARE(previousRequests.first(), int64_t(0));
    if (!corrupt) {
        QCOMPARE(previousRequests.count(int64_t(0)), 1);
        QVERIFY(previousRequests.size() >= 2);
        QCOMPARE(previousRequests.count(int64_t(101)), previousRequests.size() - 1);
    }

    repaired.store(true);
    worker.triggerSync();
    QTRY_COMPARE(completed.count(), 2);
    QCOMPARE(failed.count(), 1);
    QCOMPARE(applied.count(), 2);
    QCOMPARE(completed.at(1).at(1).toInt(), 1);
    QCOMPARE(server.pullCursors().at(previousRequests.size()), int64_t(101));
    QCOMPARE(notifiedCursors, (QList<int64_t>{101, 102}));
    QCOMPARE(notifiedTexts.last(), QString::fromStdString(source.getText()));
    QCOMPARE(document->getText(), source.getText());
}

void TestSync::test_worker_does_not_notify_rolled_back_checkpoint() {
    const QString docId = kSyncTestDocId.toString();
    QTemporaryDir dir;
    const QString database = dir.filePath(QStringLiteral("worker-rollback.sqlite"));
    const QString connection = QStringLiteral("worker_rollback_observer");
    ChangeQueue observer(connection);
    QVERIFY(observer.open(database));
    QSqlQuery query(QSqlDatabase::database(connection));
    QVERIFY(query.exec("CREATE TRIGGER fail_cursor BEFORE INSERT ON sync_document_cursors "
                       "BEGIN SELECT RAISE(ABORT, 'injected disk write failure'); END"));
    query.finish();
    auto source = SynchronizedDocument::create(233);
    source.insertText("default", 0, "remote");
    lotus_sync::test::LoopbackSyncServer server;
    server.addRemoteDelta(docId, source.clientId(), 0, bytes(source.encodeUpdate()));
    auto transport = std::make_shared<HttpSyncTransport>(server.url(), 5000);
    auto document = std::make_shared<SynchronizedDocument>(SynchronizedDocument::create(234));
    SyncWorker worker(database, transport);
    QSignalSpy completed(&worker, &SyncWorker::syncCompleted);
    QSignalSpy failed(&worker, &SyncWorker::syncFailed);
    QSignalSpy applied(&worker, &SyncWorker::remoteDeltasApplied);
    worker.registerDocument(docId, document);
    worker.triggerSync();
    QTRY_COMPARE(completed.count(), 1);
    QCOMPARE(failed.count(), 1);
    QCOMPARE(applied.count(), 0);
    QCOMPARE(completed.at(0).at(1).toInt(), 0);
    QCOMPARE(observer.getDocumentCursor(docId), int64_t(0));
    QVERIFY(observer.getDocumentSnapshot(docId).isEmpty());
    QVERIFY(document->getText().empty());
    QVERIFY(query.exec("DROP TRIGGER fail_cursor"));
    query.finish();
    worker.triggerSync();
    QTRY_COMPARE(completed.count(), 2);
    QCOMPARE(failed.count(), 1);
    QCOMPARE(applied.count(), 1);
    QCOMPARE(completed.at(1).at(1).toInt(), 1);
    QCOMPARE(observer.getDocumentCursor(docId), int64_t(101));
    QCOMPARE(document->getText(), source.getText());
}

void TestSync::test_valid_prefix_survives_process_exit() {
    const QString docId = kSyncTestDocId.toString();
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString database = dir.filePath("crash.sqlite");
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), {"--durable-prefix-child", database});
    QVERIFY(child.waitForFinished(30000));
    QCOMPARE(child.exitCode(), 73);
    ChangeQueue reopened(QStringLiteral("reopened_crash_queue"));
    QVERIFY(reopened.open(database));
    QCOMPARE(reopened.getDocumentCursor(docId), int64_t(101));
    auto restored = SynchronizedDocument::create(3);
    restored.applyUpdate(update(reopened.getDocumentSnapshot(docId)));
    QCOMPARE(restored.getText(), std::string("survives abrupt process exit"));
}

void TestSync::test_concurrent_ui_sync_activity() {
    auto doc = SynchronizedDocument::create(101);
    doc.insertText("default", 0, "Initial content");

    std::atomic<bool> stop_flag{false};
    std::atomic<int> sync_reads{0};
    std::atomic<int> ui_edits{0};

    // Thread 1: Background sync worker repeatedly reading state vector and encoding updates
    std::thread sync_thread([&]() {
        while (!stop_flag.load()) {
            std::vector<uint8_t> sv = doc.stateVector();
            std::vector<uint8_t> update = doc.encodeUpdate(sv);
            sync_reads++;
            std::this_thread::yield();
        }
    });

    // Thread 2: Simulated UI thread performing rapid typing edits
    for (int i = 0; i < 200; ++i) {
        doc.insertText("default", 0, "a");
        std::string txt = doc.getText("default");
        QVERIFY(!txt.empty());
        ui_edits++;
    }

    stop_flag.store(true);
    sync_thread.join();

    QVERIFY(ui_edits.load() >= 200);
    QVERIFY(sync_reads.load() > 0);

    // Verify reset under external synchronization
    doc.reset();
    QVERIFY(!doc.isValid());
    // Calling on reset handle must throw logic_error safely before FFI
    QVERIFY_EXCEPTION_THROWN((void)doc.getText("default"), std::logic_error);
}

void TestSync::test_application_restart_with_queued_changes() {
    QTemporaryDir temp_dir;
    QVERIFY(temp_dir.isValid());
    QString db_path = temp_dir.filePath(QStringLiteral("queue_test.sqlite"));

    // Session 1: Enqueue changes and simulate crash during in-flight transmission
    {
        ChangeQueue queue(QStringLiteral("test_session_1"));
        QVERIFY(queue.open(db_path));

        QString cid1, cid2, cid3;
        QVERIFY(queue.enqueueChange(
            QStringLiteral("vault-1"), QStringLiteral("doc-1"), QByteArray("delta_1"), 101, &cid1));
        QVERIFY(queue.enqueueChange(
            QStringLiteral("vault-1"), QStringLiteral("doc-1"), QByteArray("delta_2"), 101, &cid2));
        QVERIFY(queue.enqueueChange(
            QStringLiteral("vault-1"), QStringLiteral("doc-2"), QByteArray("delta_3"), 101, &cid3));

        QCOMPARE(queue.pendingCount(), 3);

        // Mark change 2 in-flight (as if sent right before crash)
        QVERIFY(queue.markInFlight(cid2));
        QCOMPARE(queue.pendingCount(), 3); // in_flight is counted in pendingCount

        queue.close();
    }

    // Session 2: Application restart with new ChangeQueue instance
    {
        ChangeQueue queue(QStringLiteral("test_session_2"));
        QVERIFY(queue.open(db_path));

        // Before recovery, change 2 is in_flight; peekPending only returns Pending
        QList<QueuedChange> pending_before = queue.peekPending(10);
        QCOMPARE(pending_before.size(), 2);

        // Recover: resets in_flight back to pending
        QVERIFY(queue.recover());

        QList<QueuedChange> pending_after = queue.peekPending(10);
        QCOMPARE(pending_after.size(), 3);
        QCOMPARE(pending_after[0].delta_blob, QByteArray("delta_1"));
        QCOMPARE(pending_after[1].delta_blob, QByteArray("delta_2"));
        QCOMPARE(pending_after[2].delta_blob, QByteArray("delta_3"));

        // Acknowledge change 1 and verify removal
        QVERIFY(queue.markAcknowledged(pending_after[0].change_id));
        QCOMPARE(queue.pendingCount(), 2);

        queue.close();
    }
}

int main(int argc, char **argv) {
    QApplication application(argc, argv);
    const auto arguments = application.arguments();
    if (arguments.size() == 3 && arguments[1] == "--durable-local-child") {
        ChangeQueue queue(QStringLiteral("local_crash_child"));
        if (!queue.open(arguments[2])) std::_Exit(70);
        auto editor = SynchronizedDocument::create(218);
        editor.insertText("default", 0, "Локально 😀\n\n");
        auto document = SynchronizedDocument::create(219);
        SyncEngine engine(queue, {});
        const bool saved = engine.persistLocalUpdate("vault", "doc", document,
                                                    bytes(editor.encodeUpdate()), editor.clientId());
        std::_Exit(saved ? 73 : 74);
    }
    if (arguments.size() == 3 && arguments[1] == "--durable-prefix-child") {
        const QString docId = kSyncTestDocId.toString();
        ChangeQueue queue(QStringLiteral("crash_child"));
        if (!queue.open(arguments[2])) std::_Exit(70);
        auto source = SynchronizedDocument::create(1);
        source.insertText("default", 0, "survives abrupt process exit");
        lotus_sync::test::LoopbackSyncServer server;
        server.addRemoteDelta(docId, 1, 0, bytes(source.encodeUpdate()));
        server.addRemoteDelta(docId, 1, 1, QByteArray("invalid CRDT update"));
        auto transport = std::make_shared<HttpSyncTransport>(server.url(), 5000);
        SyncEngine engine(queue, transport);
        auto target = SynchronizedDocument::create(2);
        int applied = 0;
        const bool success = engine.pullAndApplyRemoteDeltas(docId, target, &applied);
        // Deliberately bypass all Qt, SQLite and C++ destructors.
        std::_Exit(!success && applied == 1 ? 73 : 74);
    }
    TestSync test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_sync.moc"
