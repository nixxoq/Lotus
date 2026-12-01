#include "sync/change_queue.hpp"
#include "sync/document_handle.hpp"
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
    void test_interrupted_requests_and_retries();
    void test_repeated_delta_delivery_and_idempotence();
    void test_awareness_presence_sync();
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
    struct Transport : MockSyncTransport {
        QByteArray checkpoint;
        QByteArray tail;
        QList<qint64> cursors;
        PullResult pullDeltas(const QString &, const QString &, int64_t cursor, int) override {
            cursors.append(cursor);
            if (cursors.size() == 1) return {false, 409, {}, false, cursor, QStringLiteral("SNAPSHOT_REQUIRED")};
            if (cursor != 20) return {true, 200, {}, false, 20, {}, checkpoint, 20};
            return {true, 200, {{21, 1, 0, tail, 0}}, false, 21, {}};
        }
    };
    auto transport = std::make_shared<Transport>();
    QTemporaryDir dir;
    ChangeQueue queue("snapshot_bootstrap");
    QVERIFY(queue.open(dir.filePath("queue.sqlite")));
    auto remote = SynchronizedDocument::create(1001);
    remote.insertText("default", 0, "base");
    const auto baseline = remote.encodeUpdate();
    const auto vector = remote.stateVector();
    auto local = SynchronizedDocument::create(1002);
    local.applyUpdate(baseline);
    QVERIFY(queue.commitRemoteCheckpoint("doc", bytes(baseline), 10));
    auto offline = SynchronizedDocument::create(1003);
    offline.applyUpdate(baseline);
    offline.insertText("default", 0, "offline ");
    SyncEngine engine(queue, transport);
    QVERIFY(engine.persistLocalUpdate("vault", "doc", local, bytes(offline.encodeUpdate(vector)), offline.clientId()));
    const auto old = queue.getDocumentSnapshot("doc");
    const auto key = queue.peekPending(1).first().change_id;
    remote.insertText("default", 4, " snapshot");
    transport->checkpoint = failure == "corrupt" ? QByteArray::fromHex("ff")
        : bytes(failure == "dependent" ? remote.encodeUpdate(vector) : remote.encodeUpdate());
    const auto cut = remote.stateVector();
    remote.insertText("default", remote.getTextLength(), " tail");
    transport->tail = bytes(remote.encodeUpdate(cut));
    if (failure == "sqlite") {
        QSqlQuery sql(QSqlDatabase::database("snapshot_bootstrap"));
        QVERIFY(sql.exec("CREATE TRIGGER reject_snapshot BEFORE UPDATE ON sync_document_cursors "
                         "BEGIN SELECT RAISE(ABORT,'injected rollback'); END"));
    }
    int applied = -1;
    QString error;
    if (failure.isEmpty()) {
        QVERIFY2(engine.pullAndApplyRemoteDeltas("doc", local, &applied, &error), qPrintable(error));
        QCOMPARE(applied, 2);
        QCOMPARE(transport->cursors, (QList<qint64>{10, 10, 20}));
        QCOMPARE(queue.getDocumentCursor("doc"), 21);
        QCOMPARE(local.getText(), std::string("offline base snapshot tail"));
        auto reopened = SynchronizedDocument::create();
        reopened.applyUpdate(update(queue.getDocumentSnapshot("doc")));
        QCOMPARE(reopened.getText(), local.getText());
    } else {
        QVERIFY(!engine.pullAndApplyRemoteDeltas("doc", local, &applied, &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(applied, 0);
        QCOMPARE(queue.getDocumentCursor("doc"), 10);
        QCOMPARE(queue.getDocumentSnapshot("doc"), old);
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
    ChangeQueue queue(QStringLiteral("remote_checkpoint"));
    QVERIFY(queue.open(QStringLiteral(":memory:")));
    auto source = SynchronizedDocument::create(1);
    source.insertText("default", 0, "durable remote text");
    auto transport = std::make_shared<MockSyncTransport>();
    transport->addRemoteDelta("doc", 1, 0, bytes(source.encodeUpdate()));
    SyncEngine engine(queue, transport);
    auto target = SynchronizedDocument::create(2);
    QVERIFY(engine.pullAndApplyRemoteDeltas("doc", target));
    QCOMPARE(queue.getDocumentCursor("doc"), int64_t(101));
    auto restored = SynchronizedDocument::create(3);
    restored.applyUpdate(update(queue.getDocumentSnapshot("doc")));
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
    QTemporaryDir dir;
    const QString connection = QStringLiteral("checkpoint_failure");
    ChangeQueue queue(connection);
    QVERIFY(queue.open(dir.filePath(QStringLiteral("queue.sqlite"))));
    auto target = SynchronizedDocument::create(2);
    target.insertText("default", 0, "original");
    const auto original = bytes(target.encodeUpdate());
    QVERIFY(queue.commitRemoteCheckpoint("doc", original, 50));
    auto source = SynchronizedDocument::create(1);
    source.applyUpdate(target.encodeUpdate());
    source.insertText("default", source.getTextLength(), setup.isEmpty() ? std::string(600000, 'x') : " remote");
    auto transport = std::make_shared<MockSyncTransport>();
    transport->addRemoteDelta("doc", 1, 0, bytes(source.encodeUpdate()));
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
    QVERIFY(!engine.pullAndApplyRemoteDeltas("doc", target, &applied, &error));
    QCOMPARE(applied, 0);
    QVERIFY2(!error.isEmpty(), "Checkpoint failure must reach the caller");
    if (setup.isEmpty()) QVERIFY2(error.contains("full", Qt::CaseInsensitive), qPrintable(error));
    QCOMPARE(target.getText(), std::string("original"));
    QCOMPARE(queue.getDocumentCursor("doc"), int64_t(50));
    QCOMPARE(queue.getDocumentSnapshot("doc"), original);
    if (setup.isEmpty()) {
        QVERIFY(query.exec("PRAGMA max_page_count = 1073741823"));
    } else {
        QVERIFY(query.exec("DROP TRIGGER fail_remote"));
    }
    query.finish();
    QVERIFY2(engine.pullAndApplyRemoteDeltas("doc", target, &applied, &error), qPrintable(error));
    QCOMPARE(applied, 1);
    QCOMPARE(queue.getDocumentCursor("doc"), int64_t(101));
    auto restored = SynchronizedDocument::create(3);
    restored.applyUpdate(update(queue.getDocumentSnapshot("doc")));
    QCOMPARE(restored.getText(), source.getText());
    QCOMPARE(target.getText(), source.getText());
}

class PrefixFailureTransport : public ISyncTransport {
public:
    PrefixFailureTransport(QByteArray first, QByteArray second, bool corrupt)
        : m_first(std::move(first)), m_second(std::move(second)), m_corrupt(corrupt) {}

    PushResult pushDelta(const QString &, const QString &, quint64, qint64,
                         const QByteArray &, const QString &) override {
        return {false, 0, 500, QStringLiteral("Unexpected push")};
    }

    PullResult pullDeltas(const QString &, const QString &, int64_t after, int) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cursors.append(after);
        if (after == 0) {
            QList<DeltaRecord> deltas{{101, 1, 0, m_first, 0}};
            if (m_corrupt && !repaired.load()) {
                deltas.append({102, 1, 1, QByteArray("invalid CRDT update"), 0});
            }
            return {true, 200, deltas, !m_corrupt, deltas.last().delta_id, {}};
        }
        if (after == 101 && !repaired.load()) {
            return {false, 0, {}, false, 0, QStringLiteral("Network disconnected on next page")};
        }
        if (after == 101) return {true, 200, {{102, 1, 1, m_second, 0}}, false, 102, {}};
        return {true, 200, {}, false, after, {}};
    }

    QList<int64_t> cursors() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cursors;
    }

    std::atomic<bool> repaired{false};

private:
    QByteArray m_first;
    QByteArray m_second;
    bool m_corrupt;
    mutable std::mutex m_mutex;
    QList<int64_t> m_cursors;
};

void TestSync::test_worker_reports_committed_prefix_data() {
    QTest::addColumn<bool>("corrupt");
    QTest::newRow("corrupt-next-delta") << true;
    QTest::newRow("network-next-page") << false;
}

void TestSync::test_worker_reports_committed_prefix() {
    QFETCH(bool, corrupt);
    QTemporaryDir dir;
    const QString database = dir.filePath(QStringLiteral("worker.sqlite"));
    ChangeQueue observer(QStringLiteral("worker_prefix_observer"));
    QVERIFY(observer.open(database));
    auto source = SynchronizedDocument::create(230);
    source.insertText("default", 0, "Получено 😀");
    const auto first = bytes(source.encodeUpdate());
    const auto state = source.stateVector();
    source.insertText("default", source.getTextLength(), " и сохранено");
    auto transport = std::make_shared<PrefixFailureTransport>(first, bytes(source.encodeUpdate(state)), corrupt);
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
    worker.registerDocument("doc", document);
    worker.triggerSync();
    QTRY_COMPARE(completed.count(), 1);
    QCOMPARE(failed.count(), 1);
    QCOMPARE(applied.count(), 1);
    QCOMPARE(applied.at(0).at(0).toString(), QStringLiteral("doc"));
    QCOMPARE(completed.at(0).at(1).toInt(), 1);
    QCOMPARE(notifiedCursors, QList<int64_t>{101});
    QCOMPARE(notifiedTexts, QStringList{QStringLiteral("Получено 😀")});
    QCOMPARE(document->getText(), std::string("Получено 😀"));
    QCOMPARE(observer.getDocumentCursor("doc"), int64_t(101));
    const auto previousRequests = transport->cursors();
    QCOMPARE(previousRequests.first(), int64_t(0));
    if (!corrupt) QCOMPARE(previousRequests, (QList<int64_t>{0, 101}));

    transport->repaired.store(true);
    worker.triggerSync();
    QTRY_COMPARE(completed.count(), 2);
    QCOMPARE(failed.count(), 1);
    QCOMPARE(applied.count(), 2);
    QCOMPARE(completed.at(1).at(1).toInt(), 1);
    QCOMPARE(transport->cursors().at(previousRequests.size()), int64_t(101));
    QCOMPARE(notifiedCursors, (QList<int64_t>{101, 102}));
    QCOMPARE(notifiedTexts.last(), QString::fromStdString(source.getText()));
    QCOMPARE(document->getText(), source.getText());
}

void TestSync::test_worker_does_not_notify_rolled_back_checkpoint() {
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
    auto transport = std::make_shared<MockSyncTransport>();
    transport->addRemoteDelta("doc", source.clientId(), 0, bytes(source.encodeUpdate()));
    auto document = std::make_shared<SynchronizedDocument>(SynchronizedDocument::create(234));
    SyncWorker worker(database, transport);
    QSignalSpy completed(&worker, &SyncWorker::syncCompleted);
    QSignalSpy failed(&worker, &SyncWorker::syncFailed);
    QSignalSpy applied(&worker, &SyncWorker::remoteDeltasApplied);
    worker.registerDocument("doc", document);
    worker.triggerSync();
    QTRY_COMPARE(completed.count(), 1);
    QCOMPARE(failed.count(), 1);
    QCOMPARE(applied.count(), 0);
    QCOMPARE(completed.at(0).at(1).toInt(), 0);
    QCOMPARE(observer.getDocumentCursor("doc"), int64_t(0));
    QVERIFY(observer.getDocumentSnapshot("doc").isEmpty());
    QVERIFY(document->getText().empty());
    QVERIFY(query.exec("DROP TRIGGER fail_cursor"));
    query.finish();
    worker.triggerSync();
    QTRY_COMPARE(completed.count(), 2);
    QCOMPARE(failed.count(), 1);
    QCOMPARE(applied.count(), 1);
    QCOMPARE(completed.at(1).at(1).toInt(), 1);
    QCOMPARE(observer.getDocumentCursor("doc"), int64_t(101));
    QCOMPARE(document->getText(), source.getText());
}

void TestSync::test_valid_prefix_survives_process_exit() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString database = dir.filePath("crash.sqlite");
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), {"--durable-prefix-child", database});
    QVERIFY(child.waitForFinished(30000));
    QCOMPARE(child.exitCode(), 73);
    ChangeQueue reopened(QStringLiteral("reopened_crash_queue"));
    QVERIFY(reopened.open(database));
    QCOMPARE(reopened.getDocumentCursor("doc"), int64_t(101));
    auto restored = SynchronizedDocument::create(3);
    restored.applyUpdate(update(reopened.getDocumentSnapshot("doc")));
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

void TestSync::test_interrupted_requests_and_retries() {
    ChangeQueue queue(QStringLiteral("test_retry_queue"));
    QVERIFY(queue.open(QStringLiteral(":memory:")));

    auto mock_transport = std::make_shared<MockSyncTransport>();
    SyncEngine engine(queue, mock_transport);

    QString cid1, cid2;
    QVERIFY(engine.recordLocalEdit(
        QStringLiteral("v-1"), QStringLiteral("d-1"), QByteArray("edit_1"), 101, &cid1));
    QVERIFY(engine.recordLocalEdit(
        QStringLiteral("v-1"), QStringLiteral("d-1"), QByteArray("edit_2"), 101, &cid2));

    QCOMPARE(queue.pendingCount(), 2);

    // Scenario 1: Network is offline
    mock_transport->setNetworkOnline(false);
    int flushed = engine.flushPendingQueue();
    QCOMPARE(flushed, 0);
    // Edits must remain in queue without loss
    QCOMPARE(queue.pendingCount(), 2);

    // Scenario 2: Network online but server returns 503 Service Unavailable
    mock_transport->setNetworkOnline(true);
    mock_transport->setFailureStatusCode(503, QStringLiteral("Server overloaded"));
    flushed = engine.flushPendingQueue();
    QCOMPARE(flushed, 0);
    QCOMPARE(queue.pendingCount(), 2);

    // Verify retry count was incremented
    QList<QueuedChange> pending = queue.peekPending(10);
    QVERIFY(pending[0].retry_count >= 1);
    QCOMPARE(pending[0].last_error, QStringLiteral("Server overloaded"));

    // Scenario 3: Server recovers (200/201 OK)
    mock_transport->clearFailureStatusCode();
    flushed = engine.flushPendingQueue();
    QCOMPARE(flushed, 2);
    // All changes delivered and cleared from queue
    QCOMPARE(queue.pendingCount(), 0);
    QCOMPARE(mock_transport->pushedCount(QStringLiteral("d-1")), 2);
}

void TestSync::test_repeated_delta_delivery_and_idempotence() {
    auto doc_alice = SynchronizedDocument::create(1);
    auto doc_bob = SynchronizedDocument::create(2);

    // Alice writes note text
    doc_alice.insertText("default", 0, "Heading 1\n\nShared paragraph from Alice.");
    std::vector<uint8_t> update_alice = doc_alice.encodeUpdate();
    QVERIFY(!update_alice.empty());

    // Deliver update to Bob once
    QByteArray delta_bytes(reinterpret_cast<const char*>(update_alice.data()),
                           static_cast<qsizetype>(update_alice.size()));

    ChangeQueue bob_queue(QStringLiteral("test_bob_queue"));
    QVERIFY(bob_queue.open(QStringLiteral(":memory:")));

    auto mock_transport = std::make_shared<MockSyncTransport>();
    mock_transport->addRemoteDelta(QStringLiteral("doc-shared"), 1, 1, delta_bytes);

    SyncEngine bob_engine(bob_queue, mock_transport);

    int applied = 0;
    QVERIFY(bob_engine.pullAndApplyRemoteDeltas(QStringLiteral("doc-shared"), doc_bob, &applied));
    QCOMPARE(applied, 1);
    QCOMPARE(QString::fromStdString(doc_bob.getText("default")),
             QString::fromStdString(doc_alice.getText("default")));

    // Deliver duplicate update to Bob a second time (simulating repeat delivery / replay)
    doc_bob.applyUpdate(update_alice);
    // Convergence guarantee: duplicate delivery must not duplicate text or corrupt state
    QCOMPARE(QString::fromStdString(doc_bob.getText("default")),
             QString::fromStdString(doc_alice.getText("default")));

    // Deliver duplicate a third time via mock transport
    mock_transport->addRemoteDelta(QStringLiteral("doc-shared"), 1, 2, delta_bytes);
    QVERIFY(bob_engine.pullAndApplyRemoteDeltas(QStringLiteral("doc-shared"), doc_bob, &applied));
    QCOMPARE(QString::fromStdString(doc_bob.getText("default")),
             QString::fromStdString(doc_alice.getText("default")));
}

void TestSync::test_awareness_presence_sync() {
    auto doc = SynchronizedDocument::create(10);
    auto awareness_a = SynchronizedAwareness::create(doc);
    auto awareness_b = SynchronizedAwareness::create(doc);

    awareness_a.setLocalState("{\"cursor\": 42, \"user\": \"Alice\"}");
    QCOMPARE(QString::fromStdString(awareness_a.getLocalState()),
             QStringLiteral("{\"cursor\": 42, \"user\": \"Alice\"}"));

    std::vector<uint8_t> u = awareness_a.encodeUpdate();
    QVERIFY(!u.empty());

    awareness_b.applyUpdate(u);
    QCOMPARE(QString::fromStdString(awareness_b.stateForClient(awareness_a.clientId())),
             QStringLiteral("{\"cursor\": 42, \"user\": \"Alice\"}"));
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
        ChangeQueue queue(QStringLiteral("crash_child"));
        if (!queue.open(arguments[2])) std::_Exit(70);
        auto source = SynchronizedDocument::create(1);
        source.insertText("default", 0, "survives abrupt process exit");
        auto transport = std::make_shared<MockSyncTransport>();
        transport->addRemoteDelta("doc", 1, 0, bytes(source.encodeUpdate()));
        transport->addRemoteDelta("doc", 1, 1, QByteArray("invalid CRDT update"));
        SyncEngine engine(queue, transport);
        auto target = SynchronizedDocument::create(2);
        int applied = 0;
        const bool success = engine.pullAndApplyRemoteDeltas("doc", target, &applied);
        // Deliberately bypass all Qt, SQLite and C++ destructors.
        std::_Exit(!success && applied == 1 ? 73 : 74);
    }
    TestSync test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_sync.moc"
