#include "ui/main_window.hpp"

#include <algorithm>
#include <utility>

#include <QFileDialog>
#include <QMessageBox>
#include <QMimeData>
#include <QMenuBar>
#include <QStatusBar>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QTextCursor>
#include <QDialog>
#include <QInputDialog>
#include <QComboBox>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QTreeWidget>
#include <QLineEdit>
#include <QListWidget>
#include <QDirIterator>
#include <QCryptographicHash>
#include <QTextBrowser>
#include <QScrollBar>
#include <QDesktopServices>
#include <QStackedWidget>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPushButton>
#include <QUuid>
#include <QCloseEvent>
#include <QPointer>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QThread>
#include <QTabBar>
#include <QToolButton>
#include <QRegularExpression>
#include <QUrlQuery>
#include "ui/workspace_theme.hpp"
#include "sync/credential_store.hpp"
#include "sync/invite_link.hpp"
#include "sync/checkpoint_recovery.hpp"
#include "sync/sync_session.hpp"
#include "index/markdown_parser.hpp"
#include "core/atomic_file.hpp"
#include "core/byte_preservation.hpp"
#include "core/markdown_renderer.hpp"
#include "ui/graph_view.hpp"
#include "ui/command_palette.hpp"
#include "ui/vault_preview.hpp"
#include "ui/live_preview.hpp"
#include "ui/vault_search.hpp"
#include "ui/peer_overlay.hpp"
#include "sync/live_channel.hpp"
#include "sync/note_history.hpp"
#include <QTimer>
#include <chrono>
#include "core/obsidian_migration.hpp"

namespace ui {

MainWindow::MainWindow(const QString &initial_vault_path, QWidget *parent)
    : QMainWindow(parent)
{
    setupUi();
    createMenus();

    if (!initial_vault_path.isEmpty()) {
        openVault(initial_vault_path);
    }
}

MainWindow::~MainWindow() {
    stopSyncSession();
    m_active_view = nullptr;
    qDeleteAll(m_views);
    m_views.clear();
}

void MainWindow::closeEvent(QCloseEvent *event) {
    if (!(m_removal_in_progress ? closeRemovedVault() : maybeSaveAll())) {
        event->ignore();
        return;
    }
    saveWorkspace();
    stopSyncSession();
    event->accept();
}

void MainWindow::stopSyncSession() {
    ++m_session_generation;
    if (m_live) disconnect(m_live.get(), nullptr, this, nullptr);
    m_live.reset();
    m_live_documents.clear();
    m_pending_viewer_rebases.clear();
    clearPresence();
    m_live_connection_status.clear();
    refreshLiveStatus();
    if (m_sync_transport) m_sync_transport->cancelPendingRequests();
    if (m_sync_worker) {
        disconnect(m_sync_worker.get(), nullptr, this, nullptr);
        m_sync_worker->stop();
        m_sync_worker.reset();
    }
    if (m_credentials_thread) {
        m_credentials_thread->requestInterruption();
        m_credentials_thread->wait();
        delete m_credentials_thread;
        m_credentials_thread = nullptr;
    }
    m_sync_transport.reset();
    m_server_url.clear();
    m_server_vault_id.clear();
    m_auth_token.clear();
    m_account_id.clear();
    m_server_role.clear();
    m_server_vault_name.clear();
    m_sync_error.clear();
    refreshSharingActions();
    m_attachment_statuses.clear();
    refreshAttachments();
}

void MainWindow::createMenus() {
    QMenu *file_menu = menuBar()->addMenu(QStringLiteral("&File"));

    QAction *open_vault_act = file_menu->addAction(QStringLiteral("Open &Vault Folder..."));
    open_vault_act->setShortcut(QKeySequence::Open);
    connect(open_vault_act, &QAction::triggered, this, &MainWindow::onActionOpenVault);

    QAction *save_act = file_menu->addAction(QStringLiteral("&Save"));
    save_act->setShortcut(QKeySequence::Save);
    save_act->setProperty("requiresNote", true);
    connect(save_act, &QAction::triggered, this, &MainWindow::onActionSave);
    auto *autosave = file_menu->addAction(tr("Autosave"));
    autosave->setObjectName(QStringLiteral("autosaveAction"));
    autosave->setCheckable(true);
    autosave->setEnabled(false);
    connect(autosave, &QAction::toggled, this, &MainWindow::setAutosaveEnabled);
    auto *history = file_menu->addAction(tr("Note History…"));
    history->setObjectName(QStringLiteral("noteHistoryAction"));
    history->setProperty("requiresNote", true);
    connect(history, &QAction::triggered, this, &MainWindow::onActionNoteHistory);

    auto *rename_act = file_menu->addAction(QStringLiteral("Rename Note..."));
    rename_act->setObjectName(QStringLiteral("renameNoteAction"));
    rename_act->setProperty("requiresNote", true);
    connect(rename_act, &QAction::triggered, this, &MainWindow::onActionRenameNote);

    auto *resolve_act = file_menu->addAction(QStringLiteral("Resolve External Change..."));
    resolve_act->setObjectName(QStringLiteral("resolveExternalMoveAction"));
    connect(resolve_act, &QAction::triggered, this, &MainWindow::onActionResolveExternalMove);

    file_menu->addSeparator();

    QAction *exit_act = file_menu->addAction(QStringLiteral("E&xit"));
    exit_act->setShortcut(QKeySequence::Quit);
    connect(exit_act, &QAction::triggered, this, &QWidget::close);

    QMenu *view_menu = menuBar()->addMenu(QStringLiteral("&View"));
    QAction *toggle_preview_act = view_menu->addAction(QStringLiteral("&Toggle Preview Mode (Edit / Split / Reading)"));
    toggle_preview_act->setShortcut(QKeySequence(QStringLiteral("Ctrl+E")));
    toggle_preview_act->setProperty("requiresNote", true);
    connect(toggle_preview_act, &QAction::triggered, this, &MainWindow::onActionTogglePreview);

    QAction *graph_act = view_menu->addAction(QStringLiteral("&Interactive Graph View"));
    graph_act->setShortcut(QKeySequence(QStringLiteral("Ctrl+G")));
    connect(graph_act, &QAction::triggered, this, &MainWindow::onActionToggleGraph);

    auto *workspace_menu = view_menu->addMenu(QStringLiteral("Workspace"));
    const auto addWorkspaceAction = [this, workspace_menu](const QString &title, const QString &name,
        const QString &shortcut, const std::function<void()> &callback) {
        auto *action = workspace_menu->addAction(title);
        action->setObjectName(name);
        if (!shortcut.isEmpty()) action->setShortcut(QKeySequence(shortcut));
        connect(action, &QAction::triggered, this, callback);
        return action;
    };
    addWorkspaceAction("Split right", "splitRightAction", "Ctrl+\\", [this] { splitEditor(Qt::Horizontal); });
    addWorkspaceAction("Split down", "splitDownAction", "", [this] { splitEditor(Qt::Vertical); });
    addWorkspaceAction("Close tab", "closeTabAction", "Ctrl+W", [this] { closeCurrentTab(); });
    addWorkspaceAction("Close group", "closeGroupAction", "", [this] { closeGroup(m_active_group); });
    addWorkspaceAction("Move tab to next group", "moveTabAction", "", [this] {
        if (m_active_group && m_groups.size() > 1) moveCurrentTab((m_groups.indexOf(m_active_group) + 1) % m_groups.size());
    });
    addWorkspaceAction("Next tab", "nextTabAction", "Ctrl+Tab", [this] {
        if (m_active_group && m_active_group->count()) m_active_group->setCurrentIndex((m_active_group->currentIndex() + 1) % m_active_group->count());
    });
    addWorkspaceAction("Previous tab", "previousTabAction", "Ctrl+Shift+Tab", [this] {
        if (m_active_group && m_active_group->count()) m_active_group->setCurrentIndex((m_active_group->currentIndex() + m_active_group->count() - 1) % m_active_group->count());
    });
    addWorkspaceAction("Focus next group", "focusGroupAction", "Ctrl+Alt+Right", [this] {
        if (!m_active_group || m_groups.isEmpty()) return;
        auto *group = m_groups[(m_groups.indexOf(m_active_group) + 1) % m_groups.size()];
        if (auto *view = viewForPage(group->currentWidget())) { activateView(view); focusView(view); }
    });
    addWorkspaceAction("Toggle left sidebar", "toggleSidebarAction", "Ctrl+Alt+Left", [this] { m_sidebar->setVisible(!m_sidebar->isVisible()); });
    addWorkspaceAction("Toggle outline and backlinks", "toggleInspectorAction", "", [this] { m_inspector->setVisible(!m_inspector->isVisible()); refreshInspector(); });
    auto *new_note = file_menu->addAction(QStringLiteral("New note…"));
    new_note->setShortcut(QKeySequence::New);
    new_note->setObjectName(QStringLiteral("newNoteAction"));
    connect(new_note, &QAction::triggered, this, &MainWindow::createNote);

    QMenu *tools_menu = menuBar()->addMenu(QStringLiteral("&Tools"));

    auto *liveShare = menuBar()->addMenu(tr("Live Share"));
    auto *invite = liveShare->addAction(tr("Invite…"));
    invite->setObjectName(QStringLiteral("liveInviteAction"));
    invite->setEnabled(false);
    connect(invite, &QAction::triggered, this, &MainWindow::showSharing);
    auto *join = liveShare->addAction(tr("Join shared vault…"));
    join->setObjectName(QStringLiteral("joinSharedVaultAction"));
    connect(join, &QAction::triggered, this, [this] { joinSharedVault(); });
    auto *closeRemoved = liveShare->addAction(tr("Close removed vault…"));
    closeRemoved->setObjectName(QStringLiteral("closeRemovedVaultAction"));
    closeRemoved->setVisible(false);
    connect(closeRemoved, &QAction::triggered, this, [this] { closeRemovedVault(); });
    auto *copy = liveShare->addAction(tr("Edit personal copy"));
    copy->setObjectName(QStringLiteral("editPersonalCopyAction"));
    copy->setEnabled(false);
    connect(copy, &QAction::triggered, this, &MainWindow::editPersonalCopy);

    auto *daily = tools_menu->addAction(tr("Open today's note"));
    daily->setObjectName(QStringLiteral("openDailyNoteAction"));
    connect(daily, &QAction::triggered, this, &MainWindow::openDailyNote);
    connect(tools_menu->addAction(tr("Daily note settings…")), &QAction::triggered, this, &MainWindow::configureDailyNote);
    auto *insertTemplate = tools_menu->addAction(tr("Insert template…"));
    insertTemplate->setObjectName(QStringLiteral("insertTemplateAction"));
    insertTemplate->setProperty("requiresNote", true);
    connect(insertTemplate, &QAction::triggered, this, &MainWindow::insertNoteTemplate);
    auto *bookmarks = tools_menu->addMenu(tr("Bookmarks"));
    connect(bookmarks->addAction(tr("Show bookmarks")), &QAction::triggered, this, [this] { showSidebar(3); });
    auto *bookmarkNote = bookmarks->addAction(tr("Bookmark current note"));
    bookmarkNote->setObjectName(QStringLiteral("bookmarkNoteAction"));
    bookmarkNote->setProperty("requiresNote", true);
    connect(bookmarkNote, &QAction::triggered, this, [this] { addBookmark(false, false); });
    auto *bookmarkHeading = bookmarks->addAction(tr("Bookmark current heading"));
    bookmarkHeading->setObjectName(QStringLiteral("bookmarkHeadingAction"));
    bookmarkHeading->setProperty("requiresNote", true);
    connect(bookmarkHeading, &QAction::triggered, this, [this] { addBookmark(true, false); });
    connect(bookmarks->addAction(tr("Bookmark current search")), &QAction::triggered, this,
            [this] { addBookmark(false, true); });

    QAction *palette_act = tools_menu->addAction(QStringLiteral("Command Palette…"));
    palette_act->setObjectName(QStringLiteral("commandPaletteAction"));
    palette_act->setShortcut(QKeySequence(QStringLiteral("Ctrl+P")));
    connect(palette_act, &QAction::triggered, this, &MainWindow::onActionCommandPalette);

    auto *switcher_act = tools_menu->addAction(QStringLiteral("Quick Switcher…"));
    switcher_act->setObjectName(QStringLiteral("quickSwitcherAction"));
    switcher_act->setShortcut(QKeySequence(QStringLiteral("Ctrl+K")));
    connect(switcher_act, &QAction::triggered, this, &MainWindow::onActionQuickSwitcher);

    QAction *search_act = tools_menu->addAction(QStringLiteral("Search Vault…"));
    search_act->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+F")));
    connect(search_act, &QAction::triggered, this, &MainWindow::onActionSearch);
    auto *find_note = tools_menu->addAction(QStringLiteral("Find in Note…"));
    find_note->setObjectName(QStringLiteral("findInNoteAction"));
    find_note->setProperty("requiresNote", true);
    find_note->setShortcut(QKeySequence::Find);
    connect(find_note, &QAction::triggered, this, &MainWindow::onActionFind);

    QAction *rebuild_act = tools_menu->addAction(QStringLiteral("Rebuild Search Index"));
    connect(rebuild_act, &QAction::triggered, this, &MainWindow::onActionRebuildIndex);

    QAction *recovery_act = tools_menu->addAction(QStringLiteral("Recovery Storage..."));
    recovery_act->setObjectName(QStringLiteral("recoveryStorageAction"));
    connect(recovery_act, &QAction::triggered, this, &MainWindow::onActionRecoveryStorage);

    auto *insert_geogebra = tools_menu->addAction(QStringLiteral("Insert GeoGebra Graph..."));
    insert_geogebra->setObjectName(QStringLiteral("insertGeoGebraAction"));
    insert_geogebra->setProperty("requiresNote", true);
    connect(insert_geogebra, &QAction::triggered, this, &MainWindow::onActionInsertGeoGebra);

    auto *toggle_geogebra = tools_menu->addAction(tr("Toggle Formula / GeoGebra"));
    toggle_geogebra->setObjectName(QStringLiteral("toggleGeoGebraAction"));
    toggle_geogebra->setProperty("requiresNote", true);
    toggle_geogebra->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+G")));
    connect(toggle_geogebra, &QAction::triggered, this, &MainWindow::onActionToggleGeoGebra);

    auto *add_attachment = tools_menu->addAction(QStringLiteral("Add Attachment..."));
    add_attachment->setObjectName(QStringLiteral("addAttachmentAction"));
    connect(add_attachment, &QAction::triggered, this, &MainWindow::onActionAddAttachment);
    auto *attachments = tools_menu->addAction(QStringLiteral("Attachments..."));
    attachments->setObjectName(QStringLiteral("attachmentsAction"));
    connect(attachments, &QAction::triggered, this, &MainWindow::onActionAttachments);

    QAction *import_obsidian_act = tools_menu->addAction(QStringLiteral("Import Obsidian Settings..."));
    connect(import_obsidian_act, &QAction::triggered, this, &MainWindow::onActionImportObsidian);

    QAction *load_plugin_act = tools_menu->addAction(QStringLiteral("Load Extension Library (.so)..."));
    connect(load_plugin_act, &QAction::triggered, this, &MainWindow::onActionLoadPlugin);

    tools_menu->addSeparator();
    QAction *sync_settings_act = tools_menu->addAction(QStringLiteral("Sync Settings && Account..."));
    sync_settings_act->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+S")));
    connect(sync_settings_act, &QAction::triggered, this, &MainWindow::onActionSyncSettings);

    QAction *sync_now_act = tools_menu->addAction(QStringLiteral("Sync Now"));
    sync_now_act->setShortcut(QKeySequence(QStringLiteral("F5")));
    connect(sync_now_act, &QAction::triggered, this, &MainWindow::onActionSyncNow);
    auto *source = addWorkspaceAction("Source", "sourceModeAction", "Ctrl+Alt+1", [this] { setViewMode(m_active_view, 0); });
    auto *reading = addWorkspaceAction("Reading", "readingModeAction", "Ctrl+Alt+2", [this] { setViewMode(m_active_view, 2); });
    auto *live = addWorkspaceAction("Live Preview", "livePreviewModeAction", "Ctrl+Alt+3", [this] { setViewMode(m_active_view, 3); });
    for (const auto &[button, action] : {std::pair{m_source_button, source}, {m_reading_button, reading}, {m_live_button, live}}) {
        action->setCheckable(true);
        action->setIcon(button->icon());
        button->setDefaultAction(action);
        button->setToolTip(action->text() + QStringLiteral(" (") + action->shortcut().toString() + u')');
    }
    for (auto *action : {source, reading, live}) action->setProperty("requiresNote", true);
    for (const auto *name : {"splitRightAction", "splitDownAction", "closeTabAction", "moveTabAction"}) {
        if (auto *action = workspace_menu->findChild<QAction *>(QLatin1String(name)))
            action->setProperty("requiresNote", true);
    }
    auto *files = addWorkspaceAction("Files", "filesPanelAction", "", [this] { showSidebar(0); });
    auto *attachment_panel = addWorkspaceAction("Attachment transfers", "attachmentPanelAction", "", [this] {
        showSidebar(2); refreshAttachments();
        if (m_sync_worker) m_sync_worker->requestAttachmentStatuses();
    });
    auto *back = addWorkspaceAction("Back", "backAction", "Alt+Left", [this] { navigateHistory(-1); });
    auto *forward = addWorkspaceAction("Forward", "forwardAction", "Alt+Right", [this] { navigateHistory(1); });
    const QMap<QString, QAction *> buttons{
        {"files", files}, {"search", search_act}, {"graph", graph_act}, {"attachment", attachment_panel},
        {"sync", sync_now_act}, {"settings", sync_settings_act}, {"plus", new_note}, {"source", source},
        {"reading", reading}, {"back", back}, {"forward", forward},
        {"sidebar", findChild<QAction *>("toggleSidebarAction")}, {"outline", findChild<QAction *>("toggleInspectorAction")}};
    source->setCheckable(true); reading->setCheckable(true); live->setCheckable(true);
    for (auto *button : findChildren<QToolButton *>()) {
        const auto name = button->property("workspaceIcon").toString();
        if (auto *action = buttons.value(name)) {
            action->setIcon(workspaceIcon(name));
            disconnect(button, &QToolButton::clicked, this, nullptr);
            button->setDefaultAction(action);
        }
    }
    if (auto *button = findChild<QToolButton *>("noteActions")) {
        auto *menu = new QMenu(button);
        for (auto *action : {live, source, reading}) menu->addAction(action);
        menu->addSeparator();
        for (const auto *name : {"splitRightAction", "splitDownAction", "renameNoteAction", "noteHistoryAction"})
            if (auto *action = findChild<QAction *>(name)) menu->addAction(action);
        menu->addAction(QStringLiteral("Reveal in file manager"), this, [this] {
            if (m_active_view) QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(m_editor->filePath()).absolutePath()));
        });
        button->setMenu(menu);
    }
}

void MainWindow::resetVault() {
    stopSyncSession();
    m_access_revoked = false;
    m_removal_in_progress = false;
    clearWorkspace();
    if (auto *action = findChild<QAction *>("autosaveAction")) action->setEnabled(false);
    m_history_recovery_pending = false;
    {
        const QScopedValueRollback<bool> applying(m_is_applying_remote_update, true);
        m_editor->closeFile();
    }
    m_active_session->replica.reset();
    m_active_session->id.clear();
    m_active_session->pending = false;
    m_path_resolution_pending = false;
    m_active_session->failed = false;
    m_open_docs.clear();
    m_failed_checkpoint_projections.clear();
    m_failed_index_removals.clear();
    m_projection_error.clear();
    m_warning_banner->clear();
    m_warning_banner->hide();
    m_plugin_manager.unloadAll();
    m_plugin_manager.setActiveNote({}, {});
    m_index_db.close();
    m_change_queue.close();
    m_vault.close();
    m_local_vault_id.clear();
    m_plugin_manager.setVaultRoot({});
    m_fs_proxy->setVaultRoot({});
    m_file_tree->setRootIndex({});
    m_file_tree->hide();
    if (auto *action = findChild<QAction *>("closeRemovedVaultAction")) action->setVisible(false);
    refreshWorkspace();
    setWindowTitle(tr("Lotus"));
}

bool MainWindow::openVault(const QString &vault_path) {
    core::Vault next_vault;
    if (!next_vault.open(vault_path)) {
        m_status_label->setText(QStringLiteral("Failed to open vault path: ") + vault_path);
        return false;
    }
    QString legacy_error;
    if (!next_vault.checkLegacyMetadata(&legacy_error)) {
        m_status_label->setText(legacy_error);
        return false;
    }
    if (m_removal_in_progress) {
        if (!closeRemovedVault()) return false;
    } else {
        if (!maybeSaveAll()) return false;
        saveWorkspace();
        resetVault();
    }
    m_vault = std::move(next_vault);
    m_local_vault_id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_plugin_manager.setVaultRoot(m_vault.rootPath());

    // Initialize local index database in .lotus/index.db
    const QString lotus_dir = m_vault.rootPath() + QStringLiteral("/.lotus");
    if (!m_index_db.open(lotus_dir + QStringLiteral("/index.db")) ||
        !m_change_queue.open(lotus_dir + QStringLiteral("/sync_queue.sqlite")) || !m_change_queue.recover()) {
        showPersistenceError(QStringLiteral("Cannot open the vault databases; the vault remains closed."));
        m_index_db.close();
        m_change_queue.close();
        m_vault.close();
        return false;
    }

    m_fs_proxy->setVaultRoot(m_vault.rootPath());
    m_fs_model->setRootPath(m_vault.rootPath());
    m_file_tree->setRootIndex(m_fs_proxy->mapFromSource(m_fs_model->index(m_vault.rootPath())));
    m_file_tree->show();
    setWindowTitle(QStringLiteral("Vault: %1 — Lotus").arg(m_vault.name()));

    const auto replayed = lotus_sync::recoverPendingFileWrites(m_vault);
    if (!replayed.success) showProjectionError(replayed.error);
    else if (!replayed.preserved_path.isEmpty()) {
        m_warning_banner->setText(QStringLiteral("External file preserved at %1").arg(replayed.preserved_path));
        m_warning_banner->setVisible(true);
    }
    QString metadata_error;
    QSet<QString> blocked_moves;
    const bool recovered_metadata = lotus_sync::SyncSession::recoverLocalMetadata(
        m_change_queue, m_vault, &metadata_error, &blocked_moves);
    const auto recovery_error = metadata_error;
    if (!recovered_metadata && blocked_moves.isEmpty()) {
        showProjectionError(metadata_error);
        m_index_db.close();
        m_change_queue.close();
        m_vault.close();
        return false;
    }
    QSet<QString> unresolved_moves;
    QStringList external_files;
    if (!lotus_sync::SyncSession::externalMoveCandidates(m_change_queue, m_vault, &unresolved_moves,
                                                  &external_files, &metadata_error)) {
        showProjectionError(metadata_error);
        m_index_db.close();
        m_change_queue.close();
        m_vault.close();
        return false;
    }
    if (!recovered_metadata) {
        auto unrelated = blocked_moves;
        unrelated.subtract(unresolved_moves);
        if (!replayed.success || !unrelated.isEmpty()) {
            showProjectionError(recovery_error);
            m_index_db.close();
            m_change_queue.close();
            m_vault.close();
            return false;
        }
        m_path_resolution_pending = true;
    }
    // Settle history intents against the recovered Markdown before projecting a newer replica.
    m_history_recovery_pending = !replayed.success ||
        !lotus_sync::recoverRevisionIntents(m_change_queue, m_vault, &metadata_error);
    if (m_history_recovery_pending && replayed.success) showProjectionError(metadata_error);
    const auto documents = m_change_queue.documents();
    if (!m_change_queue.lastError().isEmpty()) showPersistenceError(m_change_queue.lastError());
    for (const auto &document : documents) {
        if (!m_history_recovery_pending && !unresolved_moves.contains(document.local_id)) materializeDocumentCheckpoint(document);
    }
    indexVaultNotes();
    m_vault_search->setVault(lotus_dir + QStringLiteral("/index.db"));
    loadSyncConfig();
    loadAutosaveSetting();

    if (!unresolved_moves.isEmpty())
        onSyncFailed(QStringLiteral("External changes need a decision. Choose File > Resolve External Change."));
    else if (!m_active_session->failed) m_status_label->setText(QStringLiteral("Opened vault: ") + m_vault.rootPath());

    if (core::ObsidianMigration::canMigrate(vault_path) && !QFile::exists(vault_path + QStringLiteral("/.lotus/settings.json"))) {
        QMessageBox::StandardButton reply = QMessageBox::question(
            this,
            QStringLiteral("Obsidian Vault Detected"),
            QStringLiteral("An Obsidian configuration (.obsidian) was detected in this vault.\n\n"
                           "Would you like to import its preferences and hotkeys into .lotus/settings.json?\n"
                           "Original Obsidian configuration files will remain completely untouched."),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::Yes
        );
        if (reply == QMessageBox::Yes) {
            core::ObsidianMigration::migrate(vault_path, false);
        }
    }

    restoreWorkspace();
    if (m_sidebar_stack->currentIndex() != 3) refreshBookmarks();
    refreshWorkspace();
    return true;
}

void MainWindow::showRecoveryArchiveResult(bool success, const QString &message, const QString &destination) {
    auto *dialog = new QMessageBox(success ? QMessageBox::Information : QMessageBox::Warning,
        QStringLiteral("Recovery Archive"), {}, QMessageBox::Close, this);
    dialog->setObjectName(QStringLiteral("recoveryArchiveResultDialog"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setTextFormat(Qt::PlainText);
    dialog->setText(message + (destination.isEmpty() ? QString() : QStringLiteral("\n\nDestination:\n") + destination));
    if (success) {
        auto *open = dialog->addButton(QStringLiteral("Open Archive Folder"), QMessageBox::ActionRole);
        connect(open, &QPushButton::clicked, this, [this, destination] {
            if (!QDesktopServices::openUrl(QUrl::fromLocalFile(destination)))
                onSyncFailed(QStringLiteral("Cannot open the archive folder"));
        });
    }
    dialog->open();
}

void MainWindow::onActionRecoveryStorage() {
    if (!m_vault.isOpen()) return;
    const auto root = m_vault.rootPath();
    const auto directory = QDir(root).filePath(QStringLiteral(".lotus/recovery"));
    const auto generation = m_session_generation;
    const auto inventory = std::make_shared<core::RecoveryInventory>();
    auto *thread = QThread::create([root, directory, inventory] {
        *inventory = core::AtomicFile::retainedInventory(root, directory);
    });
    connect(thread, &QThread::finished, this, [this, root, directory, generation, inventory] {
        if (m_session_generation != generation) return;
        if (!inventory->success) {
            showRecoveryArchiveResult(false, inventory->error_message, {});
            return;
        }
        auto *dialog = new QDialog(this);
        dialog->setObjectName(QStringLiteral("recoveryStorageDialog"));
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(QStringLiteral("Recovery Storage"));
        auto *layout = new QVBoxLayout(dialog);
        auto *summary = new QLabel(QStringLiteral("Retained operations: %1\nFiles: %2\nLogical size: %3 bytes\n\n%4\n\n"
            "Archive reviewed recovery files outside this vault on the same filesystem. "
            "Old open files and memory mappings continue writing to the archive.\n\n"
            "Archiving clears these entries from the vault; it does not reclaim their disk blocks. "
            "Automatic deletion is disabled. This storage is separate from document revision history.")
            .arg(inventory->transaction_count).arg(inventory->file_count).arg(inventory->logical_bytes).arg(directory), dialog);
        summary->setTextFormat(Qt::PlainText);
        summary->setWordWrap(true);
        layout->addWidget(summary);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
        auto *open = buttons->addButton(QStringLiteral("Open Recovery Folder"), QDialogButtonBox::ActionRole);
        auto *review = buttons->addButton(QStringLiteral("Review Archive..."), QDialogButtonBox::ActionRole);
        review->setObjectName(QStringLiteral("chooseRecoveryArchiveButton"));
        review->setEnabled(inventory->transaction_count != 0);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
        connect(open, &QPushButton::clicked, this, [this, directory] {
            if (!QDesktopServices::openUrl(QUrl::fromLocalFile(directory)))
                onSyncFailed(QStringLiteral("Cannot open the recovery folder"));
        });
        connect(review, &QPushButton::clicked, dialog, [this, dialog, root, directory, generation] {
            if (m_session_generation != generation) { dialog->reject(); return; }
            auto *chooser = new QFileDialog(dialog, QStringLiteral("Choose Archive Parent Folder"));
            chooser->setObjectName(QStringLiteral("recoveryArchiveDirectoryDialog"));
            chooser->setAttribute(Qt::WA_DeleteOnClose);
            chooser->setFileMode(QFileDialog::Directory);
            chooser->setOption(QFileDialog::ShowDirsOnly);
            connect(chooser, &QDialog::accepted, dialog,
                [this, dialog, chooser, root, directory, generation] {
                    if (m_session_generation != generation) { dialog->reject(); return; }
                    const auto parent = chooser->selectedFiles().value(0);
                    if (parent.isEmpty()) return;
                    const auto destination = QDir(parent).filePath(QStringLiteral("Lotus-recovery-%1")
                        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
                    reviewRecoveryArchive(root, directory, destination, generation, dialog);
                });
            chooser->open();
        });
        dialog->resize(580, 320);
        dialog->open();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void MainWindow::reviewRecoveryArchive(const QString &root, const QString &directory,
                                      const QString &destination, quint64 generation, QDialog *storage_dialog) {
    QPointer<QDialog> storage(storage_dialog);
    const auto review = std::make_shared<core::RecoveryArchiveReview>();
    auto *thread = QThread::create([root, directory, destination, review] {
        *review = core::AtomicFile::reviewArchive(root, directory, destination);
    });
    connect(thread, &QThread::finished, this, [this, root, directory, destination, generation, review, storage] {
        if (m_session_generation != generation || !storage) return;
        if (!review->success) { showRecoveryArchiveResult(false, review->error_message, destination); return; }
        auto *dialog = new QDialog(storage);
        dialog->setObjectName(QStringLiteral("recoveryArchiveReviewDialog"));
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(QStringLiteral("Review Recovery Archive"));
        auto *layout = new QVBoxLayout(dialog);
        auto *summary = new QLabel(QStringLiteral("Archive %1 finalized operations (%2 files, %3 logical bytes at review).\n\n"
            "Destination:\n%4\n\nFiles remain live: later writes through old handles remain recoverable there. "
            "Pending operations and new entries created after this review are not approved for archiving.")
            .arg(review->transaction_count).arg(review->file_count).arg(review->logical_bytes).arg(destination), dialog);
        summary->setWordWrap(true);
        summary->setTextFormat(Qt::PlainText);
        layout->addWidget(summary);
        auto *entries = new QTreeWidget(dialog);
        entries->setObjectName(QStringLiteral("recoveryEntries"));
        entries->setHeaderLabel(QStringLiteral("Reviewed recovery entries"));
        entries->setSelectionMode(QAbstractItemView::NoSelection);
        entries->setAccessibleName(QStringLiteral("Recovery files approved for this archive"));
        for (const auto &entry : review->entries) new QTreeWidgetItem(entries, {entry});
        layout->addWidget(entries);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, dialog);
        auto *archive = buttons->addButton(QStringLiteral("Archive Reviewed Files"), QDialogButtonBox::ActionRole);
        archive->setObjectName(QStringLiteral("archiveRecoveryButton"));
        archive->setEnabled(review->transaction_count != 0);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
        connect(archive, &QPushButton::clicked, dialog,
            [this, dialog, archive, buttons, summary, root, directory, destination, generation, review, storage] {
                if (m_session_generation != generation) { dialog->reject(); return; }
                archive->setEnabled(false);
                buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("Close"));
                summary->setText(QStringLiteral("Archiving reviewed files to:\n%1\n\n"
                    "Closing this view does not undo the approved archive. Interrupted steps resume safely.")
                    .arg(destination));
                const auto result = std::make_shared<core::SaveResult>();
                auto *worker = QThread::create([root, directory, destination, review, result] {
                    *result = core::AtomicFile::archiveReviewed(root, directory, destination, review->revision);
                });
                QPointer<QDialog> guard(dialog);
                connect(worker, &QThread::finished, this, [this, result, destination, generation, guard, storage] {
                    if (m_session_generation != generation) return;
                    if (guard) guard->accept();
                    if (storage) storage->accept();
                    showRecoveryArchiveResult(result->success,
                        result->success ? QStringLiteral("Reviewed recovery files were moved to the archive. "
                            "Current notes are unchanged; late writes through old handles remain available in the archive.")
                            : QStringLiteral("Archiving could not finish: %1\nAny completed moves remain recoverable. "
                                "Pending archive steps will resume safely.").arg(result->error_message), destination);
                });
                connect(worker, &QThread::finished, worker, &QObject::deleteLater);
                worker->start();
            });
        dialog->resize(680, 440);
        dialog->open();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void MainWindow::onActionInsertGeoGebra() {
    if (!m_active_view || vaultWriteRestricted() || !m_vault.isOpen()) return;
    if (m_active_view->editor->isReadOnly()) return;

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Insert GeoGebra Graph"));
    ui::applyWorkspaceTheme(&dialog);
    auto *layout = new QVBoxLayout(&dialog);

    auto *form = new QFormLayout();
    auto *modeCombo = new QComboBox(&dialog);
    modeCombo->addItem(tr("Graphing"), int(core::GeoGebraApp::Graphing));
    modeCombo->addItem(tr("Geometry"), int(core::GeoGebraApp::Geometry));
    modeCombo->addItem(tr("3D"), int(core::GeoGebraApp::ThreeD));
    modeCombo->addItem(tr("Classic"), int(core::GeoGebraApp::Classic));
    modeCombo->addItem(tr("CAS"), int(core::GeoGebraApp::Cas));
    form->addRow(tr("Mode:"), modeCombo);

    auto *heightSpin = new QSpinBox(&dialog);
    heightSpin->setRange(core::GeoGebraSpec::minHeight, core::GeoGebraSpec::maxHeight);
    heightSpin->setValue(core::GeoGebraSpec::defaultHeight);
    heightSpin->setSuffix(QStringLiteral(" px"));
    form->addRow(tr("Height:"), heightSpin);
    layout->addLayout(form);

    auto *hint = new QLabel(tr("Enter GeoGebra expressions/commands (one per line) or a geogebra.org material URL/ID:"), &dialog);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto *input = new QPlainTextEdit(&dialog);
    input->setPlainText(QStringLiteral("f(x) = sin(x)"));
    input->setMinimumSize(420, 110);
    input->setStyleSheet(QStringLiteral("QPlainTextEdit { background: %1; border: 1px solid %2; border-radius: 5px; padding: 8px; }")
        .arg(QLatin1String(WorkspaceTheme::sidebar), QLatin1String(WorkspaceTheme::border)));
    layout->addWidget(input);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto *importBtn = buttons->addButton(tr("Import .ggb File..."), QDialogButtonBox::ActionRole);
    connect(importBtn, &QPushButton::clicked, &dialog, [&] {
        const auto file = QFileDialog::getOpenFileName(&dialog, tr("Select GeoGebra File"),
            QDir::homePath(), tr("GeoGebra Files (*.ggb);;All Files (*)"));
        if (!file.isEmpty()) {
            dialog.reject();
            importAttachment(file);
        }
    });
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) return;

    auto *view = m_active_view;
    if (!view || view->editor->isReadOnly()) return;
    const int revision = view->session->owner->document()->revision();
    const QString source = view->editor->toPlainText();
    const qsizetype pos = view->mode == 3 ? view->live->sourcePosition() : view->editor->textCursor().position();
    const qsizetype safePos = qBound<qsizetype>(0, pos, source.size());

    auto spec = core::parseGeoGebraFence(
        QStringLiteral("geogebra"), input->toPlainText(), safePos, safePos);
    spec.app = static_cast<core::GeoGebraApp>(modeCombo->currentData().toInt());
    spec.height = heightSpin->value();
    const QString block = core::serializeGeoGebraFence(spec);

    QString left;
    if (safePos > 0) {
        if (source[safePos - 1] != u'\n') left = QStringLiteral("\n\n");
        else if (safePos > 1 && source[safePos - 2] != u'\n') left = QStringLiteral("\n");
    }
    QString right;
    if (safePos < source.size()) {
        if (source[safePos] != u'\n') right = QStringLiteral("\n\n");
        else if (safePos + 1 < source.size() && source[safePos + 1] != u'\n') right = QStringLiteral("\n");
    }
    const QString insertion = left + block + right;
    applyMarkdownEdit(view, revision, {{{safePos, 0, insertion}}, safePos + insertion.size()});
}

void MainWindow::onActionToggleGeoGebra() {
    auto *view = m_active_view;
    if (!view || vaultWriteRestricted() || view->mode == 2 || !view->session || view->session->owner->isReadOnly()) {
        return;
    }
    if (view->mode == 3 && view->live) {
        if (view->live->triggerFocusedGeoGebraToLatex()) {
            return;
        }
    }
    const int revision = view->session->owner->document()->revision();
    const QString source = view->session->owner->toPlainText();
    qsizetype anchor = 0;
    qsizetype pos = 0;
    if (view->mode == 3 && view->live) {
        anchor = view->live->sourceAnchor();
        pos = view->live->sourcePosition();
    } else if (view->editor) {
        const QTextCursor cursor = view->editor->textCursor();
        anchor = cursor.anchor();
        pos = cursor.position();
    }
    bool toggledToGeoGebra = false;
    const auto fEdit = core::buildToggleFormulaGeoGebraEdit(source, qMin(anchor, pos), qMax(anchor, pos),
                                                            &toggledToGeoGebra);
    if (!fEdit.isValid()) {
        statusBar()->showMessage(tr("Place the cursor on a formula or GeoGebra block to toggle."), 3000);
        return;
    }
    applyMarkdownEdit(view, revision, {{{fEdit.position, fEdit.removed, fEdit.inserted}}, fEdit.caret});
    if (m_status_label) {
        m_status_label->setText(toggledToGeoGebra
            ? tr("Switched formula to GeoGebra graph.")
            : tr("Switched GeoGebra block to LaTeX formula."));
    }
}

void MainWindow::convertGeoGebraToLatex(WorkspaceView *view, const core::GeoGebraSpec &spec) {
    if (!view || view != m_active_view || !view->session || view->session->owner->isReadOnly()) return;
    const QString source = view->session->owner->toPlainText();
    const int revision = view->session->owner->document()->revision();
    const auto fEdit = core::buildGeoGebraToLatexEdit(source, spec);
    if (!fEdit.isValid()) return;
    applyMarkdownEdit(view, revision, {{{fEdit.position, fEdit.removed, fEdit.inserted}}, fEdit.caret});
    if (m_status_label) m_status_label->setText(tr("Switched GeoGebra block to LaTeX formula."));
}

void MainWindow::saveGeoGebraState(WorkspaceView *view, const core::GeoGebraSpec &spec, const QByteArray &ggbBytes) {
    if (!view || view != m_active_view || !view->session || view->session->owner->isReadOnly()) return;

    if (spec.kind == core::GeoGebraSpec::Kind::FencedBlock) {
        const QString source = view->session->owner->toPlainText();
        if (spec.sourceBegin < 0 || spec.sourceEnd <= spec.sourceBegin || spec.sourceEnd > source.size()) return;
        const int revision = view->session->owner->document()->revision();
        const QString replacement = core::serializeGeoGebraFence(spec);
        const qsizetype oldCaret = view->mode == 3 ? view->live->sourcePosition() : view->editor->textCursor().position();
        const qsizetype delta = replacement.size() - (spec.sourceEnd - spec.sourceBegin);
        qsizetype nextCaret = -1;
        if (oldCaret > spec.sourceEnd) nextCaret = oldCaret + delta;
        else if (oldCaret >= spec.sourceBegin) {
            nextCaret = spec.sourceBegin > 0 ? spec.sourceBegin - 1 : spec.sourceBegin + replacement.size() + 1;
        }
        applyMarkdownEdit(view, revision, {{{spec.sourceBegin, spec.sourceEnd - spec.sourceBegin, replacement}},
                                           nextCaret});
        m_status_label->setText(tr("GeoGebra graph saved to note."));
        return;
    }

    if (!m_vault.isOpen() || ggbBytes.isEmpty()) return;
    const QString rel = view->live->resolveAttachmentPath(spec.attachmentTarget, spec.attachmentWikilink);
    if (rel.isEmpty()) {
        onSyncFailed(tr("Cannot resolve GeoGebra attachment path: %1").arg(spec.attachmentTarget));
        return;
    }

    const bool published = std::any_of(m_attachment_statuses.cbegin(), m_attachment_statuses.cend(), [&](const auto &st) {
        return st.path == rel && st.state != QStringLiteral("pending");
    });

    const QString root = m_vault.rootPath();
    const QString recovery = QDir(root).filePath(QStringLiteral(".lotus/recovery"));

    if (!published) {
        QString dest, err;
        if (!m_vault.resolvePath(rel, &dest, &err)) {
            onSyncFailed(err);
            return;
        }
        QDir().mkpath(QFileInfo(dest).absolutePath());
        const auto res = core::AtomicFile::writeAtomic(dest, ggbBytes);
        if (!res.success) {
            onSyncFailed(tr("Failed to save .ggb file: %1").arg(res.error_message));
            return;
        }
        refreshDocumentViews(view->session);
        m_status_label->setText(tr("Updated %1").arg(rel));
        return;
    }

    // Published attachments are immutable on the sync server; write a versioned copy and update the note link.
    const QFileInfo origInfo(rel);
    QString nextRel, nextDest, err;
    for (int copy = 1; copy < 10000; ++copy) {
        const auto candidate = QStringLiteral("assets/%1 (%2).ggb").arg(origInfo.completeBaseName()).arg(copy);
        if (!m_vault.resolvePath(candidate, &nextDest, &err)) break;
        const bool known = std::any_of(m_attachment_statuses.cbegin(), m_attachment_statuses.cend(), [&](const auto &st) {
            return st.path == candidate;
        });
        if (!known && !QFileInfo::exists(nextDest)) {
            nextRel = candidate;
            break;
        }
        nextDest.clear();
    }
    if (nextRel.isEmpty()) {
        onSyncFailed(err.isEmpty() ? tr("Cannot choose an unused .ggb version name") : err);
        return;
    }
    QDir().mkpath(QFileInfo(nextDest).absolutePath());
    const auto res = core::AtomicFile::writeAtomic(nextDest, ggbBytes);
    if (!res.success) {
        onSyncFailed(tr("Failed to save .ggb copy: %1").arg(res.error_message));
        return;
    }

    const QString source = view->session->owner->toPlainText();
    if (spec.sourceBegin >= 0 && spec.sourceEnd > spec.sourceBegin && spec.sourceEnd <= source.size()) {
        const int revision = view->session->owner->document()->revision();
        const QString target = QDir(QFileInfo(view->session->owner->filePath()).absolutePath()).relativeFilePath(nextDest);
        const QString link = spec.attachmentWikilink
            ? QStringLiteral("![[%1]]").arg(nextRel)
            : QStringLiteral("![%1](%2)").arg(QFileInfo(nextRel).fileName(),
                QString::fromLatin1(QUrl::toPercentEncoding(target, QByteArray("/-._~"))));
        applyMarkdownEdit(view, revision, {{{spec.sourceBegin, spec.sourceEnd - spec.sourceBegin, link}}, spec.sourceBegin});
    }
    m_status_label->setText(tr("Saved new attachment version: %1").arg(nextRel));
    if (m_sync_worker) triggerSync();
}

void MainWindow::exportGeoGebraAttachment(WorkspaceView *view, const core::GeoGebraSpec &spec, const QByteArray &ggbBytes) {
    if (!view || view != m_active_view || !view->session || view->session->owner->isReadOnly()) return;
    if (!m_vault.isOpen() || ggbBytes.isEmpty()) return;

    const QString root = m_vault.rootPath();
    const QString recovery = QDir(root).filePath(QStringLiteral(".lotus/recovery"));
    const QString base = QFileInfo(view->session->owner->filePath()).completeBaseName();
    QString rel, dest, err;
    for (int idx = 1; idx < 10000; ++idx) {
        const auto candidate = QStringLiteral("assets/%1-graph-%2.ggb").arg(base).arg(idx);
        if (!m_vault.resolvePath(candidate, &dest, &err)) break;
        const bool known = std::any_of(m_attachment_statuses.cbegin(), m_attachment_statuses.cend(), [&](const auto &st) {
            return st.path == candidate;
        });
        if (!known && !QFileInfo::exists(dest)) {
            rel = candidate;
            break;
        }
        dest.clear();
    }
    if (rel.isEmpty()) {
        onSyncFailed(err.isEmpty() ? tr("Cannot choose an unused .ggb filename") : err);
        return;
    }

    QDir().mkpath(QFileInfo(dest).absolutePath());
    const auto res = core::AtomicFile::writeAtomic(dest, ggbBytes);
    if (!res.success) {
        onSyncFailed(tr("Failed to export .ggb file: %1").arg(res.error_message));
        return;
    }

    const QString source = view->session->owner->toPlainText();
    if (spec.sourceBegin >= 0 && spec.sourceEnd > spec.sourceBegin && spec.sourceEnd <= source.size()) {
        const int revision = view->session->owner->document()->revision();
        const QString target = QDir(QFileInfo(view->session->owner->filePath()).absolutePath()).relativeFilePath(dest);
        const QString link = QStringLiteral("![%1](%2)").arg(QFileInfo(rel).fileName(),
            QString::fromLatin1(QUrl::toPercentEncoding(target, QByteArray("/-._~"))));
        applyMarkdownEdit(view, revision, {{{spec.sourceBegin, spec.sourceEnd - spec.sourceBegin, link}}, spec.sourceBegin});
    }
    m_status_label->setText(tr("Exported GeoGebra graph to %1").arg(rel));
    if (m_sync_worker) triggerSync();
}

void MainWindow::updateGeoGebraMetadata(WorkspaceView *view, const core::GeoGebraSpec &spec) {
    if (!view || view != m_active_view || !view->session || view->session->owner->isReadOnly()) return;
    const QString source = view->session->owner->toPlainText();
    if (spec.sourceBegin < 0 || spec.sourceEnd <= spec.sourceBegin || spec.sourceEnd > source.size()) return;
    const int revision = view->session->owner->document()->revision();
    const QString replacement = spec.kind == core::GeoGebraSpec::Kind::FencedBlock
        ? core::serializeGeoGebraFence(spec)
        : (spec.attachmentWikilink
               ? QStringLiteral("![[%1|%2]]").arg(spec.attachmentTarget).arg(spec.height)
               : QStringLiteral("![%1](%2)").arg(spec.height).arg(
                     QString::fromLatin1(QUrl::toPercentEncoding(spec.attachmentTarget, QByteArray("/-._~")))));

    const qsizetype oldCaret = view->mode == 3 ? view->live->sourcePosition() : view->editor->textCursor().position();
    const qsizetype delta = replacement.size() - (spec.sourceEnd - spec.sourceBegin);
    qsizetype nextCaret = -1;
    if (oldCaret > spec.sourceEnd) nextCaret = oldCaret + delta;
    else if (oldCaret >= spec.sourceBegin) {
        nextCaret = spec.sourceBegin > 0 ? spec.sourceBegin - 1 : spec.sourceBegin + replacement.size() + 1;
    }
    applyMarkdownEdit(view, revision, {{{spec.sourceBegin, spec.sourceEnd - spec.sourceBegin, replacement}},
                                       nextCaret});
}

void MainWindow::onActionAddAttachment() {
    if (vaultWriteRestricted()) return;
    if (!m_vault.isOpen()) return;
    const auto generation = m_session_generation;
    auto *dialog = new QFileDialog(this, QStringLiteral("Add Attachment"));
    dialog->setObjectName(QStringLiteral("addAttachmentDialog"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setFileMode(QFileDialog::ExistingFile);
    connect(dialog, &QDialog::accepted, this, [this, dialog, generation] {
        if (generation == m_session_generation) importAttachment(dialog->selectedFiles().value(0));
    });
    dialog->open();
}

void MainWindow::importAttachment(const QString &source) {
    if (source.isEmpty() || !m_vault.isOpen()) return;
    const QFileInfo file(source);
    if (file.suffix().compare(QStringLiteral("md"), Qt::CaseInsensitive) == 0
        || file.suffix().compare(QStringLiteral("markdown"), Qt::CaseInsensitive) == 0) {
        QMessageBox::information(this, QStringLiteral("Add Attachment"), QStringLiteral("Markdown files are notes. Choose a binary or other non-Markdown file."));
        return;
    }
    if (m_active_view && QStringList{"png", "jpg", "jpeg", "gif", "webp", "bmp"}.contains(file.suffix().toLower())) {
        QMimeData image;
        image.setUrls({QUrl::fromLocalFile(source)});
        const auto view = m_active_view;
        const auto cursor = view->editor->textCursor();
        const int begin = view->mode == 3 ? qMin(view->live->sourceAnchor(), view->live->sourcePosition()) : cursor.selectionStart();
        const int end = view->mode == 3 ? qMax(view->live->sourceAnchor(), view->live->sourcePosition()) : cursor.selectionEnd();
        importImages(view, &image, begin, end);
        return;
    }
    QString relative, destination, error;
    for (int copy = 0; copy < 10000; ++copy) {
        const auto name = copy == 0 ? file.fileName() : file.completeBaseName() + QStringLiteral(" (%1)").arg(copy)
            + (file.suffix().isEmpty() ? QString() : QLatin1Char('.') + file.suffix());
        relative = QStringLiteral("assets/") + name;
        if (!m_vault.resolvePath(relative, &destination, &error)) break;
        const bool known = std::any_of(m_attachment_statuses.begin(), m_attachment_statuses.end(), [&](const auto &status) {
            return status.path == relative;
        });
        if (!known && !QFileInfo::exists(destination)) break;
        destination.clear();
    }
    if (destination.isEmpty()) { onSyncFailed(error.isEmpty() ? QStringLiteral("Cannot choose an unused attachment name") : error); return; }
    const auto root = m_vault.rootPath();
    const auto generation = m_session_generation;
    const auto document_id = m_active_session->id;
    const auto insertion = editor()->textCursor();
    const auto result = std::make_shared<core::SaveResult>();
    auto *thread = QThread::create([source, destination, root, result] {
        *result = core::AtomicFile::importFile(source, destination, root, QDir(root).filePath(QStringLiteral(".lotus/recovery")));
    });
    connect(thread, &QThread::finished, this, [this, result, relative, destination, generation, document_id, insertion] {
        if (generation != m_session_generation) return;
        if (!result->success) {
            onSyncFailed(QStringLiteral("Attachment import failed: %1%2").arg(result->error_message,
                result->preserved_path.isEmpty() ? QString() : QStringLiteral("\nPreserved at: ") + result->preserved_path));
            return;
        }
        const auto session = sessionForId(document_id);
        if (session && !session->owner->isReadOnly()) {
            DocumentScope scope(*this, session);
            const auto target = QDir(QFileInfo(m_editor->filePath()).absolutePath()).relativeFilePath(destination);
            auto label = QFileInfo(relative).fileName();
            label.replace(QStringLiteral("\\"), QStringLiteral("\\\\"));
            label.replace(QStringLiteral("["), QStringLiteral("\\["));
            label.replace(QStringLiteral("]"), QStringLiteral("\\]"));
            const auto suffix = QFileInfo(relative).suffix().toLower();
            const bool embeddable = QStringList{"png", "jpg", "jpeg", "gif", "webp", "bmp", "ggb"}.contains(suffix);
            auto cursor = insertion;
            cursor.insertText(QStringLiteral("\n%1[%2](%3)\n").arg(embeddable ? QStringLiteral("!") : QString(), label,
                QString::fromLatin1(QUrl::toPercentEncoding(target, QByteArray("/-._~")))));
        }
        m_status_label->setText(QStringLiteral("Attachment added: %1. Press F5 to sync; Tools > Attachments shows progress.").arg(relative));
        if (m_sync_worker) triggerSync();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void MainWindow::onActionAttachments() {
    if (!m_vault.isOpen()) return;
    const auto generation = m_session_generation;
    auto *dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName(QStringLiteral("attachmentsDialog"));
    dialog->setWindowTitle(QStringLiteral("Attachments"));
    auto *layout = new QVBoxLayout(dialog);
    auto *summary = new QLabel(m_sync_worker ? QStringLiteral("Files in assets/ and local attachment links sync with this vault. Published files are immutable; import a changed file with a new name.")
        : QStringLiteral("Add files with Tools > Add Attachment. Connect through Sync Settings & Account to transfer attachments."), dialog);
    summary->setWordWrap(true);
    layout->addWidget(summary);
    auto *entries = new QTreeWidget(dialog);
    entries->setObjectName(QStringLiteral("attachmentEntries"));
    entries->setHeaderLabels({QStringLiteral("Path"), QStringLiteral("State"), QStringLiteral("Bytes"), QStringLiteral("References"), QStringLiteral("Error")});
    layout->addWidget(entries);
    const auto show = [entries, summary](const QList<lotus_sync::AttachmentStatus> &statuses, const QString &error) {
        QString selection;
        if (auto *current = entries->currentItem()) selection = current->text(0);
        entries->clear();
        for (const auto &status : statuses) {
            auto *item = new QTreeWidgetItem(entries, {status.path, status.state,
                QStringLiteral("%1 / %2").arg(status.offset).arg(status.total_size), QString::number(status.reference_count), status.error});
            if (status.path == selection) entries->setCurrentItem(item);
        }
        if (!error.isEmpty()) summary->setText(error);
    };
    show(m_attachment_statuses, {});
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    auto *sync_now = buttons->addButton(QStringLiteral("Sync Now"), QDialogButtonBox::ActionRole);
    auto *refresh = buttons->addButton(QStringLiteral("Refresh"), QDialogButtonBox::ActionRole);
    auto *cancel = buttons->addButton(QStringLiteral("Cancel Transfer"), QDialogButtonBox::ActionRole);
    cancel->setObjectName(QStringLiteral("cancelAttachmentButton"));
    auto *folder = buttons->addButton(QStringLiteral("Open Folder"), QDialogButtonBox::ActionRole);
    sync_now->setEnabled(bool(m_sync_worker)); refresh->setEnabled(bool(m_sync_worker)); cancel->setEnabled(bool(m_sync_worker));
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(sync_now, &QPushButton::clicked, dialog, [this, dialog, generation] {
        if (generation != m_session_generation) { dialog->reject(); return; }
        triggerSync();
    });
    connect(refresh, &QPushButton::clicked, dialog, [this, dialog, generation] {
        if (generation != m_session_generation) { dialog->reject(); return; }
        if (m_sync_worker) m_sync_worker->requestAttachmentStatuses();
    });
    connect(cancel, &QPushButton::clicked, dialog, [this, entries, dialog, generation] {
        if (generation != m_session_generation) { dialog->reject(); return; }
        if (auto *item = entries->currentItem(); item && m_sync_worker && !viewerVault()) m_sync_worker->cancelAttachment(item->text(0));
    });
    connect(entries, &QTreeWidget::currentItemChanged, dialog, [cancel](QTreeWidgetItem *item) {
        cancel->setEnabled(item && item->text(1) != QStringLiteral("published") && item->text(1) != QStringLiteral("cancelled"));
    });
    connect(folder, &QPushButton::clicked, dialog, [this, entries, dialog, generation] {
        if (generation != m_session_generation) { dialog->reject(); return; }
        QString directory = m_vault.rootPath();
        if (auto *item = entries->currentItem()) {
            QString path;
            if (!m_vault.resolvePath(item->text(0), &path)) return;
            directory = QFileInfo(path).absolutePath();
        }
        QDesktopServices::openUrl(QUrl::fromLocalFile(directory));
    });
    if (m_sync_worker) {
        connect(m_sync_worker.get(), &lotus_sync::SyncWorker::attachmentStatuses, dialog,
            [this, dialog, generation, show](const auto &statuses, const QString &error) {
                if (generation != m_session_generation) { dialog->reject(); return; }
                show(statuses, error);
            });
        connect(m_sync_worker.get(), &lotus_sync::SyncWorker::attachmentProgress, dialog,
            [entries](const QString &path, quint64 offset, quint64 size) {
                auto items = entries->findItems(path, Qt::MatchExactly, 0);
                auto *item = items.isEmpty() ? new QTreeWidgetItem(entries, {path}) : items.first();
                item->setText(1, QStringLiteral("transferring"));
                item->setText(2, QStringLiteral("%1 / %2").arg(offset).arg(size));
            });
        m_sync_worker->requestAttachmentStatuses();
    }
    dialog->resize(1000, 450);
    dialog->open();
}

void MainWindow::indexVaultNotes() {
    if (!m_vault.isOpen() || !m_index_db.isOpen()) return;

    QStringList indexed;
    if (!m_index_db.notePaths(&indexed)) {
        showProjectionError(QStringLiteral("Cannot read indexed note paths"));
        return;
    }
    for (const auto &relative : indexed) {
        bool exists = false;
        QString error;
        if (!m_vault.fileExists(relative, &exists, &error)) {
            showProjectionError(error);
        } else if (!exists && !m_index_db.removeNote(relative)) {
            m_failed_index_removals.insert(relative);
            showProjectionError(QStringLiteral("Cannot remove old index entry: %1").arg(relative));
        }
    }

    for (const auto &relative : m_vault.scanMarkdownFiles()) {
        QByteArray data;
        QString error;
        if (!m_vault.readFile(relative, &data, &error)) {
            showProjectionError(error);
            continue;
        }
        const QFileInfo info(m_vault.absolutePath(relative));
        if (!m_index_db.indexNote(relative, QString::fromUtf8(data),
                QCryptographicHash::hash(data, QCryptographicHash::Sha256), data.size(),
                info.lastModified().toSecsSinceEpoch())) {
            showProjectionError(QStringLiteral("Cannot index %1").arg(relative));
        }
    }
}

bool MainWindow::openFile(const QString &file_path) {
    return openNoteView(file_path, false);
}

bool MainWindow::openNoteView(const QString &file_path, bool new_tab) {
    if (!m_vault.isOpen()) return false;
    const auto suffix = QFileInfo(file_path).suffix().toLower();
    if (suffix != QStringLiteral("md") && suffix != QStringLiteral("markdown")) {
        onSyncFailed(QStringLiteral("Open attachments through the attachment viewer; this editor accepts Markdown notes."));
        return false;
    }
    QString error, path;
    if (!recoverPendingPathChanges(&error)) {
        onSyncFailed(QStringLiteral("Finish the pending change through File > Resolve External Change. ") + error);
        return false;
    }
    if (!m_vault.resolvePath(m_vault.relativePath(file_path), &path, &error)) {
        showPersistenceError(error);
        return false;
    }
    const auto id = m_change_queue.getLocalDocumentId(m_vault.relativePath(path));
    const auto metadata_error = m_change_queue.lastError();
    // Failed metadata reads still allow a read-only file preview; attachEditorDocument enforces the durable barrier.
    std::shared_ptr<DocumentSession> session;
    for (const auto &candidate : m_sessions) {
        if ((!id.isEmpty() && candidate->id == id) || candidate->owner->filePath() == path) { session = candidate; break; }
    }
    if (!m_active_group) m_active_group = m_groups.first();
    for (auto *view : m_views) if (!new_tab && view->session == session && groupForView(view) == m_active_group) {
        activateView(view);
        const auto stored = m_change_queue.getDocumentSnapshot(session->id);
        const auto store_error = metadata_error.isEmpty() ? m_change_queue.lastError() : metadata_error;
        if (!store_error.isEmpty()) {
            DocumentScope scope(*this, session);
            if (!session->owner->document()->isModified() && !session->pending) {
                const QScopedValueRollback<bool> applying(m_is_applying_remote_update, true);
                session->owner->openFile(path);
                session->replica.reset();
                session->id.clear();
                attachEditorDocument();
            } else {
                session->owner->setReadOnly(true);
                showPersistenceError(store_error);
            }
        } else if (session->replica && !stored.isEmpty()) {
            try {
                const auto previous = session->replica->getText();
                session->replica->applyUpdate({stored.begin(), stored.end()});
                if (const auto shared = m_open_docs.value(path)) shared->applyUpdate({stored.begin(), stored.end()});
                if (previous != session->replica->getText() || session->failed || m_failed_checkpoint_projections.contains(session->id))
                    onRemoteDeltasApplied(session->id);
            } catch (const std::exception &exception) {
                session->owner->setReadOnly(true);
                showPersistenceError(QString::fromUtf8(exception.what()));
            }
        }
        m_right_stack->setCurrentIndex(0);
        if (!m_restoring_workspace && view->mode == 3) focusView(view);
        return true;
    }
    if (!session) {
        session = createDocumentSession();
        DocumentScope scope(*this, session);
        const QScopedValueRollback<bool> applying(m_is_applying_remote_update, true);
        if (!m_editor->openFile(path)) {
            m_sessions.removeOne(session);
            delete session->owner;
            return false;
        }
        if (!m_editor->isReadOnlyWarning() && attachEditorDocument() && persistEditorChanges()) {
            if (m_editor->document()->isModified()) saveRecoveredEditor();
            if (m_sync_worker && !session->id.isEmpty()) m_sync_worker->registerDocument(session->id, m_open_docs.value(path));
        }
    }
    auto *view = addDocumentView(session, m_active_group, true);
    activateView(view);
    m_right_stack->setCurrentIndex(0);
    if (!m_restoring_workspace && view->mode == 3) focusView(view);
    if (!m_restoring_workspace) saveWorkspace();
    return true;
}

bool MainWindow::attachEditorDocument() {
    const QString path = m_editor->filePath();
    const QString relative = m_vault.relativePath(path);
    try {
        if (vaultWriteRestricted()) {
            m_editor->setVaultReadOnly(true);
            const auto id = m_change_queue.getLocalDocumentId(relative);
            const auto record = id.isEmpty() ? std::nullopt : m_change_queue.document(id);
            if (!record || record->deleted || record->server_id.isEmpty()) return true;
            const auto stored = m_change_queue.getDocumentSnapshot(id);
            if (!m_change_queue.lastError().isEmpty()) return false;
            auto replica = lotus_sync::SynchronizedDocument::createShared();
            replica->applyUpdate({stored.begin(), stored.end()});
            m_open_docs.insert(path, replica);
            auto editorReplica = lotus_sync::SynchronizedDocument::createShared();
            editorReplica->applyUpdate(replica->encodeUpdate());
            m_active_session->replica = std::move(editorReplica);
            m_active_session->id = id;
            m_editor->applySynchronizedText(QString::fromStdString(replica->getText()));
            m_editor->document()->setModified(false);
            return true;
        }
        QSet<QString> unresolved;
        QStringList external;
        QString error;
        if (!lotus_sync::SyncSession::externalMoveCandidates(m_change_queue, m_vault, &unresolved, &external, &error))
            throw std::runtime_error(error.toStdString());
        if (!unresolved.isEmpty() && external.contains(relative))
            throw std::runtime_error("Choose File > Resolve External Change before registering this file as a new note");
        QString id = m_change_queue.getLocalDocumentId(relative);
        if (!m_change_queue.lastError().isEmpty()) {
            throw std::runtime_error(m_change_queue.lastError().toStdString());
        }
        if (id.isEmpty()) id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        const QByteArray stored = m_change_queue.getDocumentSnapshot(id);
        if (!m_change_queue.lastError().isEmpty()) {
            throw std::runtime_error(m_change_queue.lastError().toStdString());
        }
        if (stored.isEmpty() && !m_change_queue.setDocumentFileHash(id,
                QCryptographicHash::hash(m_editor->savedBytes(), QCryptographicHash::Sha256))) {
            throw std::runtime_error(m_change_queue.lastError().toStdString());
        }
        auto shared = m_open_docs.value(path);
        if (!shared && m_sync_worker) shared = m_sync_worker->registeredDocument(id);
        if (!shared) {
            shared = lotus_sync::SynchronizedDocument::createShared();
            if (!stored.isEmpty()) shared->applyUpdate(std::vector<uint8_t>(stored.begin(), stored.end()));
        } else if (!stored.isEmpty()) {
            shared->applyUpdate({stored.begin(), stored.end()});
        }
        m_open_docs.insert(path, shared);
        auto editor_document = lotus_sync::SynchronizedDocument::createShared();
        editor_document->applyUpdate(shared->encodeUpdate());
        if (stored.isEmpty()) {
            (void)editor_document->replaceText(m_editor->toPlainText().toStdString());
        }
        m_active_session->replica = std::move(editor_document);
        m_active_session->id = id;
        m_editor->setReadOnly(false);
        if (stored.isEmpty()) {
            m_active_session->pending = true;
        } else {
            m_editor->applySynchronizedText(QString::fromStdString(m_active_session->replica->getText()));
        }
        return true;
    } catch (const std::exception &error) {
        // A failed read is not an empty checkpoint. Pause input until Save can load the baseline.
        m_editor->setReadOnly(true);
        showPersistenceError(QStringLiteral("Cannot load saved changes; editing is paused. ")
                             + QString::fromUtf8(error.what()));
        return false;
    }
}

bool MainWindow::maybeSavePrompt() {
    // Remote checkpoints already have durable recovery; only local candidates need a close decision.
    if (!m_active_session->local_edits && !m_active_session->pending) return true;

    QMessageBox::StandardButton ret = QMessageBox::warning(
        this,
        QStringLiteral("Unsaved Changes"),
        QStringLiteral("The document has been modified.\nDo you want to save your changes?"),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel
    );

    if (ret == QMessageBox::Save) {
        return m_editor->saveFile();
    } else if (ret != QMessageBox::Discard) {
        return false;
    }
    // A discard is a new CRDT edit restoring the last saved Markdown content.
    if (!m_editor->reloadFromDisk()) return false;
    stopAutosave(m_active_session);
    m_active_session->local_edits = false;
    return persistEditorChanges();
}

bool MainWindow::renameDocument(const QString &id, const QString &destination, QString *error) {
    return changeDocumentPath(id, destination, PathAction::Rename, error);
}

bool MainWindow::resolveExternalMove(const QString &id, const QString &destination, QString *error) {
    return changeDocumentPath(id, destination, PathAction::Associate, error);
}

bool MainWindow::keepExternalFilesSeparate(const QString &id, QString *error) {
    return changeDocumentPath(id, {}, PathAction::KeepBoth, error);
}

bool MainWindow::confirmExternalDeletion(const QString &id, QString *error) {
    return changeDocumentPath(id, {}, PathAction::ConfirmDeletion, error);
}

bool MainWindow::changeDocumentPath(const QString &id, const QString &destination,
                                   PathAction action, QString *error) {
    if (error) error->clear();
    const auto fail = [&](const QString &message) {
        if (error) *error = message;
        onSyncFailed(message);
        return false;
    };
    if (!m_vault.isOpen() || !m_change_queue.isOpen()) return fail(QStringLiteral("Open a vault first"));
    auto before = m_change_queue.document(id);
    if (!m_change_queue.lastError().isEmpty()) return fail(m_change_queue.lastError());
    if (!before) return fail(QStringLiteral("Select a tracked note"));
    const auto prior_records = m_change_queue.documents();
    if (!m_change_queue.lastError().isEmpty()) return fail(m_change_queue.lastError());

    const auto account = m_account_id;
    const auto role = m_server_role;
    const auto vaultName = m_server_vault_name;
    const auto url = m_server_url;
    const auto token = m_auth_token;
    const auto vault = m_server_vault_id;
    const bool resume = !token.isEmpty() && !vault.isEmpty();
    stopSyncSession();
    m_server_url = url;
    m_auth_token = token;
    m_server_vault_id = vault;
    m_account_id = account;
    m_server_role = role;
    m_server_vault_name = vaultName;
    QMap<QString, lotus_sync::LocalDocument> settled_records;
    for (const auto &record : m_change_queue.documents()) settled_records.insert(record.local_id, record);
    if (!m_change_queue.lastError().isEmpty()) return fail(m_change_queue.lastError());
    for (const auto &prior : prior_records) {
        const auto current = settled_records.value(prior.local_id);
        if (!current.local_id.isEmpty() && (prior.relative_path != current.relative_path || prior.deleted != current.deleted))
            onDocumentMetadataChanged(current.local_id, prior.relative_path, current.relative_path, current.deleted);
    }
    if (action == PathAction::Rename && !persistAllEditors()) return fail(m_warning_banner->text());
    const bool preview_only = m_editor->isReadOnly() && m_active_session->id.isEmpty()
        && !m_active_session->pending;
    if (m_path_resolution_pending && action == PathAction::Associate) {
        const QScopedValueRollback<bool> resolving(m_path_resolution_pending, false);
        if (!preview_only && !persistEditorChanges()) return fail(m_warning_banner->text());
    } else if (!preview_only && !persistEditorChanges()) {
        return fail(m_warning_banner->text());
    }
    before = m_change_queue.document(id);
    if (!m_change_queue.lastError().isEmpty() || !before)
        return fail(QStringLiteral("Cannot load the note for resolution: ") + m_change_queue.lastError());

    QString failure;
    bool changed = false;
    QStringList rewritten_ids;
    switch (action) {
    case PathAction::Rename:
        changed = lotus_sync::SyncSession::renameLocalDocument(m_change_queue, m_vault, id, destination, &failure,
            ownedEditorPaths(), &rewritten_ids);
        break;
    case PathAction::Associate:
        for (const auto &update : m_change_queue.pendingRenameLinkProjections(true)) rewritten_ids.append(update.document_id);
        if (!m_change_queue.lastError().isEmpty()) return fail(m_change_queue.lastError());
        changed = lotus_sync::SyncSession::associateExternalMove(m_change_queue, m_vault, id, destination, &failure);
        break;
    case PathAction::KeepBoth:
        changed = lotus_sync::SyncSession::restoreMissingDocument(m_change_queue, m_vault, id, &failure);
        break;
    case PathAction::ConfirmDeletion:
        changed = lotus_sync::SyncSession::confirmLocalDeletion(m_change_queue, m_vault, id, &failure);
        break;
    }
    if (changed) {
        m_active_session->failed = false;
        if (m_projection_error.isEmpty() && !m_editor->isReadOnlyWarning()) m_warning_banner->hide();
        m_path_resolution_pending = !m_change_queue.pendingDocumentMoves().isEmpty();
        if (m_path_resolution_pending)
            m_editor->setReadOnly(true);
        else if (!m_editor->isReadOnlyWarning() && !m_active_session->id.isEmpty())
            m_editor->setReadOnly(false);
        const auto after = m_change_queue.document(id);
        if (!m_change_queue.lastError().isEmpty() || !after)
            return fail(QStringLiteral("Cannot read resolved note metadata: ") + m_change_queue.lastError());
        try {
            const auto state = m_change_queue.getDocumentSnapshot(id);
            if (!m_change_queue.lastError().isEmpty()) return fail(m_change_queue.lastError());
            const auto old_path = m_vault.absolutePath(before->relative_path);
            auto shared = m_open_docs.value(old_path);
            if (!shared) shared = lotus_sync::SynchronizedDocument::createShared();
            if (!state.isEmpty()) shared->applyUpdate({state.begin(), state.end()});
            m_open_docs.insert(old_path, shared);

            if (action == PathAction::Associate && (m_active_session->id == id
                || (preview_only && m_editor->filePath() == m_vault.absolutePath(after->relative_path)))) {
                // Load the selected file's byte format before any automatic editor save.
                const QScopedValueRollback<bool> applying(m_is_applying_remote_update, true);
                if (!m_editor->openFile(m_vault.absolutePath(after->relative_path))) {
                    m_editor->setReadOnly(true);
                    return fail(QStringLiteral("The move is recorded, but its file could not be reopened. Reopen the note to retry."));
                }
                m_active_session->replica = lotus_sync::SynchronizedDocument::createShared();
                m_active_session->replica->applyUpdate(shared->encodeUpdate());
                m_active_session->id = id;
                m_active_session->pending = false;
                m_editor->setReadOnly(m_path_resolution_pending);
            }
            if (before->relative_path != after->relative_path || before->deleted != after->deleted)
                onDocumentMetadataChanged(id, before->relative_path, after->relative_path, after->deleted);
            if (!after->deleted) {
                if (m_path_resolution_pending && m_active_session->id == id)
                    materializeDocumentCheckpoint(*after);
                else
                    onRemoteDeltasApplied(id);
                if (m_active_session->failed) {
                    changed = false;
                    failure = m_warning_banner->text();
                }
            }
            if ((action == PathAction::KeepBoth || action == PathAction::ConfirmDeletion) && !prepareLocalSync()) {
                changed = false;
                failure = m_sync_error;
            }
            if (changed && preview_only && !m_path_resolution_pending && !m_editor->isReadOnlyWarning()
                && !m_editor->filePath().isEmpty()) {
                const QScopedValueRollback<bool> applying(m_is_applying_remote_update, true);
                if (!attachEditorDocument() || !persistEditorChanges()) {
                    changed = false;
                    failure = m_warning_banner->text();
                }
            }
        } catch (const std::exception &exception) {
            return fail(QString::fromUtf8(exception.what()));
        }
    } else {
        if (action == PathAction::Rename) {
            const auto current = m_change_queue.document(id);
            if (current && current->relative_path != before->relative_path)
                onDocumentMetadataChanged(id, before->relative_path, current->relative_path, current->deleted);
        }
        const auto pending = m_change_queue.pendingDocumentMoves();
        m_path_resolution_pending = !pending.isEmpty();
        for (const auto &move : pending) {
            if (move.local_id == m_active_session->id) {
                m_path_resolution_pending = true;
                m_editor->setReadOnly(true);
            }
        }
    }
    for (const auto &rewritten : rewritten_ids) onRemoteDeltasApplied(rewritten);
    if (resume && !m_path_resolution_pending) configureSync(url, token, vault, account, role, vaultName);
    if (!changed) return fail(failure.isEmpty() ? QStringLiteral("Cannot resolve this change") : failure);
    if (m_sync_error.isEmpty()) m_status_label->setText(QStringLiteral("Change saved. Sync will publish it."));
    return true;
}

void MainWindow::onActionRenameNote() {
    if (vaultWriteRestricted()) return;
    if (!m_vault.isOpen() || m_active_session->id.isEmpty()) {
        QMessageBox::information(this, QStringLiteral("Rename Note"), QStringLiteral("Open the note to rename first."));
        return;
    }
    const auto id = m_active_session->id;
    const auto generation = m_session_generation;
    QInputDialog dialog(this);
    dialog.setObjectName(QStringLiteral("renameNoteDialog"));
    dialog.setWindowTitle(QStringLiteral("Rename Note"));
    dialog.setLabelText(QStringLiteral("New path relative to this vault:"));
    dialog.setTextValue(m_vault.relativePath(m_editor->filePath()));
    if (dialog.exec() != QDialog::Accepted || generation != m_session_generation) return;
    QString error;
    if (!renameDocument(id, dialog.textValue().trimmed(), &error))
        QMessageBox::warning(this, QStringLiteral("Rename Note"), error);
}

void MainWindow::onActionResolveExternalMove() {
    if (vaultWriteRestricted()) return;
    if (!m_vault.isOpen()) return;
    const auto generation = m_session_generation;
    const auto records = m_change_queue.documents();
    if (!m_change_queue.lastError().isEmpty()) {
        onSyncFailed(m_change_queue.lastError());
        return;
    }
    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("resolveExternalMoveDialog"));
    dialog.setWindowTitle(QStringLiteral("Resolve External Change"));
    auto *layout = new QVBoxLayout(&dialog);
    layout->addWidget(new QLabel(QStringLiteral("Choose the missing note and the file you moved it to.\n"
        "Use Selected File applies that file's text to the note's history.\n"
        "Keep Both restores the missing note and keeps new files independent."), &dialog));
    auto *notes = new QComboBox(&dialog);
    notes->setObjectName(QStringLiteral("missingNoteCombo"));
    auto *files = new QComboBox(&dialog);
    files->setObjectName(QStringLiteral("externalFileCombo"));
    QSet<QString> missing;
    QStringList candidates;
    QString scan_error;
    if (!lotus_sync::SyncSession::externalMoveCandidates(m_change_queue, m_vault, &missing, &candidates, &scan_error)) {
        onSyncFailed(scan_error);
        return;
    }
    for (const auto &record : records) {
        if (missing.contains(record.local_id)) notes->addItem(record.relative_path, record.local_id);
    }
    files->addItems(candidates);
    if (notes->count() == 0) {
        QMessageBox::information(this, dialog.windowTitle(), QStringLiteral("No tracked notes are missing. To rename a conflict copy, open it and choose Rename Note."));
        return;
    }
    layout->addWidget(notes);
    layout->addWidget(files);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dialog);
    auto *use = buttons->addButton(QStringLiteral("Use Selected File"), QDialogButtonBox::AcceptRole);
    auto *both = buttons->addButton(QStringLiteral("Keep Both"), QDialogButtonBox::ActionRole);
    auto *remove = buttons->addButton(QStringLiteral("Confirm Deletion"), QDialogButtonBox::DestructiveRole);
    use->setEnabled(files->count() != 0);
    layout->addWidget(buttons);
    auto action = PathAction::Associate;
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(use, &QPushButton::clicked, &dialog, &QDialog::accept);
    connect(both, &QPushButton::clicked, &dialog, [&] { action = PathAction::KeepBoth; dialog.accept(); });
    connect(remove, &QPushButton::clicked, &dialog, [&] { action = PathAction::ConfirmDeletion; dialog.accept(); });
    if (dialog.exec() != QDialog::Accepted || generation != m_session_generation) return;
    QString error;
    if (!changeDocumentPath(notes->currentData().toString(), files->currentText(), action, &error))
        QMessageBox::warning(this, dialog.windowTitle(), error);
}

void MainWindow::onActionOpenVault() {
    QString dir = QFileDialog::getExistingDirectory(
        this,
        QStringLiteral("Select Vault Directory"),
        m_vault.isOpen() ? m_vault.rootPath() : QDir::homePath()
    );

    if (!dir.isEmpty()) {
        openVault(dir);
    }
}

void MainWindow::onActionSave() {
    if (m_editor->saveFile()) publishPending(m_active_session->id, true);
}

void MainWindow::onActionSearch() {
    showSidebar(1);
}

void MainWindow::onActionRebuildIndex() {
    if (!m_index_db.isOpen()) return;
    if (m_index_db.rebuildSearchIndex()) {
        refreshVaultSearch();
        QMessageBox::information(this, QStringLiteral("Search Index"), QStringLiteral("Search index rebuilt successfully."));
    } else {
        QMessageBox::warning(this, QStringLiteral("Search Index"), QStringLiteral("Failed to rebuild search index."));
    }
}

void MainWindow::onActionImportObsidian() {
    if (!m_vault.isOpen()) {
        QMessageBox::information(this, QStringLiteral("Import Obsidian Settings"), QStringLiteral("Please open a vault first."));
        return;
    }

    if (!core::ObsidianMigration::canMigrate(m_vault.rootPath())) {
        QMessageBox::information(this, QStringLiteral("Import Obsidian Settings"), QStringLiteral("No .obsidian configuration folder found in this vault."));
        return;
    }

    auto report = core::ObsidianMigration::migrate(m_vault.rootPath(), true);
    if (report.success) {
        QString msg = QStringLiteral("Obsidian settings imported successfully into .lotus/settings.json!\n\n"
                                     "• Preferences imported: %1\n"
                                     "• Hotkeys mapped: %2\n\n"
                                     "Original .obsidian files were preserved completely untouched.")
            .arg(report.preferences_imported)
            .arg(report.hotkeys_imported);
        QMessageBox::information(this, QStringLiteral("Import Obsidian Settings"), msg);
    } else {
        QString warn = report.warnings.join(QLatin1Char('\n'));
        QMessageBox::warning(this, QStringLiteral("Import Obsidian Settings"), QStringLiteral("Migration failed:\n") + warn);
    }
}

void MainWindow::onFileTreeClicked(const QModelIndex &index) {
    const auto source = index.model() == m_fs_proxy ? m_fs_proxy->mapToSource(index) : index;
    const auto path = m_fs_model->filePath(source);
    if (m_fs_model->isDir(source)) return;
    const auto prior = m_views;
    WorkspaceView *preview = nullptr;
    for (auto *view : prior) if (groupForView(view) == m_active_group && !view->pinned
        && !view->session->owner->document()->isModified() && !view->session->pending && !view->session->failed) preview = view;
    if (!openFile(path)) return;
    if (m_active_view && (!preview || preview != m_active_view)) {
        if (!prior.contains(m_active_view)) m_active_view->pinned = false;
        if (preview) closeView(preview, false);
    }
    refreshWorkspace();
}

void MainWindow::onEditorStatusChanged(const QString &message) {
    m_status_label->setText(message);
}

void MainWindow::onReadOnlyStateChanged(bool read_only, const QString &reason) {
    if (read_only) {
        m_warning_banner->setText(reason);
        m_warning_banner->setVisible(true);
    } else {
        m_warning_banner->setVisible(false);
    }
}

void MainWindow::onExternalConflictDetected(const QString &file_path) {
    QMessageBox::StandardButton ret = QMessageBox::warning(
        this,
        QStringLiteral("External Modification Conflict"),
        QStringLiteral("File '%1' was modified externally while you have unsaved edits.\n\nDo you want to reload the disk version (discarding your edits), or keep your edits and overwrite the disk version?").arg(QFileInfo(file_path).fileName()),
        QMessageBox::Apply | QMessageBox::Discard,
        QMessageBox::Apply
    );
    if (ret == QMessageBox::Discard) {
        m_editor->reloadFromDisk();
    } else {
        m_editor->saveFile();
    }
}

void MainWindow::onFileDeletedExternally(const QString &file_path) {
    m_warning_banner->setText(QStringLiteral("WARNING: File '%1' was deleted on disk! Save to recreate or close.").arg(QFileInfo(file_path).fileName()));
    m_warning_banner->setVisible(true);
}

void MainWindow::onCursorPositionChanged() {
    QTextCursor cursor = editor()->textCursor();
    if (m_active_view && m_active_view->mode == 3) cursor.setPosition(m_active_view->live->sourcePosition());
    int line = cursor.blockNumber() + 1;
    int col = cursor.positionInBlock() + 1;
    m_cursor_label->setText(QStringLiteral("%1 words · %2 characters    Ln %3, Col %4")
        .arg(editor()->toPlainText().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts).size())
        .arg(editor()->toPlainText().size()).arg(line).arg(col));
}

void MainWindow::onFileSaved(const QString &file_path) {
    if (!m_vault.isOpen() || !m_index_db.isOpen()) return;

    QString rel = m_vault.relativePath(file_path);
    QFileInfo fi(file_path);
    QString body = m_editor->toPlainText();
    QByteArray hash = QCryptographicHash::hash(m_editor->savedBytes(), QCryptographicHash::Sha256);
    const auto id = m_change_queue.getLocalDocumentId(rel);
    if (!m_change_queue.lastError().isEmpty()) {
        showPersistenceError(m_change_queue.lastError());
        return;
    }
    if (!id.isEmpty()) m_failed_checkpoint_projections.insert(id);
    if (!m_index_db.indexNote(rel, body, hash, m_editor->savedBytes().size(), fi.lastModified().toSecsSinceEpoch())) {
        showPersistenceError(QStringLiteral("Cannot update the search index for %1").arg(rel));
        return;
    }
    refreshVaultSearch();
    if (!id.isEmpty() && !m_change_queue.setDocumentFileHash(id, hash)) {
        showPersistenceError(m_change_queue.lastError());
        return;
    }
    m_failed_checkpoint_projections.remove(id);
    clearResolvedProjectionError();

    // Update backlinks count in status label
    auto backlinks = m_index_db.getBacklinks(rel);
    if (!backlinks.isEmpty()) {
        m_status_label->setText(m_editor->statusDescription() + QStringLiteral(" | %1 Backlink(s)").arg(backlinks.size()));
    }

}

void MainWindow::onActionTogglePreview() {
    if (!m_active_view) return;
    setViewMode(m_active_view, m_active_view->mode == 1 ? 2 : m_active_view->mode == 2 ? 0 : 1);
}

void MainWindow::onActionToggleGraph() {
    if (m_right_stack->currentIndex() == 0) {
        if (m_index_db.isOpen()) {
            m_graph_view->setGraphData(m_index_db.getGraphData());
        }
        m_right_stack->setCurrentIndex(1);
        m_status_label->setText(QStringLiteral("Interactive Graph View"));
    } else {
        m_right_stack->setCurrentIndex(0);
        if (m_editor) {
            m_status_label->setText(m_editor->statusDescription());
        }
    }
}

void MainWindow::onGraphNodeClicked(const QString &node_id) {
    m_right_stack->setCurrentIndex(0);
    if (!m_vault.isOpen()) return;

    QString file_path = m_vault.absolutePath(node_id);
    if (QFile::exists(file_path)) {
        openFile(file_path);
    } else {
        QString target = node_id;
        if (!target.endsWith(QStringLiteral(".md")) && !target.endsWith(QStringLiteral(".markdown"))) {
            target += QStringLiteral(".md");
        }
        QDirIterator it(m_vault.rootPath(), QStringList{target}, QDir::Files, QDirIterator::Subdirectories);
        if (it.hasNext()) {
            openFile(it.next());
        }
    }
}

void MainWindow::onActionCommandPalette() {
    CommandPalette palette(PaletteItem::Kind::Command, this);
    QList<PaletteItem> items;

    for (auto *action : menuBar()->findChildren<QAction *>()) {
        if (action->isSeparator() || action->menu() || action->text().isEmpty() || !action->isEnabled()
            || !action->isVisible() || (!m_active_view && action->property("requiresNote").toBool())
            || action->objectName() == QStringLiteral("commandPaletteAction")) continue;
        const QPointer<QAction> target(action);
        items.append(PaletteItem{PaletteItem::Kind::Command, action->objectName(), action->iconText(),
            action->shortcut().toString(QKeySequence::NativeText), [target] {
                if (target && target->isEnabled()) target->trigger();
            }});
    }

    // Commands registered by plugins
    for (const auto &p_cmd : m_plugin_manager.registeredCommands()) {
        items.append(PaletteItem{
            PaletteItem::Kind::Command,
            p_cmd.command_id,
            p_cmd.title,
            QStringLiteral("Plugin: %1").arg(p_cmd.plugin_id),
            p_cmd.callback
        });
    }

    std::stable_sort(items.begin(), items.end(), [](const PaletteItem &a, const PaletteItem &b) {
        return a.title.compare(b.title, Qt::CaseInsensitive) < 0;
    });
    palette.setItems(items);
    if (palette.exec() == QDialog::Accepted)
        if (const auto *item = palette.selectedItem(); item && item->action) item->action();
}

void MainWindow::populateNotePicker(CommandPalette &palette, const QStringList &available) {
    auto paths = available;
    paths.sort(Qt::CaseInsensitive);
    QSet<QString> remaining(paths.cbegin(), paths.cend());
    QList<PaletteItem> items;
    items.reserve(remaining.size());
    const auto add = [&](const QString &relative, bool recent) {
        if (!remaining.remove(relative)) return;
        const QFileInfo file(relative);
        const auto folder = file.path();
        items.append(PaletteItem{PaletteItem::Kind::Note, relative, file.completeBaseName(),
            folder == QStringLiteral(".") ? QString() : folder, nullptr, recent});
    };
    for (const auto &id : std::as_const(m_recent_note_ids)) {
        const auto note = m_change_queue.document(id);
        if (note && !note->deleted) add(note->relative_path, true);
    }
    for (const auto &path : std::as_const(paths)) add(path, false);

    palette.setItems(items);
}

void MainWindow::onActionQuickSwitcher() {
    if (!m_vault.isOpen()) return;
    const auto root = m_vault.rootPath();
    CommandPalette palette(PaletteItem::Kind::Note, this);
    populateNotePicker(palette, m_vault.scanMarkdownFiles());
    if (palette.exec() != QDialog::Accepted || m_vault.rootPath() != root) return;
    const auto choice = palette.activation();
    if (choice == CommandPalette::Activation::Create) {
        createNoteWithName(palette.query());
        return;
    }
    const auto *selected = palette.selectedItem();
    if (!selected) return;
    const auto filePath = m_vault.absolutePath(selected->id);
    if (choice == CommandPalette::Activation::OpenRight) {
        auto *previous = m_active_group;
        auto *group = splitGroup(Qt::Horizontal);
        if (!group) return;
        m_active_group = group;
        if (!openFile(filePath)) {
            closeGroup(group);
            m_active_group = previous;
        }
    } else {
        openNoteView(filePath, choice == CommandPalette::Activation::NewTab);
    }
}

void MainWindow::insertEditorLink(WorkspaceView *view, int revision, qsizetype begin, qsizetype end, bool external) {
    if (!view || m_active_view != view || !m_vault.isOpen() || view->editor->isReadOnly() ||
        view->editor->document()->revision() != revision) return;
    const auto markdown = view->editor->toPlainText();
    if (begin < 0 || end < begin || end > markdown.size()) return;
    const auto original = markdown.mid(begin, end - begin);
    if (original.contains(u'\n')) {
        statusBar()->showMessage(tr("Select text on one line to add a link."), 4000);
        return;
    }
    auto label = original.trimmed();
    const auto first = label.isEmpty() ? original.size() : original.indexOf(label);
    const auto suffix = label.isEmpty() ? QString{} : original.mid(first + label.size());
    const QPointer<QWidget> page(view->page);
    const auto mode = view->mode;
    QString link;
    if (external) {
        bool accepted = false;
        const auto value = QInputDialog::getText(this, tr("Add external link"), tr("Address"),
            QLineEdit::Normal, {}, &accepted).trimmed();
        if (!accepted) return;
        const QUrl url(value, QUrl::StrictMode);
        const bool web = (url.scheme() == u"http" || url.scheme() == u"https") && !url.host().isEmpty();
        const bool mail = url.scheme() == u"mailto" && !url.path().isEmpty();
        if (!url.isValid() || (!web && !mail)) {
            statusBar()->showMessage(tr("Enter an HTTP, HTTPS or mailto address."), 4000);
            return;
        }
        if (label.isEmpty()) label = web ? url.host() : url.path();
        for (const auto ch : {u'\\', u'[', u']'}) label.replace(ch, QString(u'\\') + ch);
        link = u'[' + label + QStringLiteral("](<") + QString::fromUtf8(url.toEncoded()) + QStringLiteral(">)");
    } else {
        const auto paths = m_vault.scanMarkdownFiles();
        CommandPalette palette(PaletteItem::Kind::Note, this);
        palette.setNoteLinkMode();
        populateNotePicker(palette, paths);
        if (palette.exec() != QDialog::Accepted || !page || view != m_active_view || view->mode != mode) return;
        const auto *selected = palette.selectedItem();
        if (!selected) return;
        const indexer::LinkCompletion context{indexer::LinkCompletionKind::Target, begin, end - begin,
                                             {}, {}, true, false, false, false};
        const auto target = indexer::MarkdownParser::completeLink(context, selected->id,
            m_vault.relativePath(view->editor->filePath()), paths);
        if (target.isEmpty()) return;
        for (const auto ch : {u'\\', u'[', u']', u'|', u'#'}) label.replace(ch, QString(u'\\') + ch);
        link = QStringLiteral("[[") + target + (label.isEmpty() ? QString{} : u'|' + label) + QStringLiteral("]]");
    }
    if (!page || view != m_active_view || view->mode != mode) return;
    const auto replacement = original.left(first) + link + suffix;
    applyMarkdownEdit(view, revision, {{{begin, end - begin, replacement}}, begin + replacement.size()});
}

void MainWindow::onActionLoadPlugin() {
    QString filter = QStringLiteral("Shared Libraries (*.so *.dylib *.dll);;All Files (*)");
    QString path = QFileDialog::getOpenFileName(
        this,
        QStringLiteral("Select Extension Library (.so)"),
        m_vault.isOpen() ? m_vault.rootPath() : QDir::homePath(),
        filter
    );

    if (path.isEmpty()) return;

    QString error_msg;
    bool ok = m_plugin_manager.loadPlugin(path, &error_msg);
    if (ok) {
        auto plugins = m_plugin_manager.loadedPlugins();
        const auto &meta = plugins.last();
        QString msg = QStringLiteral("Plugin '%1' (v%2) by %3 loaded successfully.\n\nDescription: %4")
            .arg(meta.name, meta.version, meta.author, meta.description);
        QMessageBox::information(this, QStringLiteral("Plugin Loaded"), msg);
    } else {
        QMessageBox::warning(this, QStringLiteral("Plugin Load Failed"), QStringLiteral("Could not load extension:\n") + error_msg);
    }
}

void MainWindow::showPersistenceError(const QString &message) {
    m_active_session->failed = true;
    m_active_session->warning = QStringLiteral("Changes are still in the editor: %1 Save to retry.").arg(message);
    refreshDocumentViews(m_active_session);
    m_warning_banner->setText(QStringLiteral("Changes are still in the editor: %1 Save to retry.").arg(message));
    m_warning_banner->setVisible(true);
    m_status_label->setText(QStringLiteral("Local save failed: ") + message);
}

void MainWindow::showProjectionError(const QString &message) {
    m_projection_error = message;
    if (m_active_session->failed) return;
    m_warning_banner->setText(QStringLiteral("File recovery failed: %1 Sync to retry.").arg(message));
    m_warning_banner->setVisible(true);
    m_status_label->setText(QStringLiteral("File recovery failed: ") + message);
}

void MainWindow::clearResolvedProjectionError() {
    if (!m_failed_checkpoint_projections.isEmpty() || !m_failed_index_removals.isEmpty()
        || m_projection_error.isEmpty()) return;
    m_projection_error.clear();
    if (!m_active_session->failed && !m_editor->isReadOnlyWarning()) m_warning_banner->setVisible(false);
}

bool MainWindow::recoverPendingPathChanges(QString *error) {
    if (!m_path_resolution_pending) return true;
    if (!lotus_sync::SyncSession::recoverLocalMetadata(m_change_queue, m_vault, error)) return false;
    m_path_resolution_pending = false;
    if (m_active_session->id.isEmpty()) return true;
    const auto record = m_change_queue.document(m_active_session->id);
    if (!m_change_queue.lastError().isEmpty() || !record) {
        if (error) *error = QStringLiteral("Cannot load the recovered note: ") + m_change_queue.lastError();
        return false;
    }
    if (!m_editor->isReadOnlyWarning()) m_editor->setReadOnly(false);
    const auto previous = m_vault.relativePath(m_editor->filePath());
    if (previous != record->relative_path)
        onDocumentMetadataChanged(record->local_id, previous, record->relative_path, record->deleted);
    return true;
}

bool MainWindow::persistEditorChanges() {
    if (vaultWriteRestricted()) return true;
    QString recovery_error;
    if (!recoverPendingPathChanges(&recovery_error)) {
        showPersistenceError(recovery_error);
        return false;
    }
    if (m_editor->filePath().isEmpty() || m_editor->isReadOnlyWarning()) return !m_active_session->pending;
    if (!m_active_session->replica || m_active_session->id.isEmpty()) {
        if (!attachEditorDocument()) return false;
    }
    auto shared = m_open_docs.value(m_editor->filePath());
    if (!shared) return false;
    try {
        if (m_active_session->pending) {
            const auto metadata = m_change_queue.document(m_active_session->id);
            if (!m_change_queue.lastError().isEmpty()) {
                showPersistenceError(m_change_queue.lastError());
                return false;
            }
            if (metadata && metadata->deleted) {
                const QFileInfo info(metadata->relative_path);
                const auto relative = QDir::cleanPath(QDir(info.path()).filePath(info.completeBaseName()
                    + QStringLiteral(" (conflict %1).md").arg(m_active_session->id)));
                QString destination;
                QString error;
                if (!m_vault.resolvePath(relative, &destination, &error)) {
                    showPersistenceError(error);
                    return false;
                }
                if (QFileInfo::exists(destination)
                    || !m_change_queue.republishDocument(m_active_session->id, relative)) {
                    showPersistenceError(QStringLiteral("Cannot preserve edits after remote deletion: ")
                        + m_change_queue.lastError());
                    return false;
                }
                m_open_docs.remove(m_editor->filePath());
                m_open_docs.insert(destination, shared);
                m_editor->setFilePath(destination);
                m_editor->document()->setModified(true);
            }
            if (!m_change_queue.ensureLocalDocument(m_vault.relativePath(m_editor->filePath()),
                                                    m_active_session->id, m_local_vault_id)) {
                showPersistenceError(m_change_queue.lastError());
                m_editor->document()->setModified(true);
                return false;
            }
            const auto delta = m_active_session->replica->encodeUpdate(shared->stateVector());
            const QByteArray bytes(reinterpret_cast<const char *>(delta.data()), delta.size());
            lotus_sync::SyncEngine engine(m_change_queue, {});
            QString error;
            const QString vault = m_server_vault_id.isEmpty() ? m_local_vault_id : m_server_vault_id;
            if (!engine.persistLocalUpdate(vault, m_active_session->id, *shared, bytes,
                                           m_active_session->replica->clientId(), &error)) {
                showPersistenceError(error);
                m_editor->document()->setModified(true);
                return false;
            }
            m_active_session->pending = false;
            if (m_sync_worker) m_sync_worker->protectDocument(m_active_session->id, false);
            publishPending(m_active_session->id, false);
        }
        // The shared replica can gain a remote update while SQLite is committing.
        // Merge into the editor replica before rendering so its local edits remain present.
        mergeEditorReplica(shared->encodeUpdate());
        if (m_active_session->failed) {
            if (m_sync_worker) m_sync_worker->registerDocument(m_active_session->id, shared);
            m_active_session->failed = false;
            m_active_session->warning.clear();
            m_warning_banner->setVisible(false);
            if (!m_projection_error.isEmpty()) showProjectionError(m_projection_error);
            m_status_label->setText(QStringLiteral("Local changes saved."));
        }
        return true;
    } catch (const std::exception &error) {
        showPersistenceError(QString::fromUtf8(error.what()));
        return false;
    }
}

void MainWindow::mergeEditorReplica(const std::vector<uint8_t> &update) {
    auto &replica = *m_active_session->replica;
    struct Selection {
        WorkspaceView *view;
        bool live;
        std::vector<uint8_t> anchor, head;
    };
    std::vector<Selection> selections;
    const auto before = m_editor->toPlainText();
    if (QString::fromStdString(replica.getText()) == before) {
        const auto track = [&](WorkspaceView *view, bool live, int anchor, int head) {
            try {
                selections.push_back({view, live, replica.createTextAnchor(anchor, anchor > head),
                                      replica.createTextAnchor(head, head > anchor)});
            } catch (const std::exception &) {
                // A transient input position outside Unicode boundaries cannot be anchored.
            }
        };
        for (auto *view : m_views) if (view->session == m_active_session) {
            const auto cursor = view->editor->textCursor();
            track(view, false, cursor.anchor(), cursor.position());
            track(view, true, view->live->sourceAnchor(), view->live->sourcePosition());
        }
    }
    replica.applyUpdate(update);
    const auto text = QString::fromStdString(replica.getText());
    if (before == text) return;
    const QScopedValueRollback applying(m_is_applying_remote_update, true);
    m_editor->applySynchronizedText(text);
    for (const auto &selection : selections) {
        const auto anchor = replica.resolveTextAnchor(selection.anchor);
        const auto head = replica.resolveTextAnchor(selection.head);
        if (!anchor || !head) continue;
        if (selection.live) selection.view->live->setSourceSelection(*anchor, *head);
        else {
            auto *editor = selection.view->editor;
            const auto vertical = editor->verticalScrollBar()->value();
            const auto horizontal = editor->horizontalScrollBar()->value();
            auto cursor = editor->textCursor();
            cursor.setPosition(*anchor);
            cursor.setPosition(*head, QTextCursor::KeepAnchor);
            editor->setTextCursor(cursor);
            editor->verticalScrollBar()->setValue(vertical);
            editor->horizontalScrollBar()->setValue(horizontal);
        }
    }
}

void MainWindow::onEditorContentsChanged(int position, int removed, int added) {
    if (vaultWriteRestricted()) return;
    if (m_is_applying_remote_update || m_editor->signalsBlocked() || !m_active_session->replica
        || m_editor->isReadOnlyWarning() || (removed == 0 && added == 0)) return;
    try {
        if (m_sync_worker) m_sync_worker->protectDocument(m_active_session->id, true);
        const QString text = m_editor->toPlainText();
        const auto previous_length = m_active_session->replica->getTextLength();
        if (position < 0 || static_cast<uint32_t>(position) > previous_length || position > text.size()) {
            throw std::runtime_error("Editor change is outside the known CRDT text");
        }
        // QTextDocument resets may include its final paragraph sentinel, absent from Yrs text.
        const auto count = std::min(static_cast<uint32_t>(removed), previous_length - position);
        const auto inserted = text.mid(position, std::min(qsizetype(added), text.size() - position)).toStdString();
        m_active_session->replica->applyLocalEdit(static_cast<uint32_t>(position), count, inserted);
        m_active_session->local_edits = true;
        m_active_session->pending = true;
        scheduleAutosave(m_active_session);
    } catch (const std::exception &error) {
        showPersistenceError(QString::fromUtf8(error.what()));
    }
}

void MainWindow::runEditorUndo(const std::shared_ptr<DocumentSession> &session, bool redo) {
    if (!session->replica || session->owner->isReadOnly()) return;
    DocumentScope scope(*this, session);
    try {
        if (!(redo ? session->replica->redoLocal() : session->replica->undoLocal())) return;
        if (m_sync_worker) m_sync_worker->protectDocument(session->id, true);
        session->local_edits = true;
        session->pending = true;
        scheduleAutosave(session);
        session->owner->applySynchronizedText(QString::fromStdString(session->replica->getText()));
        persistEditorChanges();
        refreshDocumentViews(session);
        queuePresence();
    } catch (const std::exception &error) {
        showPersistenceError(QString::fromUtf8(error.what()));
    }
}

void MainWindow::onEditorTextChanged() {
    if (vaultWriteRestricted()) { updatePreview(); return; }
    if (!m_is_applying_remote_update && !m_editor->filePath().isEmpty() && !m_editor->isReadOnlyWarning()) {
        try {
            if (!m_active_session->replica && !attachEditorDocument()) {
                updatePreview();
                return;
            }
            if (m_active_session->replica->getText() != m_editor->toPlainText().toStdString()) {
                if (m_sync_worker) m_sync_worker->protectDocument(m_active_session->id, true);
                (void)m_active_session->replica->replaceText(m_editor->toPlainText().toStdString(), "default", true);
                m_active_session->local_edits = m_active_session->local_edits || m_editor->document()->isModified();
                m_active_session->pending = true;
                scheduleAutosave(m_active_session);
            }
            if (m_active_session->pending) persistEditorChanges();
        } catch (const std::exception &error) {
            showPersistenceError(QString::fromUtf8(error.what()));
        }
    }
    updatePreview();
}

bool MainWindow::openSourceLinkAt(int position) {
    if (!m_active_view) return false;
    const auto links = indexer::MarkdownParser::inlineLinks(m_active_view->session->owner->toPlainText());
    for (const auto &link : links) {
        if (position < link.position || position >= link.position + link.length) continue;
        onPreviewLinkClicked(core::MarkdownRenderer::linkUrl(link));
        return true;
    }
    return false;
}

void MainWindow::navigateNoteAnchor(const QString &fragment, bool wikilink) {
    if (!m_active_view || fragment.isEmpty()) return;
    auto *view = m_active_view;
    bool ambiguous = false;
    const auto position = indexer::MarkdownParser::resolveNoteAnchor(
        view->session->owner->toPlainText(), fragment, wikilink, &ambiguous);
    if (!position) {
        statusBar()->showMessage(ambiguous ? tr("Ambiguous heading or block: %1").arg(fragment)
                                          : tr("Heading or block not found: %1").arg(fragment), 5000);
        return;
    }
    navigateNoteOffset(*position);
}

void MainWindow::navigateNoteOffset(qsizetype position) {
    if (!m_active_view || position < 0 ||
        position >= m_active_view->editor->document()->characterCount()) return;
    auto *view = m_active_view;
    statusBar()->clearMessage();
    focusView(view);
    if (view->mode < 2) {
        auto cursor = view->editor->textCursor();
        cursor.setPosition(position);
        view->editor->setTextCursor(cursor);
        view->editor->centerCursor();
    }
    if (view->mode == 1 || view->mode == 2) {
        auto cursor = view->preview->textCursor();
        cursor.setPosition(view->readingMap.documentPosition(position));
        view->preview->setTextCursor(cursor);
        view->preview->ensureCursorVisible();
    }
    if (view->mode == 3) {
        view->live->setSourceSelection(position, position);
        view->live->ensureCursorVisible();
    }
}

void MainWindow::onPreviewLinkClicked(const QUrl &url) {
    if (url.scheme() == u"lotus-footnote") {
        bool valid = false;
        const auto offset = url.path().mid(1).toLongLong(&valid);
        if (!valid || offset < 0 || !m_active_view) return;
        const auto note = QUrlQuery(url).queryItemValue(QStringLiteral("note"), QUrl::FullyDecoded);
        if (!note.isEmpty() && note != m_vault.relativePath(m_active_view->editor->filePath())) {
            QString absolute;
            const auto suffix = QFileInfo(note).suffix().toLower();
            if ((suffix != u"md" && suffix != u"markdown") || !m_vault.resolvePath(note, &absolute) || !openFile(absolute)) return;
        }
        navigateNoteOffset(offset);
        return;
    }
    if (url.scheme() == QStringLiteral("lotus-note") || url.isRelative() || url.isLocalFile()) {
        const bool wiki = url.scheme() == QStringLiteral("lotus-note");
        const bool file_url = url.isLocalFile();
        const auto source = m_vault.relativePath(m_editor->filePath());
        const auto openNote = [&](const QString &path) {
            if (path.isEmpty()) return;
            if (!m_active_view || path != source || !url.hasFragment()) {
                if (!openFile(m_vault.absolutePath(path))) return;
            }
            navigateNoteAnchor(url.fragment(QUrl::FullyDecoded), wiki);
        };
        QString target = file_url ? m_vault.relativePath(url.toLocalFile())
            : wiki ? QUrl::fromPercentEncoding(url.host(QUrl::FullyEncoded).toUtf8()) : QString();
        if (file_url && target.isEmpty()) { onSyncFailed(QStringLiteral("Local links must stay inside the current vault")); return; }
        if (target.isEmpty() && !file_url) {
            target = wiki ? QUrl::fromPercentEncoding(url.path(QUrl::FullyEncoded).toUtf8()) : url.path(QUrl::FullyEncoded);
            if (wiki && target.startsWith(QLatin1Char('/'))) target = target.mid(1);
        }
        const auto attachment = wiki || file_url ? target : QUrl::fromPercentEncoding(target.toUtf8());
        const auto extension = QFileInfo(attachment).suffix().toLower();
        if (file_url && (extension == QStringLiteral("md") || extension == QStringLiteral("markdown"))) {
            openNote(target);
            return;
        }
        if (target.isEmpty() && url.hasFragment()) {
            openNote(source);
            return;
        }
        if (!file_url) {
            auto noteTarget = target;
            if (wiki) {
                noteTarget.replace(QStringLiteral("\\"), QStringLiteral("\\\\"));
                noteTarget.replace(QStringLiteral("#"), QStringLiteral("\\#"));
            }
            QString path;
            try {
                path = indexer::MarkdownParser::resolveNoteLink(noteTarget, source, m_vault.scanMarkdownFiles(), wiki);
            } catch (const std::exception &error) {
                onSyncFailed(QString::fromUtf8(error.what()));
                return;
            }
            if (!path.isEmpty()) {
                openNote(path);
                return;
            }
        }
        auto attachment_path = wiki || file_url ? attachment : QDir::cleanPath(QDir(QFileInfo(source).path()).filePath(attachment));
        if (wiki && attachment_path.startsWith('/')) attachment_path.remove(0, 1);
        const bool file_without_extension = extension.isEmpty() && QFileInfo::exists(m_vault.absolutePath(attachment_path));
        if ((!extension.isEmpty() || file_url || file_without_extension) && extension != QStringLiteral("md") && extension != QStringLiteral("markdown")) {
            auto relative = attachment_path;
            if (wiki && relative.startsWith('/')) relative.remove(0, 1);
            QString absolute, error;
            bool exists = false;
            if (!m_vault.resolvePath(relative, &absolute, &error) || !m_vault.fileExists(relative, &exists, &error) || !exists) {
                onSyncFailed(error.isEmpty() ? QStringLiteral("Attachment is not available locally; press F5 to sync") : error);
                return;
            }
            const QStringList documents{"pdf", "png", "jpg", "jpeg", "gif", "webp", "bmp", "txt", "csv", "json", "wav", "mp3", "mp4", "webm"};
            QDesktopServices::openUrl(QUrl::fromLocalFile(documents.contains(extension) ? absolute : QFileInfo(absolute).absolutePath()));
            return;
        }
        statusBar()->showMessage(tr("Target note not found or ambiguous: %1").arg(target), 5000);
    } else if (url.scheme() == QStringLiteral("http") || url.scheme() == QStringLiteral("https") || url.scheme() == QStringLiteral("mailto")) {
        QDesktopServices::openUrl(url);
    } else onSyncFailed(QStringLiteral("Unsupported link scheme"));
}

void MainWindow::updatePreview() {
    if (m_active_session) refreshDocumentViews(m_active_session);
}

void MainWindow::loadSyncConfig() {
    if (!m_vault.isOpen()) return;
    QByteArray bytes;
    QString error;
    if (!core::AtomicFile::readMetadata(m_vault.rootPath() + QStringLiteral("/.lotus/sync_config.json"), &bytes, &error)) {
        onSyncFailed(QStringLiteral("Cannot read sync settings: ") + error);
        return;
    }
    const auto object = QJsonDocument::fromJson(bytes).object();
    const QUrl url(object[QStringLiteral("server_url")].toString());
    const QString vault = object[QStringLiteral("server_vault_id")].toString();
    if (!url.isValid() || url.isEmpty() || vault.isEmpty()) return;
    m_server_url = url;
    m_server_vault_id = vault;
    const auto account = object.value("account_id").toString();
    m_account_id = QUuid(account).isNull() ? QString{} : account;
    m_server_role = object.value("role").toString();
    m_server_vault_name = object.value("vault_name").toString();
    m_access_revoked = object.value("access_revoked").toBool();
    for (const auto &session : m_sessions) session->owner->setVaultReadOnly(vaultWriteRestricted());
    refreshSharingActions();
    if (object.contains("auth_token")) saveSyncConfig();
    if (m_access_revoked) {
        onSyncFailed(tr("Access was removed. Sign in to connect again if access has been restored."));
        return;
    }
    if (m_account_id.isEmpty() || !lotus_sync::sharingOrigin(url) || sharesPersonalStorage()) {
        onSyncFailed(tr("Sign in once to reconnect this vault."));
        return;
    }

    const quint64 generation = m_session_generation;
    const QPointer<MainWindow> receiver(this);
    m_credentials_thread = QThread::create([receiver, generation, url, vault, account] {
        const auto token = lotus_sync::CredentialStore::load(url.toString(), vault, account);
        lotus_sync::HttpSyncTransport::VaultAccess vaultAccess;
        bool removed = false;
        if (!token.isEmpty() && !QThread::currentThread()->isInterruptionRequested()) {
            lotus_sync::HttpSyncTransport http(url);
            const auto access = http.listVaults(token);
            for (const auto &item : access.vaults) if (item.id == vault) { vaultAccess = item; break; }
            removed = access.error.isEmpty() && vaultAccess.id.isEmpty();
        }
        if (!receiver || QThread::currentThread()->isInterruptionRequested()) return;
        QMetaObject::invokeMethod(receiver, [receiver, generation, url, vault, token, account, vaultAccess, removed] {
            if (!receiver || receiver->m_session_generation != generation) return;
            if (removed) receiver->handleAccessRemoved();
            else if (!vaultAccess.id.isEmpty()) {
                if (receiver->configureSync(url, token, vault, account, vaultAccess.role, vaultAccess.name))
                    receiver->triggerSync();
            } else receiver->onSyncFailed(tr("Sign in to resume sync when the server is available."));
        }, Qt::QueuedConnection);
    });
    m_credentials_thread->start();
}

void MainWindow::checkVaultMembership() {
    if (m_access_revoked || !m_sync_transport || m_auth_token.isEmpty() || m_server_vault_id.isEmpty()) return;
    if (m_credentials_thread) {
        if (m_credentials_thread->isRunning()) return;
        delete m_credentials_thread;
    }
    const QPointer<MainWindow> receiver(this);
    const auto generation = m_session_generation;
    const auto transport = m_sync_transport;
    const auto token = m_auth_token;
    const auto vault = m_server_vault_id;
    m_credentials_thread = QThread::create([receiver, generation, transport, token, vault] {
        const auto access = transport->listVaults(token);
        if (!receiver || QThread::currentThread()->isInterruptionRequested() || !access.error.isEmpty()) return;
        if (std::any_of(access.vaults.cbegin(), access.vaults.cend(), [&vault](const auto &item) { return item.id == vault; }))
            return;
        QMetaObject::invokeMethod(receiver, [receiver, generation] {
            if (receiver && receiver->m_session_generation == generation) receiver->handleAccessRemoved();
        }, Qt::QueuedConnection);
    });
    m_credentials_thread->start();
}

void MainWindow::handleAccessRemoved() {
    if (m_access_revoked || !m_vault.isOpen() || m_server_vault_id.isEmpty()) return;

    const auto url = m_server_url;
    const auto vault = m_server_vault_id;
    const auto account = m_account_id;
    const auto role = m_server_role;
    const auto name = m_server_vault_name.isEmpty() ? m_vault.name() : m_server_vault_name;

    m_access_revoked = true;
    m_removal_in_progress = true;
    stopSyncSession();
    m_server_url = url;
    m_server_vault_id = vault;
    m_account_id = account;
    m_server_role = role;
    m_server_vault_name = name;
    const auto generation = m_session_generation;
    for (const auto &session : m_sessions) {
        stopAutosave(session);
        session->owner->setVaultReadOnly(true);
        refreshDocumentViews(session);
    }
    refreshSharingActions();
    saveSyncConfig();
    if (auto *action = findChild<QAction *>("closeRemovedVaultAction")) action->setVisible(true);

    QMessageBox notice(QMessageBox::Information, tr("Access removed"),
        tr("Your access to “%1” was removed. Select OK to close this shared vault.").arg(name),
        QMessageBox::Ok, this);
    notice.setTextFormat(Qt::PlainText);
    notice.setWindowModality(Qt::WindowModal);
    notice.setObjectName(QStringLiteral("vaultAccessRemovedDialog"));
    if (notice.exec() == QMessageBox::Ok && generation == m_session_generation) closeRemovedVault();
}

bool MainWindow::saveRemovedVaultEdits(const QString &directory, QString *error) {
    for (const auto &session : m_sessions) {
        const auto *owner = session->owner;
        if (!owner->document()->isModified() && !session->local_edits && !session->pending) continue;
        const auto relative = m_vault.relativePath(owner->filePath());
        if (relative.isEmpty()) {
            *error = tr("Could not resolve the path of an unsaved note.");
            return false;
        }
        const auto text = core::BytePreservation::serializeEdited(owner->toPlainText(), owner->encodingInfo());
        const auto result = core::AtomicFile::writeAtomic(QDir(directory).filePath(relative), text);
        if (!result.success) {
            *error = result.error_message;
            return false;
        }
    }
    return true;
}

bool MainWindow::closeRemovedVault() {
    if (!m_removal_in_progress || m_saving_removed_vault) return false;
    const QScopedValueRollback saving(m_saving_removed_vault, true);
    const bool dirty = std::any_of(m_sessions.cbegin(), m_sessions.cend(), [](const auto &session) {
        return session->local_edits || session->pending || session->owner->document()->isModified();
    });
    QString directory;
    if (dirty) {
        const auto folder = QStringLiteral("Access removed %1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        directory = QDir(m_vault.rootPath()).filePath(QStringLiteral(".lotus/recovery/") + folder);
        QString error;
        if (!saveRemovedVaultEdits(directory, &error)) {
            QMessageBox failed(QMessageBox::Warning, tr("Save recovered edits"),
                tr("Could not save the recovery copies. The vault is still open for recovery.\n%1").arg(error),
                QMessageBox::NoButton, this);
            failed.setTextFormat(Qt::PlainText);
            failed.setWindowModality(Qt::WindowModal);
            failed.setObjectName(QStringLiteral("revokedVaultRecoveryDialog"));
            auto *save = failed.addButton(tr("Save copies elsewhere…"), QMessageBox::ActionRole);
            failed.addButton(tr("Keep open"), QMessageBox::RejectRole);
            failed.exec();
            if (failed.clickedButton() != save) return false;
            const auto selected = QFileDialog::getExistingDirectory(this, tr("Save recovered edits outside the shared vault"));
            if (selected.isEmpty()) return false;
            const auto target = QFileInfo(selected).canonicalFilePath();
            if (target.isEmpty() || target == m_vault.rootPath() || target.startsWith(m_vault.rootPath() + u'/')) {
                onSyncFailed(tr("Choose a folder outside the shared vault."));
                return false;
            }
            directory = QDir(target).filePath(folder);
            if (!saveRemovedVaultEdits(directory, &error)) {
                onSyncFailed(tr("Could not save recovered edits: %1").arg(error));
                return false;
            }
        }
    }
    if (!saveSyncConfig()) {
        onSyncFailed(directory.isEmpty() ? tr("Could not save the access state. Retry closing the vault.") :
                     tr("Edits recovered in %1. Could not save the access state. Retry closing the vault.").arg(directory));
        return false;
    }
    saveWorkspace();
    resetVault();
    m_status_label->setText(directory.isEmpty() ? tr("Shared vault closed. Access was removed.") :
                            tr("Shared vault closed. Edits recovered in %1.").arg(directory));
    return true;
}

bool MainWindow::saveSyncConfig() {
    if (!m_vault.isOpen()) return false;
    const QJsonObject object{{"server_url", m_server_url.toString()}, {"server_vault_id", m_server_vault_id},
                             {"account_id", m_account_id}, {"role", m_server_role},
                             {"vault_name", m_server_vault_name}, {"access_revoked", m_access_revoked}};
    const auto result = core::AtomicFile::writeAtomic(
        m_vault.rootPath() + QStringLiteral("/.lotus/sync_config.json"), QJsonDocument(object).toJson());
    if (!result.success) onSyncFailed(QStringLiteral("Cannot save sync settings: ") + result.error_message);
    return result.success;
}

bool MainWindow::configureSync(const QUrl &server_url, const QString &auth_token, const QString &server_vault_id,
                               const QString &account, const QString &role, const QString &vault_name) {
    // Callers reconnecting the current vault may pass aliases of the active binding.
    const auto url = server_url;
    const auto token = auth_token;
    const auto vault = server_vault_id;
    const auto id = account;
    const auto effective = role.isEmpty() ? QStringLiteral("owner") : role;
    const auto name = vault_name;
    if (m_removal_in_progress) {
        onSyncFailed(tr("Close the removed vault to recover its edits before connecting again."));
        return false;
    }
    if (sharesPersonalStorage()) {
        onSyncFailed(tr("The folder overlaps local personal copies and cannot be linked to a remote vault."));
        return false;
    }
    if (!m_vault.isOpen() || token.isEmpty() || vault.isEmpty() ||
        (effective != u"owner" && effective != u"editor" && effective != u"viewer")) return false;
    if (!id.isEmpty()) {
        const auto origin = lotus_sync::sharingOrigin(url);
        QString error;
        if (!origin || !m_change_queue.bindRemoteVault(origin->toString(QUrl::FullyEncoded), vault, &error)) {
            onSyncFailed(error.isEmpty() ? tr("Cannot bind this local folder to the selected remote vault.") : error);
            return false;
        }
    }
    const bool wasRestricted = vaultWriteRestricted();
    stopSyncSession();
    m_access_revoked = false;
    m_server_url = url;
    m_auth_token = token;
    m_server_vault_id = vault;
    m_account_id = id;
    m_server_role = effective;
    m_server_vault_name = name;
    for (const auto &session : m_sessions) {
        if (wasRestricted || viewerVault()) session->owner->setVaultReadOnly(viewerVault());
        refreshDocumentViews(session);
    }
    refreshSharingActions();
    if (!saveSyncConfig() || !prepareLocalSync()) {
        m_auth_token.clear();
        refreshSharingActions();
        return false;
    }

    m_sync_transport = std::make_shared<lotus_sync::HttpSyncTransport>(url);
    m_sync_worker = std::make_unique<lotus_sync::SyncWorker>(m_change_queue.databasePath(), m_sync_transport, this);
    m_sync_worker->setAuthToken(token);
    m_sync_worker->configureVault(m_vault.rootPath(), vault, viewerVault());
    m_sync_worker->requireLocalPreparation();
    const quint64 generation = m_session_generation;
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::localPreparationRequested, this, [this, generation] {
        if (m_session_generation != generation || !m_sync_worker) return;
        const bool prepared = persistAllEditors() && prepareLocalSync();
        QSet<QString> protected_ids, locally_edited_ids;
        for (const auto &session : m_sessions) {
            if (session->pending || session->failed || (!viewerVault() && session->owner->isReadOnly())) protected_ids.insert(session->id);
            if (session->local_edits) locally_edited_ids.insert(session->id);
        }
        m_sync_worker->completeLocalPreparation(prepared, protected_ids, m_sync_error, locally_edited_ids);
    });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::attachmentProgress, this,
        [this, generation](const QString &path, quint64 offset, quint64 size) {
            if (m_session_generation != generation) return;
            m_status_label->setText(QStringLiteral("Attachment %1: %2 / %3 bytes").arg(path).arg(offset).arg(size));
            for (auto &status : m_attachment_statuses) if (status.path == path) { status.offset = offset; status.total_size = size; }
            refreshAttachments();
        });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::attachmentStatuses, this,
        [this, generation](const QList<lotus_sync::AttachmentStatus> &statuses, const QString &error) {
            if (m_session_generation != generation) return;
            QHash<QString, QString> previouslyPublished;
            for (const auto &status : std::as_const(m_attachment_statuses))
                if (status.state == u"published" && status.error.isEmpty())
                    previouslyPublished.insert(status.path, status.sha256);
            QSet<QString> published;
            for (const auto &status : statuses)
                if (status.state == u"published" && status.error.isEmpty() &&
                    status.sha256 != previouslyPublished.value(status.path)) published.insert(status.path);
            m_attachment_statuses = statuses;
            refreshAttachments();
            if (!error.isEmpty()) onSyncFailed(error);
            if (!published.isEmpty()) {
                QSet<DocumentSession *> reading;
                for (auto *view : m_views) {
                    if (view->mode == 3 && view->live->usesImageResources(published)) {
                        view->live->invalidateImageCache(published);
                        view->live->invalidateProjection();
                    } else if ((view->mode == 1 || view->mode == 2) &&
                            static_cast<VaultPreviewBrowser *>(view->preview)->usesImageResources(published)) {
                        static_cast<VaultPreviewBrowser *>(view->preview)->invalidateImageCache(published);
                        view->readingPath.clear();
                        reading.insert(view->session.get());
                    }
                }
                for (const auto &session : m_sessions)
                    if (reading.contains(session.get())) refreshDocumentViews(session);
            }
            updatePreview();
        });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::syncStarted, this, [this, generation] {
        if (m_session_generation == generation) onSyncStarted();
    });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::syncCompleted, this, [this, generation](int flushed, int pulled) {
        if (m_session_generation == generation) onSyncCompleted(flushed, pulled);
    });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::membershipCheckNeeded, this, [this, generation] {
        if (generation == m_session_generation) checkVaultMembership();
    });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::liveGenerationChanged, this,
        [this, generation](const QString &serverGeneration, bool ready) {
            if (generation != m_session_generation || !m_live) return;
            refreshLiveDocuments();
            m_live->setServerGeneration(serverGeneration, ready);
        });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::restoredRoleChanged, this,
        [this, generation](const QString &role) {
            if (generation != m_session_generation || role == m_server_role) return;
            m_server_role = role;
            for (const auto &session : m_sessions) {
                session->owner->setVaultReadOnly(vaultWriteRestricted());
                refreshDocumentViews(session);
            }
            saveSyncConfig();
            refreshSharingActions();
        });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::readOnlyReplicaRecovered, this,
        [this, generation](const QString &id, const QString &path) {
            if (generation != m_session_generation) return;
            m_pending_viewer_rebases.insert(id);
            onRemoteDeltasApplied(id);
            if (!path.isEmpty()) {
                m_warning_banner->setText(tr("Edits were kept in %1. The restored vault is read-only.").arg(path));
                m_warning_banner->setVisible(true);
            }
        });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::syncFailed, this, [this, generation](const QString &error) {
        if (m_session_generation == generation) onSyncFailed(error);
    });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::remoteDeltasApplied, this, [this, generation](const QString &id) {
        if (m_session_generation == generation) onRemoteDeltasApplied(id);
    });
    connect(m_sync_worker.get(), &lotus_sync::SyncWorker::documentMetadataChanged, this,
            [this, generation](const QString &id, const QString &old_path, const QString &new_path, bool deleted) {
        if (m_session_generation == generation) onDocumentMetadataChanged(id, old_path, new_path, deleted);
    });
    for (auto entry = m_open_docs.cbegin(); entry != m_open_docs.cend(); ++entry) {
        const QString id = m_change_queue.getLocalDocumentId(m_vault.relativePath(entry.key()));
        if (!id.isEmpty()) m_sync_worker->registerDocument(id, entry.value());
    }
    m_sync_worker->start(5000);
    m_live = std::make_unique<lotus_sync::LiveChannel>(url, vault, token);
    connect(m_live.get(), &lotus_sync::LiveChannel::statusChanged, this, [this](const QString &status) {
        m_live_connection_status = status;
        refreshLiveStatus();
    });
    connect(m_live.get(), &lotus_sync::LiveChannel::subscribed, this, [this](const QSet<QString> &documents) {
        QSet<QString> local;
        for (const auto &id : documents) if (m_live_documents.contains(id)) local.insert(m_live_documents.value(id));
        m_sync_worker->requestLiveSync(local, true);
        m_presence_heartbeat->start();
        queuePresence();
    });
    connect(m_live.get(), &lotus_sync::LiveChannel::deltaCommitted, this, [this](const QString &id) {
        if (m_live_documents.contains(id)) m_sync_worker->requestLiveSync({m_live_documents.value(id)});
    });
    connect(m_live.get(), &lotus_sync::LiveChannel::peerPresence, this,
        [this](const QString &document, const QString &participant, const QString &name,
               const QByteArray &anchor, const QByteArray &head) {
            const auto local = m_live_documents.value(document);
            const auto session = sessionForId(local);
            if (!session) return;
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            m_peers[local].insert(participant, {name, anchor, head,
                std::chrono::duration_cast<std::chrono::milliseconds>(now).count() + 15000});
            refreshPeers(session);
        });
    connect(m_live.get(), &lotus_sync::LiveChannel::peerLeft, this, [this](const QString &document, const QString &participant) {
        const auto local = m_live_documents.value(document);
        if (auto peers = m_peers.find(local); peers != m_peers.end()) {
            peers->remove(participant);
            if (peers->isEmpty()) m_peers.erase(peers);
        }
        if (auto session = sessionForId(local)) refreshPeers(session);
    });
    connect(m_live.get(), &lotus_sync::LiveChannel::disconnected, this, [this] {
        clearPresence();
        checkVaultMembership();
    });
    connect(m_live.get(), &lotus_sync::LiveChannel::accessRevoked, this, [this, generation] {
        if (generation == m_session_generation) handleAccessRemoved();
    }, Qt::QueuedConnection);
    refreshLiveDocuments();
    m_sync_worker->requestLiveSync({}, false, true);
    return true;
}

void MainWindow::refreshLiveDocuments() {
    if (!m_live) return;
    QHash<QString, QString> documents;
    const auto add = [&](const WorkspaceView *view) {
        const auto &id = view->session->id;
        if (id.isEmpty()) return;
        const auto document = m_change_queue.document(id);
        if (document && !document->deleted && !document->server_id.isEmpty()
            && document->server_vault_id == m_server_vault_id) documents.insert(document->server_id, id);
    };
    if (m_active_view) add(m_active_view);
    for (const auto *view : m_views) {
        if (documents.size() >= 100) break;
        if (view != m_active_view) add(view);
    }
    m_live_documents = std::move(documents);
    m_live->setDocuments(QSet<QString>(m_live_documents.keyBegin(), m_live_documents.keyEnd()));
    const auto ids = m_peers.keys();
    for (const auto &id : ids) {
        if (!m_live_documents.key(id).isEmpty()) continue;
        m_peers.remove(id);
        if (const auto session = sessionForId(id)) refreshPeers(session);
    }
}

void MainWindow::refreshLiveStatus() {
    if (!m_live_status) return;
    const int pending = m_sync_worker && !m_live_connection_status.isEmpty() ? m_change_queue.pendingCount() : 0;
    m_live_status->setText(pending > 0
        ? tr("%1 · %2 pending").arg(m_live_connection_status).arg(pending) : m_live_connection_status);
    m_live_status->setVisible(!m_live_connection_status.isEmpty());
}

void MainWindow::publishPending(const QString &id, bool save) {
    if (vaultWriteRestricted()) return;
    if (!m_sync_worker || (!save && (!m_live || !m_live->isReady()))) return;
    const auto document = m_change_queue.document(id);
    m_sync_worker->requestLiveSync({}, true, !document || document->server_id.isEmpty());
    refreshLiveStatus();
}

void MainWindow::queuePresence() {
    if (!m_live || !m_live->isReady()) return;
    const auto id = m_active_view ? m_active_view->session->id : QString();
    const auto document = id.isEmpty() ? QString() : m_live_documents.key(id);
    if (!m_presence_document.isEmpty() && document != m_presence_document) {
        m_live->leavePresence();
        m_presence_document.clear();
    }
    if (!document.isEmpty() && !m_presence_debounce->isActive()) m_presence_debounce->start();
}

void MainWindow::sendPresence() {
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    for (auto it = m_peers.begin(); it != m_peers.end();) {
        const auto removed = it->removeIf([now](auto item) { return item.value().expires <= now; });
        if (removed > 0) {
            if (const auto session = sessionForId(it.key())) refreshPeers(session);
        }
        if (it->isEmpty()) it = m_peers.erase(it);
        else ++it;
    }
    if (!m_live || !m_live->isReady() || !m_active_view) return;
    const auto *view = m_active_view;
    const auto &session = view->session;
    const auto document = session->id.isEmpty() ? QString() : m_live_documents.key(session->id);
    if (document.isEmpty() || !session->replica || session->pending || session->failed) return;
    int anchor, head;
    if (view->mode == 3) {
        anchor = view->live->sourceAnchor();
        head = view->live->sourcePosition();
    } else if (view->mode == 2) {
        const auto cursor = view->preview->textCursor();
        anchor = view->readingMap.sourcePosition(cursor.anchor());
        head = view->readingMap.sourcePosition(cursor.position());
    } else {
        const auto cursor = view->editor->textCursor();
        anchor = cursor.anchor();
        head = cursor.position();
    }
    try {
        const auto start = session->replica->createTextAnchor(anchor, anchor > head);
        const auto end = session->replica->createTextAnchor(head, head > anchor);
        m_live->sendPresence(document, QByteArray(reinterpret_cast<const char *>(start.data()), start.size()),
                             QByteArray(reinterpret_cast<const char *>(end.data()), end.size()));
        m_presence_document = document;
    } catch (const std::exception &) {
        // The projection can briefly be ahead of its replica during editor input.
    }
}

void MainWindow::refreshPeers(const std::shared_ptr<DocumentSession> &session) {
    QList<PeerMark> marks;
    if (const auto peers = m_peers.constFind(session->id); session->replica && peers != m_peers.cend()) {
        for (auto it = peers->cbegin(); it != peers->cend(); ++it) {
            try {
                const auto anchor = session->replica->resolveTextAnchor({it->anchor.begin(), it->anchor.end()});
                const auto head = session->replica->resolveTextAnchor({it->head.begin(), it->head.end()});
                if (anchor && head) {
                    const auto color = QColor::fromHsv(int(qHash(it.key()) % 360), 145, 250);
                    marks.append({it->name, color, int(*anchor), int(*head)});
                }
            } catch (const std::exception &) {
                // Ignore invalid ephemeral anchors independently of note synchronization.
            }
        }
    }
    for (auto *view : m_views) if (view->session == session) {
        view->sourcePeers->setMarks(view->mode < 2 ? marks : QList<PeerMark>{});
        view->readingPeers->setMarks(view->mode == 1 || view->mode == 2 ? marks : QList<PeerMark>{});
        view->livePeers->setMarks(view->mode == 3 ? marks : QList<PeerMark>{});
    }
}

void MainWindow::clearPresence() {
    if (m_presence_debounce) m_presence_debounce->stop();
    if (m_presence_heartbeat) m_presence_heartbeat->stop();
    m_presence_document.clear();
    m_peers.clear();
    for (const auto &session : m_sessions) refreshPeers(session);
}

bool MainWindow::prepareLocalSync() {
    if (vaultWriteRestricted()) return true;
    const auto owned = ownedEditorPaths();
    const auto before = m_change_queue.documents();
    if (!m_change_queue.lastError().isEmpty()) {
        onSyncFailed(m_change_queue.lastError());
        return false;
    }
    QString error;
    if (!lotus_sync::SyncSession::prepareLocalDocuments(m_change_queue, m_vault, m_local_vault_id, owned, &error)) {
        onSyncFailed(error);
        return false;
    }
    const auto after = m_change_queue.documents();
    if (!m_change_queue.lastError().isEmpty()) {
        onSyncFailed(m_change_queue.lastError());
        return false;
    }
    QMap<QString, lotus_sync::LocalDocument> previous;
    for (const auto &record : before) previous.insert(record.local_id, record);
    for (const auto &record : after) {
        const auto prior = previous.value(record.local_id);
        if (!prior.local_id.isEmpty() && (prior.relative_path != record.relative_path || prior.deleted != record.deleted))
            onDocumentMetadataChanged(record.local_id, prior.relative_path, record.relative_path, record.deleted);
        if (record.deleted) continue;
        const auto path = m_vault.absolutePath(record.relative_path);
        auto shared = m_open_docs.value(path);
        if (!shared && m_sync_worker) shared = m_sync_worker->registeredDocument(record.local_id);
        const auto bytes = m_change_queue.getDocumentSnapshot(record.local_id);
        if (!m_change_queue.lastError().isEmpty()) {
            onSyncFailed(m_change_queue.lastError());
            return false;
        }
        try {
            if (!shared) shared = lotus_sync::SynchronizedDocument::createShared();
            shared->applyUpdate({bytes.begin(), bytes.end()});
            m_open_docs.insert(path, shared);
            if (m_sync_worker) m_sync_worker->registerDocument(record.local_id, shared);
        } catch (const std::exception &exception) {
            onSyncFailed(QString::fromUtf8(exception.what()));
            return false;
        }
    }
    return true;
}

void MainWindow::triggerSync() {
    if (m_access_revoked) return;
    if (!m_sync_worker && !m_auth_token.isEmpty() && !m_server_vault_id.isEmpty()) {
        const auto url = m_server_url;
        const auto token = m_auth_token;
        const auto vault = m_server_vault_id;
        configureSync(url, token, vault, m_account_id, m_server_role, m_server_vault_name);
    }
    if (m_sync_worker) {
        m_sync_worker->triggerSync();
    }
}

void MainWindow::onSyncStarted() {
    m_sync_error.clear();
    m_status_label->setText(QStringLiteral("Syncing with server..."));
}

void MainWindow::onSyncCompleted(int flushed, int pulled) {
    refreshLiveDocuments();
    refreshLiveStatus();
    bool projection_failed = false;
    const auto failed_removals = m_failed_index_removals;
    for (const auto &path : failed_removals) {
        bool exists = false;
        QString error;
        if (!m_vault.fileExists(path, &exists, &error)) {
            showProjectionError(error);
            projection_failed = true;
        } else if (exists || m_index_db.removeNote(path)) {
            m_failed_index_removals.remove(path);
        } else {
            projection_failed = true;
        }
    }
    const auto failed_projections = m_failed_checkpoint_projections;
    for (const auto &id : failed_projections) {
        // The editor owns its local candidate, which may include uncommitted edits.
        if (const auto session = sessionForId(id)) {
            if ((session->local_edits || session->pending) && !m_pending_viewer_rebases.contains(id)) continue;
            DocumentScope scope(*this, session);
            onRemoteDeltasApplied(id);
            projection_failed = projection_failed || m_failed_checkpoint_projections.contains(id);
            continue;
        }
        const auto document = m_change_queue.document(id);
        if (!m_change_queue.lastError().isEmpty()) {
            showProjectionError(m_change_queue.lastError());
            projection_failed = true;
        } else if (!document || document->deleted) {
            m_failed_checkpoint_projections.remove(id);
        } else {
            onRemoteDeltasApplied(id);
            projection_failed = projection_failed || m_failed_checkpoint_projections.contains(id);
        }
    }
    clearResolvedProjectionError();
    if (!m_sync_error.isEmpty()) {
        m_status_label->setText(QStringLiteral("Sync error: ") + m_sync_error);
        return;
    }
    if (projection_failed) return;
    if (flushed > 0 || pulled > 0) {
        m_status_label->setText(QStringLiteral("Sync complete (flushed %1, pulled %2)").arg(flushed).arg(pulled));
    } else {
        m_status_label->setText(m_editor ? m_editor->statusDescription() : QStringLiteral("Sync idle"));
    }
}

void MainWindow::onSyncFailed(const QString &error_message) {
    m_sync_error = error_message;
    m_status_label->setText(QStringLiteral("Sync error: ") + error_message);
}

bool MainWindow::saveRecoveredEditor() {
    if (m_editor->document()->isModified()) {
        if (!m_editor->saveFile(editor::SaveReason::Projection)) {
            showPersistenceError(QStringLiteral("Cannot write synchronized Markdown. Save to retry."));
            return false;
        }
    } else {
        onFileSaved(m_editor->filePath());
    }
    return !m_active_session->failed;
}

bool MainWindow::materializeDocumentCheckpoint(const lotus_sync::LocalDocument &document) {
    if (!finishHistoryRecovery()) return false;
    const auto recovered = lotus_sync::materializeCheckpoint(m_change_queue, m_vault, m_index_db, document);
    if (!recovered.success) {
        m_failed_checkpoint_projections.insert(document.local_id);
        showProjectionError(recovered.error);
        return false;
    }
    refreshVaultSearch();
    m_failed_checkpoint_projections.remove(document.local_id);
    clearResolvedProjectionError();
    if (!recovered.preserved_path.isEmpty()) {
        m_warning_banner->setText(QStringLiteral("External file preserved at %1").arg(recovered.preserved_path));
        m_warning_banner->setVisible(true);
    }
    return true;
}

void MainWindow::onRemoteDeltasApplied(const QString &document_id) {
    const auto session = sessionForId(document_id);
    if (session && session != m_active_session) {
        DocumentScope scope(*this, session);
        onRemoteDeltasApplied(document_id);
        refreshDocumentViews(session);
        return;
    }

    m_failed_checkpoint_projections.insert(document_id);
    const auto metadata = m_change_queue.document(document_id);
    if (!m_change_queue.lastError().isEmpty()) {
        showProjectionError(m_change_queue.lastError());
        return;
    }
    if (!metadata || metadata->deleted) {
        m_failed_checkpoint_projections.remove(document_id);
        m_pending_viewer_rebases.remove(document_id);
        return;
    }
    QString path;
    QString error;
    if (!m_vault.resolvePath(metadata->relative_path, &path, &error)) {
        showProjectionError(error);
        return;
    }
    if (m_sync_worker && !vaultWriteRestricted()) {
        bool exists = false;
        if (!m_vault.fileExists(metadata->relative_path, &exists, &error)) {
            showProjectionError(error);
            return;
        }
        if (!exists) {
            const auto baseline = m_change_queue.getDocumentFileHash(document_id);
            if (!m_change_queue.lastError().isEmpty()) {
                showProjectionError(m_change_queue.lastError());
                return;
            }
            // An incoming projection can arrive after a local move or deletion.
            // A known file's disappearance belongs to the next local inventory.
            if (!baseline.isEmpty()) {
                m_failed_checkpoint_projections.remove(document_id);
                if (!session) m_sync_worker->requestLiveSync({}, false, true);
                return;
            }
        }
    }
    const auto bytes = m_change_queue.getDocumentSnapshot(document_id);
    if (!m_change_queue.lastError().isEmpty()) {
        showProjectionError(m_change_queue.lastError());
        return;
    }
    if (bytes.isEmpty()) {
        m_failed_checkpoint_projections.remove(document_id);
        return;
    }
    try {
        if (m_pending_viewer_rebases.contains(document_id)) {
            if (session && (session->pending || session->failed || session->local_edits)) {
                const auto folder = QUuid::createUuid().toString(QUuid::WithoutBraces);
                const auto recovery = QDir(m_vault.rootPath()).filePath(
                    QStringLiteral(".lotus/recovery/Read-only edits ") + folder);
                if (!saveRemovedVaultEdits(recovery, &error)) {
                    showProjectionError(error);
                    return;
                }
            }
            if (!materializeDocumentCheckpoint(*metadata)) return;
            m_open_docs.remove(path);
            if (session && session->owner->filePath() == path) {
                const QScopedValueRollback applying(m_is_applying_remote_update, true);
                if (!attachEditorDocument()) {
                    m_failed_checkpoint_projections.insert(document_id);
                    return;
                }
                session->pending = false;
                session->failed = false;
                session->local_edits = false;
            }
            m_pending_viewer_rebases.remove(document_id);
            updatePreview();
            return;
        }
        auto shared = m_open_docs.value(path);
        if (!shared && m_sync_worker) shared = m_sync_worker->registeredDocument(document_id);
        if (!shared) {
            shared = lotus_sync::SynchronizedDocument::createShared();
        }
        m_open_docs.insert(path, shared);
        shared->applyUpdate(std::vector<uint8_t>(bytes.begin(), bytes.end()));
        if (viewerVault()) {
            if (!materializeDocumentCheckpoint(*metadata) || m_editor->filePath() != path) return;
            if (!m_active_session->replica || m_editor->isReadOnlyWarning()) {
                const QScopedValueRollback applying(m_is_applying_remote_update, true);
                if (m_editor->openFile(path)) attachEditorDocument();
            } else {
                mergeEditorReplica({bytes.begin(), bytes.end()});
                m_editor->document()->setModified(false);
            }
            updatePreview();
        } else if (m_editor->filePath() == path) {
            if (m_editor->isReadOnlyWarning() || !m_active_session->replica) return;
            mergeEditorReplica({bytes.begin(), bytes.end()});
            if (!persistEditorChanges()) return;
            if (!m_active_session->local_edits) saveRecoveredEditor();
            updatePreview();
            refreshVaultSearch();
        } else {
            materializeDocumentCheckpoint(*metadata);
        }
    } catch (const std::exception &error) {
        showPersistenceError(QString::fromUtf8(error.what()));
    }
}

void MainWindow::onDocumentMetadataChanged(const QString &document_id, const QString &old_path,
                                           const QString &new_path, bool deleted) {
    refreshLiveDocuments();
    const auto session = sessionForId(document_id);
    if (session && session != m_active_session) {
        DocumentScope scope(*this, session);
        onDocumentMetadataChanged(document_id, old_path, new_path, deleted);
        refreshDocumentViews(session);
        refreshWorkspace();
        return;
    }

    if (!deleted) for (auto &entry : m_history) if (entry == old_path) entry = new_path;
    const auto current = m_change_queue.document(document_id);
    if (!m_change_queue.lastError().isEmpty()) {
        showProjectionError(m_change_queue.lastError());
        return;
    }
    if (current && (current->relative_path != new_path || current->deleted != deleted)) {
        onDocumentMetadataChanged(document_id, old_path, current->relative_path, current->deleted);
        return;
    }
    if (!m_index_db.removeNote(old_path)) {
        m_failed_index_removals.insert(old_path);
        showProjectionError(QStringLiteral("Cannot remove old index entry: %1").arg(old_path));
    } else {
        m_failed_index_removals.remove(old_path);
    }
    refreshVaultSearch();
    if (deleted) {
        m_failed_checkpoint_projections.remove(document_id);
        clearResolvedProjectionError();
    }
    QString old_absolute;
    if (!m_vault.resolvePath(old_path, &old_absolute)) return;
    auto document = m_open_docs.take(old_absolute);
    if (!deleted) {
        QString new_absolute;
        if (!m_vault.resolvePath(new_path, &new_absolute)) return;
        if (document) m_open_docs.insert(new_absolute, document);
        if (m_active_session->id == document_id) {
            m_editor->setFilePath(new_absolute);
            refreshDocumentViews(m_active_session);
            refreshWorkspace();
            setWindowTitle(QStringLiteral("%1 — %2").arg(new_path, m_vault.name()));
            if (m_editor->document()->isModified() && persistEditorChanges()) saveRecoveredEditor();
        }
    } else if (m_active_session->id == document_id) {
        if (m_active_session->pending || m_active_session->local_edits) {
            m_active_session->pending = true;
            m_open_docs.insert(old_absolute, document);
            if (!persistEditorChanges())
                showPersistenceError(QStringLiteral("This note was deleted remotely. Unsaved text remains open for recovery."));
            refreshDocumentViews(m_active_session);
            refreshWorkspace();
            return;
        }
        const QScopedValueRollback<bool> applying(m_is_applying_remote_update, true);
        const auto deleted_session = m_active_session;
        deleted_session->owner->closeFile();
        deleted_session->replica.reset();
        deleted_session->id.clear();
        const auto closing = m_views;
        for (auto *view : closing) if (view->session == deleted_session) closeView(view, false);
        m_status_label->setText(QStringLiteral("Note deleted remotely. Any conflicting changes were preserved in a recovery copy."));
        updatePreview();
    }
}

void MainWindow::onActionSyncSettings() {
    connectVaultAccount({});
}

void MainWindow::onActionSyncNow() {
    triggerSync();
}

} // namespace ui
