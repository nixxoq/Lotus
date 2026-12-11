#include "ui/main_window.hpp"
#include "ui/live_preview.hpp"
#include "sync/change_queue.hpp"
#include "sync/credential_store.hpp"
#include "sync/document_handle.hpp"
#include "sync/http_transport.hpp"
#include "sync/sync_engine.hpp"
#include "sync/sync_worker.hpp"
#include "sync/sync_session.hpp"
#include "sync/attachment_sync.hpp"
#include "ui/vault_preview.hpp"

#include <algorithm>
#include <functional>
#include <future>
#include <QDirIterator>
#include <QTabWidget>
#include <utility>

#include <QApplication>
#include <QAbstractTextDocumentLayout>
#include <QAction>
#include <QDialog>
#include <QClipboard>
#include <QComboBox>
#include <QInputDialog>
#include <QListWidget>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QToolButton>
#include <QBuffer>
#include <QImage>
#include <QHelpEvent>
#include <QJsonDocument>
#include <QJsonObject>
#include <QElapsedTimer>
#include <QTimer>
#include <QLineEdit>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QScrollBar>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSqlQuery>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTest>
#include <QTextTable>
#include <QThread>
#include <QTreeWidget>
#include <QToolTip>
#include <QTextDocument>
#include <QUuid>

using namespace lotus_sync;

class RegistrationReplyLossTransport : public HttpSyncTransport {
public:
    RegistrationReplyLossTransport(const QUrl &url, bool lose_reply) : HttpSyncTransport(url), m_lose_reply(lose_reply) {}
    DocumentResult upsertDocument(const QString &token, const QString &vault, const QString &path,
                                  const QString &id = {}) override {
        ++registrations;
        auto result = HttpSyncTransport::upsertDocument(token, vault, path, id);
        if (result.success && m_lose_reply.exchange(false)) {
            return {false, 0, {}, QStringLiteral("Lost registration response after server commit"), {}};
        }
        return result;
    }
    std::atomic<int> registrations{0};
private:
    std::atomic<bool> m_lose_reply;
};

class ResponseLossAfterCommitTransport : public HttpSyncTransport {
public:
    using HttpSyncTransport::HttpSyncTransport;

    void setSimulateLoss(bool enable) {
        m_simulate_loss = enable;
    }

    [[nodiscard]] bool wasLossTriggered() const {
        return m_loss_triggered;
    }

    [[nodiscard]] int64_t committedDeltaId() const {
        return m_committed_delta_id;
    }

    PushResult pushDelta(const QString &auth_token,
                         const QString &document_id,
                         quint64 client_id,
                         qint64 clock,
                         const QByteArray &delta_bytes,
                         const QString &idempotency_key = QString()) override {
        PushResult real_res = HttpSyncTransport::pushDelta(
            auth_token, document_id, client_id, clock, delta_bytes, idempotency_key);

        if (m_simulate_loss && real_res.success) {
            m_simulate_loss = false;
            m_loss_triggered = true;
            m_committed_delta_id = real_res.delta_id;
            return {false, 0, 0, QStringLiteral("Simulated connection reset after server commit")};
        }

        return real_res;
    }

private:
    bool m_simulate_loss{false};
    bool m_loss_triggered{false};
    int64_t m_committed_delta_id{0};
};

class TestRealSync : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();

    void test_real_auth();
    void test_real_sync_bidirectional();
    void test_real_response_loss_and_idempotency();
    void test_real_response_loss_after_server_commit();
    void test_real_invalid_delta_cursor_protection();
    void test_real_repeated_delta_delivery();
    void test_real_app_restart_with_queued_edits();
    void test_real_full_application_pipeline_and_restart();
    void test_idle_peer_receives_saved_checklist();
    void test_real_first_enrollment_preserves_offline_history();
    void test_real_first_enrollment_conflict_preserves_both_replicas();
    void test_real_first_enrollment_empty_note_joins_existing_baseline();
    void test_real_first_enrollment_retries_committed_registration_data();
    void test_real_first_enrollment_retries_committed_registration();
    void test_real_pagination_beyond_100_deltas();
    void test_offline_first_connection_discovers_unopened_note();
    void test_remote_rename_and_delete_keep_stable_id();
    void test_local_rename_and_delete_reach_second_client();
    void test_explicit_rename_preserves_dirty_history_and_remote_edits();
    void test_selected_external_move_survives_restart_and_remote_edit();
    void test_conflict_copy_can_be_renamed_without_merging_histories();
    void test_explicit_rename_racing_remote_delete_preserves_candidate();
    void test_remote_delete_preserves_dirty_editor();
    void test_periodic_sync_publishes_new_unopened_note();
    void test_large_initial_snapshot_reaches_second_client();
    void test_committed_delta_reply_loss_then_remote_delete_republishes();
    void test_real_attachment_two_application_windows_and_restart();
    void test_real_attachment_lost_upload_reply_and_server_restart_resume();
    void test_real_attachment_viewer_and_revocation();
    void test_invite_ui_viewer_copy_and_credential_isolation();
    void test_revoked_editor_keeps_draft_when_recovery_write_fails();
    void test_real_attachment_cancel_pending_file_before_it_starts();
    void test_real_attachment_idle_cancellations_do_not_reenter();
    void test_restore_reconfirms_after_peer_edit();
    void test_table_drag_cancels_after_peer_edit();
    void test_formatted_edit_and_local_undo_with_peer();
    void test_image_size_converges_and_does_not_change_attachment();
    void test_compacted_document_bootstraps_from_real_server();
    void test_server_restore_recovers_acknowledged_and_offline_changes_data();
    void test_server_restore_recovers_acknowledged_and_offline_changes();

private:
    quint16 findFreePort();
    bool waitForHealth(int timeout_ms = 8000);

    QTemporaryDir m_server_dir;
    QProcess m_server_proc;
    quint16 m_port{0};
    QUrl m_base_url;
    std::shared_ptr<HttpSyncTransport> m_transport;
    HttpSyncTransport::AuthResult m_attachment_owner;
};

quint16 TestRealSync::findFreePort() {
    QTcpServer server;
    if (server.listen(QHostAddress::LocalHost, 0)) {
        quint16 port = server.serverPort();
        server.close();
        return port;
    }
    return 18080;
}

bool TestRealSync::waitForHealth(int timeout_ms) {
    QElapsedTimer timer;
    timer.start();
    QNetworkAccessManager nam;
    QUrl health_url = m_base_url;
    health_url.setPath(QStringLiteral("/health"));

    while (timer.elapsed() < timeout_ms) {
        if (m_server_proc.state() == QProcess::NotRunning) {
            return false;
        }

        QNetworkRequest req(health_url);
        QNetworkReply *reply = nam.get(req);
        QEventLoop loop;
        connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        loop.exec();

        int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        reply->deleteLater();

        if (status == 200) {
            return true;
        }
        QThread::msleep(100);
    }
    return false;
}

void TestRealSync::initTestCase() {
    if (qEnvironmentVariableIsSet("LOTUS_TEST_CHECKLIST_PEER")) return;
    QVERIFY(m_server_dir.isValid());

    m_port = findFreePort();
    m_base_url = QUrl(QStringLiteral("http://127.0.0.1:%1").arg(m_port));
    m_transport = std::make_shared<HttpSyncTransport>(m_base_url, 5000);

    QString server_bin = QStringLiteral(LOTUS_SERVER_BIN);
    QVERIFY2(QFile::exists(server_bin), "lotus_server binary does not exist");

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("LOTUS_BIND_ADDRESS"), QStringLiteral("127.0.0.1:%1").arg(m_port));
    env.insert(QStringLiteral("LOTUS_DATABASE_PATH"), m_server_dir.filePath(QStringLiteral("server.db")));
    env.insert(QStringLiteral("LOTUS_STORAGE_PATH"), m_server_dir.filePath(QStringLiteral("storage")));
    env.insert(QStringLiteral("LOTUS_JWT_SECRET"),
               QStringLiteral("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
    env.insert(QStringLiteral("LOTUS_PBKDF2_ITERATIONS"), QStringLiteral("1000"));
    env.remove(QStringLiteral("LOTUS_SYNC_PRUNE"));
    env.remove(QStringLiteral("LOTUS_PUBLIC_URL"));

    m_server_proc.setProcessEnvironment(env);
    m_server_proc.setProgram(server_bin);
    m_server_proc.start();

    QVERIFY2(m_server_proc.waitForStarted(5000), "Failed to start lotus_server process");
    QVERIFY2(waitForHealth(8000), "lotus_server failed to respond to /health in time");
    // Reuse one attachment owner so the full suite stays within the real 30-auth/IP/minute policy.
    m_attachment_owner = m_transport->registerUser("attachment_fixture_" + QUuid::createUuid().toString(QUuid::WithoutBraces), "P@ssword123");
    QVERIFY2(m_attachment_owner.success, qPrintable(m_attachment_owner.error_message));
}

void TestRealSync::test_idle_peer_receives_saved_checklist() {
    const QString note = QStringLiteral("Workspace demo/Projects/Launch checklist.md");
    const QString base = QStringLiteral("# Launch checklist\n\n- [ ] Open two tabs.\n");
    const QString saved = base + QString::fromUtf8("\n## Ready 😀\n");
    const QString typed = saved + QStringLiteral("x");
    const QString aliceEdit = QString::fromUtf8("aaA😀");
    const QString bobEdit = QString::fromUtf8("aaB🙂");
    const QString offlineEdit = QString::fromUtf8(" offline Я😀");
    const QString afterReconnect = typed + offlineEdit;
    constexpr int liveTimeout = 4000;
    const bool isPeer = qEnvironmentVariableIsSet("LOTUS_TEST_CHECKLIST_PEER");
    QTemporaryDir root, coordination;
    QVERIFY(root.isValid());
    QVERIFY(coordination.isValid());
    const QDir markers(isPeer ? qEnvironmentVariable("LOTUS_TEST_PEER_EXCHANGE") : coordination.path());
    const auto has = [&](const QString &name) { return markers.exists(name); };
    const auto mark = [&](const QString &name, const QByteArray &bytes = QByteArray("ready")) {
        QSaveFile file(markers.filePath(name));
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
    };
    const auto readBytes = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    const auto sawBothEdits = [&](const QString &text) {
        return text == typed + aliceEdit + bobEdit || text == typed + bobEdit + aliceEdit;
    };
    ui::MainWindow window(root.path());
    window.show();
    const auto *liveStatus = window.findChild<QLabel *>("liveConnectionStatus");
    auto *source = window.findChild<QAction *>("sourceModeAction");
    auto *reading = window.findChild<QAction *>("readingModeAction");
    QVERIFY(liveStatus && source && reading);
    const auto save = [&] { return QMetaObject::invokeMethod(&window, "onActionSave", Qt::DirectConnection); };
    const auto insertAt = [&](int position, const QString &text) {
        auto *editor = window.editor();
        auto cursor = editor->textCursor();
        cursor.setPosition(position);
        editor->setTextCursor(cursor);
        editor->insertPlainText(text);
    };
    const auto durableText = [&] {
        const auto id = window.changeQueue().getLocalDocumentId(note);
        const auto bytes = window.changeQueue().getDocumentSnapshot(id);
        auto document = SynchronizedDocument::create();
        document.applyUpdate({bytes.begin(), bytes.end()});
        return QString::fromStdString(document.getText());
    };

    if (isPeer) {
        window.configureSync(QUrl(qEnvironmentVariable("LOTUS_TEST_SERVER")),
                             qEnvironmentVariable("LOTUS_TEST_TOKEN"), qEnvironmentVariable("LOTUS_TEST_VAULT"));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(root.filePath(note)), 12000);
        QVERIFY(window.openFile(root.filePath(note)));
        source->trigger();
        QVERIFY(window.splitEditor(Qt::Horizontal));
        reading->trigger();
        QCOMPARE(window.editor()->toPlainText(), base);
        const auto browsers = window.findChildren<QTextBrowser *>("workspaceReading");
        QCOMPARE(browsers.size(), 2);
        const auto visible = std::find_if(browsers.begin(), browsers.end(), [](auto *view) { return view->isVisible(); });
        QVERIFY(visible != browsers.end());
        auto *browser = *visible;

        QTRY_VERIFY_WITH_TIMEOUT(liveStatus->text().startsWith("Live connected"), 5000);
        QVERIFY(window.syncWorker());
        window.syncWorker()->stop();
        QVERIFY(!window.syncWorker()->isRunning());
        window.findChild<QAction *>("findInNoteAction")->trigger();
        auto *findQuery = browser->parentWidget()->parentWidget()->findChild<QLineEdit *>("noteFindQuery");
        auto *findCount = browser->parentWidget()->parentWidget()->findChild<QLabel *>("noteFindCount");
        QVERIFY(findQuery && findCount && findQuery->isVisible());
        findQuery->setText(QStringLiteral("Ready"));
        QCOMPARE(findCount->text(), QStringLiteral("0 / 0"));
        QVERIFY(mark("ready"));

        QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText(), saved, liveTimeout);
        QVERIFY(browser->toPlainText().contains(QStringLiteral("Ready")));
        QCOMPARE(findCount->text(), QStringLiteral("1 / 1"));
        QTest::keyClick(findQuery, Qt::Key_Escape);
        QVERIFY(!findQuery->isVisible());
        QCOMPARE(readBytes(root.filePath(note)), saved.toUtf8());
        QCOMPARE(window.changeQueue().pendingCount(), 0);
        QVERIFY(mark("saw-save"));

        QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText(), typed, liveTimeout);
        QVERIFY(browser->toPlainText().trimmed().endsWith(QStringLiteral("x")));
        QVERIFY(mark("saw-typing"));

        const auto ownerName = qEnvironmentVariable("LOTUS_TEST_OWNER_NAME");
        QTRY_VERIFY_WITH_TIMEOUT(browser->accessibleDescription().contains(ownerName), 6000);
        const auto selection = browser->document()->find(QStringLiteral("Ready"));
        QVERIFY(!selection.isNull());
        browser->setTextCursor(selection);
        QTRY_VERIFY_WITH_TIMEOUT(has("saw-selection"), 7000);

        source->trigger();
        QVERIFY(mark("concurrent-ready"));
        // Use the same causal state in both actors. This short barrier leaves the
        // GUI event queues idle until both actors make their own local edit.
        QElapsedTimer barrier;
        barrier.start();
        while (!has("concurrent-go") && barrier.elapsed() < liveTimeout) QThread::msleep(10);
        QVERIFY(has("concurrent-go"));
        QCOMPARE(window.editor()->toPlainText(), typed);
        insertAt(typed.size(), bobEdit);
        QCOMPARE(window.editor()->toPlainText(), typed + bobEdit);
        QVERIFY(mark("peer-local-commit"));
        QTRY_VERIFY_WITH_TIMEOUT(sawBothEdits(window.editor()->toPlainText()), liveTimeout);
        QCOMPARE(durableText(), window.editor()->toPlainText());
        QVERIFY(save());
        QCOMPARE(readBytes(root.filePath(note)), window.editor()->toPlainText().toUtf8());
        QVERIFY(mark("peer-converged", window.editor()->toPlainText().toUtf8()));

        QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText(), typed + bobEdit, liveTimeout);
        QTest::keyClick(window.editor(), Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(window.editor()->toPlainText(), typed);
        QVERIFY(save());
        QCOMPARE(durableText(), typed);
        QCOMPARE(readBytes(root.filePath(note)), typed.toUtf8());
        QVERIFY(mark("peer-undone"));

        QTRY_VERIFY_WITH_TIMEOUT(window.editor()->accessibleDescription().contains(ownerName), 6000);
        const auto oldPresence = window.editor()->document()->find(QStringLiteral("Ready"));
        QVERIFY(!oldPresence.isNull());
        window.editor()->setTextCursor(oldPresence);
        QVERIFY(mark("peer-restart-ready"));
        QTRY_VERIFY_WITH_TIMEOUT(liveStatus->text().contains("HTTP sync"), liveTimeout);
        QVERIFY(window.editor()->accessibleDescription().isEmpty());
        QVERIFY(window.editor()->extraSelections().isEmpty());
        QVERIFY(mark("peer-disconnected"));
        QTRY_VERIFY_WITH_TIMEOUT(has("offline-commit"), liveTimeout);
        QCOMPARE(window.editor()->toPlainText(), typed);
        QCOMPARE(durableText(), typed);
        const auto newPresence = window.editor()->document()->find(QStringLiteral("Open two"));
        QVERIFY(!newPresence.isNull());
        window.editor()->setTextCursor(newPresence);
        QVERIFY(mark("peer-offline-ready"));

        QTRY_VERIFY_WITH_TIMEOUT(liveStatus->text().startsWith("Live connected"), 8000);
        QVERIFY(!window.syncWorker()->isRunning());
        QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText(), afterReconnect, liveTimeout);
        QCOMPARE(durableText(), afterReconnect);
        QCOMPARE(readBytes(root.filePath(note)), afterReconnect.toUtf8());
        QTRY_VERIFY_WITH_TIMEOUT(window.editor()->accessibleDescription().contains(ownerName), 6000);
        QTimer acknowledge;
        bool accessRemoved = false;
        bool stoppedBeforeAccept = false;
        connect(&acknowledge, &QTimer::timeout, &window, [&] {
            auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!message || message->objectName() != u"vaultAccessRemovedDialog") return;
            accessRemoved = true;
            stoppedBeforeAccept = !window.syncWorker() && !window.editor()->filePath().isEmpty();
            message->button(QMessageBox::Ok)->click();
        });
        acknowledge.start(15);
        QVERIFY(mark("peer-caught-up"));

        QTRY_VERIFY_WITH_TIMEOUT(accessRemoved, 8000);
        QVERIFY(stoppedBeforeAccept);
        QVERIFY(window.editor()->filePath().isEmpty());
        QCOMPARE(readBytes(root.filePath(note)), afterReconnect.toUtf8());
        return;
    }

    const auto owner = m_attachment_owner;
    const QString peerName = "checklist_peer_" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto peer = m_transport->registerUser(peerName, "P@ssword123");
    QVERIFY(peer.success);
    const auto vault = m_transport->createVault(owner.token, QStringLiteral("Live checklist"));
    QVERIFY(vault.success);
    QUrl url(m_base_url);
    url.setPath("/api/v1/vaults/" + vault.vault_id + "/members");
    QNetworkAccessManager manager;
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", "Bearer " + owner.token.toUtf8());
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    auto *reply = manager.post(request, QJsonDocument(QJsonObject{{"user_id", peer.user_id}, {"role", "editor"}}).toJson());
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
    QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 204);

    QVERIFY(QDir().mkpath(QFileInfo(root.filePath(note)).absolutePath()));
    QFile file(root.filePath(note));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(base.toUtf8()), qint64(base.toUtf8().size()));
    file.close();
    QVERIFY(window.openFile(root.filePath(note)));
    source->trigger();
    window.configureSync(m_base_url, owner.token, vault.vault_id);
    window.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(window.changeQueue().pendingCount(), 0, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(liveStatus->text().startsWith("Live connected"), 5000);
    QVERIFY(window.syncWorker());
    window.syncWorker()->stop();
    QVERIFY(!window.syncWorker()->isRunning());

    QProcess child;
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("LOTUS_TEST_CHECKLIST_PEER", "1");
    env.insert("LOTUS_TEST_SERVER", m_base_url.toString());
    env.insert("LOTUS_TEST_TOKEN", peer.token);
    env.insert("LOTUS_TEST_VAULT", vault.vault_id);
    env.insert("LOTUS_TEST_PEER_EXCHANGE", coordination.path());
    env.insert("LOTUS_TEST_OWNER_NAME", owner.username);
    QVERIFY(!owner.username.isEmpty());
    child.setProcessEnvironment(env);
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.start(QCoreApplication::applicationFilePath(), {"test_idle_peer_receives_saved_checklist"});
    QVERIFY(child.waitForStarted(5000));
    const auto peerReached = [&](const QString &name) { return has(name) || child.state() == QProcess::NotRunning; };
    QTRY_VERIFY_WITH_TIMEOUT(peerReached("ready"), 14000);
    QVERIFY2(has("ready"), child.readAll().constData());

    QElapsedTimer latency;
    latency.start();
    insertAt(base.size(), saved.mid(base.size()));
    QVERIFY(save());
    QTRY_VERIFY_WITH_TIMEOUT(peerReached("saw-save"), liveTimeout);
    QVERIFY2(has("saw-save"), child.readAll().constData());
    const auto savedLatency = latency.elapsed();
    QVERIFY(savedLatency < 5000);
    qInfo() << "Live edit and Save to peer verification:" << savedLatency << "ms";

    auto cursor = window.editor()->textCursor();
    cursor.movePosition(QTextCursor::End);
    window.editor()->setTextCursor(cursor);
    latency.restart();
    QTest::keyClick(window.editor(), Qt::Key_X);
    QCOMPARE(window.editor()->toPlainText(), typed);
    QCOMPARE(readBytes(root.filePath(note)), saved.toUtf8());
    QTRY_VERIFY_WITH_TIMEOUT(peerReached("saw-typing"), liveTimeout);
    QVERIFY2(has("saw-typing"), child.readAll().constData());
    const auto typedLatency = latency.elapsed();
    QVERIFY(typedLatency < 5000);
    qInfo() << "Live keypress without Save to peer verification:" << typedLatency << "ms";

    QTRY_VERIFY_WITH_TIMEOUT(
        window.editor()->accessibleDescription().contains(QStringLiteral("Collaborators: ") + peerName), 6000);
    const auto cursorSelection = [&](const QString &text) {
        const auto selections = window.editor()->extraSelections();
        return std::any_of(selections.begin(), selections.end(), [&](const auto &selection) {
            return selection.cursor.selectedText() == text;
        });
    };
    QTRY_VERIFY_WITH_TIMEOUT(cursorSelection(QStringLiteral("Ready")), 6000);
    const auto peerSelections = window.editor()->extraSelections();
    const auto peerSelection = std::find_if(peerSelections.begin(), peerSelections.end(), [](const auto &selection) {
        return selection.cursor.selectedText() == QStringLiteral("Ready");
    });
    QVERIFY(peerSelection != peerSelections.end());
    const auto pos = window.editor()->cursorRect(peerSelection->cursor).center();
    QHelpEvent hover(QEvent::ToolTip, pos, window.editor()->viewport()->mapToGlobal(pos));
    QApplication::sendEvent(window.editor()->viewport(), &hover);
    QCOMPARE(QToolTip::text(), peerName);
    QToolTip::hideText();
    QVERIFY(mark("saw-selection"));

    QTRY_VERIFY_WITH_TIMEOUT(peerReached("concurrent-ready"), liveTimeout);
    QVERIFY2(has("concurrent-ready"), child.readAll().constData());
    QVERIFY(mark("concurrent-go"));
    insertAt(typed.size(), aliceEdit);
    QCOMPARE(window.editor()->toPlainText(), typed + aliceEdit);
    QElapsedTimer barrier;
    barrier.start();
    while (!has("peer-local-commit") && barrier.elapsed() < liveTimeout) QThread::msleep(10);
    QVERIFY2(has("peer-local-commit"), child.readAll().constData());
    QTRY_VERIFY_WITH_TIMEOUT(sawBothEdits(window.editor()->toPlainText()), liveTimeout);
    QTRY_VERIFY_WITH_TIMEOUT(peerReached("peer-converged"), liveTimeout);
    QVERIFY2(has("peer-converged"), child.readAll().constData());
    QCOMPARE(readBytes(markers.filePath("peer-converged")), window.editor()->toPlainText().toUtf8());
    QCOMPARE(durableText(), window.editor()->toPlainText());
    QVERIFY(save());
    QCOMPARE(readBytes(root.filePath(note)), window.editor()->toPlainText().toUtf8());

    QTest::keyClick(window.editor(), Qt::Key_Z, Qt::ControlModifier);
    QCOMPARE(window.editor()->toPlainText(), typed + bobEdit);
    QTRY_COMPARE_WITH_TIMEOUT(window.editor()->toPlainText(), typed, liveTimeout);
    QTRY_VERIFY_WITH_TIMEOUT(peerReached("peer-undone"), liveTimeout);
    QVERIFY2(has("peer-undone"), child.readAll().constData());
    QCOMPARE(durableText(), typed);
    QVERIFY(save());
    QCOMPARE(readBytes(root.filePath(note)), typed.toUtf8());
    QTRY_COMPARE_WITH_TIMEOUT(window.changeQueue().pendingCount(), 0, liveTimeout);

    QTRY_VERIFY_WITH_TIMEOUT(peerReached("peer-restart-ready"), 6000);
    QVERIFY2(has("peer-restart-ready"), child.readAll().constData());
    QTRY_VERIFY_WITH_TIMEOUT(cursorSelection(QStringLiteral("Ready")), 6000);
    auto restoreServer = qScopeGuard([this] {
        if (m_server_proc.state() == QProcess::NotRunning) {
            m_server_proc.start();
            if (m_server_proc.waitForStarted(5000)) waitForHealth();
        }
    });
    m_server_proc.kill();
    QVERIFY(m_server_proc.waitForFinished(3000));
    QTRY_VERIFY_WITH_TIMEOUT(liveStatus->text().contains("HTTP sync"), liveTimeout);
    QVERIFY(window.editor()->accessibleDescription().isEmpty());
    QVERIFY(window.editor()->extraSelections().isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(peerReached("peer-disconnected"), liveTimeout);
    QVERIFY2(has("peer-disconnected"), child.readAll().constData());
    insertAt(typed.size(), offlineEdit);
    QCOMPARE(window.editor()->toPlainText(), afterReconnect);
    QCOMPARE(durableText(), afterReconnect);
    QCOMPARE(window.changeQueue().pendingCount(), 1);
    QCOMPARE(readBytes(root.filePath(note)), typed.toUtf8());
    QVERIFY(mark("offline-commit"));
    QTRY_VERIFY_WITH_TIMEOUT(peerReached("peer-offline-ready"), liveTimeout);
    QVERIFY2(has("peer-offline-ready"), child.readAll().constData());

    latency.restart();
    m_server_proc.start();
    QVERIFY(m_server_proc.waitForStarted(5000));
    QVERIFY(waitForHealth());
    restoreServer.dismiss();
    QTRY_VERIFY_WITH_TIMEOUT(liveStatus->text().startsWith("Live connected"), 8000);
    QVERIFY(!window.syncWorker()->isRunning());
    QTRY_COMPARE_WITH_TIMEOUT(window.changeQueue().pendingCount(), 0, liveTimeout);
    QTRY_VERIFY_WITH_TIMEOUT(peerReached("peer-caught-up"), 8000);
    QVERIFY2(has("peer-caught-up"), child.readAll().constData());
    qInfo() << "Live server restart and offline edit catch-up:" << latency.elapsed() << "ms";
    QCOMPARE(durableText(), afterReconnect);
    QTRY_VERIFY_WITH_TIMEOUT(cursorSelection(QStringLiteral("Open two")), 6000);
    QVERIFY(!cursorSelection(QStringLiteral("Ready")));
    QVERIFY(save());
    QCOMPARE(readBytes(root.filePath(note)), afterReconnect.toUtf8());

    url.setPath(url.path() + "/" + peer.user_id);
    request.setUrl(url);
    auto *revoke = manager.deleteResource(request);
    QTRY_VERIFY_WITH_TIMEOUT(revoke->isFinished(), liveTimeout);
    QCOMPARE(revoke->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 204);
    QTRY_VERIFY_WITH_TIMEOUT(window.editor()->accessibleDescription().isEmpty(), liveTimeout);
    QTRY_COMPARE_WITH_TIMEOUT(child.state(), QProcess::NotRunning, liveTimeout);
    QVERIFY2(child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0, child.readAll().constData());
}

void TestRealSync::cleanupTestCase() {
    if (m_server_proc.state() != QProcess::NotRunning) {
        m_server_proc.terminate();
        if (!m_server_proc.waitForFinished(3000)) {
            m_server_proc.kill();
            m_server_proc.waitForFinished(1000);
        }
    }
}

void TestRealSync::test_real_auth() {
    QString username = QStringLiteral("alice_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    QString password = QStringLiteral("SecretPass123!");

    // 1. Register new user
    auto reg_res = m_transport->registerUser(username, password, QStringLiteral("Desktop-Linux"));
    QVERIFY2(reg_res.success, qPrintable(reg_res.error_message));
    QCOMPARE(reg_res.http_status, 201);
    QVERIFY(!reg_res.user_id.isEmpty());
    QVERIFY(!reg_res.token.isEmpty());
    QCOMPARE(reg_res.username, username);

    // 2. Duplicate registration must fail (409 Conflict)
    auto dup_res = m_transport->registerUser(username, password);
    QVERIFY(!dup_res.success);
    QCOMPARE(dup_res.http_status, 409);

    // 3. Login with correct password
    auto login_res = m_transport->loginUser(username, password, QStringLiteral("Desktop-Linux-2"));
    QVERIFY2(login_res.success, qPrintable(login_res.error_message));
    QCOMPARE(login_res.http_status, 200);
    QVERIFY(!login_res.token.isEmpty());

    // 4. Login with bad password must fail (401 Unauthorized)
    auto bad_res = m_transport->loginUser(username, QStringLiteral("WrongPassword!"));
    QVERIFY(!bad_res.success);
    QCOMPARE(bad_res.http_status, 401);
}

void TestRealSync::test_real_sync_bidirectional() {
    QString username = QStringLiteral("sync_user_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    auto auth = m_transport->registerUser(username, QStringLiteral("P@ssword123"));
    QVERIFY(auth.success);

    // Create vault and document on server
    auto vault = m_transport->createVault(auth.token, QStringLiteral("TeamVault"));
    QVERIFY2(vault.success, qPrintable(vault.error_message));

    auto doc_res = m_transport->upsertDocument(auth.token, vault.vault_id, QStringLiteral("notes/meeting.md"));
    QVERIFY2(doc_res.success, qPrintable(doc_res.error_message));
    QString doc_id = doc_res.document_id;

    // Client A: Alice edits note
    auto doc_alice = SynchronizedDocument::create(1001);
    doc_alice.insertText("default", 0, "Meeting Notes: Sprint Review\n\n- Task 1 complete");
    std::vector<uint8_t> update_a = doc_alice.encodeUpdate();
    QVERIFY(!update_a.empty());

    QByteArray delta_a(reinterpret_cast<const char*>(update_a.data()), static_cast<qsizetype>(update_a.size()));
    auto push_a = m_transport->pushDelta(auth.token, doc_id, 1001, 1, delta_a, QStringLiteral("idemp-a-1"));
    QVERIFY2(push_a.success, qPrintable(push_a.error_message));
    QVERIFY(push_a.delta_id > 0);

    // Client B: Bob pulls Alice's update
    auto doc_bob = SynchronizedDocument::create(1002);
    QTemporaryDir bob_dir;
    ChangeQueue bob_queue(QStringLiteral("bob_queue"));
    QVERIFY(bob_queue.open(bob_dir.filePath(QStringLiteral("bob.db"))));

    SyncEngine bob_engine(bob_queue, m_transport);
    bob_engine.setAuthToken(auth.token);

    int applied = 0;
    QVERIFY(bob_engine.pullAndApplyRemoteDeltas(doc_id, doc_bob, &applied));
    QCOMPARE(applied, 1);
    QCOMPARE(QString::fromStdString(doc_bob.getText("default")),
             QStringLiteral("Meeting Notes: Sprint Review\n\n- Task 1 complete"));

    // Client B: Bob appends note content and pushes
    doc_bob.insertText("default", static_cast<uint32_t>(doc_bob.getTextLength("default")), "\n- Task 2 in progress");
    std::vector<uint8_t> update_b = doc_bob.encodeUpdate(doc_alice.stateVector());
    QVERIFY(!update_b.empty());

    QByteArray delta_b(reinterpret_cast<const char*>(update_b.data()), static_cast<qsizetype>(update_b.size()));
    auto push_b = m_transport->pushDelta(auth.token, doc_id, 1002, 2, delta_b, QStringLiteral("idemp-b-1"));
    QVERIFY2(push_b.success, qPrintable(push_b.error_message));

    // Client A: Alice pulls Bob's update
    QTemporaryDir alice_dir;
    ChangeQueue alice_queue(QStringLiteral("alice_queue"));
    QVERIFY(alice_queue.open(alice_dir.filePath(QStringLiteral("alice.db"))));
    SyncEngine alice_engine(alice_queue, m_transport);
    alice_engine.setAuthToken(auth.token);
    alice_queue.setDocumentCursor(doc_id, push_a.delta_id);

    QVERIFY(alice_engine.pullAndApplyRemoteDeltas(doc_id, doc_alice, &applied));
    QCOMPARE(applied, 1);

    // Convergence: Both Alice and Bob must have identical content
    QString expected = QStringLiteral("Meeting Notes: Sprint Review\n\n- Task 1 complete\n- Task 2 in progress");
    QCOMPARE(QString::fromStdString(doc_alice.getText("default")), expected);
    QCOMPARE(QString::fromStdString(doc_bob.getText("default")), expected);
}

void TestRealSync::test_real_response_loss_and_idempotency() {
    QString username = QStringLiteral("idemp_user_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    auto auth = m_transport->registerUser(username, QStringLiteral("P@ssword123"));
    QVERIFY(auth.success);

    auto vault = m_transport->createVault(auth.token, QStringLiteral("IdempVault"));
    QVERIFY(vault.success);
    auto doc_res = m_transport->upsertDocument(auth.token, vault.vault_id, QStringLiteral("idemp.md"));
    QVERIFY(doc_res.success);

    auto doc = SynchronizedDocument::create(2001);
    doc.insertText("default", 0, "Idempotency test content");
    std::vector<uint8_t> update = doc.encodeUpdate();
    QByteArray delta(reinterpret_cast<const char*>(update.data()), static_cast<qsizetype>(update.size()));

    QString idempotency_key = QStringLiteral("unique-client-key-") + QUuid::createUuid().toString(QUuid::WithoutBraces);

    // 1. Initial push
    auto push1 = m_transport->pushDelta(auth.token, doc_res.document_id, 2001, 1, delta, idempotency_key);
    QVERIFY2(push1.success, qPrintable(push1.error_message));
    int64_t initial_id = push1.delta_id;

    // 2. Retry with same idempotency key (simulating network drop / lost response retry)
    auto push2 = m_transport->pushDelta(auth.token, doc_res.document_id, 2001, 1, delta, idempotency_key);
    QVERIFY2(push2.success, qPrintable(push2.error_message));
    QCOMPARE(push2.delta_id, initial_id);

    // 3. Pull deltas: server must contain exactly 1 delta, not 2
    auto pull = m_transport->pullDeltas(auth.token, doc_res.document_id, 0, 100);
    QVERIFY(pull.success);
    QCOMPARE(pull.deltas.size(), 1);
    QCOMPARE(pull.deltas[0].delta_id, initial_id);
}

void TestRealSync::test_real_response_loss_after_server_commit() {
    QString username = QStringLiteral("loss_user_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    auto auth = m_transport->registerUser(username, QStringLiteral("P@ssword123"));
    QVERIFY(auth.success);

    auto vault = m_transport->createVault(auth.token, QStringLiteral("LossVault"));
    QVERIFY(vault.success);
    auto doc_res = m_transport->upsertDocument(auth.token, vault.vault_id, QStringLiteral("loss_test.md"));
    QVERIFY(doc_res.success);
    QString doc_id = doc_res.document_id;

    auto loss_transport = std::make_shared<ResponseLossAfterCommitTransport>(m_base_url, 5000);
    QTemporaryDir client_dir;
    ChangeQueue queue(QStringLiteral("loss_queue"));
    QVERIFY(queue.open(client_dir.filePath(QStringLiteral("loss.sqlite"))));

    SyncEngine engine(queue, loss_transport);
    engine.setAuthToken(auth.token);

    auto doc = SynchronizedDocument::create(7001);
    doc.insertText("default", 0, "Critical transaction content");
    std::vector<uint8_t> update = doc.encodeUpdate();
    QByteArray delta_bytes(reinterpret_cast<const char*>(update.data()), static_cast<qsizetype>(update.size()));

    QVERIFY(queue.enqueueChange(vault.vault_id, doc_id, delta_bytes, 7001));
    QCOMPARE(queue.pendingCount(), 1);

    auto items = queue.peekPending();
    QCOMPARE(items.size(), 1);
    QString original_idempotency_key = items[0].change_id;
    QVERIFY(!original_idempotency_key.isEmpty());

    // Flush queue while simulating network drop right after server commits to DB
    loss_transport->setSimulateLoss(true);
    int flushed = engine.flushPendingQueue();
    QCOMPARE(flushed, 0);
    QVERIFY(loss_transport->wasLossTriggered());
    int64_t committed_id = loss_transport->committedDeltaId();
    QVERIFY(committed_id > 0);

    // Queue item remains in queue, preserving the exact same idempotency key
    queue.recover();
    QCOMPARE(queue.pendingCount(), 1);
    auto pending_again = queue.peekPending();
    QCOMPARE(pending_again.size(), 1);
    QCOMPARE(pending_again[0].change_id, original_idempotency_key);

    // Retry flush: server recognizes idempotency key, returns 200 with same delta_id
    int retry_flushed = engine.flushPendingQueue();
    QCOMPARE(retry_flushed, 1);
    QCOMPARE(queue.pendingCount(), 0);

    // Pull deltas from server to prove zero duplicate records exist in crdt_deltas
    auto pull = m_transport->pullDeltas(auth.token, doc_id, 0, 100);
    QVERIFY(pull.success);
    QCOMPARE(pull.deltas.size(), 1);
    QCOMPARE(pull.deltas[0].delta_id, committed_id);
}

void TestRealSync::test_real_invalid_delta_cursor_protection() {
    QString username = QStringLiteral("corrupt_user_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    auto auth = m_transport->registerUser(username, QStringLiteral("P@ssword123"));
    QVERIFY(auth.success);

    auto vault = m_transport->createVault(auth.token, QStringLiteral("CorruptVault"));
    QVERIFY(vault.success);
    auto doc_res = m_transport->upsertDocument(auth.token, vault.vault_id, QStringLiteral("corrupt.md"));
    QVERIFY(doc_res.success);
    QString doc_id = doc_res.document_id;

    // 1. Valid delta 1
    auto doc_a = SynchronizedDocument::create(8001);
    doc_a.insertText("default", 0, "Valid line 1\n");
    std::vector<uint8_t> u1 = doc_a.encodeUpdate();
    QByteArray d1(reinterpret_cast<const char*>(u1.data()), static_cast<qsizetype>(u1.size()));

    auto push1 = m_transport->pushDelta(auth.token, doc_id, 8001, 1, d1, QStringLiteral("valid-delta-1"));
    QVERIFY(push1.success);
    int64_t valid_delta_id = push1.delta_id;
    QVERIFY(valid_delta_id > 0);

    // 2. Corrupt delta 2 pushed to server (opaque bytes on server, but invalid for Yrs)
    QByteArray corrupt_payload("\xFF\xFE\x00\x01\xDE\xAD\xBE\xEF\x99\x88", 10);
    auto push2 = m_transport->pushDelta(auth.token, doc_id, 8001, 2, corrupt_payload, QStringLiteral("corrupt-delta-2"));
    QVERIFY(push2.success);
    int64_t corrupt_delta_id = push2.delta_id;
    QVERIFY(corrupt_delta_id > valid_delta_id);

    // 3. Client B pulls deltas: delta 1 applies, delta 2 must halt pull without advancing cursor
    QTemporaryDir bob_dir;
    ChangeQueue bob_queue(QStringLiteral("bob_corrupt_queue"));
    QVERIFY(bob_queue.open(bob_dir.filePath(QStringLiteral("bob.sqlite"))));
    SyncEngine bob_engine(bob_queue, m_transport);
    bob_engine.setAuthToken(auth.token);

    auto doc_bob = SynchronizedDocument::create(8002);
    int applied_count = 0;
    QString pull_error;

    bool pull_ok = bob_engine.pullAndApplyRemoteDeltas(doc_id, doc_bob, &applied_count, &pull_error);
    QVERIFY(!pull_ok);
    QVERIFY(!pull_error.isEmpty());
    QCOMPARE(applied_count, 1);
    QCOMPARE(QString::fromStdString(doc_bob.getText("default")), QStringLiteral("Valid line 1\n"));

    // Durable cursor in SQLite must NOT advance to corrupt_delta_id
    int64_t saved_cursor = bob_queue.getDocumentCursor(doc_id);
    QCOMPARE(saved_cursor, valid_delta_id);

    // Verify SyncWorker emits syncFailed on corrupt deltas without crashing
    SyncWorker worker(bob_dir.filePath(QStringLiteral("worker_corrupt.sqlite")), m_transport);
    worker.setAuthToken(auth.token);
    auto doc_worker = SynchronizedDocument::createShared(8003);
    worker.registerDocument(doc_id, doc_worker);

    QSignalSpy spy_failed(&worker, &SyncWorker::syncFailed);
    worker.triggerSync();
    QVERIFY(spy_failed.wait(5000));
    QVERIFY(!spy_failed.isEmpty());
}

void TestRealSync::test_real_repeated_delta_delivery() {
    QString username = QStringLiteral("rep_user_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    auto auth = m_transport->registerUser(username, QStringLiteral("P@ssword123"));
    QVERIFY(auth.success);

    auto vault = m_transport->createVault(auth.token, QStringLiteral("RepVault"));
    QVERIFY(vault.success);
    auto doc_res = m_transport->upsertDocument(auth.token, vault.vault_id, QStringLiteral("rep.md"));
    QVERIFY(doc_res.success);

    auto doc_src = SynchronizedDocument::create(3001);
    doc_src.insertText("default", 0, "Stable text");
    std::vector<uint8_t> update = doc_src.encodeUpdate();
    QByteArray delta(reinterpret_cast<const char*>(update.data()), static_cast<qsizetype>(update.size()));

    auto push = m_transport->pushDelta(auth.token, doc_res.document_id, 3001, 1, delta, QStringLiteral("rep-key-1"));
    QVERIFY(push.success);

    // Target replica applies update once
    auto doc_dst = SynchronizedDocument::create(3002);
    doc_dst.applyUpdate(update);
    QCOMPARE(QString::fromStdString(doc_dst.getText("default")), QStringLiteral("Stable text"));

    // Target replica applies same update multiple times (re-delivery / replay)
    doc_dst.applyUpdate(update);
    doc_dst.applyUpdate(update);
    QCOMPARE(QString::fromStdString(doc_dst.getText("default")), QStringLiteral("Stable text"));
}

void TestRealSync::test_real_app_restart_with_queued_edits() {
    QString username = QStringLiteral("restart_user_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    auto auth = m_transport->registerUser(username, QStringLiteral("P@ssword123"));
    QVERIFY(auth.success);

    auto vault = m_transport->createVault(auth.token, QStringLiteral("RestartVault"));
    QVERIFY(vault.success);
    auto doc_res = m_transport->upsertDocument(auth.token, vault.vault_id, QStringLiteral("restart.md"));
    QVERIFY(doc_res.success);

    QTemporaryDir client_dir;
    QString client_db = client_dir.filePath(QStringLiteral("offline_queue.sqlite"));

    // Session 1: Client works offline and queues 2 edits
    {
        ChangeQueue queue(QStringLiteral("restart_session_1"));
        QVERIFY(queue.open(client_db));

        auto doc = SynchronizedDocument::create(4001);
        doc.insertText("default", 0, "Offline paragraph 1.\n");
        std::vector<uint8_t> u1 = doc.encodeUpdate();
        QByteArray d1(reinterpret_cast<const char*>(u1.data()), static_cast<qsizetype>(u1.size()));
        QVERIFY(queue.enqueueChange(vault.vault_id, doc_res.document_id, d1, 4001));

        doc.insertText("default", static_cast<uint32_t>(doc.getTextLength("default")), "Offline paragraph 2.\n");
        std::vector<uint8_t> u2 = doc.encodeUpdate(u1);
        QByteArray d2(reinterpret_cast<const char*>(u2.data()), static_cast<qsizetype>(u2.size()));
        QVERIFY(queue.enqueueChange(vault.vault_id, doc_res.document_id, d2, 4001));

        QCOMPARE(queue.pendingCount(), 2);
        queue.close();
    }

    // Session 2: Application restart, recovers queue, and flushes to live server
    {
        ChangeQueue queue(QStringLiteral("restart_session_2"));
        QVERIFY(queue.open(client_db));
        QVERIFY(queue.recover());
        QCOMPARE(queue.pendingCount(), 2);

        SyncEngine engine(queue, m_transport);
        engine.setAuthToken(auth.token);

        int flushed = engine.flushPendingQueue();
        QCOMPARE(flushed, 2);
        QCOMPARE(queue.pendingCount(), 0);

        // Verify remote server received both deltas
        auto pull = m_transport->pullDeltas(auth.token, doc_res.document_id, 0, 100);
        QVERIFY(pull.success);
        QCOMPARE(pull.deltas.size(), 2);

        // Verify another client reconstructs the complete offline work
        auto doc_other = SynchronizedDocument::create(4002);
        int applied = 0;
        QVERIFY(engine.pullAndApplyRemoteDeltas(doc_res.document_id, doc_other, &applied));
        QCOMPARE(applied, 2);
        QCOMPARE(QString::fromStdString(doc_other.getText("default")),
                 QStringLiteral("Offline paragraph 1.\nOffline paragraph 2.\n"));

        queue.close();
    }
}

void TestRealSync::test_real_full_application_pipeline_and_restart() {
    QString username = QStringLiteral("pipe_user_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    auto auth = m_transport->registerUser(username, QStringLiteral("P@ssword123"));
    QVERIFY(auth.success);

    auto vault_res = m_transport->createVault(auth.token, QStringLiteral("PipelineVault"));
    QVERIFY(vault_res.success);
    QString server_vault_id = vault_res.vault_id;

    // Phase 1: Client 1 (Alice) creates note, edits in editor, saves locally, syncs to live server
    QTemporaryDir alice_dir;
    QVERIFY(alice_dir.isValid());
    QDir(alice_dir.path()).mkpath(QStringLiteral("notes"));
    QString alice_note_path = alice_dir.filePath(QStringLiteral("notes/pipeline.md"));
    {
        QFile f(alice_note_path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("");
        f.close();
    }

    QString mapped_doc_id;
    {
        ui::MainWindow alice_win;
        QVERIFY(alice_win.openVault(alice_dir.path()));
        alice_win.configureSync(m_base_url, auth.token, server_vault_id);
        QVERIFY(alice_win.openFile(alice_note_path));

        alice_win.editor()->setPlainText(QStringLiteral("# Production Pipeline\n\nInitial live test content."));
        alice_win.editor()->document()->setModified(true);
        QVERIFY(alice_win.editor()->document()->isModified());
        QVERIFY(alice_win.editor()->saveFile());

        // Verify local disk file was written atomically
        {
            QFile f(alice_note_path);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(QString::fromUtf8(f.readAll()), QStringLiteral("# Production Pipeline\n\nInitial live test content."));
        }

        // Wait for SyncWorker to push change
        QSignalSpy spy_alice(alice_win.syncWorker(), &lotus_sync::SyncWorker::syncCompleted);
        alice_win.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(!spy_alice.isEmpty(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(alice_win.changeQueue().pendingCount(), 0, 10000);
        mapped_doc_id = alice_win.changeQueue().getServerDocumentId(QStringLiteral("notes/pipeline.md"));
        QVERIFY(!mapped_doc_id.isEmpty());
        // Enforce UUID invariant: never paths or filenames
        QVERIFY(!mapped_doc_id.contains(QLatin1Char('/')));
        QVERIFY(!mapped_doc_id.contains(QLatin1Char('\\')));
        QVERIFY(!mapped_doc_id.endsWith(QStringLiteral(".md")));
    }

    // Phase 2: Client 2 (Bob) opens second client, syncs and applies to editor and disk
    QTemporaryDir bob_dir;
    QVERIFY(bob_dir.isValid());
    QDir(bob_dir.path()).mkpath(QStringLiteral("notes"));
    QString bob_note_path = bob_dir.filePath(QStringLiteral("notes/pipeline.md"));
    {
        QFile f(bob_note_path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("");
        f.close();
    }

    {
        ui::MainWindow bob_win;
        QVERIFY(bob_win.openVault(bob_dir.path()));
        bob_win.configureSync(m_base_url, auth.token, server_vault_id);
        QVERIFY(bob_win.openFile(bob_note_path));

        QSignalSpy spy_bob_applied(bob_win.syncWorker(), &lotus_sync::SyncWorker::remoteDeltasApplied);
        QSignalSpy spy_bob_done(bob_win.syncWorker(), &lotus_sync::SyncWorker::syncCompleted);

        bob_win.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(!spy_bob_done.isEmpty(), 10000);
        // Mapping is confirmed by background enrollment before incoming content is published.
        QCOMPARE(bob_win.changeQueue().getServerDocumentId(QStringLiteral("notes/pipeline.md")), mapped_doc_id);

        // Editor and disk buffer must display Alice's content
        QString expected = QStringLiteral("# Production Pipeline\n\nInitial live test content.");
        QCOMPARE(bob_win.editor()->toPlainText(), expected);
        {
            QFile f(bob_note_path);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(QString::fromUtf8(f.readAll()), expected);
        }

        // Feedback loop check: Bob must not re-enqueue deltas for Alice's changes
        QCOMPARE(bob_win.changeQueue().pendingCount(), 0);
    }

    // Phase 3: Offline edits & real application process restart
    QList<QueuedChange> offline_pipeline_changes;
    {
        // Alice edits offline (worker configured with unreachable URL)
        ui::MainWindow alice_win;
        QVERIFY(alice_win.openVault(alice_dir.path()));
        alice_win.configureSync(QUrl(QStringLiteral("http://127.0.0.1:1")), auth.token, server_vault_id);
        QVERIFY(alice_win.openFile(alice_note_path));

        alice_win.editor()->setPlainText(QStringLiteral("# Production Pipeline\n\nInitial live test content.\n\nOffline section appended."));
        alice_win.editor()->document()->setModified(true);
        QVERIFY(alice_win.editor()->saveFile());

        // Queued offline
        offline_pipeline_changes = alice_win.changeQueue().peekPending();
        QVERIFY(!offline_pipeline_changes.isEmpty());
        // Process terminates (alice_win destructed)
    }

    // Process restart: fresh MainWindow recovers queued edits and flushes to live server
    {
        ui::MainWindow alice_restarted;
        QVERIFY(alice_restarted.openVault(alice_dir.path()));
        QVERIFY(alice_restarted.openFile(alice_note_path));

        // Recovered queue still preserves the offline changes across restart
        const auto recovered = alice_restarted.changeQueue().peekPending();
        QCOMPARE(recovered.size(), offline_pipeline_changes.size());
        for (qsizetype i = 0; i < recovered.size(); ++i) {
            QCOMPARE(recovered[i].change_id, offline_pipeline_changes[i].change_id);
            QCOMPARE(recovered[i].delta_blob, offline_pipeline_changes[i].delta_blob);
        }

        // Reconnect to live server
        alice_restarted.configureSync(m_base_url, auth.token, server_vault_id);
        QSignalSpy spy_restarted(alice_restarted.syncWorker(), &lotus_sync::SyncWorker::syncCompleted);
        alice_restarted.triggerSync();
        QVERIFY(spy_restarted.wait(5000));
        QCOMPARE(alice_restarted.changeQueue().pendingCount(), 0);
    }

    // Bob pulls the post-restart offline edits
    {
        ui::MainWindow bob_win;
        QVERIFY(bob_win.openVault(bob_dir.path()));
        bob_win.configureSync(m_base_url, auth.token, server_vault_id);
        QVERIFY(bob_win.openFile(bob_note_path));

        QSignalSpy spy_bob(bob_win.syncWorker(), &lotus_sync::SyncWorker::syncCompleted);
        bob_win.triggerSync();
        QVERIFY(spy_bob.wait(5000));

        QString final_expected = QStringLiteral("# Production Pipeline\n\nInitial live test content.\n\nOffline section appended.");
        QCOMPARE(bob_win.editor()->toPlainText(), final_expected);
        {
            QFile f(bob_note_path);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(QString::fromUtf8(f.readAll()), final_expected);
        }
    }
}


void TestRealSync::test_real_first_enrollment_preserves_offline_history() {
    const auto auth = m_transport->registerUser(
        QStringLiteral("enroll_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8),
        QStringLiteral("Password123!"));
    QVERIFY2(auth.success, qPrintable(auth.error_message));
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("First enrollment"));
    QVERIFY2(vault.success, qPrintable(vault.error_message));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("notes")));
    const QString relative = QString::fromUtf8("notes/Офлайн 😀.md");
    const QString unopened = QStringLiteral("notes/unopened.md");
    const QString initial = QString::fromUtf8("Исходная заметка 😀\n");
    const QString untouched = QString::fromUtf8("Неоткрытая заметка 🚀\n");
    for (const auto &entry : {qMakePair(relative, initial), qMakePair(unopened, untouched)}) {
        QFile file(dir.filePath(entry.first));
        QVERIFY(file.open(QIODevice::WriteOnly));
        const QByteArray bytes = entry.second.toUtf8();
        QCOMPARE(file.write(bytes), bytes.size());
    }

    QString local_id;
    QList<QueuedChange> original_queue;
    const QString expected = initial + QString::fromUtf8("Первая правка\nПосле перезапуска 🚀\n");
    {
        ui::MainWindow offline(dir.path());
        QVERIFY(offline.openFile(dir.filePath(relative)));
        local_id = offline.changeQueue().getLocalDocumentId(relative);
        QVERIFY(!local_id.isEmpty());
        QVERIFY(offline.changeQueue().getServerDocumentId(relative).isEmpty());
        auto cursor = offline.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8("Первая правка\n"));
        QVERIFY(offline.editor()->saveFile());
        QCOMPARE(offline.changeQueue().pendingCount(), 2);
    }
    {
        ui::MainWindow offline(dir.path());
        QVERIFY(offline.openFile(dir.filePath(relative)));
        QCOMPARE(offline.changeQueue().getLocalDocumentId(relative), local_id);
        auto cursor = offline.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8("После перезапуска 🚀\n"));
        QVERIFY(offline.editor()->saveFile());
        QCOMPARE(offline.editor()->toPlainText(), expected);
        original_queue = offline.changeQueue().peekPending();
        QCOMPARE(original_queue.size(), 3);
        for (const auto &change : original_queue) {
            QCOMPARE(change.document_id, local_id);
        }
    }

    QString server_id;
    QString unopened_local_id;
    QString unopened_server_id;
    {
        ui::MainWindow online(dir.path());
        QCOMPARE(online.changeQueue().getLocalDocumentId(relative), local_id);
        const auto recovered = online.changeQueue().peekPending();
        QCOMPARE(recovered.size(), original_queue.size());
        for (qsizetype i = 0; i < recovered.size(); ++i) {
            QCOMPARE(recovered[i].change_id, original_queue[i].change_id);
            QCOMPARE(recovered[i].document_id, local_id);
            QCOMPARE(recovered[i].delta_blob, original_queue[i].delta_blob);
        }
        online.configureSync(m_base_url, auth.token, vault.vault_id);
        QSignalSpy completed(online.syncWorker(), &SyncWorker::syncCompleted);
        online.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(online.changeQueue().pendingCount(), 0, 10000);
        server_id = online.changeQueue().getServerDocumentId(relative);
        unopened_local_id = online.changeQueue().getLocalDocumentId(unopened);
        unopened_server_id = online.changeQueue().getServerDocumentId(unopened);
        QVERIFY(!server_id.isEmpty());
        QVERIFY(!unopened_local_id.isEmpty());
        QVERIFY(!unopened_server_id.isEmpty());
        const auto confirmed = online.changeQueue().document(local_id);
        QVERIFY(confirmed.has_value());
        QCOMPARE(confirmed->server_id, server_id);
        QCOMPARE(confirmed->server_vault_id, vault.vault_id);
        QCOMPARE(confirmed->remote_path, relative);
        QCOMPARE(online.changeQueue().getLocalDocumentId(relative), local_id);

        const auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
        QVERIFY2(listing.success, qPrintable(listing.error_message));
        QCOMPARE(listing.documents.size(), 2);
        for (const auto &entry : {qMakePair(server_id, expected), qMakePair(unopened_server_id, untouched)}) {
            const auto pull = m_transport->pullDeltas(auth.token, entry.first, 0, 100);
            QVERIFY2(pull.success, qPrintable(pull.error_message));
            QVERIFY(!pull.deltas.isEmpty());
            auto replica = SynchronizedDocument::create();
            for (const auto &delta : pull.deltas) {
                replica.applyUpdate(std::vector<uint8_t>(delta.delta_bytes.begin(), delta.delta_bytes.end()));
            }
            QCOMPARE(QString::fromStdString(replica.getText("default")), entry.second);
        }
    }
    {
        ui::MainWindow restarted(dir.path());
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(relative), local_id);
        QCOMPARE(restarted.changeQueue().getServerDocumentId(relative), server_id);
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(unopened), unopened_local_id);
        QCOMPARE(restarted.changeQueue().getServerDocumentId(unopened), unopened_server_id);
        QCOMPARE(restarted.changeQueue().pendingCount(), 0);
        QVERIFY(restarted.openFile(dir.filePath(relative)));
        QCOMPARE(restarted.editor()->toPlainText(), expected);
        QVERIFY(restarted.openFile(dir.filePath(unopened)));
        QCOMPARE(restarted.editor()->toPlainText(), untouched);
        restarted.configureSync(m_base_url, auth.token, vault.vault_id);
        QSignalSpy completed(restarted.syncWorker(), &SyncWorker::syncCompleted);
        restarted.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 10000);
        QCOMPARE(restarted.changeQueue().pendingCount(), 0);
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(relative), local_id);
        const auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
        QVERIFY(listing.success);
        QCOMPARE(listing.documents.size(), 2);
    }
}

void TestRealSync::test_real_first_enrollment_conflict_preserves_both_replicas() {
    const auto auth = m_transport->registerUser(
        QStringLiteral("conflict_enroll_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8),
        QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Existing path conflict"));
    QVERIFY(vault.success);
    const QString relative = QStringLiteral("shared.md");
    const auto remote = m_transport->upsertDocument(auth.token, vault.vault_id, relative);
    QVERIFY(remote.success);
    auto remote_document = SynchronizedDocument::create(99001);
    remote_document.insertText("default", 0, "Remote baseline\n");
    const auto baseline = remote_document.encodeUpdate();
    QVERIFY(m_transport->pushDelta(auth.token, remote.document_id, 99001, 1,
        QByteArray(reinterpret_cast<const char *>(baseline.data()), static_cast<qsizetype>(baseline.size())),
        QStringLiteral("existing-baseline-") + remote.document_id).success);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    {
        QFile file(dir.filePath(relative));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("Local baseline\n"), qint64(15));
    }
    QString local_id;
    QList<QueuedChange> original_queue;
    const QString local_text = QStringLiteral("Local baseline\nOffline addition\n");
    {
        ui::MainWindow offline(dir.path());
        QVERIFY(offline.openFile(dir.filePath(relative)));
        local_id = offline.changeQueue().getLocalDocumentId(relative);
        auto cursor = offline.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QStringLiteral("Offline addition\n"));
        QVERIFY(offline.editor()->saveFile());
        original_queue = offline.changeQueue().peekPending();
        QCOMPARE(original_queue.size(), 2);
    }
    const QString conflict = QStringLiteral("shared (conflict %1).md").arg(local_id);
    QString conflict_server_id;
    {
        ui::MainWindow online(dir.path());
        QVERIFY(online.openFile(dir.filePath(relative)));
        online.configureSync(m_base_url, auth.token, vault.vault_id);
        online.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(!online.changeQueue().getServerDocumentId(conflict).isEmpty(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(online.changeQueue().pendingCount(), 0, 10000);
        conflict_server_id = online.changeQueue().getServerDocumentId(conflict);
        QVERIFY(conflict_server_id != remote.document_id);
        QCOMPARE(online.changeQueue().getLocalDocumentId(conflict), local_id);
        QCOMPARE(online.editor()->toPlainText(), local_text);
        QFile file(dir.filePath(conflict));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(file.readAll()), local_text);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(dir.filePath(relative)), 10000);
        QFile original(dir.filePath(relative));
        QVERIFY(original.open(QIODevice::ReadOnly));
        QCOMPARE(original.readAll(), QByteArray("Remote baseline\n"));
    }
    {
        ui::MainWindow restarted(dir.path());
        QVERIFY(restarted.openFile(dir.filePath(conflict)));
        QCOMPARE(restarted.editor()->toPlainText(), local_text);
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(conflict), local_id);
        QCOMPARE(restarted.changeQueue().getServerDocumentId(conflict), conflict_server_id);
        QCOMPARE(restarted.changeQueue().pendingCount(), 0);
    }
    const auto pull = m_transport->pullDeltas(auth.token, remote.document_id, 0, 100);
    QVERIFY(pull.success);
    QCOMPARE(pull.deltas.size(), 1);
    QCOMPARE(pull.deltas.front().delta_bytes,
             QByteArray(reinterpret_cast<const char *>(baseline.data()), static_cast<qsizetype>(baseline.size())));
    const auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    QCOMPARE(listing.documents.size(), 2);
    const auto local_pull = m_transport->pullDeltas(auth.token, conflict_server_id, 0, 100);
    QVERIFY(local_pull.success);
    auto recovered = SynchronizedDocument::create();
    for (const auto &delta : local_pull.deltas)
        recovered.applyUpdate({delta.delta_bytes.begin(), delta.delta_bytes.end()});
    QCOMPARE(QString::fromStdString(recovered.getText()), local_text);
    for (const auto &change : original_queue) {
        QVERIFY(std::any_of(local_pull.deltas.begin(), local_pull.deltas.end(), [&](const auto &delta) {
            return delta.delta_bytes == change.delta_blob;
        }));
    }
}

void TestRealSync::test_real_first_enrollment_empty_note_joins_existing_baseline() {
    const auto auth = m_transport->registerUser(
        QStringLiteral("empty_enroll_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8),
        QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Existing path join"));
    QVERIFY(vault.success);
    const QString relative = QStringLiteral("shared.md");
    const auto remote = m_transport->upsertDocument(auth.token, vault.vault_id, relative);
    QVERIFY(remote.success);
    auto remote_document = SynchronizedDocument::create(99002);
    remote_document.insertText("default", 0, "Remote baseline\n");
    const auto baseline = remote_document.encodeUpdate();
    QVERIFY(m_transport->pushDelta(auth.token, remote.document_id, 99002, 1,
        QByteArray(reinterpret_cast<const char *>(baseline.data()), static_cast<qsizetype>(baseline.size())),
        QStringLiteral("existing-baseline-") + remote.document_id).success);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    {
        QFile file(dir.filePath(relative));
        QVERIFY(file.open(QIODevice::WriteOnly));
    }
    QString local_id;
    const QString expected = QString::fromUtf8("Remote baseline\nAfter join 😀\n");
    {
        ui::MainWindow client(dir.path());
        QVERIFY(client.openFile(dir.filePath(relative)));
        local_id = client.changeQueue().getLocalDocumentId(relative);
        QVERIFY(!local_id.isEmpty());
        QVERIFY(client.changeQueue().getServerDocumentId(relative).isEmpty());
        QCOMPARE(client.changeQueue().pendingCount(), 1);
        client.configureSync(m_base_url, auth.token, vault.vault_id);
        QSignalSpy completed(client.syncWorker(), &SyncWorker::syncCompleted);
        client.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(client.editor()->toPlainText(), QStringLiteral("Remote baseline\n"), 10000);
        QCOMPARE(client.changeQueue().getLocalDocumentId(relative), local_id);
        QCOMPARE(client.changeQueue().getServerDocumentId(relative), remote.document_id);
        QCOMPARE(client.changeQueue().pendingCount(), 0);

        auto cursor = client.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8("After join 😀\n"));
        QVERIFY(client.editor()->saveFile());
        QCOMPARE(client.changeQueue().pendingCount(), 1);
        completed.clear();
        client.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(client.changeQueue().pendingCount(), 0, 10000);
        QCOMPARE(client.editor()->toPlainText(), expected);
    }
    {
        ui::MainWindow restarted(dir.path());
        QVERIFY(restarted.openFile(dir.filePath(relative)));
        QCOMPARE(restarted.changeQueue().getLocalDocumentId(relative), local_id);
        QCOMPARE(restarted.changeQueue().getServerDocumentId(relative), remote.document_id);
        QCOMPARE(restarted.editor()->toPlainText(), expected);
        QCOMPARE(restarted.changeQueue().pendingCount(), 0);
    }
    const auto pull = m_transport->pullDeltas(auth.token, remote.document_id, 0, 100);
    QVERIFY(pull.success);
    auto independent = SynchronizedDocument::create();
    for (const auto &delta : pull.deltas) {
        independent.applyUpdate(std::vector<uint8_t>(delta.delta_bytes.begin(), delta.delta_bytes.end()));
    }
    QCOMPARE(QString::fromStdString(independent.getText("default")), expected);
    QFile file(dir.filePath(relative));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(QString::fromUtf8(file.readAll()), expected);
    const auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    QCOMPARE(listing.documents.size(), 1);
    QCOMPARE(listing.documents.front().document_id, remote.document_id);
}

void TestRealSync::test_real_first_enrollment_retries_committed_registration_data() {
    QTest::addColumn<bool>("lost_reply");
    QTest::newRow("lost-post-response") << true;
    QTest::newRow("sqlite-confirmation") << false;
}

void TestRealSync::test_real_first_enrollment_retries_committed_registration() {
    QFETCH(bool, lost_reply);
    const auto auth = m_transport->registerUser(QStringLiteral("retry_enroll_")
        + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Registration retry"));
    QVERIFY(vault.success);
    QTemporaryDir dir;
    QFile note(dir.filePath(QStringLiteral("note.md")));
    QVERIFY(note.open(QIODevice::WriteOnly));
    const auto text = QString::fromUtf8("Initial state Привет 😀\n\n");
    QCOMPARE(note.write(text.toUtf8()), text.toUtf8().size());
    note.close();
    ChangeQueue queue(QStringLiteral("real_registration_retry"));
    QVERIFY(queue.open(dir.filePath(QStringLiteral(".lotus/queue.sqlite"))));
    core::Vault local(dir.path());
    QString error;
    QVERIFY2(SyncSession::prepareLocalDocuments(queue, local, QStringLiteral("offline"), {}, &error), qPrintable(error));
    const auto id = queue.getLocalDocumentId(QStringLiteral("note.md"));
    const auto original = queue.peekPending();
    QVERIFY(!original.isEmpty());
    const auto saved_snapshot = queue.getDocumentSnapshot(id);
    QSqlQuery injection(QSqlDatabase::database(QStringLiteral("real_registration_retry")));
    if (!lost_reply) QVERIFY(injection.exec(QStringLiteral("CREATE TRIGGER fail_confirmation BEFORE UPDATE OF server_id ON sync_local_documents BEGIN SELECT RAISE(ABORT, 'confirmation failed'); END")));
    auto transport = std::make_shared<RegistrationReplyLossTransport>(m_base_url, lost_reply);
    SyncWorker worker(queue.databasePath(), transport);
    worker.setAuthToken(auth.token);
    worker.configureVault(dir.path(), vault.vault_id);
    QSignalSpy completed(&worker, &SyncWorker::syncCompleted);
    QSignalSpy failed(&worker, &SyncWorker::syncFailed);
    worker.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 10000);
    QVERIFY(!failed.isEmpty());
    QCOMPARE(transport->registrations.load(), 1);
    QVERIFY(queue.getServerDocumentId(QStringLiteral("note.md")).isEmpty());
    QCOMPARE(queue.getDocumentSnapshot(id), saved_snapshot);
    auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    QCOMPARE(listing.documents.size(), 1);
    QCOMPARE(listing.documents.first().document_id, id);
    const auto empty_remote = m_transport->pullDeltas(auth.token, id, 0, 100);
    QVERIFY(empty_remote.success);
    QVERIFY(empty_remote.deltas.isEmpty());
    const auto pending = queue.peekPending();
    for (const auto &change : original) {
        const auto found = std::find_if(pending.begin(), pending.end(), [&](const QueuedChange &entry) { return entry.change_id == change.change_id; });
        QVERIFY(found != pending.end());
        QCOMPARE(found->delta_blob, change.delta_blob);
        QCOMPARE(found->document_id, id);
    }
    if (!lost_reply) QVERIFY(injection.exec(QStringLiteral("DROP TRIGGER fail_confirmation")));
    worker.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 2, 10000);
    QCOMPARE(transport->registrations.load(), 2);
    QCOMPARE(queue.getServerDocumentId(QStringLiteral("note.md")), id);
    QCOMPARE(queue.pendingCount(), 0);
    const auto pulled = m_transport->pullDeltas(auth.token, id, 0, 100);
    QVERIFY(pulled.success);
    QVERIFY(pulled.deltas.size() >= 2);
    auto replica = SynchronizedDocument::create();
    // The very first delivered record must already contain a usable complete baseline.
    replica.applyUpdate({pulled.deltas.first().delta_bytes.begin(), pulled.deltas.first().delta_bytes.end()});
    QCOMPARE(QString::fromStdString(replica.getText()), text);
    for (const auto &delta : pulled.deltas) replica.applyUpdate({delta.delta_bytes.begin(), delta.delta_bytes.end()});
    QCOMPARE(QString::fromStdString(replica.getText()), text);
    listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    QCOMPARE(listing.documents.size(), 1);
    worker.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 3, 10000);
    QCOMPARE(transport->registrations.load(), 2);
    const auto repeated = m_transport->pullDeltas(auth.token, id, 0, 100);
    QVERIFY(repeated.success);
    QCOMPARE(repeated.deltas.size(), pulled.deltas.size());
}

void TestRealSync::test_real_pagination_beyond_100_deltas() {
    QString username = QStringLiteral("page_user_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    auto auth = m_transport->registerUser(username, QStringLiteral("P@ssword123"));
    QVERIFY(auth.success);

    auto vault = m_transport->createVault(auth.token, QStringLiteral("PageVault"));
    QVERIFY(vault.success);
    auto doc_res = m_transport->upsertDocument(auth.token, vault.vault_id, QStringLiteral("paginated.md"));
    QVERIFY(doc_res.success);

    // Alice pushes 120 incremental deltas (exceeding single page limit of 100)
    auto doc_alice = SynchronizedDocument::create(5001);
    const int total_deltas = 120;

    for (int i = 0; i < total_deltas; ++i) {
        std::vector<uint8_t> prev_sv = doc_alice.stateVector();
        doc_alice.insertText("default", static_cast<uint32_t>(doc_alice.getTextLength("default")), "x");
        std::vector<uint8_t> update = doc_alice.encodeUpdate(prev_sv);
        QByteArray delta(reinterpret_cast<const char*>(update.data()), static_cast<qsizetype>(update.size()));

        QString key = QStringLiteral("page-delta-%1").arg(i);
        auto push = m_transport->pushDelta(auth.token, doc_res.document_id, 5001, i + 1, delta, key);
        QVERIFY2(push.success, qPrintable(push.error_message));
    }

    // Bob pulls all deltas using SyncEngine which handles pagination loops
    QTemporaryDir bob_dir;
    ChangeQueue bob_queue(QStringLiteral("page_bob_queue"));
    QVERIFY(bob_queue.open(bob_dir.filePath(QStringLiteral("bob_page.db"))));

    SyncEngine bob_engine(bob_queue, m_transport);
    bob_engine.setAuthToken(auth.token);

    auto doc_bob = SynchronizedDocument::create(5002);
    int total_applied = 0;
    QVERIFY(bob_engine.pullAndApplyRemoteDeltas(doc_res.document_id, doc_bob, &total_applied));
    QCOMPARE(total_applied, total_deltas);
    QCOMPARE(static_cast<int>(doc_bob.getTextLength("default")), total_deltas);

    // Durable cursor check: subsequent pull should find 0 new deltas
    int second_pull_applied = 0;
    QVERIFY(bob_engine.pullAndApplyRemoteDeltas(doc_res.document_id, doc_bob, &second_pull_applied));
    QCOMPARE(second_pull_applied, 0);
}

void TestRealSync::test_offline_first_connection_discovers_unopened_note() {
    const auto auth = m_transport->registerUser(QStringLiteral("discover_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY2(auth.success, qPrintable(auth.error_message));
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Discovery"));
    QVERIFY(vault.success);
    QTemporaryDir aliceDir, bobDir;
    const QString relative = QString::fromUtf8("notes/Новая 😀.md");
    QDir().mkpath(aliceDir.filePath(QStringLiteral("notes")));
    QFile file(aliceDir.filePath(relative));
    QVERIFY(file.open(QIODevice::WriteOnly));
    const QByteArray original = QByteArray::fromHex("efbbbf") + QString::fromUtf8("Привет 😀\r\n").toUtf8();
    QCOMPARE(file.write(original), original.size());
    file.close();
    {
        ui::MainWindow offline(aliceDir.path());
        QVERIFY(offline.openFile(aliceDir.filePath(relative)));
        auto cursor = offline.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QString::fromUtf8("Offline 🚀\n\n"));
        QVERIFY(offline.editor()->saveFile());
    }
    ui::MainWindow alice(aliceDir.path()), bob(bobDir.path());
    alice.configureSync(m_base_url, auth.token, vault.vault_id);
    alice.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().pendingCount(), 0, 10000);
    bob.configureSync(m_base_url, auth.token, vault.vault_id);
    bob.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bobDir.filePath(relative)), 10000);
    QVERIFY(bob.openFile(bobDir.filePath(relative)));
    QCOMPARE(bob.editor()->toPlainText(), QString::fromUtf8("Привет 😀\nOffline 🚀\n\n"));
    QVERIFY(alice.openFile(aliceDir.filePath(relative)));
    QCOMPARE(alice.editor()->toPlainText(), bob.editor()->toPlainText());
}

void TestRealSync::test_remote_rename_and_delete_keep_stable_id() {
    const auto auth = m_transport->registerUser(QStringLiteral("metadata_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Metadata"));
    QVERIFY(vault.success);
    auto remote = m_transport->upsertDocument(auth.token, vault.vault_id, QStringLiteral("before.md"));
    QVERIFY(remote.success);
    auto doc = SynchronizedDocument::create(701);
    doc.insertText("default", 0, "Remote text");
    const auto encoded = doc.encodeUpdate();
    QVERIFY(m_transport->pushDelta(auth.token, remote.document_id, 701, 0,
            QByteArray(reinterpret_cast<const char *>(encoded.data()), encoded.size()), QStringLiteral("initial")).success);
    QTemporaryDir dir;
    ui::MainWindow client(dir.path());
    client.configureSync(m_base_url, auth.token, vault.vault_id);
    client.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(dir.filePath(QStringLiteral("before.md"))), 10000);
    QVERIFY(client.openFile(dir.filePath(QStringLiteral("before.md"))));
    const QString local_id = client.changeQueue().getLocalDocumentId(QStringLiteral("before.md"));
    const auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    const auto renamed = m_transport->renameDocument(auth.token, remote.document_id, QStringLiteral("nested/after.md"), listing.documents.front().version, QStringLiteral("rename-once"));
    QVERIFY2(renamed.success, qPrintable(renamed.error_message));
    client.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(dir.filePath(QStringLiteral("nested/after.md"))), 10000);
    QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("before.md"))));
    // The filesystem move is visible before the worker commits its SQLite mapping.
    QTRY_COMPARE_WITH_TIMEOUT(client.changeQueue().getServerDocumentId(QStringLiteral("nested/after.md")),
                              remote.document_id, 10000);
    QCOMPARE(client.changeQueue().getLocalDocumentId(QStringLiteral("nested/after.md")), local_id);
    QTRY_COMPARE_WITH_TIMEOUT(client.editor()->filePath(), dir.filePath(QStringLiteral("nested/after.md")), 10000);
    QCOMPARE(client.editor()->toPlainText(), QStringLiteral("Remote text"));
    auto cursor = client.editor()->textCursor();
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(QStringLiteral(" after rename"));
    QVERIFY(client.editor()->saveFile());
    client.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(client.changeQueue().pendingCount(), 0, 10000);
    QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("before.md"))));
    const auto latest = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(latest.success);
    const auto removed = m_transport->deleteDocument(auth.token, remote.document_id, latest.documents.front().version, QStringLiteral("delete-once"));
    QVERIFY2(removed.success, qPrintable(removed.error_message));
    client.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(dir.filePath(QStringLiteral("nested/after.md"))), 10000);
}

void TestRealSync::test_local_rename_and_delete_reach_second_client() {
    const auto auth = m_transport->registerUser(QStringLiteral("local_metadata_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Local metadata"));
    QVERIFY(vault.success);
    QTemporaryDir alice_dir, bob_dir;
    const QString before = QStringLiteral("before.md"), after = QString::fromUtf8("nested/После 😀.md");
    {
        QFile file(alice_dir.filePath(before));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("stable unique contents\n"), qint64(23));
    }
    ui::MainWindow alice(alice_dir.path()), bob(bob_dir.path());
    alice.configureSync(m_base_url, auth.token, vault.vault_id);
    alice.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!alice.changeQueue().getServerDocumentId(before).isEmpty(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().pendingCount(), 0, 10000);
    const QString local_id = alice.changeQueue().getLocalDocumentId(before);
    const QString server_id = alice.changeQueue().getServerDocumentId(before);
    bob.configureSync(m_base_url, auth.token, vault.vault_id);
    bob.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bob_dir.filePath(before)), 10000);
    const QString bob_id = bob.changeQueue().getLocalDocumentId(before);
    QVERIFY(QDir(alice_dir.path()).mkpath(QStringLiteral("nested")));
    QVERIFY(QFile::rename(alice_dir.filePath(before), alice_dir.filePath(after)));
    QVERIFY(QMetaObject::invokeMethod(&alice, "onRemoteDeltasApplied", Q_ARG(QString, local_id)));
    QVERIFY(!QFile::exists(alice_dir.filePath(before)));
    alice.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().getServerDocumentId(after), server_id, 10000);
    QCOMPARE(alice.changeQueue().getLocalDocumentId(after), local_id);
    bob.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bob_dir.filePath(after)), 10000);
    QVERIFY(!QFile::exists(bob_dir.filePath(before)));
    QCOMPARE(bob.changeQueue().getLocalDocumentId(after), bob_id);
    QCOMPARE(bob.changeQueue().getServerDocumentId(after), server_id);
    QVERIFY(QFile::remove(alice_dir.filePath(after)));
    QVERIFY(QMetaObject::invokeMethod(&alice, "onRemoteDeltasApplied", Q_ARG(QString, local_id)));
    QVERIFY(!QFile::exists(alice_dir.filePath(after)));
    alice.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(alice.changeQueue().document(local_id)->deleted, 10000);
    bob.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(bob_dir.filePath(after)), 10000);
    const auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    QCOMPARE(listing.documents.size(), 1);
    QCOMPARE(listing.documents.front().document_id, server_id);
    QVERIFY(listing.documents.front().deleted);
}

void TestRealSync::test_explicit_rename_preserves_dirty_history_and_remote_edits() {
    const auto auth = m_transport->registerUser(QStringLiteral("explicit_rename_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Explicit rename"));
    QVERIFY(vault.success);
    QTemporaryDir alice_dir, bob_dir;
    const QString before = QStringLiteral("before.md");
    const QString after = QString::fromUtf8("nested/После 😀.md");
    {
        QFile file(alice_dir.filePath(before));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("base"), qint64(4));
    }
    ui::MainWindow alice(alice_dir.path()), bob(bob_dir.path());
    alice.configureSync(m_base_url, auth.token, vault.vault_id);
    alice.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().pendingCount(), 0, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!alice.changeQueue().getServerDocumentId(before).isEmpty(), 10000);
    const QString id = alice.changeQueue().getLocalDocumentId(before);
    const QString server_id = alice.changeQueue().getServerDocumentId(before);
    bob.configureSync(m_base_url, auth.token, vault.vault_id);
    bob.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bob_dir.filePath(before)), 10000);
    const QString bob_id = bob.changeQueue().getLocalDocumentId(before);
    QVERIFY(alice.openFile(alice_dir.filePath(before)));
    QVERIFY(bob.openFile(bob_dir.filePath(before)));
    auto bob_cursor = bob.editor()->textCursor();
    bob_cursor.movePosition(QTextCursor::End);
    bob_cursor.insertText(QStringLiteral(" remote"));
    QVERIFY(bob.editor()->saveFile());
    auto alice_cursor = alice.editor()->textCursor();
    alice_cursor.setPosition(0);
    alice_cursor.insertText(QString::fromUtf8("Локально 😀 "));
    QVERIFY(alice.editor()->document()->isModified());
    const auto queued = alice.changeQueue().peekPending();
    QVERIFY(alice.renameDocument(id, after));
    QCOMPARE(alice.editor()->filePath(), alice_dir.filePath(after));
    QCOMPARE(alice.editor()->toPlainText(), QString::fromUtf8("Локально 😀 base"));
    QCOMPARE(alice.changeQueue().getLocalDocumentId(after), id);
    QCOMPARE(alice.changeQueue().getServerDocumentId(after), server_id);
    for (const auto &change : queued) {
        const auto pending = alice.changeQueue().peekPending();
        QVERIFY(std::any_of(pending.begin(), pending.end(), [&](const auto &entry) {
            return entry.change_id == change.change_id && entry.delta_blob == change.delta_blob;
        }));
    }
    QVERIFY(!QFile::exists(alice_dir.filePath(before)));
    bob.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(bob.changeQueue().pendingCount(), 0, 10000);
    alice.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().pendingCount(), 0, 10000);
    bob.triggerSync();
    const QString expected = QString::fromUtf8("Локально 😀 base remote");
    QTRY_COMPARE_WITH_TIMEOUT(bob.editor()->filePath(), bob_dir.filePath(after), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(bob.editor()->toPlainText(), expected, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(alice.editor()->toPlainText(), expected, 10000);
    QCOMPARE(bob.changeQueue().getLocalDocumentId(after), bob_id);
    QCOMPARE(bob.changeQueue().getServerDocumentId(after), server_id);
    const auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    QCOMPARE(listing.documents.size(), 1);
    QCOMPARE(listing.documents.front().path, after);
    QCOMPARE(listing.documents.front().document_id, server_id);
}

void TestRealSync::test_selected_external_move_survives_restart_and_remote_edit() {
    const auto auth = m_transport->registerUser(QStringLiteral("selected_move_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Selected external move"));
    QVERIFY(vault.success);
    QTemporaryDir alice_dir, bob_dir;
    const QString before = QStringLiteral("before.md");
    const QString after = QString::fromUtf8("После 😀.md");
    const QByteArray external("external base");
    QString id, server_id;
    ui::MainWindow bob(bob_dir.path());
    {
        QFile file(alice_dir.filePath(before));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("base"), qint64(4));
    }
    {
        ui::MainWindow alice(alice_dir.path());
        alice.configureSync(m_base_url, auth.token, vault.vault_id);
        alice.triggerSync();
        QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().pendingCount(), 0, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(!alice.changeQueue().getServerDocumentId(before).isEmpty(), 10000);
        id = alice.changeQueue().getLocalDocumentId(before);
        server_id = alice.changeQueue().getServerDocumentId(before);
        bob.configureSync(m_base_url, auth.token, vault.vault_id);
        bob.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bob_dir.filePath(before)), 10000);
        QVERIFY(bob.openFile(bob_dir.filePath(before)));
        auto cursor = bob.editor()->textCursor();
        cursor.movePosition(QTextCursor::End);
        cursor.insertText(QStringLiteral(" remote"));
        QVERIFY(bob.editor()->saveFile());
        QVERIFY(QFile::rename(alice_dir.filePath(before), alice_dir.filePath(after)));
        QFile moved(alice_dir.filePath(after));
        QVERIFY(moved.open(QIODevice::WriteOnly));
        QCOMPARE(moved.write(external), external.size());
        moved.close();
        QSignalSpy unresolved(alice.syncWorker(), &SyncWorker::syncFailed);
        alice.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(!unresolved.isEmpty(), 10000);
        QVERIFY(!alice.changeQueue().document(id)->deleted);
        QCOMPARE(alice.changeQueue().getLocalDocumentId(before), id);
        QVERIFY(alice.changeQueue().getLocalDocumentId(after).isEmpty());
    }
    {
        ui::MainWindow unresolved(alice_dir.path());
        QVERIFY(!QFile::exists(alice_dir.filePath(before)));
        QCOMPARE(unresolved.changeQueue().getLocalDocumentId(before), id);
        QVERIFY(!unresolved.changeQueue().document(id)->deleted);
        QVERIFY(unresolved.changeQueue().getLocalDocumentId(after).isEmpty());
        QFile selected(alice_dir.filePath(after));
        QVERIFY(selected.open(QIODevice::ReadOnly));
        QCOMPARE(selected.readAll(), external);
        selected.close();
        QVERIFY(unresolved.resolveExternalMove(id, after));
        QCOMPARE(unresolved.changeQueue().getLocalDocumentId(after), id);
        QCOMPARE(unresolved.changeQueue().getServerDocumentId(after), server_id);
    }
    ui::MainWindow restarted(alice_dir.path());
    QCOMPARE(restarted.changeQueue().getLocalDocumentId(after), id);
    QCOMPARE(restarted.changeQueue().getServerDocumentId(after), server_id);
    QVERIFY(restarted.openFile(alice_dir.filePath(after)));
    QCOMPARE(restarted.editor()->toPlainText(), QString::fromLatin1(external));
    bob.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(bob.changeQueue().pendingCount(), 0, 10000);
    restarted.configureSync(m_base_url, auth.token, vault.vault_id);
    restarted.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(restarted.changeQueue().pendingCount(), 0, 10000);
    bob.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(bob.editor()->filePath(), bob_dir.filePath(after), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(bob.editor()->toPlainText(), QStringLiteral("external base remote"), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(restarted.editor()->toPlainText(), bob.editor()->toPlainText(), 10000);
    const auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    QCOMPARE(listing.documents.size(), 1);
    QCOMPARE(listing.documents.front().document_id, server_id);
}

void TestRealSync::test_conflict_copy_can_be_renamed_without_merging_histories() {
    const auto auth = m_transport->registerUser(QStringLiteral("chosen_conflict_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Chosen conflict path"));
    QVERIFY(vault.success);
    QTemporaryDir alice_dir, bob_dir;
    const QString relative = QStringLiteral("shared.md");
    const QString chosen = QString::fromUtf8("Разобрано 😀.md");
    const auto remote = m_transport->upsertDocument(auth.token, vault.vault_id, relative);
    QVERIFY(remote.success);
    auto independent = SynchronizedDocument::create(99331);
    independent.insertText("default", 0, "independent remote");
    const auto bytes = independent.encodeUpdate();
    QVERIFY(m_transport->pushDelta(auth.token, remote.document_id, independent.clientId(), 1,
        QByteArray(reinterpret_cast<const char *>(bytes.data()), bytes.size()), QStringLiteral("independent-") + remote.document_id).success);
    {
        QFile local(alice_dir.filePath(relative));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("independent local"), qint64(17));
    }
    ui::MainWindow alice(alice_dir.path());
    QVERIFY(alice.openFile(alice_dir.filePath(relative)));
    const QString id = alice.changeQueue().getLocalDocumentId(relative);
    alice.configureSync(m_base_url, auth.token, vault.vault_id);
    alice.triggerSync();
    const QString conflict = QStringLiteral("shared (conflict %1).md").arg(id);
    QTRY_VERIFY_WITH_TIMEOUT(!alice.changeQueue().getServerDocumentId(conflict).isEmpty(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().pendingCount(), 0, 10000);
    const QString conflict_server = alice.changeQueue().getServerDocumentId(conflict);
    QVERIFY(conflict_server != remote.document_id);
    QVERIFY(alice.renameDocument(id, chosen));
    alice.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().document(id)->remote_path, chosen, 10000);
    ui::MainWindow bob(bob_dir.path());
    bob.configureSync(m_base_url, auth.token, vault.vault_id);
    bob.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bob_dir.filePath(chosen)), 10000);
    QVERIFY(bob.openFile(bob_dir.filePath(chosen)));
    QCOMPARE(bob.editor()->toPlainText(), QStringLiteral("independent local"));
    QCOMPARE(bob.changeQueue().getServerDocumentId(chosen), conflict_server);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bob_dir.filePath(relative)), 10000);
    QVERIFY(bob.openFile(bob_dir.filePath(relative)));
    QCOMPARE(bob.editor()->toPlainText(), QStringLiteral("independent remote"));
    QCOMPARE(bob.changeQueue().getServerDocumentId(relative), remote.document_id);
    const auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    QCOMPARE(listing.documents.size(), 2);
    QVERIFY(!QFile::exists(bob_dir.filePath(conflict)));
}

static HttpSyncTransport::DocumentResult deleteRacingTyping(
    HttpSyncTransport &transport, const QString &token, const QString &vault, const QString &document,
    const QString &key) {
    const auto attempt = [&]() -> HttpSyncTransport::DocumentResult {
        const auto listing = transport.listDocuments(token, vault);
        if (!listing.success) return {false, listing.http_status, {}, listing.error_message, {}};
        const auto match = std::find_if(listing.documents.begin(), listing.documents.end(),
            [&](const auto &info) { return info.document_id == document; });
        if (match == listing.documents.end())
            return {false, listing.http_status, {}, QStringLiteral("Test document missing from catalog"), {}};
        return transport.deleteDocument(token, document, match->version, key);
    };
    auto removed = attempt();
    // The single local edit may commit between the catalog read and deletion.
    if (removed.http_status == 409 && removed.error_message.contains(QStringLiteral("VERSION_CONFLICT")))
        removed = attempt();
    return removed;
}

void TestRealSync::test_explicit_rename_racing_remote_delete_preserves_candidate() {
    const auto auth = m_transport->registerUser(QStringLiteral("rename_delete_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Rename versus remote deletion"));
    QVERIFY(vault.success);
    QTemporaryDir alice_dir, bob_dir;
    const QString before = QStringLiteral("before.md"), chosen = QStringLiteral("chosen.md");
    {
        QFile file(alice_dir.filePath(before));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("base"), qint64(4));
    }
    ui::MainWindow alice(alice_dir.path());
    alice.configureSync(m_base_url, auth.token, vault.vault_id);
    alice.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!alice.changeQueue().getServerDocumentId(before).isEmpty(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().pendingCount(), 0, 10000);
    const QString id = alice.changeQueue().getLocalDocumentId(before);
    const QString deleted_server = alice.changeQueue().getServerDocumentId(before);
    QVERIFY(alice.openFile(alice_dir.filePath(before)));
    auto cursor = alice.editor()->textCursor();
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(QString::fromUtf8(" chosen text 😀"));
    const QString expected = alice.editor()->toPlainText();
    const auto removed = deleteRacingTyping(*m_transport, auth.token, vault.vault_id, deleted_server,
        QStringLiteral("delete-before-explicit-rename"));
    QVERIFY2(removed.success, qPrintable(removed.error_message));
    QVERIFY(alice.renameDocument(id, chosen));
    alice.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!alice.changeQueue().document(id)->server_id.isEmpty()
        && alice.changeQueue().document(id)->server_id != deleted_server, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().pendingCount(), 0, 10000);
    const auto surviving = alice.changeQueue().document(id);
    QVERIFY(surviving);
    QVERIFY(!surviving->deleted);
    QCOMPARE(alice.editor()->toPlainText(), expected);
    QCOMPARE(alice.editor()->filePath(), alice_dir.filePath(surviving->relative_path));
    ui::MainWindow bob(bob_dir.path());
    bob.configureSync(m_base_url, auth.token, vault.vault_id);
    bob.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bob_dir.filePath(surviving->relative_path)), 10000);
    QVERIFY(bob.openFile(bob_dir.filePath(surviving->relative_path)));
    QCOMPARE(bob.editor()->toPlainText(), expected);
    QVERIFY(!QFile::exists(bob_dir.filePath(before)));
    const auto latest = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(latest.success);
    QCOMPARE(latest.documents.size(), 2);
    const auto old = std::find_if(latest.documents.begin(), latest.documents.end(), [&](const auto &document) {
        return document.document_id == deleted_server;
    });
    QVERIFY(old != latest.documents.end());
    QVERIFY(old->deleted);
}

void TestRealSync::test_remote_delete_preserves_dirty_editor() {
    const auto auth = m_transport->registerUser(QStringLiteral("dirty_delete_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Dirty delete"));
    QVERIFY(vault.success);
    QTemporaryDir dir;
    {
        QFile file(dir.filePath(QStringLiteral("note.md")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("base\n"), qint64(5));
    }
    ui::MainWindow client(dir.path());
    // This scenario exercises deletion of a note that is still unsaved after server acknowledgement.
    client.findChild<QAction *>("autosaveAction")->setChecked(false);
    client.configureSync(m_base_url, auth.token, vault.vault_id);
    client.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!client.changeQueue().getServerDocumentId(QStringLiteral("note.md")).isEmpty(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(client.changeQueue().pendingCount(), 0, 10000);
    const QString local_id = client.changeQueue().getLocalDocumentId(QStringLiteral("note.md"));
    const QString server_id = client.changeQueue().getServerDocumentId(QStringLiteral("note.md"));
    QVERIFY(client.openFile(dir.filePath(QStringLiteral("note.md"))));
    auto cursor = client.editor()->textCursor();
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(QString::fromUtf8("Набираемый текст 🚀\n"));
    const QString expected = client.editor()->toPlainText();
    QVERIFY(client.editor()->document()->isModified());
    QTRY_COMPARE_WITH_TIMEOUT(client.changeQueue().pendingCount(), 0, 7000);
    QVERIFY(client.editor()->document()->isModified());
    const auto removed = deleteRacingTyping(*m_transport, auth.token, vault.vault_id, server_id,
        QStringLiteral("dirty-delete-once"));
    QVERIFY2(removed.success, qPrintable(removed.error_message));
    client.triggerSync();
    const QString conflict = QStringLiteral("note (conflict %1).md").arg(local_id);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(dir.filePath(conflict)), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(client.editor()->filePath(), dir.filePath(conflict), 10000);
    QCOMPARE(client.editor()->toPlainText(), expected);
    QCOMPARE(client.changeQueue().getLocalDocumentId(conflict), local_id);
    QFile saved(dir.filePath(conflict));
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QCOMPARE(QString::fromUtf8(saved.readAll()), expected);
    QTRY_VERIFY_WITH_TIMEOUT(!client.changeQueue().getServerDocumentId(conflict).isEmpty(), 10000);
    QVERIFY(client.changeQueue().getServerDocumentId(conflict) != server_id);
    QTRY_COMPARE_WITH_TIMEOUT(client.changeQueue().pendingCount(), 0, 10000);
    QTemporaryDir other_dir;
    ui::MainWindow other(other_dir.path());
    other.configureSync(m_base_url, auth.token, vault.vault_id);
    other.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(other_dir.filePath(conflict)), 10000);
    QVERIFY(other.openFile(other_dir.filePath(conflict)));
    QCOMPARE(other.editor()->toPlainText(), expected);
    QVERIFY(!QFile::exists(other_dir.filePath(QStringLiteral("note.md"))));
}

void TestRealSync::test_periodic_sync_publishes_new_unopened_note() {
    const auto auth = m_transport->registerUser(QStringLiteral("periodic_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Periodic discovery"));
    QVERIFY(vault.success);
    QTemporaryDir alice_dir, bob_dir;
    ui::MainWindow alice(alice_dir.path()), bob(bob_dir.path());
    alice.configureSync(m_base_url, auth.token, vault.vault_id);
    bob.configureSync(m_base_url, auth.token, vault.vault_id);
    const QString relative = QString::fromUtf8("Появилась позже 😀.md");
    const QByteArray expected = QByteArray::fromHex("efbbbf") + QString::fromUtf8("Новая заметка\r\n").toUtf8();
    {
        QFile file(alice_dir.filePath(relative));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(expected), expected.size());
    }
    // Neither client receives a manual trigger after the file is created.
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bob_dir.filePath(relative)), 20000);
    QVERIFY(!alice.changeQueue().getServerDocumentId(relative).isEmpty());
    QFile original(alice_dir.filePath(relative));
    QVERIFY(original.open(QIODevice::ReadOnly));
    QCOMPARE(original.readAll(), expected);
    QVERIFY(bob.openFile(bob_dir.filePath(relative)));
    QCOMPARE(bob.editor()->toPlainText(), QString::fromUtf8("Новая заметка\n"));
}

void TestRealSync::test_large_initial_snapshot_reaches_second_client() {
    const auto auth = m_transport->registerUser(QStringLiteral("large_snapshot_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Large initial snapshot"));
    QVERIFY(vault.success);
    QTemporaryDir alice_dir, bob_dir;
    QByteArray expected(6 * 1024 * 1024, 'x');
    expected.replace(expected.size() - 10, 10, QByteArray("tail-end!!"));
    {
        QFile file(alice_dir.filePath(QStringLiteral("large.md")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(expected), expected.size());
    }
    ui::MainWindow alice(alice_dir.path()), bob(bob_dir.path());
    alice.configureSync(m_base_url, auth.token, vault.vault_id);
    const QString large_id = alice.changeQueue().getLocalDocumentId(QStringLiteral("large.md"));
    QVERIFY(alice.changeQueue().getDocumentSnapshot(large_id).size() > 5 * 1024 * 1024);
    alice.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!alice.changeQueue().getServerDocumentId(QStringLiteral("large.md")).isEmpty(), 30000);
    QTRY_COMPARE_WITH_TIMEOUT(alice.changeQueue().pendingCount(), 0, 30000);
    bob.configureSync(m_base_url, auth.token, vault.vault_id);
    bob.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bob_dir.filePath(QStringLiteral("large.md"))), 30000);
    QFile received(bob_dir.filePath(QStringLiteral("large.md")));
    QVERIFY(received.open(QIODevice::ReadOnly));
    QCOMPARE(received.readAll(), expected);
}

void TestRealSync::test_committed_delta_reply_loss_then_remote_delete_republishes() {
    const auto auth = m_transport->registerUser(QStringLiteral("delete_after_loss_") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8), QStringLiteral("Password123!"));
    QVERIFY(auth.success);
    const auto vault = m_transport->createVault(auth.token, QStringLiteral("Delete after lost acknowledgement"));
    QVERIFY(vault.success);
    QTemporaryDir dir;
    const QString relative = QStringLiteral("note.md");
    const QByteArray expected = QString::fromUtf8("Committed but unacknowledged 😀\n").toUtf8();
    {
        QFile file(dir.filePath(relative));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(expected), expected.size());
    }
    ChangeQueue queue(QStringLiteral("delete_after_lost_ack"));
    QVERIFY(queue.open(dir.filePath(QStringLiteral(".lotus/queue.sqlite"))));
    core::Vault local(dir.path());
    QString error;
    QVERIFY2(SyncSession::prepareLocalDocuments(queue, local, QStringLiteral("offline"), {}, &error), qPrintable(error));
    const QString id = queue.getLocalDocumentId(relative);
    auto document = SynchronizedDocument::createShared();
    const auto baseline = queue.getDocumentSnapshot(id);
    document->applyUpdate({baseline.begin(), baseline.end()});
    auto transport = std::make_shared<ResponseLossAfterCommitTransport>(m_base_url, 5000);
    SyncSession session(queue, transport, dir.path(), vault.vault_id);
    SyncSession::Documents documents{{id, document}};
    QStringList errors;
    QVERIFY2(session.enroll(auth.token, documents, &errors), qPrintable(errors.join(QStringLiteral("; "))));
    const QString old_server = queue.getServerDocumentId(relative);
    const auto original = queue.peekPending();
    QVERIFY(!original.isEmpty());
    SyncEngine engine(queue, transport);
    engine.setAuthToken(auth.token);
    transport->setSimulateLoss(true);
    QCOMPARE(engine.flushPendingQueue(1), 0);
    QVERIFY(transport->wasLossTriggered());
    const auto committed = m_transport->pullDeltas(auth.token, old_server, 0, 100);
    QVERIFY(committed.success);
    QCOMPARE(committed.deltas.size(), 1);
    auto listing = m_transport->listDocuments(auth.token, vault.vault_id);
    QVERIFY(listing.success);
    const auto removed = m_transport->deleteDocument(auth.token, old_server, listing.documents.front().version,
        QStringLiteral("delete-after-lost-ack"));
    QVERIFY2(removed.success, qPrintable(removed.error_message));
    QStringList changed;
    QVERIFY2(session.reconcile(auth.token, documents, &changed, &errors), qPrintable(errors.join(QStringLiteral("; "))));
    const QString conflict = QStringLiteral("note (conflict %1).md").arg(id);
    const QString new_server = queue.getServerDocumentId(conflict);
    QVERIFY(!new_server.isEmpty());
    QVERIFY(new_server != old_server);
    QCOMPARE(queue.getLocalDocumentId(conflict), id);
    const auto pending = queue.peekPending();
    for (const auto &change : original) {
        const auto found = std::find_if(pending.begin(), pending.end(), [&](const QueuedChange &entry) { return entry.change_id == change.change_id; });
        QVERIFY(found != pending.end());
        QCOMPARE(found->document_id, id);
        QCOMPARE(found->delta_blob, change.delta_blob);
    }
    QVERIFY(engine.flushPendingQueue() > 0);
    QCOMPARE(queue.pendingCount(), 0);
    const auto pulled = m_transport->pullDeltas(auth.token, new_server, 0, 100);
    QVERIFY2(pulled.success, qPrintable(pulled.error_message));
    QVERIFY(!pulled.deltas.isEmpty());
    auto recovered = SynchronizedDocument::create();
    for (const auto &delta : pulled.deltas) recovered.applyUpdate({delta.delta_bytes.begin(), delta.delta_bytes.end()});
    QCOMPARE(QByteArray::fromStdString(recovered.getText()), expected);
    QFile preserved(dir.filePath(conflict));
    QVERIFY(preserved.open(QIODevice::ReadOnly));
    QCOMPARE(preserved.readAll(), expected);
    QCOMPARE(engine.flushPendingQueue(), 0);
    const auto repeated = m_transport->pullDeltas(auth.token, new_server, 0, 100);
    QVERIFY(repeated.success);
    QCOMPARE(repeated.deltas.size(), pulled.deltas.size());
}


void TestRealSync::test_real_attachment_two_application_windows_and_restart() {
    const auto auth = m_attachment_owner;
    QVERIFY2(auth.success, qPrintable(auth.error_message));
    const auto remote = m_transport->createVault(auth.token, "Attachment integration");
    QVERIFY2(remote.success, qPrintable(remote.error_message));
    QTemporaryDir first, second;
    QVERIFY(QDir().mkpath(first.filePath("assets")));
    const auto put = [](const QString &path, const QByteArray &bytes) {
        QFile file(path); return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    };
    const auto read = [](const QString &path) {
        QFile file(path); return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    QByteArray binary(2 * 1024 * 1024 + 321, Qt::Uninitialized);
    for (qsizetype i = 0; i < binary.size(); ++i) binary[i] = char(i % 251);
    QImage image(4, 3, QImage::Format_ARGB32); image.fill(Qt::green);
    QByteArray png;
    QBuffer buffer(&png); QVERIFY(buffer.open(QIODevice::WriteOnly)); QVERIFY(image.save(&buffer, "PNG"));
    QVERIFY(put(first.filePath("assets/binary.bin"), binary));
    QVERIFY(put(first.filePath(QString::fromUtf8("assets/Картинка.png")), png));
    QVERIFY(put(first.filePath("guide.md"), QString::fromUtf8("# Files\n\n[data](assets/binary.bin)\n![[assets/Картинка.png]]\n").toUtf8()));
    {
        ui::MainWindow a(first.path()), b(second.path());
        a.show(); b.show();
        QVERIFY(a.openFile(first.filePath("guide.md")));
        a.configureSync(m_base_url, auth.token, remote.vault_id);
        b.configureSync(m_base_url, auth.token, remote.vault_id);
        QSignalSpy progress(a.syncWorker(), &SyncWorker::attachmentProgress);
        a.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(read(second.filePath("assets/binary.bin")) == binary, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(read(second.filePath(QString::fromUtf8("assets/Картинка.png"))) == png, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(second.filePath("guide.md")), 10000);
        QVERIFY(b.openFile(second.filePath("guide.md")));
        QTRY_VERIFY_WITH_TIMEOUT(b.editor()->toPlainText().contains("assets/binary.bin"), 5000);
        QVERIFY(!progress.isEmpty());
        struct PreviewProbe : ui::VaultPreviewBrowser { using VaultPreviewBrowser::loadResource; } preview;
        preview.setNote(second.path(), "guide.md");
        const auto url = QUrl("lotus-note:///" + QString::fromLatin1(QUrl::toPercentEncoding(QString::fromUtf8("assets/Картинка.png"))));
        QCOMPARE(qvariant_cast<QImage>(preview.loadResource(QTextDocument::ImageResource, url)).size(), QSize(4, 3));
        auto *action = b.findChild<QAction *>("attachmentsAction");
        QVERIFY(action); action->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(b.findChild<QTreeWidget *>("attachmentEntries") && b.findChild<QTreeWidget *>("attachmentEntries")->topLevelItemCount() == 2, 5000);
    }
    const auto catalog = m_transport->listAttachments(auth.token, remote.vault_id);
    QVERIFY(catalog.success); QCOMPARE(catalog.attachments.size(), 2);
    {
        ui::MainWindow restarted(second.path());
        restarted.configureSync(m_base_url, auth.token, remote.vault_id);
        QSignalSpy completed(restarted.syncWorker(), &SyncWorker::syncCompleted);
        restarted.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 10000);
        QCOMPARE(read(second.filePath("assets/binary.bin")), binary);
        const auto again = m_transport->listAttachments(auth.token, remote.vault_id);
        QVERIFY(again.success); QCOMPARE(again.attachments.size(), 2);
        for (qsizetype i = 0; i < again.attachments.size(); ++i) QCOMPARE(again.attachments[i].id, catalog.attachments[i].id);
    }
}

void TestRealSync::test_real_attachment_lost_upload_reply_and_server_restart_resume() {
    class LostReply : public HttpSyncTransport {
    public:
        using HttpSyncTransport::HttpSyncTransport;
        bool lose = true;
        quint64 lost_offset = 0;
        std::function<void()> stop_server;
        AttachmentResult uploadAttachmentChunk(const QString &token, const QString &vault, const QString &id,
                                                quint64 offset, const QByteArray &bytes) override {
            auto result = HttpSyncTransport::uploadAttachmentChunk(token, vault, id, offset, bytes);
            if (result.success && std::exchange(lose, false)) {
                lost_offset = result.info.next_offset;
                if (stop_server) stop_server();
                return {false, 0, {}, "Lost attachment acknowledgement after commit"};
            }
            return result;
        }
    };
    const auto auth = m_attachment_owner;
    QVERIFY(auth.success);
    const auto remote = m_transport->createVault(auth.token, "Attachment retry"); QVERIFY(remote.success);
    QTemporaryDir root, receiver;
    QVERIFY(QDir().mkpath(root.filePath("assets")));
    const QByteArray bytes(2 * 1024 * 1024 + 71, '\xff');
    { QFile file(root.filePath("assets/file.bin")); QVERIFY(file.open(QIODevice::WriteOnly)); QCOMPARE(file.write(bytes), bytes.size()); }
    auto transport = std::make_shared<LostReply>(m_base_url);
    transport->stop_server = [this] {
        m_server_proc.kill();
        QVERIFY(m_server_proc.waitForFinished(5000));
    };
    QString id, error;
    {
        AttachmentSync sync(root.path(), remote.vault_id, transport); QVERIFY(sync.open(&error));
        QVERIFY(!sync.synchronize(auth.token, &error));
        const auto rows = sync.statuses(); QCOMPARE(rows.size(), 1); id = rows.first().id;
        QCOMPARE(transport->lost_offset, quint64(1024 * 1024));
    }
    m_server_proc.start();
    QVERIFY(m_server_proc.waitForStarted(5000));
    QVERIFY(waitForHealth());
    const auto retained = m_transport->attachmentMetadata(auth.token, remote.vault_id, id);
    QVERIFY2(retained.success, qPrintable(retained.error_message));
    QCOMPARE(retained.info.next_offset, quint64(1024 * 1024));
    {
        AttachmentSync restarted(root.path(), remote.vault_id, transport); QVERIFY(restarted.open(&error));
        QList<quint64> offsets;
        QVERIFY2(restarted.synchronize(auth.token, &error, [&](const QString &, quint64 offset, quint64) { offsets.append(offset); }), qPrintable(error));
        QVERIFY(!offsets.isEmpty());
        QCOMPARE(offsets.first(), quint64(1024 * 1024));
        QCOMPARE(restarted.statuses().first().id, id);
    }
    AttachmentSync downloaded(receiver.path(), remote.vault_id, m_transport); QVERIFY(downloaded.open(&error));
    QVERIFY2(downloaded.synchronize(auth.token, &error), qPrintable(error));
    QFile file(receiver.filePath("assets/file.bin")); QVERIFY(file.open(QIODevice::ReadOnly)); QCOMPARE(file.readAll(), bytes);
    const auto catalog = m_transport->listAttachments(auth.token, remote.vault_id); QVERIFY(catalog.success); QCOMPARE(catalog.attachments.size(), 1);
}

void TestRealSync::test_invite_ui_viewer_copy_and_credential_isolation() {
    QTemporaryDir aDir, bDir, privateData;
    const auto write = [](const QString &path, const QByteArray &bytes) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    };
    const auto read = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    const auto helper = privateData.filePath("secret-tool");
    QVERIFY(write(helper, R"sh(#!/bin/sh
umask 077
operation=$1
shift
while [ "$#" -gt 0 ] && [ "$1" != "--" ]; do shift; done
shift
key=$(printf '%s\n' "$@" | sha256sum)
key=${key%% *}
case "$operation" in
store) cat >"$D6_TEST_DATA/$key";;
lookup) cat "$D6_TEST_DATA/$key";;
*) exit 2;;
esac
)sh"));
    QVERIFY(QFile::setPermissions(helper, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    const auto oldPath = qgetenv("PATH"), oldData = qgetenv("XDG_DATA_HOME");
    const auto restore = qScopeGuard([&] {
        qputenv("PATH", oldPath);
        if (oldData.isNull()) qunsetenv("XDG_DATA_HOME");
        else qputenv("XDG_DATA_HOME", oldData);
        qunsetenv("D6_TEST_DATA");
    });
    qputenv("PATH", (privateData.path() + u':').toUtf8() + oldPath);
    qputenv("XDG_DATA_HOME", privateData.path().toUtf8());
    qputenv("D6_TEST_DATA", privateData.path().toUtf8());

    const auto aPath = aDir.filePath("Shared.md"), bPath = bDir.filePath("Shared.md");
    QVERIFY(write(aPath, "Shared original\n"));
    const auto viewer = m_transport->registerUser(QStringLiteral("invite_") + QUuid::createUuid().toString(QUuid::Id128),
                                                   QStringLiteral("Viewer-account-12"));
    QVERIFY(viewer.success);

    const auto drive = [&](const auto &dialogs, const auto &operation) {
        QTimer timer;
        QElapsedTimer elapsed;
        elapsed.start();
        connect(&timer, &QTimer::timeout, this, [&] {
            auto *widget = QApplication::activeModalWidget();
            if (elapsed.elapsed() > 9000) {
                if (auto *dialog = qobject_cast<QDialog *>(widget)) dialog->reject();
            } else if (widget) dialogs(widget);
        });
        timer.start(15);
        operation();
    };
    const auto signIn = [&](QWidget *dialog, const QString &username, const QString &password) {
        dialog->findChild<QLineEdit *>("sharingServer")->setText(m_base_url.toString());
        dialog->findChild<QLineEdit *>("sharingUsername")->setText(username);
        dialog->findChild<QLineEdit *>("sharingPassword")->setText(password);
        qobject_cast<QDialog *>(dialog)->accept();
    };

    auto owner = std::make_unique<ui::MainWindow>(aDir.path());
    auto guest = std::make_unique<ui::MainWindow>();
    owner->show();
    guest->show();
    QVERIFY(owner->openFile(aPath));
    auto *settings = [&] {
        for (auto *action : owner->findChildren<QAction *>())
            if (action->text().contains(QStringLiteral("Sync Settings"))) return action;
        return static_cast<QAction *>(nullptr);
    }();
    QVERIFY(settings);
    bool named = false;
    drive([&](QWidget *widget) {
        if (widget->objectName() == u"vaultSignInDialog")
            signIn(widget, m_attachment_owner.username, "P@ssword123");
        else if (widget->objectName() == u"remoteVaultDialog") widget->findChild<QPushButton *>("createRemoteVault")->click();
        else if (auto *dialog = qobject_cast<QInputDialog *>(widget); dialog && dialog->windowTitle() == u"Create vault") {
            named = true;
            dialog->setTextValue(QStringLiteral("Invite UI integration"));
            dialog->accept();
        }
    }, [&] { settings->trigger(); });
    QVERIFY(named);
    const auto ownerConfig = QJsonDocument::fromJson(read(aDir.filePath(".lotus/sync_config.json"))).object();
    const auto vault = ownerConfig.value("server_vault_id").toString();
    QVERIFY(!QUuid(vault).isNull());
    QCOMPARE(ownerConfig.value("account_id").toString(), m_attachment_owner.user_id);

    auto *invite = owner->findChild<QAction *>("liveInviteAction");
    QVERIFY(invite && invite->isEnabled());
    QApplication::clipboard()->clear();
    bool hasInviteTabs = false;
    bool generated = false;
    drive([&](QWidget *widget) {
        if (widget->objectName() != u"liveInviteDialog") return;
        if (!generated) {
            generated = true;
            auto *tabs = widget->findChild<QTabWidget *>("liveInviteTabs");
            hasInviteTabs = tabs && tabs->count() == 2;

            auto *mode = widget->findChild<QComboBox *>("inviteMode");
            mode->setCurrentIndex(mode->findData(QStringLiteral("custom")));
            widget->findChild<QLineEdit *>("customInvitePassword")->setText(QStringLiteral("Private-invite-12"));
            widget->findChild<QPushButton *>("generateInvite")->click();
        } else if (!QApplication::clipboard()->text().isEmpty()) qobject_cast<QDialog *>(widget)->accept();
    }, [&] { invite->trigger(); });
    QVERIFY(hasInviteTabs);
    const auto link = QApplication::clipboard()->text();
    QVERIFY(link.startsWith(m_base_url.toString() + QStringLiteral("/join#")));

    const auto protectedInvite = m_transport->sharingRequest("POST", "invites/inspect", viewer.token,
                                                            {{"token", QUrl(link).fragment()}});
    QCOMPARE(protectedInvite.status, 200);
    QVERIFY(protectedInvite.data.object().value("requires_password").toBool());
    bool folderChosen = false;
    QString dialogError;
    auto *join = guest->findChild<QAction *>("joinSharedVaultAction");
    QVERIFY(join);
    drive([&](QWidget *widget) {
        if (auto *message = qobject_cast<QMessageBox *>(widget)) {
            dialogError = message->text();
            message->reject();
        } else if (auto *dialog = qobject_cast<QInputDialog *>(widget); dialog && dialog->labelText() == u"Invite link") {
            dialog->setTextValue(link);
            dialog->accept();
        } else if (widget->objectName() == u"vaultSignInDialog") signIn(widget, viewer.username, "Viewer-account-12");
        else if (widget->objectName() == u"acceptInviteDialog") {
            widget->findChild<QLineEdit *>("invitePassword")->setText(QStringLiteral("Private-invite-12"));
            folderChosen = true;
            widget->findChild<QLineEdit *>("inviteLocalFolder")->setText(bDir.path());
            qobject_cast<QDialog *>(widget)->accept();
        }
    }, [&] { join->trigger(); });
    QVERIFY2(dialogError.isEmpty(), qPrintable(dialogError));
    QVERIFY(folderChosen);
    const auto viewerConfig = QJsonDocument::fromJson(read(bDir.filePath(".lotus/sync_config.json"))).object();
    QCOMPARE(viewerConfig.value("server_vault_id").toString(), vault);
    QCOMPARE(viewerConfig.value("account_id").toString(), viewer.user_id);
    QCOMPARE(viewerConfig.value("role").toString(), QStringLiteral("viewer"));
    QVERIFY(!viewerConfig.contains("auth_token"));
    QTRY_COMPARE_WITH_TIMEOUT(read(bPath), QByteArray("Shared original\n"), 10000);
    QVERIFY(guest->openFile(bPath));
    QVERIFY(guest->editor()->isReadOnly());

    auto *copy = guest->findChild<QAction *>("editPersonalCopyAction");
    QVERIFY(copy && copy->isEnabled());
    copy->trigger();
    ui::MainWindow *personal = nullptr;
    for (auto *window : QApplication::topLevelWidgets()) {
        auto *main = qobject_cast<ui::MainWindow *>(window);
        if (main && main != guest.get() && main != owner.get() &&
            main->editor()->filePath().startsWith(privateData.path() + u'/')) personal = main;
    }
    QVERIFY(personal);
    const QPointer<ui::MainWindow> personalWindow(personal);
    const auto closePersonal = qScopeGuard([&] { if (personalWindow) personalWindow->close(); });
    QVERIFY(!personal->editor()->isReadOnly());
    personal->editor()->moveCursor(QTextCursor::End);
    personal->editor()->insertPlainText(QStringLiteral("Private change\n"));
    QVERIFY(personal->editor()->saveFile());
    const auto copyPath = personal->editor()->filePath();

    QVERIFY(write(bPath, "External local edit\n"));
    owner->editor()->moveCursor(QTextCursor::End);
    owner->editor()->insertPlainText(QStringLiteral("Editor update\n"));
    QVERIFY(owner->editor()->saveFile());
    QTRY_COMPARE_WITH_TIMEOUT(read(bPath), QByteArray("Shared original\nEditor update\n"), 10000);
    QCOMPARE(read(copyPath), QByteArray("Shared original\nPrivate change\n"));
    QCOMPARE(guest->changeQueue().pendingCount(), 0);

    owner.reset();
    guest.reset();
    owner = std::make_unique<ui::MainWindow>(aDir.path());
    guest = std::make_unique<ui::MainWindow>(bDir.path());
    QTRY_VERIFY_WITH_TIMEOUT(owner->syncWorker() && guest->syncWorker(), 8000);
    QVERIFY(owner->openFile(aPath));
    QVERIFY(guest->openFile(bPath));
    QVERIFY(guest->editor()->isReadOnly());
    QVERIFY(owner->findChild<QAction *>("liveInviteAction")->isEnabled());

    owner->show();
    guest->show();
    auto *ownerSource = owner->findChild<QToolButton *>("workspaceSource");
    QVERIFY(ownerSource);
    ownerSource->click();
    auto *guestLive = guest->findChild<ui::LivePreview *>("workspaceLivePreview");
    QVERIFY(guestLive);
    guestLive->setFocus();
    guestLive->setSourceSelection(2, 4);
    QTRY_VERIFY_WITH_TIMEOUT(owner->editor()->accessibleDescription().contains(viewer.username), 6000);
    QTimer acknowledge;
    int notices = 0;
    bool wasStopped = false;
    QString removedName;
    connect(&acknowledge, &QTimer::timeout, this, [&] {
        auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!message || message->objectName() != u"vaultAccessRemovedDialog") return;
        ++notices;
        wasStopped = !guest->syncWorker() && !guest->editor()->filePath().isEmpty();
        removedName = message->text();
        message->button(QMessageBox::Ok)->click();
    });
    acknowledge.start(15);
    const auto removed = m_transport->sharingRequest("DELETE", QStringLiteral("vaults/") + vault +
        QStringLiteral("/members/") + viewer.user_id, m_attachment_owner.token);
    QCOMPARE(removed.status, 204);
    QTRY_COMPARE_WITH_TIMEOUT(notices, 1, 6000);
    QVERIFY(wasStopped);
    QVERIFY(removedName.contains(u"Invite UI integration"));
    QVERIFY(guest->editor()->filePath().isEmpty());
    QVERIFY(guest->isVisible());
    const auto blocked = QJsonDocument::fromJson(read(bDir.filePath(".lotus/sync_config.json"))).object();
    QVERIFY(blocked.value("access_revoked").toBool());
    QCOMPARE(read(bPath), QByteArray("Shared original\nEditor update\n"));
    QTRY_VERIFY_WITH_TIMEOUT(!owner->editor()->accessibleDescription().contains(viewer.username), 6000);
    QCOMPARE(m_transport->listDocuments(viewer.token, vault).success, false);
    QCOMPARE(read(copyPath), QByteArray("Shared original\nPrivate change\n"));

    // A second binding loses its membership while the client is closed.
    QTemporaryDir offline;
    const auto offlineVault = m_transport->createVault(m_attachment_owner.token, "Offline removal integration");
    QVERIFY(offlineVault.success);
    const auto members = QStringLiteral("vaults/%1/members").arg(offlineVault.vault_id);
    QCOMPARE(m_transport->sharingRequest("POST", members, m_attachment_owner.token,
                                        {{"user_id", viewer.user_id}, {"role", "viewer"}}).status, 204);
    guest = std::make_unique<ui::MainWindow>(offline.path());
    QVERIFY(guest->configureSync(m_base_url, viewer.token, offlineVault.vault_id, viewer.user_id, "viewer",
                                 "Offline removal integration"));
    QVERIFY(std::async(std::launch::async, [&] {
        return CredentialStore::store(m_base_url.toString(), offlineVault.vault_id, viewer.token, viewer.user_id);
    }).get());
    guest.reset();
    QCOMPARE(m_transport->sharingRequest("DELETE", members + u'/' + viewer.user_id, m_attachment_owner.token).status, 204);
    guest = std::make_unique<ui::MainWindow>(offline.path());
    guest->show();
    QTRY_COMPARE_WITH_TIMEOUT(notices, 2, 6000);
    QVERIFY(removedName.contains(u"Offline removal integration"));
    QVERIFY(!guest->syncWorker());
    QVERIFY(guest->openVault(offline.path()));
    QTest::qWait(200);
    QCOMPARE(notices, 2);
    QVERIFY(!guest->syncWorker());

}

void TestRealSync::test_revoked_editor_keeps_draft_when_recovery_write_fails() {
    const auto account = m_transport->registerUser(QStringLiteral("removed_") + QUuid::createUuid().toString(QUuid::Id128),
                                                    QStringLiteral("Editor-account-12"));
    QVERIFY(account.success);
    const auto token = m_attachment_owner.token;
    const auto vault = m_transport->createVault(token, "Editor removal integration");
    QVERIFY(vault.success);
    const auto members = QStringLiteral("vaults/%1/members").arg(vault.vault_id);
    QCOMPARE(m_transport->sharingRequest("POST", members, token,
                                        {{"user_id", account.user_id}, {"role", "editor"}}).status, 204);
    const auto note = m_transport->upsertDocument(token, vault.vault_id, "Draft.md");
    QVERIFY(note.success);
    auto source = SynchronizedDocument::create();
    source.insertText("default", 0, "Original");
    const auto snapshot = source.encodeUpdate();
    QVERIFY(m_transport->pushDelta(token, note.document_id, source.clientId(), 0,
        QByteArray(reinterpret_cast<const char *>(snapshot.data()), qsizetype(snapshot.size())), "original-text").success);

    QTemporaryDir root, external;
    const auto path = root.filePath("Draft.md");
    ui::MainWindow guest(root.path());
    guest.show();
    QVERIFY(guest.configureSync(m_base_url, account.token, vault.vault_id, account.user_id, "editor",
                               "Editor removal integration"));
    guest.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(path), 8000);
    QVERIFY(guest.openFile(path));
    auto *autosave = guest.findChild<QAction *>("autosaveAction");
    QVERIFY(autosave);
    autosave->setChecked(false);
    const auto *liveStatus = guest.findChild<QLabel *>("liveConnectionStatus");
    QVERIFY(liveStatus);
    QTRY_VERIFY_WITH_TIMEOUT(liveStatus->text().startsWith("Live connected"), 6000);
    guest.editor()->moveCursor(QTextCursor::End);
    guest.editor()->insertPlainText(QStringLiteral(" unsaved"));
    QVERIFY(guest.editor()->document()->isModified());

    const auto recovery = root.filePath(".lotus/recovery");
    const auto backup = recovery + u".before";
    QVERIFY(QDir().mkpath(recovery));
    QVERIFY(QDir().rename(recovery, backup));
    QVERIFY(QFile::link(external.path(), recovery));
    QTimer acknowledge;
    bool heldOpen = false;
    connect(&acknowledge, &QTimer::timeout, this, [&] {
        auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!message) return;
        if (message->objectName() == u"vaultAccessRemovedDialog") message->button(QMessageBox::Ok)->click();
        if (message->objectName() == u"revokedVaultRecoveryDialog") {
            heldOpen = true;
            message->reject();
        }
    });
    acknowledge.start(15);
    QCOMPARE(m_transport->sharingRequest("DELETE", members + u'/' + account.user_id, token).status, 204);
    QTRY_VERIFY_WITH_TIMEOUT(heldOpen, 6000);
    QVERIFY(!guest.syncWorker());
    QVERIFY(guest.editor()->isReadOnly());
    QCOMPARE(guest.editor()->toPlainText(), QStringLiteral("Original unsaved"));
    QVERIFY(QFile::remove(recovery));
    QVERIFY(QDir().rename(backup, recovery));
    auto *finish = guest.findChild<QAction *>("closeRemovedVaultAction");
    QVERIFY(finish && finish->isVisible());
    finish->trigger();
    QVERIFY(guest.editor()->filePath().isEmpty());
    QDirIterator drafts(recovery, {"Draft.md"}, QDir::Files, QDirIterator::Subdirectories);
    QVERIFY(drafts.hasNext());
    QFile saved(drafts.next());
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QCOMPARE(saved.readAll(), QByteArray("Original unsaved"));
    QFile original(path);
    QVERIFY(original.open(QIODevice::ReadOnly));
    QCOMPARE(original.readAll(), QByteArray("Original"));
}

void TestRealSync::test_real_attachment_viewer_and_revocation() {
    const auto owner = m_attachment_owner;
    const auto viewer = m_transport->registerUser("attachment_viewer_" + QUuid::createUuid().toString(QUuid::WithoutBraces), "P@ssword123");
    QVERIFY(owner.success && viewer.success);
    const auto remote = m_transport->createVault(owner.token, "Attachment permission"); QVERIFY(remote.success);
    QUrl url(m_base_url); url.setPath("/api/v1/vaults/" + remote.vault_id + "/members");
    QNetworkAccessManager manager;
    QNetworkRequest request(url); request.setRawHeader("Authorization", "Bearer " + owner.token.toUtf8());
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    auto *reply = manager.post(request, QJsonDocument(QJsonObject{{"user_id", viewer.user_id}, {"role", "viewer"}}).toJson());
    QEventLoop loop; connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit); if (!reply->isFinished()) loop.exec();
    QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 204); reply->deleteLater();
    QTemporaryDir origin, target;
    QVERIFY(QDir().mkpath(origin.filePath("assets")));
    { QFile file(origin.filePath("assets/file.bin")); QVERIFY(file.open(QIODevice::WriteOnly)); QCOMPARE(file.write("binary"), 6); }
    QString error;
    AttachmentSync upload(origin.path(), remote.vault_id, m_transport); QVERIFY(upload.open(&error));
    QVERIFY2(upload.synchronize(owner.token, &error), qPrintable(error));
    AttachmentSync download(target.path(), remote.vault_id, m_transport); QVERIFY(download.open(&error));
    QVERIFY2(download.synchronize(viewer.token, &error), qPrintable(error));
    { QFile file(target.filePath("assets/viewer.bin")); QVERIFY(file.open(QIODevice::WriteOnly)); QCOMPARE(file.write("denied"), 6); }
    QVERIFY(!download.synchronize(viewer.token, &error));
    QVERIFY(QFileInfo::exists(target.filePath("assets/viewer.bin")));
    const auto catalog = m_transport->listAttachments(owner.token, remote.vault_id); QVERIFY(catalog.success); QCOMPARE(catalog.attachments.size(), 1);
    const auto connection = "attachment-revoke-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    {
        auto db = QSqlDatabase::addDatabase("QSQLITE", connection); db.setDatabaseName(m_server_dir.filePath("server.db")); QVERIFY(db.open());
        QSqlQuery query(db); query.prepare("DELETE FROM vault_members WHERE vault_id=? AND user_id=?");
        query.addBindValue(remote.vault_id); query.addBindValue(viewer.user_id); QVERIFY(query.exec()); db.close();
    }
    QSqlDatabase::removeDatabase(connection);
    QVERIFY(!download.synchronize(viewer.token, &error));
    QVERIFY(!m_transport->attachmentMetadata(viewer.token, remote.vault_id, catalog.attachments.first().id).success);
}

void TestRealSync::test_real_attachment_cancel_pending_file_before_it_starts() {
    class CancelDuringUpload : public HttpSyncTransport {
    public:
        using HttpSyncTransport::HttpSyncTransport;
        std::function<void()> cancel_pending;
        AttachmentResult uploadAttachmentChunk(const QString &token, const QString &vault, const QString &id,
                                                quint64 offset, const QByteArray &bytes) override {
            auto result = HttpSyncTransport::uploadAttachmentChunk(token, vault, id, offset, bytes);
            if (result.success) if (auto callback = std::exchange(cancel_pending, {})) callback();
            return result;
        }
    };
    const auto auth = m_attachment_owner;
    QVERIFY(auth.success);
    const auto remote = m_transport->createVault(auth.token, "Pending cancellation"); QVERIFY(remote.success);
    QTemporaryDir root; QVERIFY(QDir().mkpath(root.filePath("assets")));
    { QFile file(root.filePath("assets/a.bin")); QVERIFY(file.open(QIODevice::WriteOnly)); QCOMPARE(file.write(QByteArray(2 * 1024 * 1024, 'a')), qint64(2 * 1024 * 1024)); }
    { QFile file(root.filePath("assets/b.bin")); QVERIFY(file.open(QIODevice::WriteOnly)); QCOMPARE(file.write("keep local"), qint64(10)); }
    ChangeQueue queue; QVERIFY(queue.open(root.filePath(".lotus/queue.sqlite")));
    auto transport = std::make_shared<CancelDuringUpload>(m_base_url);
    SyncWorker worker(queue.databasePath(), transport);
    worker.setAuthToken(auth.token); worker.configureVault(root.path(), remote.vault_id);
    transport->cancel_pending = [&worker] { worker.cancelAttachment("assets/b.bin"); };
    QSignalSpy completed(&worker, &SyncWorker::syncCompleted);
    QSignalSpy statuses(&worker, &SyncWorker::attachmentStatuses);
    worker.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 10000);
    worker.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 2, 10000);
    QVERIFY(!statuses.isEmpty());
    bool cancelled = false;
    for (const auto &row : qvariant_cast<QList<AttachmentStatus>>(statuses.last().at(0)))
        if (row.path == "assets/b.bin") cancelled = row.state == "cancelled";
    QVERIFY(cancelled);
    const auto catalog = m_transport->listAttachments(auth.token, remote.vault_id);
    QVERIFY(catalog.success); QCOMPARE(catalog.attachments.size(), 1); QCOMPARE(catalog.attachments.first().path, QString("assets/a.bin"));
    QFile local(root.filePath("assets/b.bin")); QVERIFY(local.open(QIODevice::ReadOnly)); QCOMPARE(local.readAll(), QByteArray("keep local"));
}

void TestRealSync::test_real_attachment_idle_cancellations_do_not_reenter() {
    class CancellationTransport : public HttpSyncTransport {
    public:
        using HttpSyncTransport::HttpSyncTransport;
        std::function<void()> cancel_another;
        AttachmentResult uploadAttachmentChunk(const QString &token, const QString &vault, const QString &id,
                                                quint64 offset, const QByteArray &bytes) override {
            const auto result = HttpSyncTransport::uploadAttachmentChunk(token, vault, id, offset, bytes);
            return result.success ? AttachmentResult{false, 0, {}, "Lost partial upload acknowledgement"} : result;
        }
        AttachmentResult cancelAttachment(const QString &token, const QString &vault, const QString &id) override {
            auto result = HttpSyncTransport::cancelAttachment(token, vault, id);
            if (result.success) if (auto callback = std::exchange(cancel_another, {})) callback();
            return result;
        }
    };
    const auto auth = m_attachment_owner;
    QVERIFY(auth.success);
    const auto remote = m_transport->createVault(auth.token, "Idle cancellation"); QVERIFY(remote.success);
    QTemporaryDir root; QVERIFY(QDir().mkpath(root.filePath("assets")));
    for (const auto &name : {"b.bin", "c.bin"}) {
        QFile file(root.filePath(QString("assets/") + name)); QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(QByteArray(2 * 1024 * 1024, name[0])), qint64(2 * 1024 * 1024));
    }
    auto transport = std::make_shared<CancellationTransport>(m_base_url);
    QString error;
    {
        AttachmentSync seed(root.path(), remote.vault_id, transport); QVERIFY(seed.open(&error));
        QVERIFY(!seed.synchronize(auth.token, &error)); QCOMPARE(seed.statuses().size(), 2);
    }
    ChangeQueue queue; QVERIFY(queue.open(root.filePath(".lotus/queue.sqlite")));
    SyncWorker worker(queue.databasePath(), transport);
    worker.setAuthToken(auth.token); worker.configureVault(root.path(), remote.vault_id);
    transport->cancel_another = [&worker] { worker.cancelAttachment("assets/c.bin"); };
    QSignalSpy statuses(&worker, &SyncWorker::attachmentStatuses);
    worker.cancelAttachment("assets/b.bin");
    QTRY_VERIFY_WITH_TIMEOUT(!statuses.isEmpty(), 10000);
    const auto rows = qvariant_cast<QList<AttachmentStatus>>(statuses.last().at(0));
    QCOMPARE(rows.size(), 2);
    for (const auto &row : rows) {
        QCOMPARE(row.state, QString("cancelled"));
        const auto remote_row = m_transport->attachmentMetadata(auth.token, remote.vault_id, row.id);
        QVERIFY(remote_row.success); QCOMPARE(remote_row.info.state, QString("cancelled"));
    }
}

void TestRealSync::test_restore_reconfirms_after_peer_edit() {
    const auto &token = m_attachment_owner.token;
    const auto vault = m_transport->createVault(token, "Restore integration");
    QVERIFY(vault.success);
    QTemporaryDir aDir, bDir;
    const auto aPath = aDir.filePath("Note.md"), bPath = bDir.filePath("Note.md");
    {
        QFile file(aPath);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("base"), 4);
    }
    ui::MainWindow a(aDir.path()), b(bDir.path());
    a.show();
    QVERIFY(a.openFile(aPath));
    a.findChild<QAction *>("autosaveAction")->trigger();
    b.findChild<QAction *>("autosaveAction")->trigger();
    auto *editor = a.editor();
    editor->moveCursor(QTextCursor::End);
    editor->insertPlainText(" first");
    QVERIFY(editor->saveFile());
    const auto id = a.changeQueue().getLocalDocumentId("Note.md");
    const auto old = a.changeQueue().listRevisions(id).first().id;
    editor->moveCursor(QTextCursor::End);
    editor->insertPlainText(" second");
    QVERIFY(editor->saveFile());
    a.configureSync(m_base_url, token, vault.vault_id);
    a.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!a.changeQueue().getServerDocumentId("Note.md").isEmpty(), 8000);
    QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().pendingCount(), 0, 8000);
    b.configureSync(m_base_url, token, vault.vault_id);
    b.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bPath), 8000);
    QVERIFY(b.openFile(bPath));
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), QStringLiteral("base first second"), 8000);

    const auto beforeRestore = QStringLiteral("base first second peer");
    bool peerSeen = false;
    int confirmations = 0;
    QTimer abort;
    abort.setSingleShot(true);
    connect(&abort, &QTimer::timeout, &a, [&] {
        if (auto *modal = qobject_cast<QDialog *>(QApplication::activeModalWidget())) modal->reject();
        if (auto *dialog = a.findChild<QDialog *>("noteHistoryDialog")) dialog->reject();
    });
    abort.start(12000);
    QTimer::singleShot(0, &a, [&] {
        auto *dialog = a.findChild<QDialog *>("noteHistoryDialog");
        QVERIFY(dialog);
        auto *list = dialog->findChild<QListWidget *>("noteHistoryList");
        auto *restore = dialog->findChild<QPushButton *>("restoreRevisionAction");
        QVERIFY(list && restore);
        for (int i = 0; i < list->count(); ++i)
            if (list->item(i)->data(Qt::UserRole).toString() == old) list->setCurrentRow(i);
        QVERIFY(list->currentItem());
        QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), old);
        QTimer::singleShot(0, dialog, [&] {
            auto *prompt = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            QVERIFY(prompt);
            ++confirmations;
            b.editor()->moveCursor(QTextCursor::End);
            b.editor()->insertPlainText(" peer");
            QVERIFY(b.editor()->saveFile());
            b.triggerSync();
            a.triggerSync();
            QTRY_COMPARE_WITH_TIMEOUT(editor->toPlainText(), beforeRestore, 6000);
            peerSeen = true;
            QTimer::singleShot(0, dialog, [&] {
                auto *again = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                QVERIFY(again);
                QVERIFY(again->detailedText().contains(beforeRestore));
                ++confirmations;
                again->button(QMessageBox::Yes)->click();
            });
            prompt->button(QMessageBox::Yes)->click();
        });
        restore->click();
    });
    a.findChild<QAction *>("noteHistoryAction")->trigger();
    QVERIFY(peerSeen);
    QCOMPARE(confirmations, 2);
    QCOMPARE(editor->toPlainText(), QStringLiteral("base first"));
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), QStringLiteral("base first"), 6500);
    const auto revisions = a.changeQueue().listRevisions(id);
    QVERIFY(revisions.size() >= 4);
    QCOMPARE(revisions.front().kind, lotus_sync::RevisionKind::Restore);
    QCOMPARE(a.changeQueue().revisionBody(id, revisions.at(1).id).value(), beforeRestore.toUtf8());
    editor->undo();
    QCOMPARE(editor->toPlainText(), beforeRestore);
}

void TestRealSync::test_table_drag_cancels_after_peer_edit() {
    const auto &token = m_attachment_owner.token;
    const auto vault = m_transport->createVault(token, "Table move integration");
    QVERIFY(vault.success);
    QTemporaryDir aDir, bDir;
    const auto aPath = aDir.filePath("Tables.md"), bPath = bDir.filePath("Tables.md");
    const QByteArray markdown("## Words\n\n| Word | Meaning |\n| --- | --- |\n"
                              "| spine | back |\n\n## Phrases\n\nA paragraph.\n\n## Ending\n");
    {
        QFile file(aPath);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(markdown), markdown.size());
    }
    ui::MainWindow a(aDir.path()), b(bDir.path());
    a.resize(1000, 700);
    a.show();
    QVERIFY(a.openFile(aPath));
    a.configureSync(m_base_url, token, vault.vault_id);
    a.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!a.changeQueue().getServerDocumentId("Tables.md").isEmpty(), 8000);
    QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().pendingCount(), 0, 8000);
    b.configureSync(m_base_url, token, vault.vault_id);
    b.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bPath), 8000);
    QVERIFY(b.openFile(bPath));
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText().toUtf8(), markdown, 8000);

    auto *live = a.findChild<ui::LivePreview *>();
    QVERIFY(live);
    live->setFocus();
    const int cell = markdown.indexOf("spine");
    live->setSourceSelection(cell, cell);
    auto *grip = live->findChild<QToolButton *>("tableColumnGrip");
    auto *marker = live->findChild<QWidget *>("tableDropMarker");
    QVERIFY(grip && marker);
    const auto *table = live->textCursor().currentTable();
    QVERIFY(table);
    const auto header = live->document()->documentLayout()->blockBoundingRect(table->firstCursorPosition().block());
    QTest::mouseMove(live->viewport(), {
        qRound(header.center().x()) - live->horizontalScrollBar()->value(),
        qFloor(header.top() - table->format().cellPadding() - table->format().border())
            - live->verticalScrollBar()->value() - 7});
    QTRY_VERIFY(grip->isVisible());
    const auto end = live->document()->find("Ending");
    QVERIFY(!end.isNull());
    const auto destination = live->cursorRect(end).topLeft() - QPoint(0, 3);
    const auto mouse = [&](QEvent::Type type) {
        const auto global = live->viewport()->mapToGlobal(destination);
        const bool release = type == QEvent::MouseButtonRelease;
        QMouseEvent event(type, grip->mapFromGlobal(global), global,
                          release ? Qt::LeftButton : Qt::NoButton,
                          release ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(grip, &event);
    };
    QTest::mousePress(grip, Qt::LeftButton, Qt::ShiftModifier);
    mouse(QEvent::MouseMove);
    QVERIFY(marker->isVisible());
    b.editor()->moveCursor(QTextCursor::Start);
    b.editor()->insertPlainText("Peer\n\n");
    QVERIFY(b.editor()->saveFile());
    b.triggerSync();
    a.triggerSync();
    const auto expected = QByteArray("Peer\n\n") + markdown;
    QTRY_COMPARE_WITH_TIMEOUT(a.editor()->toPlainText().toUtf8(), expected, 8000);
    QVERIFY(!marker->isVisible());
    mouse(QEvent::MouseButtonRelease);
    QCOMPARE(a.editor()->toPlainText().toUtf8(), expected);
    QCOMPARE(a.changeQueue().pendingCount(), 0);
}

void TestRealSync::test_formatted_edit_and_local_undo_with_peer() {
    const auto &token = m_attachment_owner.token;
    const auto vault = m_transport->createVault(token, "Formatted edit");
    QVERIFY(vault.success);
    const auto peer = m_transport->registerUser(QStringLiteral("editor_") + QUuid::createUuid().toString(QUuid::Id128),
                                                 QStringLiteral("Editor-account-12"));
    QVERIFY(peer.success);
    const auto invite = m_transport->sharingRequest("POST", QStringLiteral("vaults/") + vault.vault_id +
        QStringLiteral("/invites"), token, {{"role", "editor"}, {"mode", "open"}});
    QCOMPARE(invite.status, 201);
    const auto joined = m_transport->sharingRequest("POST", "invites/redeem", peer.token,
        {{"token", QUrl(invite.data.object().value("url").toString()).fragment()}});
    QCOMPARE(joined.status, 200);
    QCOMPARE(joined.data.object().value("role").toString(), QStringLiteral("editor"));
    QTemporaryDir aDir, bDir;
    const auto aPath = aDir.filePath("Format.md"), bPath = bDir.filePath("Format.md");
    const auto marker = QStringLiteral("<mark data-color=\"red\">");
    const auto initial = marker + u"world</mark> **next**\n";
    {
        QFile file(aPath);
        QVERIFY(file.open(QIODevice::WriteOnly));
        const auto bytes = initial.toUtf8();
        QCOMPARE(file.write(bytes), bytes.size());
    }
    ui::MainWindow a(aDir.path()), b(bDir.path());
    a.show();
    QVERIFY(a.openFile(aPath));
    a.configureSync(m_base_url, token, vault.vault_id);
    a.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!a.changeQueue().getServerDocumentId("Format.md").isEmpty(), 8000);
    QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().pendingCount(), 0, 8000);
    QVERIFY(b.configureSync(m_base_url, peer.token, vault.vault_id, peer.user_id, "editor"));
    b.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(bPath), 8000);
    QVERIFY(b.openFile(bPath));
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), initial, 8000);

    auto *live = a.findChild<ui::LivePreview *>("workspaceLivePreview");
    QVERIFY(live);
    live->setFocus();
    const auto caret = marker.size() + 2;
    live->setSourceSelection(caret, caret);
    QTest::keyClicks(live, "X");
    const auto local = marker + u"woXrld</mark> **next**\n";
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), local, 8000);
    b.editor()->moveCursor(QTextCursor::Start);
    b.editor()->insertPlainText(QStringLiteral("Peer\n\n"));
    QVERIFY(b.editor()->saveFile());
    b.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(a.editor()->toPlainText(), QStringLiteral("Peer\n\n") + local, 8000);
    QVERIFY(live->toPlainText().contains(u"woXrld next"));
    a.editor()->undo();
    const auto restored = QStringLiteral("Peer\n\n") + initial;
    QCOMPARE(a.editor()->toPlainText(), restored);
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), restored, 8000);
    QVERIFY(live->toPlainText().contains(u"world next"));
}


void TestRealSync::test_image_size_converges_and_does_not_change_attachment() {
    const auto &token = m_attachment_owner.token;
    const auto vault = m_transport->createVault(token, "Image resize");
    QVERIFY(vault.success);
    QTemporaryDir aDir, bDir;
    QVERIFY(QDir().mkpath(aDir.filePath("assets")));
    QImage photo(160, 80, QImage::Format_RGB32);
    photo.fill(Qt::darkCyan);
    const auto imagePath = aDir.filePath("assets/photo.png");
    const auto read = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    const auto path = aDir.filePath("Image.md"), peerPath = bDir.filePath("Image.md");
    const QByteArray markdown("![photo|160](assets/photo.png)\n\n![second|80x40](assets/photo.png)\n");
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(markdown), markdown.size());
    }
    ui::MainWindow a(aDir.path()), b(bDir.path());
    a.show();
    b.show();
    QVERIFY(a.openFile(path));
    QVERIFY(a.configureSync(m_base_url, token, vault.vault_id));
    a.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!a.changeQueue().getServerDocumentId("Image.md").isEmpty(), 8000);
    QVERIFY(b.configureSync(m_base_url, token, vault.vault_id));
    b.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(peerPath), 8000);
    QVERIFY(b.openFile(peerPath));
    auto *other = b.findChild<ui::LivePreview *>("workspaceLivePreview");
    QVERIFY(other);
    const auto photoFormat = [&] {
        return other->document()->find(QString(QChar::ObjectReplacementCharacter)).charFormat().toImageFormat();
    };
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText().toUtf8(), markdown, 8000);
    QVERIFY(photoFormat().isValid());
    QCOMPARE(photoFormat().height(), 0.0);

    QVERIFY(photo.save(imagePath));
    const auto original = read(imagePath);
    a.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(m_transport->listAttachments(token, vault.vault_id).attachments.size() == 1, 8000);
    b.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(read(bDir.filePath("assets/photo.png")), original, 10000);
    QTRY_COMPARE_WITH_TIMEOUT(photoFormat().height(), 80.0, 5000);
    QCOMPARE(b.editor()->toPlainText().toUtf8(), markdown);
    auto *live = a.findChild<ui::LivePreview *>("workspaceLivePreview");
    QVERIFY(live);
    const auto selected = live->document()->find(QString(QChar::ObjectReplacementCharacter));
    QVERIFY(!selected.isNull());
    QTextCursor at(live->document());
    at.setPosition(selected.selectionStart());
    QTest::mouseClick(live->viewport(), Qt::LeftButton, Qt::NoModifier, live->cursorRect(at).topLeft() + QPoint(10,10));
    auto *handle = live->findChild<QToolButton *>("imageResizeHandle4");
    QTRY_VERIFY(handle && handle->isVisible());
    QTest::mousePress(handle, Qt::LeftButton);
    const auto destination = handle->mapToGlobal(handle->rect().center()) + QPoint(20,10);
    QMouseEvent move(QEvent::MouseMove, handle->mapFromGlobal(destination), destination,
                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(handle, &move);
    QTest::mouseRelease(handle, Qt::LeftButton);
    const auto expected = QStringLiteral("![photo|180x90](assets/photo.png)\n\n![second|80x40](assets/photo.png)\n");
    QCOMPARE(a.editor()->toPlainText(), expected);
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), expected, 8000);
    QCOMPARE(photoFormat().width(), 180.0);
    a.editor()->undo();
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText().toUtf8(), markdown, 8000);
    const auto proportional = live->document()->find(QString(QChar::ObjectReplacementCharacter));
    at.setPosition(proportional.selectionStart());
    QTest::mouseClick(live->viewport(), Qt::LeftButton, Qt::NoModifier, live->cursorRect(at).topLeft() + QPoint(10,10));
    auto *sideHandle = live->findChild<QToolButton *>("imageResizeHandle3");
    QTRY_VERIFY(sideHandle && sideHandle->isVisible());
    QTest::mousePress(sideHandle, Qt::LeftButton, Qt::ShiftModifier);
    const auto sideDestination = sideHandle->mapToGlobal(sideHandle->rect().center()) + QPoint(40, 20);
    QMouseEvent sideMove(QEvent::MouseMove, sideHandle->mapFromGlobal(sideDestination), sideDestination,
                         Qt::NoButton, Qt::LeftButton, Qt::ShiftModifier);
    QApplication::sendEvent(sideHandle, &sideMove);
    QTest::mouseRelease(sideHandle, Qt::LeftButton);
    const auto proportionalExpected = QStringLiteral("![photo|200x100](assets/photo.png)\n\n![second|80x40](assets/photo.png)\n");
    QCOMPARE(a.editor()->toPlainText(), proportionalExpected);
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), proportionalExpected, 8000);
    QCOMPARE(photoFormat().width(), 200.0);
    QCOMPARE(photoFormat().height(), 100.0);
    a.editor()->undo();
    QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText().toUtf8(), markdown, 8000);
    const auto again = live->document()->find(QString(QChar::ObjectReplacementCharacter));
    at.setPosition(again.selectionStart());
    QTest::mouseClick(live->viewport(), Qt::LeftButton, Qt::NoModifier, live->cursorRect(at).topLeft() + QPoint(10,10));
    QTRY_VERIFY(handle->isVisible());
    QTest::mousePress(handle, Qt::LeftButton);
    QMouseEvent staleMove(QEvent::MouseMove, handle->mapFromGlobal(destination), destination,
                          Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(handle, &staleMove);
    auto peerEdit = b.editor()->textCursor();
    peerEdit.setPosition(2);
    peerEdit.setPosition(7, QTextCursor::KeepAnchor);
    peerEdit.insertText(QStringLiteral("peer"));
    b.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(a.editor()->toPlainText(), b.editor()->toPlainText(), 8000);
    const auto peerMarkdown = b.editor()->toPlainText();
    QCOMPARE(live->cursorWidth(), 1);
    QTest::mouseRelease(handle, Qt::LeftButton);
    QCOMPARE(a.editor()->toPlainText(), peerMarkdown);
    QCOMPARE(read(imagePath), original);
    QCOMPARE(read(bDir.filePath("assets/photo.png")), original);
}

void TestRealSync::test_compacted_document_bootstraps_from_real_server() {
    const auto &token = m_attachment_owner.token;
    const auto vault = m_transport->createVault(token, "Compaction integration");
    QVERIFY(vault.success);
    const auto note = m_transport->upsertDocument(token, vault.vault_id, "Note.md");
    QVERIFY(note.success);
    auto source = SynchronizedDocument::create(41201);
    source.insertText("default", 0, std::string(1024 * 1024 + 31, 'x'));
    const auto snapshot = source.encodeUpdate();
    const QByteArray baseline(reinterpret_cast<const char *>(snapshot.data()), snapshot.size());
    const auto first = m_transport->pushDelta(token, note.document_id, source.clientId(), 0, baseline, "compact-prefix");
    QVERIFY2(first.success, qPrintable(first.error_message));
    const auto request = [&](const QByteArray &method, const QString &path) {
        QUrl url(m_base_url);
        url.setPath(path);
        QNetworkRequest req(url);
        req.setRawHeader("Authorization", "Bearer " + token.toUtf8());
        QNetworkAccessManager manager;
        auto *reply = manager.sendCustomRequest(req, method);
        QEventLoop loop;
        connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        if (!reply->isFinished()) loop.exec();
        return std::pair{reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
                         QJsonDocument::fromJson(reply->readAll()).object()};
    };
    const auto route = "/api/v1/sync/compact/" + note.document_id;
    const auto published = request("POST", route);
    QCOMPARE(published.first, 200);
    QCOMPARE(published.second.value("through_delta_id").toInteger(), first.delta_id);
    QCOMPARE(published.second.value("pruned_through_delta_id").toInteger(), 0);
    const auto full = m_transport->pullDeltas(token, note.document_id, 0);
    QVERIFY(full.success);
    QCOMPARE(full.deltas.size(), 1);

    m_server_proc.terminate();
    QVERIFY(m_server_proc.waitForFinished(5000));
    auto env = m_server_proc.processEnvironment();
    env.insert("LOTUS_SYNC_PRUNE", "1");
    m_server_proc.setProcessEnvironment(env);
    m_server_proc.start();
    QVERIFY(m_server_proc.waitForStarted(5000));
    QVERIFY(waitForHealth());
    const auto pruned = request("POST", route);
    QCOMPARE(pruned.first, 200);
    QCOMPARE(pruned.second.value("pruned_through_delta_id").toInteger(), first.delta_id);
    QCOMPARE(request("GET", "/api/v1/sync/deltas/" + note.document_id).second.value("error").toString(),
             QStringLiteral("CLIENT_UPGRADE_REQUIRED"));
    QCOMPARE(m_transport->pushDelta(token, note.document_id, source.clientId(), 0, baseline, "compact-prefix").delta_id,
             first.delta_id);
    const auto vector = source.stateVector();
    source.insertText("default", source.getTextLength(), " tail");
    const auto suffix = source.encodeUpdate(vector);
    const auto last = m_transport->pushDelta(token, note.document_id, source.clientId(), 0,
        QByteArray(reinterpret_cast<const char *>(suffix.data()), suffix.size()), "compact-tail");
    QVERIFY(last.success);
    QTemporaryDir root;
    ChangeQueue queue;
    QVERIFY(queue.open(root.filePath("queue.sqlite")));
    auto fresh = SynchronizedDocument::create();
    SyncEngine engine(queue, m_transport);
    engine.setAuthToken(token);
    QString error;
    int applied = 0;
    QVERIFY2(engine.pullAndApplyRemoteDeltas(note.document_id, fresh, &applied, &error), qPrintable(error));
    QCOMPARE(applied, 2);
    QCOMPARE(queue.getDocumentCursor(note.document_id), last.delta_id);
    QCOMPARE(fresh.getText(), source.getText());
}

void TestRealSync::test_server_restore_recovers_acknowledged_and_offline_changes_data() {
    QTest::addColumn<bool>("viewer_after_restore");
    QTest::newRow("two-writers") << false;
    QTest::newRow("downgraded-to-viewer") << true;
}

void TestRealSync::test_server_restore_recovers_acknowledged_and_offline_changes() {
    QFETCH(bool, viewer_after_restore);
    QTemporaryDir managedDir, ownerDir, editorDir;
    QVERIFY(managedDir.isValid() && ownerDir.isValid() && editorDir.isValid());
    const auto port = findFreePort();
    const QUrl url(QStringLiteral("http://127.0.0.1:%1").arg(port));
    const auto binary = QStringLiteral(LOTUS_SERVER_BIN);
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto &name : {"LOTUS_JWT_SECRET", "LOTUS_JWT_SECRET_FILE", "LOTUS_DATABASE_PATH",
                             "LOTUS_PUBLIC_URL", "LOTUS_STORAGE_PATH", "LOTUS_SYNC_PRUNE"})
        environment.remove(QString::fromLatin1(name));
    environment.insert(QStringLiteral("LOTUS_DATA_DIR"), managedDir.filePath("managed"));
    environment.insert(QStringLiteral("LOTUS_BIND_ADDRESS"), QStringLiteral("127.0.0.1:%1").arg(port));
    environment.insert(QStringLiteral("LOTUS_PBKDF2_ITERATIONS"), QStringLiteral("1000"));
    environment.insert(QStringLiteral("LOTUS_SYNC_PRUNE"), QStringLiteral("1"));

    auto command = [&](const QStringList &arguments, const QByteArray &input = {}) {
        QProcess process;
        process.setProcessEnvironment(environment);
        process.start(binary, arguments);
        if (!process.waitForStarted(5000)) return std::pair{QByteArray(), process.errorString()};
        if (!input.isEmpty()) process.write(input);
        process.closeWriteChannel();
        if (!process.waitForFinished(15000)) {
            process.kill();
            process.waitForFinished(3000);
            return std::pair{QByteArray(), QStringLiteral("Server command timed out")};
        }
        const auto error = process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0
            ? QString::fromUtf8(process.readAllStandardError()) : QString();
        return std::pair{process.readAllStandardOutput(), error};
    };

    const auto initialized = command({"init"});
    QVERIFY2(initialized.second.isEmpty(), qPrintable(initialized.second));

    QProcess process;
    process.setProcessEnvironment(environment);
    process.setProgram(binary);
    const auto stop = [&] {
        if (process.state() == QProcess::NotRunning) return true;
        process.terminate();
        if (process.waitForFinished(5000)) return process.exitStatus() == QProcess::NormalExit;
        process.kill();
        process.waitForFinished(3000);
        return false;
    };
    const auto guard = qScopeGuard([&] { stop(); });
    HttpSyncTransport controller(url, 500);

    process.start();
    QVERIFY(process.waitForStarted(5000));
    QTRY_VERIFY_WITH_TIMEOUT(!controller.serverState().generation.isEmpty(), 5000);
    const auto original = controller.serverState();
    QVERIFY(!original.restored);
    controller.pinServerGeneration(original.generation);

    const auto owner = controller.registerUser("restore_owner", "restore-owner-password");
    QVERIFY2(owner.success, qPrintable(owner.error_message));
    const auto editor = controller.registerUser("restore_editor", "restore-editor-password");
    QVERIFY2(editor.success, qPrintable(editor.error_message));
    const auto remote = controller.createVault(owner.token, QStringLiteral("Restore test"));
    QVERIFY2(remote.success, qPrintable(remote.error_message));
    const auto setRole = [&](const QString &role) {
        return controller.sharingRequest("POST", "vaults/" + remote.vault_id + "/members",
            owner.token, {{"user_id", editor.user_id}, {"role", role}});
    };
    const QString backupRole = viewer_after_restore ? QStringLiteral("viewer") : QStringLiteral("editor");
    const auto member = setRole(backupRole);
    QCOMPARE(member.status, 204);

    const auto write = [](const QString &path, const QByteArray &data) {
        QFile file(path);
        return QDir().mkpath(QFileInfo(file).absolutePath()) && file.open(QIODevice::WriteOnly)
            && file.write(data) == data.size();
    };
    const QString name = QStringLiteral("Note.md");
    const QString ownerPath = ownerDir.filePath(name);
    const QString editorPath = editorDir.filePath(name);
    QVERIFY(write(ownerPath, "base x\n"));
    const QString originalPath = QStringLiteral("Original path.md");
    const QString oldGenerationPath = QStringLiteral("Old generation name.md");
    const QString newGenerationPath = QStringLiteral("New generation name.md");
    QVERIFY(write(ownerDir.filePath(originalPath), "A note with a name change\n"));

    ui::MainWindow a(ownerDir.path());
    QVERIFY(a.openFile(ownerPath));
    QVERIFY(a.configureSync(url, owner.token, remote.vault_id));
    a.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!a.changeQueue().getServerDocumentId(name).isEmpty(), 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!a.changeQueue().getServerDocumentId(originalPath).isEmpty(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().pendingCount(), 0, 10000);
    const auto remoteId = a.changeQueue().getServerDocumentId(name);
    const auto renamedId = a.changeQueue().getServerDocumentId(originalPath);
    const auto renameVersion = [&] {
        const auto listing = controller.listDocuments(owner.token, remote.vault_id);
        for (const auto &note : listing.documents) if (note.document_id == renamedId) return note.version;
        return qint64(0);
    };
    {
        ui::MainWindow b(editorDir.path());
        QVERIFY(b.configureSync(url, editor.token, remote.vault_id, {}, backupRole));
        b.triggerSync();
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(editorPath), 10000);
        QVERIFY(b.openFile(editorPath));
        QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), QStringLiteral("base x\n"), 10000);
        QCOMPARE(b.changeQueue().serverGeneration(), original.generation);
    }
    const auto compacted = controller.sharingRequest("POST", "sync/compact/" + remoteId, owner.token);
    QCOMPARE(compacted.status, 200);
    QVERIFY(compacted.data.object().value("pruned_through_delta_id").toInteger() > 0);
    const auto [archive, backupError] = command({"backup"});
    QVERIFY2(backupError.isEmpty(), qPrintable(backupError));
    QVERIFY(!archive.isEmpty());
    QCOMPARE(controller.serverState().generation, original.generation);
    QCOMPARE(setRole(QStringLiteral("editor")).status, 204);
    const auto renamedBeforeRestore = controller.renameDocument(owner.token, renamedId, oldGenerationPath, renameVersion(),
        QStringLiteral("rename-in-old-generation"));
    QVERIFY2(renamedBeforeRestore.success, qPrintable(renamedBeforeRestore.error_message));
    a.triggerSync();
    QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().getServerDocumentId(oldGenerationPath), renamedId, 10000);

    const auto binaryBytes = QByteArray::fromHex("00ee691af000");
    QVERIFY(write(ownerDir.filePath("assets/recovered.bin"), binaryBytes));
    auto cursor = a.editor()->textCursor();
    cursor.setPosition(5);
    cursor.deleteChar();
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(QStringLiteral("Owner 🚀 [asset](assets/recovered.bin)\n"));
    QVERIFY(a.editor()->saveFile());
    a.triggerSync();
    const QString ownerText = QStringLiteral("base \nOwner 🚀 [asset](assets/recovered.bin)\n");
    QCOMPARE(a.editor()->toPlainText(), ownerText);
    QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().pendingCount(), 0, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(controller.listAttachments(owner.token, remote.vault_id).attachments.size() == 1, 10000);

    auto publishedRevision = [&] {
        QList<RevisionInfo> revisions;
        QString error;
        if (!controller.fetchRevisionHistory(owner.token, remoteId, &revisions, &error)) return QString();
        const auto hash = QString::fromLatin1(
            QCryptographicHash::hash(ownerText.toUtf8(), QCryptographicHash::Sha256).toHex());
        for (const auto &version : revisions) if (version.sha256 == hash) return version.id;
        return QString();
    };
    QTRY_VERIFY_WITH_TIMEOUT(!publishedRevision().isEmpty(), 10000);
    const auto revisionId = publishedRevision();

    const auto newPath = ownerDir.filePath("After backup.md");
    QVERIFY(write(newPath, "A new note after backup\n"));
    a.triggerSync();
    QTRY_VERIFY_WITH_TIMEOUT(!a.changeQueue().getServerDocumentId("After backup.md").isEmpty(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().pendingCount(), 0, 10000);
    const auto newNoteId = a.changeQueue().getServerDocumentId("After backup.md");

    QVERIFY(stop());
    ui::MainWindow b(editorDir.path());
    QVERIFY(b.configureSync(url, editor.token, remote.vault_id, {}, "editor"));
    QVERIFY(b.openFile(editorPath));
    auto offline = b.editor()->textCursor();
    offline.setPosition(0);
    offline.insertText(QStringLiteral("Offline Ω\n"));
    QVERIFY(b.editor()->saveFile());
    QVERIFY(b.changeQueue().pendingCount() > 0);
    const auto expected = viewer_after_restore ? ownerText : QStringLiteral("Offline Ω\n") + ownerText;

    QString lastGeneration = original.generation;
    for (int pass = 0; pass < 2; ++pass) {
        const auto restored = command({"restore", "--confirm"}, archive);
        QVERIFY2(restored.second.isEmpty(), qPrintable(restored.second));
        process.start();
        QVERIFY(process.waitForStarted(5000));
        QTRY_VERIFY_WITH_TIMEOUT(!controller.serverState().generation.isEmpty(), 5000);
        const auto state = controller.serverState();
        QVERIFY(state.restored);
        QVERIFY(state.generation != lastGeneration);
        lastGeneration = state.generation;
        controller.pinServerGeneration(state.generation);
        const auto renamedAfterRestore = controller.renameDocument(owner.token, renamedId, newGenerationPath, renameVersion(),
            QStringLiteral("rename-in-new-generation"));
        QVERIFY2(renamedAfterRestore.success, qPrintable(renamedAfterRestore.error_message));
        a.triggerSync();
        b.triggerSync();
        QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().serverGeneration(), state.generation, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(b.changeQueue().serverGeneration(), state.generation, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(a.editor()->toPlainText(), expected, 12000);
        QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), expected, 12000);
        QCOMPARE(b.editor()->isReadOnly(), viewer_after_restore);
        QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().pendingCount(), 0, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(b.changeQueue().pendingCount(), 0, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(publishedRevision(), revisionId, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(b.changeQueue().getServerDocumentId("After backup.md"), newNoteId, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(a.changeQueue().getServerDocumentId(newGenerationPath), renamedId, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(b.changeQueue().getServerDocumentId(newGenerationPath), renamedId, 10000);
        const auto recordedPath = [&] {
            QDirIterator files(ownerDir.filePath(".lotus/recovery"), {QStringLiteral("metadata-*.json")},
                               QDir::Files, QDirIterator::Subdirectories);
            while (files.hasNext()) {
                QFile copy(files.next());
                if (copy.open(QIODevice::ReadOnly) && copy.readAll().contains(oldGenerationPath.toUtf8())) return true;
            }
            return false;
        };
        QVERIFY(recordedPath());
        if (viewer_after_restore) {
            const auto offlineCopy = [&] {
                QDirIterator files(editorDir.filePath(".lotus/recovery"), {name}, QDir::Files,
                                   QDirIterator::Subdirectories);
                while (files.hasNext()) {
                    QFile copy(files.next());
                    if (copy.open(QIODevice::ReadOnly) && copy.readAll().contains(QStringLiteral("Offline Ω").toUtf8()))
                        return true;
                }
                return false;
            };
            QVERIFY(offlineCopy());
        }
        QTRY_VERIFY_WITH_TIMEOUT(controller.listAttachments(owner.token, remote.vault_id).attachments.size() == 1, 10000);
        QFile asset(editorDir.filePath("assets/recovered.bin"));
        QTRY_VERIFY_WITH_TIMEOUT(asset.exists(), 10000);
        QVERIFY(asset.open(QIODevice::ReadOnly));
        QCOMPARE(asset.readAll(), binaryBytes);
        for (const auto &path : {ownerPath, editorPath}) {
            QFile note(path);
            QVERIFY(note.open(QIODevice::ReadOnly));
            QCOMPARE(note.readAll(), expected.toUtf8());
        }

        ChangeQueue fresh;
        QVERIFY(fresh.open(":memory:"));
        auto verified = SynchronizedDocument::create();
        auto serverTransport = std::make_shared<HttpSyncTransport>(url);
        serverTransport->pinServerGeneration(state.generation);
        SyncEngine engine(fresh, serverTransport);
        engine.setAuthToken(owner.token);
        QString error;
        QVERIFY2(engine.pullAndApplyRemoteDeltas(remoteId, verified, nullptr, &error), qPrintable(error));
        QCOMPARE(QString::fromStdString(verified.getText()), expected);
        if (pass == 1 && !viewer_after_restore) {
            a.editor()->undo();
            const auto undone = a.editor()->toPlainText();
            QVERIFY(undone.startsWith(QStringLiteral("Offline Ω\n")));
            QVERIFY(!undone.contains(QStringLiteral("Owner 🚀")));
            QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), undone, 10000);
            a.editor()->redo();
            QTRY_COMPARE_WITH_TIMEOUT(b.editor()->toPlainText(), expected, 10000);
        }
        QVERIFY(stop());
    }
}

QTEST_MAIN(TestRealSync)
#include "test_real_sync.moc"
