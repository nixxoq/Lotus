#include "ui/image_mime.hpp"
#include "ui/main_window.hpp"
#include "ui/workspace_theme.hpp"
#include "ui/vault_preview.hpp"
#include "ui/live_preview.hpp"
#include "ui/vault_search.hpp"
#include "ui/peer_overlay.hpp"
#include "ui/graph_view.hpp"
#include "core/atomic_file.hpp"
#include "core/markdown_renderer.hpp"
#include "sync/checkpoint_recovery.hpp"

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QDrag>
#include <QDesktopServices>
#include <QPushButton>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPointer>
#include <QMouseEvent>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTabBar>
#include <QTextBlock>
#include <QToolButton>
#include <QTreeWidget>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>

namespace ui {
namespace {
int noteInset(int width) {
    return qMax(0, (width - WorkspaceTheme::noteWidth) / 2)
        + WorkspaceTheme::notePadding + WorkspaceTheme::documentMargin;
}

QToolButton *iconButton(const QString &icon, const QString &label, QWidget *parent) {
    auto *button = new QToolButton(parent);
    button->setIcon(workspaceIcon(icon));
    button->setProperty("workspaceIcon", icon);
    button->setIconSize(QSize(20, 20));
    button->setToolTip(label);
    button->setAccessibleName(label);
    button->setAutoRaise(true);
    button->setMinimumSize(30, 30);
    return button;
}
bool markdownPath(const QString &path) {
    const auto suffix = QFileInfo(path).suffix().toLower();
    return suffix == QStringLiteral("md") || suffix == QStringLiteral("markdown");
}
}

MainWindow::DocumentScope::DocumentScope(MainWindow &target, const std::shared_ptr<DocumentSession> &session)
    : window(target), previous(target.m_active_session) {
    window.m_active_session = session;
    window.m_editor = session->owner;
}
MainWindow::DocumentScope::~DocumentScope() {
    window.m_active_session = previous;
    window.m_editor = previous->owner;
}

editor::MarkdownEditor *MainWindow::editor() const {
    return m_active_view ? m_active_view->editor : m_editor;
}

std::shared_ptr<MainWindow::DocumentSession> MainWindow::createDocumentSession() {
    auto session = std::make_shared<DocumentSession>();
    auto *owner = new editor::MarkdownEditor(this);
    owner->hide();
    owner->setVaultReadOnly(vaultWriteRestricted());
    session->owner = owner;
    m_sessions.append(session);
    setupAutosave(session);
    owner->setSessionUndo([this, session](bool redo) { runEditorUndo(session, redo); });
    owner->setFileReader([this](const QString &path, QByteArray *bytes, QString *error) {
        return m_vault.readFile(m_vault.relativePath(path), bytes, error);
    });
    owner->setBeforeSave([this, session] {
        DocumentScope scope(*this, session);
        return persistEditorChanges();
    });
    owner->setFileWriter([this, session](const QString &path, const QByteArray &bytes) -> core::SaveResult {
        DocumentScope scope(*this, session);
        const auto document = m_change_queue.document(session->id);
        if (!m_change_queue.lastError().isEmpty() || !document || document->deleted
            || m_vault.relativePath(path) != document->relative_path) {
            const auto error = QStringLiteral("Cannot resolve the document for saving: ") + m_change_queue.lastError();
            showPersistenceError(error);
            return {false, error, {}};
        }
        const auto saved = saveDocumentRevision(session, *document, bytes);
        if (!saved.success) {
            m_failed_checkpoint_projections.insert(document->local_id);
            showPersistenceError(saved.error_message);
        } else if (!saved.preserved_path.isEmpty()) {
            session->warning = QStringLiteral("External file preserved at %1").arg(saved.preserved_path);
            m_warning_banner->setText(session->warning);
            m_warning_banner->show();
        }
        return saved;
    });
    connect(owner, &editor::MarkdownEditor::statusChanged, this, [this, session](const QString &message) {
        if (m_active_session == session) onEditorStatusChanged(message);
        refreshDocumentViews(session);
    });
    connect(owner, &editor::MarkdownEditor::readOnlyStateChanged, this, [this, session](bool readOnly, const QString &reason) {
        session->warning = reason;
        if (m_active_session == session) onReadOnlyStateChanged(readOnly, reason);
        refreshDocumentViews(session);
    });
    connect(owner, &editor::MarkdownEditor::externalConflictDetected, this, [this, session](const QString &path) {
        session->autosaveBlocked = true;
        stopAutosave(session);
        for (auto *view : m_views) if (view->session == session) { activateView(view); break; }
        DocumentScope scope(*this, session);
        onExternalConflictDetected(path);
    });
    connect(owner, &editor::MarkdownEditor::fileDeletedExternally, this, [this, session](const QString &path) {
        session->autosaveBlocked = true;
        stopAutosave(session);
        session->warning = QStringLiteral("File deleted externally: %1. Resolve External Change before saving.").arg(path);
        if (m_active_session == session) onFileDeletedExternally(path);
    });
    connect(owner, &editor::MarkdownEditor::fileSaved, this, [this, session](const QString &path) {
        DocumentScope scope(*this, session);
        const bool authored = session->local_edits;
        session->local_edits = false;
        session->autosaveBlocked = false;
        stopAutosave(session);
        onFileSaved(path);
        if (authored) publishPending(session->id, true);
        refreshDocumentViews(session);
    });
    // Connect mutation once per document. Shared views must not enqueue a second delta.
    connect(owner->document(), &QTextDocument::contentsChange, this, [this, session](int position, int removed, int added) {
        DocumentScope scope(*this, session);
        onEditorContentsChanged(position, removed, added);
    });
    connect(owner, &QPlainTextEdit::textChanged, this, [this, session] {
        DocumentScope scope(*this, session);
        onEditorTextChanged();
        refreshVaultSearch();
        if (!m_is_applying_remote_update) {
            for (auto *view : m_views) if (view->session == session) view->pinned = true;
        }
        refreshDocumentViews(session);
        if (m_active_view && m_active_view->session == session) refreshInspector();
    });
    connect(owner->document(), &QTextDocument::modificationChanged, this, [this, session] {
        refreshDocumentViews(session);
    });
    return session;
}

void MainWindow::setupUi() {
    resize(1440, 900);
    setMinimumSize(720, 480);
    setWindowTitle(QStringLiteral("Lotus"));
    applyWorkspaceTheme(this);
    auto *shell = new QWidget(this);
    auto *shellLayout = new QHBoxLayout(shell);
    shellLayout->setContentsMargins(0, 0, 0, 0);
    shellLayout->setSpacing(0);
    auto *rail = new QWidget(shell);
    rail->setObjectName(QStringLiteral("workspaceRail"));
    rail->setFixedWidth(46);
    auto *railLayout = new QVBoxLayout(rail);
    railLayout->setContentsMargins(6, 8, 6, 8);
    railLayout->setSpacing(8);
    const auto railButton = [&](const QString &icon, const QString &label, const std::function<void()> &callback) {
        auto *button = iconButton(icon, label, rail);
        connect(button, &QToolButton::clicked, this, callback);
        railLayout->addWidget(button);
    };
    railButton("files", "Files", [this] { showSidebar(0); });
    railButton("search", "Search notes", [this] { onActionSearch(); });
    railButton("graph", "Graph", [this] { onActionToggleGraph(); });
    railButton("attachment", "Attachments", [this] { showSidebar(2); refreshAttachments(); if (m_sync_worker) m_sync_worker->requestAttachmentStatuses(); });
    railLayout->addStretch();
    railButton("sync", "Sync now (F5)", [this] { onActionSyncNow(); });
    railButton("settings", "Sync settings & account", [this] { onActionSyncSettings(); });
    shellLayout->addWidget(rail);

    m_workspace_splitter = new QSplitter(Qt::Horizontal, shell);
    m_workspace_splitter->setObjectName(QStringLiteral("workspaceSplitter"));
    m_sidebar = new QWidget(m_workspace_splitter);
    m_sidebar->setObjectName(QStringLiteral("workspaceSidebar"));
    m_sidebar->setMinimumWidth(180);
    auto *sideLayout = new QVBoxLayout(m_sidebar);
    sideLayout->setContentsMargins(8, 8, 8, 8);
    auto *sideHeader = new QHBoxLayout;
    auto *filesLabel = new QLabel(QStringLiteral("EXPLORER"), m_sidebar);
    filesLabel->setObjectName(QStringLiteral("sidebarHeading"));
    sideHeader->addWidget(filesLabel, 1);
    auto *newNote = iconButton("plus", "New note", m_sidebar);
    connect(newNote, &QToolButton::clicked, this, &MainWindow::createNote);
    sideHeader->addWidget(newNote);
    sideLayout->addLayout(sideHeader);
    m_sidebar_stack = new QStackedWidget(m_sidebar);
    m_file_tree = new QTreeView(m_sidebar);
    m_file_tree->setObjectName(QStringLiteral("fileExplorer"));
    m_fs_model = new QFileSystemModel(this);
    m_fs_model->setFilter(QDir::AllDirs | QDir::Files | QDir::NoDotAndDotDot);
    m_fs_model->setNameFilters({QStringLiteral("*.md"), QStringLiteral("*.markdown")});
    m_fs_model->setNameFilterDisables(false);
    m_fs_proxy = new VaultExplorerProxyModel(this);
    m_fs_proxy->setSourceModel(m_fs_model);
    m_file_tree->setModel(m_fs_proxy);
    for (int column = 1; column < 4; ++column) m_file_tree->hideColumn(column);
    m_file_tree->setHeaderHidden(true);
    m_file_tree->setAnimated(false);
    m_file_tree->setIndentation(16);
    connect(m_file_tree, &QTreeView::clicked, this, &MainWindow::onFileTreeClicked);
    connect(m_file_tree, &QTreeView::doubleClicked, this, [this](const QModelIndex &index) {
        const auto source = index.model() == m_fs_proxy ? m_fs_proxy->mapToSource(index) : index;
        if (openFile(m_fs_model->filePath(source)) && m_active_view) { m_active_view->pinned = true; refreshWorkspace(); }
    });
    m_file_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_file_tree, &QWidget::customContextMenuRequested, this, [this](const QPoint &position) {
        const auto index = m_file_tree->indexAt(position);
        const auto source = index.model() == m_fs_proxy ? m_fs_proxy->mapToSource(index) : index;
        if (!source.isValid() || m_fs_model->isDir(source)) return;
        QMenu menu(this);
        auto *open = menu.addAction(QStringLiteral("Open in new tab"));
        auto *rename = menu.addAction(QStringLiteral("Rename note…"));
        auto *reveal = menu.addAction(QStringLiteral("Reveal in file manager"));
        const auto choice = menu.exec(m_file_tree->viewport()->mapToGlobal(position));
        const auto path = m_fs_model->filePath(source);
        if (choice == open || choice == rename) {
            if (openFile(path) && m_active_view) m_active_view->pinned = true;
            if (choice == rename) onActionRenameNote();
        } else if (choice == reveal) QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
    });
    m_sidebar_stack->addWidget(m_file_tree);
    m_vault_search = new VaultSearch(m_sidebar);
    m_vault_search->setOpenNotesProvider([this] {
        QList<indexer::SearchBuffer> buffers;
        QSet<QString> seen;
        for (const auto *view : m_views) {
            auto *owner = view->session->owner;
            if (!owner->document()->isModified() && !view->session->pending) continue;
            const auto path = m_vault.relativePath(owner->filePath());
            if (path.isEmpty() || seen.contains(path)) continue;
            seen.insert(path);
            buffers.append({path, QFileInfo(path).completeBaseName(), owner->toPlainText()});
        }
        return buffers;
    });
    connect(m_vault_search, &VaultSearch::hitActivated, this, &MainWindow::jumpToVaultHit);
    m_sidebar_stack->addWidget(m_vault_search);
    auto *attachmentPage = new QWidget(m_sidebar);
    auto *attachmentLayout = new QVBoxLayout(attachmentPage);
    attachmentLayout->setContentsMargins(0, 0, 0, 0);
    m_attachment_entries = new QTreeWidget(attachmentPage);
    m_attachment_entries->setHeaderLabels({QStringLiteral("Attachment"), QStringLiteral("State"), QStringLiteral("Bytes")});
    m_attachment_entries->setColumnWidth(0, 150);
    attachmentLayout->addWidget(m_attachment_entries);
    auto *attachmentButtons = new QHBoxLayout;
    auto *import = new QPushButton(QStringLiteral("Add file"), attachmentPage);
    auto *cancel = new QPushButton(QStringLiteral("Cancel transfer"), attachmentPage);
    cancel->setObjectName(QStringLiteral("workspaceCancelAttachment"));
    attachmentButtons->addWidget(import);
    attachmentButtons->addWidget(cancel);
    attachmentLayout->addLayout(attachmentButtons);
    connect(import, &QPushButton::clicked, this, &MainWindow::onActionAddAttachment);
    connect(cancel, &QPushButton::clicked, this, [this] {
        auto *item = m_attachment_entries->currentItem();
        if (item && m_sync_worker && !viewerVault() && item->text(1) != QStringLiteral("published")) m_sync_worker->cancelAttachment(item->text(0));
    });
    m_sidebar_stack->addWidget(attachmentPage);
    buildBookmarks();
    sideLayout->addWidget(m_sidebar_stack, 1);
    m_vault_name = new QLabel(QStringLiteral("Open a vault · Ctrl+O"), m_sidebar);
    m_vault_name->setObjectName(QStringLiteral("vaultName"));
    sideLayout->addWidget(m_vault_name);

    auto *center = new QWidget(m_workspace_splitter);
    center->setMinimumWidth(360);
    auto *centerLayout = new QVBoxLayout(center);
    centerLayout->setContentsMargins(0, 0, 0, 0);
    centerLayout->setSpacing(0);
    auto *header = new QWidget(center);
    header->setObjectName(QStringLiteral("workspaceHeader"));
    auto *headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(12, 4, 12, 4);
    auto *sidebar = iconButton("sidebar", "Toggle left sidebar", header);
    connect(sidebar, &QToolButton::clicked, this, [this] { m_sidebar->setVisible(!m_sidebar->isVisible()); });
    headerLayout->addWidget(sidebar);
    for (const auto &direction : {QStringLiteral("back"), QStringLiteral("forward")}) {
        auto *button = iconButton(direction, direction == "back" ? "Back" : "Forward", header);
        connect(button, &QToolButton::clicked, this, [this, direction] { navigateHistory(direction == "back" ? -1 : 1); });
        headerLayout->addWidget(button);
    }
    m_breadcrumbs = new QLabel(QStringLiteral("Your workspace"), header);
    m_breadcrumbs->setObjectName(QStringLiteral("breadcrumbs"));
    headerLayout->addWidget(m_breadcrumbs, 1);
    m_source_button = iconButton("source", "Source", header);
    m_source_button->setObjectName(QStringLiteral("workspaceSource"));
    m_reading_button = iconButton("reading", "Reading", header);
    m_source_button->setCheckable(true);
    m_reading_button->setCheckable(true);
    headerLayout->addWidget(m_source_button);
    headerLayout->addWidget(m_reading_button);
    m_live_button = iconButton("edit", "Live Preview", header);
    m_live_button->setObjectName(QStringLiteral("workspaceLiveMode"));
    m_live_button->setCheckable(true);
    headerLayout->addWidget(m_live_button);
    auto *noteActions = new QToolButton(header);
    noteActions->setObjectName(QStringLiteral("noteActions"));
    noteActions->setText(QStringLiteral("⋯"));
    noteActions->setAccessibleName(QStringLiteral("Note actions"));
    noteActions->setToolTip(QStringLiteral("Note actions"));
    noteActions->setPopupMode(QToolButton::InstantPopup);
    noteActions->setAutoRaise(true);
    headerLayout->addWidget(noteActions);
    auto *outline = iconButton("outline", "Toggle outline and backlinks", header);
    connect(outline, &QToolButton::clicked, this, [this] { m_inspector->setVisible(!m_inspector->isVisible()); refreshInspector(); });
    headerLayout->addWidget(outline);
    centerLayout->addWidget(header);
    m_warning_banner = new QLabel(center);
    m_warning_banner->setObjectName(QStringLiteral("workspaceWarning"));
    m_warning_banner->setWordWrap(true);
    m_warning_banner->hide();
    centerLayout->addWidget(m_warning_banner);
    m_right_stack = new QStackedWidget(center);
    m_group_root = createEditorGroup();
    m_right_stack->addWidget(m_group_root);
    m_graph_view = new GraphView(this);
    connect(m_graph_view, &GraphView::nodeClicked, this, &MainWindow::onGraphNodeClicked);
    m_right_stack->addWidget(m_graph_view);
    centerLayout->addWidget(m_right_stack, 1);
    m_inspector = new QWidget(m_workspace_splitter);
    m_inspector->setObjectName(QStringLiteral("workspaceInspector"));
    m_inspector->setMinimumWidth(180);
    auto *inspectorLayout = new QVBoxLayout(m_inspector);
    inspectorLayout->setContentsMargins(12, 12, 12, 12);
    buildNoteInspector(inspectorLayout);
    connect(m_outline, &QListWidget::itemActivated, this, [this](QListWidgetItem *item) {
        if (!m_active_view) return;
        auto cursor = editor()->textCursor();
        cursor.setPosition(qBound(0, item->data(Qt::UserRole).toInt(), int(editor()->toPlainText().size())));
        editor()->setTextCursor(cursor);
        if (m_active_view->mode == 2) setViewMode(m_active_view, 0);
        if (m_active_view->mode == 3)
            m_active_view->live->setSourceSelection(cursor.position(), cursor.position());
        focusView(m_active_view);
    });
    m_workspace_splitter->setStretchFactor(0, 0);
    m_workspace_splitter->setStretchFactor(1, 1);
    m_workspace_splitter->setStretchFactor(2, 0);
    m_workspace_splitter->setCollapsible(1, false);
    m_workspace_splitter->setSizes({260, 900, 240});
    m_inspector->hide();
    shellLayout->addWidget(m_workspace_splitter, 1);
    setCentralWidget(shell);
    m_status_label = new QLabel(QStringLiteral("Open a vault to begin · Ctrl+O"), this);
    m_cursor_label = new QLabel(QStringLiteral("Ln 1, Col 1"), this);
    statusBar()->setObjectName(QStringLiteral("workspaceStatus"));
    statusBar()->addWidget(m_status_label, 1);
    m_live_status = new QLabel(this);
    m_live_status->setObjectName(QStringLiteral("liveConnectionStatus"));
    m_live_status->hide();
    statusBar()->addPermanentWidget(m_live_status);
    statusBar()->addPermanentWidget(m_cursor_label);
    m_presence_debounce = new QTimer(this);
    m_presence_debounce->setSingleShot(true);
    m_presence_debounce->setInterval(75);
    connect(m_presence_debounce, &QTimer::timeout, this, &MainWindow::sendPresence);
    m_presence_heartbeat = new QTimer(this);
    m_presence_heartbeat->setInterval(4000);
    connect(m_presence_heartbeat, &QTimer::timeout, this, &MainWindow::sendPresence);
    m_active_session = createDocumentSession();
    m_editor = m_active_session->owner;
}

QTabWidget *MainWindow::createEditorGroup() {
    auto *group = new QTabWidget(this);
    group->setObjectName(QStringLiteral("workspaceTabs"));
    group->setDocumentMode(true);
    group->setTabsClosable(true);
    group->setMovable(true);
    group->setAcceptDrops(true);
    group->tabBar()->setAcceptDrops(true);
    group->tabBar()->setExpanding(false);
    group->tabBar()->setDrawBase(false);
    group->tabBar()->setElideMode(Qt::ElideRight);
    group->tabBar()->setContextMenuPolicy(Qt::CustomContextMenu);
    group->tabBar()->installEventFilter(this);
    group->installEventFilter(this);
    auto *plus = iconButton("plus", "New note", group);
    if (auto *action = findChild<QAction *>(QStringLiteral("newNoteAction"))) plus->setDefaultAction(action);
    else connect(plus, &QToolButton::clicked, this, [this, group] { m_active_group = group; createNote(); });
    group->setCornerWidget(plus);
    connect(group, &QTabWidget::currentChanged, this, [this, group](int index) {
        if (auto *view = viewForPage(group->widget(index))) activateView(view);
    });
    connect(group, &QTabWidget::tabCloseRequested, this, [this, group](int index) { closeView(viewForPage(group->widget(index))); });
    connect(group->tabBar(), &QTabBar::tabBarDoubleClicked, this, [this, group](int index) {
        if (auto *view = viewForPage(group->widget(index))) { view->pinned = true; refreshWorkspace(); }
    });
    connect(group->tabBar(), &QWidget::customContextMenuRequested, this, [this, group](const QPoint &position) {
        const int index = group->tabBar()->tabAt(position);
        if (auto *view = viewForPage(group->widget(index))) activateView(view);
        QMenu menu(this);
        auto *pin = menu.addAction(QStringLiteral("Pin tab"));
        auto *horizontal = menu.addAction(QStringLiteral("Split right"));
        auto *vertical = menu.addAction(QStringLiteral("Split down"));
        auto *move = menu.addAction(QStringLiteral("Move tab to next group"));
        move->setEnabled(m_groups.size() > 1);
        auto *close = menu.addAction(QStringLiteral("Close group"));
        close->setEnabled(m_groups.size() > 1);
        auto *choice = menu.exec(group->tabBar()->mapToGlobal(position));
        if (choice == pin && m_active_view) { m_active_view->pinned = true; refreshWorkspace(); }
        else if (choice == horizontal) splitEditor(Qt::Horizontal);
        else if (choice == vertical) splitEditor(Qt::Vertical);
        else if (choice == move) moveCurrentTab((m_groups.indexOf(group) + 1) % m_groups.size());
        else if (choice == close) closeGroup(group);
    });
    auto *empty = new QLabel(QStringLiteral("Open a note\n\nChoose a file or press Ctrl+K.\nCreate a note with Ctrl+N."), group);
    empty->setObjectName(QStringLiteral("workspaceEmpty"));
    empty->setAlignment(Qt::AlignCenter);
    empty->setAttribute(Qt::WA_TransparentForMouseEvents);
    empty->setGeometry(group->rect().adjusted(0, 48, 0, 0));
    empty->show();
    m_groups.append(group);
    if (!m_active_group) m_active_group = group;
    return group;
}

MainWindow::WorkspaceView *MainWindow::addDocumentView(const std::shared_ptr<DocumentSession> &session, QTabWidget *group, bool pinned) {
    auto *view = new WorkspaceView;
    view->session = session;
    view->key = QUuid::createUuid().toString(QUuid::WithoutBraces);
    view->pinned = pinned;
    view->page = new QWidget(group);
    view->page->installEventFilter(this);
    auto *layout = new QVBoxLayout(view->page);
    layout->setContentsMargins(0, 0, 0, 0);
    view->title = new QLabel(QFileInfo(session->owner->filePath()).completeBaseName(), view->page);
    view->title->setObjectName(QStringLiteral("noteTitle"));
    view->title->setContentsMargins(noteInset(0), 0, noteInset(0), 0);
    view->title->setFixedHeight(44);
    view->findBar = createFindBar(view);
    layout->addWidget(view->findBar);
    layout->addWidget(view->title);
    view->splitter = new QSplitter(Qt::Horizontal, view->page);
    const bool ownerUsed = std::any_of(m_views.begin(), m_views.end(), [session](auto *other) { return other->editor == session->owner; });
    if (!ownerUsed) view->editor = session->owner;
    else {
        view->editor = new editor::MarkdownEditor(view->splitter);
        view->editor->shareWith(session->owner);
    }
    view->editor->installEventFilter(this);
    view->editor->viewport()->installEventFilter(this);
    view->splitter->addWidget(view->editor);
    view->preview = new VaultPreviewBrowser(view->splitter);
    connect(static_cast<VaultPreviewBrowser *>(view->preview), &VaultPreviewBrowser::imageLayoutWidthChanged, view->page, [this, view] {
        view->readingPath.clear();
        refreshDocumentViews(view->session);
    });
    connect(static_cast<VaultPreviewBrowser *>(view->preview), &VaultPreviewBrowser::calloutFoldChanged, view->page, [this, view] {
        view->readingPath.clear();
        refreshDocumentViews(view->session);
    });
    view->preview->setObjectName(QStringLiteral("workspaceReading"));
    view->preview->setOpenLinks(false);
    view->preview->setOpenExternalLinks(false);
    view->preview->installEventFilter(this);
    view->preview->viewport()->installEventFilter(this);
    view->splitter->addWidget(view->preview);
    view->live = new LivePreview(session->owner, view->splitter);
    view->live->installEventFilter(this);
    view->live->viewport()->installEventFilter(this);
    view->splitter->addWidget(view->live);
    auto *editor = view->editor;
    view->sourcePeers = new PeerOverlay(editor, editor->document(),
        [](int position) { return position; }, [editor](const QTextCursor &cursor) { return editor->cursorRect(cursor); });
    view->readingPeers = new PeerOverlay(view->preview, view->preview->document(),
        [view](int position) { return view->readingMap.documentPosition(position); },
        [view](const QTextCursor &cursor) { return view->preview->cursorRect(cursor); });
    view->livePeers = new PeerOverlay(view->live, view->live->document(),
        [view](int position) { return view->live->renderedPosition(position); },
        [view](const QTextCursor &cursor) { return view->live->cursorRect(cursor); });
    connect(view->live, &LivePreview::projectionChanged, view->page, [this, view] {
        if (view->mode == 3) refreshFind(view);
    });
    const auto chooseLink = [this, view](int revision, qsizetype begin, qsizetype end, bool external) {
        insertEditorLink(view, revision, begin, end, external);
    };
    connect(view->editor, &editor::MarkdownEditor::insertLinkRequested, view->page, chooseLink);
    connect(view->live, &LivePreview::insertLinkRequested, view->page, chooseLink);
    connect(view->editor, &editor::MarkdownEditor::markdownEditRequested, view->page,
            [this, view](int revision, const core::TableEdit &edit) { applyMarkdownEdit(view, revision, edit); });
    connect(view->editor, &editor::MarkdownEditor::imageInputRequested, view->page,
        [this, view](const QMimeData *data, int begin, int end) { importImages(view, data, begin, end); });
    connect(view->live, &LivePreview::imageCopyRequested, view->page,
        [this, view](QMimeData *data, const QUrl &url, const QSize &size) {
            QString relative;
            if (url.isLocalFile()) relative = m_vault.relativePath(url.toLocalFile());
            else if (url.scheme() == u"lotus-note") {
                relative = url.path(QUrl::FullyDecoded);
                while (relative.startsWith(u'/')) relative.remove(0, 1);
            } else if (url.isRelative()) relative = QDir(QFileInfo(view->editor->filePath()).path()).relativeFilePath(
                QUrl::fromLocalFile(view->editor->filePath()).resolved(url).toLocalFile());
            QString absolute;
            if (!m_vault.resolvePath(relative, &absolute)) return;
            const QJsonObject info{{"vault",m_vault.rootPath()},{"path",relative},
                                   {"width",size.width()},{"height",size.height()}};
            data->setData(imageReferenceMime,QJsonDocument(info).toJson(QJsonDocument::Compact));
        });
    connect(view->live, &LivePreview::imageInputRequested, view->page,
        [this, view](const QMimeData *data, int begin, int end) { importImages(view, data, begin, end); });
    connect(view->live, &LivePreview::tableEditRequested, view->page, [this, view](int revision, const core::TableEdit &edit) {
        applyMarkdownEdit(view, revision, edit);
    });
    connect(view->live, &VaultPreviewBrowser::geoGebraSaveRequested, view->page,
            [this, view](const core::GeoGebraSpec &spec, const QByteArray &ggbBytes) {
                saveGeoGebraState(view, spec, ggbBytes);
            });
    connect(view->live, &VaultPreviewBrowser::geoGebraExportRequested, view->page,
            [this, view](const core::GeoGebraSpec &spec, const QByteArray &ggbBytes) {
                exportGeoGebraAttachment(view, spec, ggbBytes);
            });
    connect(view->live, &VaultPreviewBrowser::geoGebraMetadataChanged, view->page,
            [this, view](const core::GeoGebraSpec &spec) {
                updateGeoGebraMetadata(view, spec);
            });
    connect(view->live, &VaultPreviewBrowser::geoGebraConvertToLatexRequested, view->page,
            [this, view](const core::GeoGebraSpec &spec) {
                convertGeoGebraToLatex(view, spec);
            });
    connect(view->live, &LivePreview::tableInteractionStarted, this, &MainWindow::dismissLinkCompletion);
    connect(view->editor->document(), &QTextDocument::contentsChange, view->page,
        [this, view](int, int removed, int added) {
            if ((removed || added) && m_active_view == view &&
                (m_link_view_key == view->key || m_is_applying_remote_update))
                dismissLinkCompletion();
        });
    view->splitter->setSizes({500, 500});
    layout->addWidget(view->splitter, 1);
    connect(view->preview, &QTextBrowser::anchorClicked, this, [this, view](const QUrl &url) { activateView(view); onPreviewLinkClicked(url); });
    connect(view->live, &QTextBrowser::anchorClicked, this, [this, view](const QUrl &url) { activateView(view); onPreviewLinkClicked(url); });
    connect(view->live, &LivePreview::saveRequested, this, [this, session] {
        if (session->owner->saveFile()) publishPending(session->id, true);
    });
    connect(view->live, &LivePreview::undoRequested, this, [view](bool redo) {
        if (redo) view->editor->redo();
        else view->editor->undo();
    });
    connect(view->live, &LivePreview::sourceSelectionChanged, this, [this, view] {
        if (m_active_view == view && view->mode == 3) {
            onCursorPositionChanged();
            queuePresence();
        }
    });
    connect(view->editor, &QPlainTextEdit::cursorPositionChanged, this, [this, view] {
        if (m_active_view == view) onCursorPositionChanged();
    });
    connect(view->editor, &QPlainTextEdit::selectionChanged, view->page, [this, view] {
        if (m_active_view == view && view->mode < 2) queuePresence();
    });
    connect(view->editor, &QPlainTextEdit::cursorPositionChanged, view->page, [this, view] {
        if (m_active_view == view && view->mode < 2) queuePresence();
    });
    connect(view->preview, &QTextBrowser::selectionChanged, view->page, [this, view] {
        if (m_active_view == view && view->mode == 2) queuePresence();
    });
    connect(view->editor->verticalScrollBar(), &QScrollBar::valueChanged, view->page, [view](int value) {
        if (view->mode == 1 && view->editor->verticalScrollBar()->maximum() > 0)
            view->preview->verticalScrollBar()->setValue(qRound(double(value) / view->editor->verticalScrollBar()->maximum() * view->preview->verticalScrollBar()->maximum()));
    });
    m_views.append(view);
    group->addTab(view->page, QFileInfo(session->owner->filePath()).completeBaseName());
    group->setCurrentWidget(view->page);
    setViewMode(view, 3);
    refreshDocumentViews(session);
    activateView(view);
    return view;
}

MainWindow::WorkspaceView *MainWindow::viewForPage(QWidget *page) const {
    for (auto *view : m_views) if (view->page == page) return view;
    return nullptr;
}
QTabWidget *MainWindow::groupForView(WorkspaceView *view) const {
    if (!view) return nullptr;
    for (auto *group : m_groups) if (group->indexOf(view->page) >= 0) return group;
    return nullptr;
}
std::shared_ptr<MainWindow::DocumentSession> MainWindow::sessionForId(const QString &id) const {
    if (id.isEmpty()) return {};
    for (const auto &session : m_sessions) if (session->id == id) return session;
    return {};
}
void MainWindow::applyMarkdownEdit(WorkspaceView *view, int revision, const core::TableEdit &edit) {
    if (!view || view != m_active_view || view->mode == 2 || edit.edits.isEmpty() || m_path_resolution_pending) return;
    const QPointer<QWidget> page(view->page);
    if (!applySessionEdit(view->session, revision, edit) || !page || view != m_active_view || edit.caret < 0) return;
    const auto document = view->editor->document();
    const int caret = qBound(0, int(edit.caret), document->characterCount() - 1);
    if (view->mode == 3) view->live->setSourceSelection(caret, caret);
    else { QTextCursor cursor(document); cursor.setPosition(caret); view->editor->setTextCursor(cursor); }
}

bool MainWindow::applySessionEdit(const std::shared_ptr<DocumentSession> &session, int revision, const core::TableEdit &edit) {
    auto *document = session->owner->document();
    if (m_path_resolution_pending || edit.edits.isEmpty() || session->owner->isReadOnly() || !session->replica || m_access_revoked) return false;
    if (document->revision() != revision) {
        statusBar()->showMessage(tr("The note changed. Open the menu and try again."), 4000);
        return false;
    }
    DocumentScope scope(*this, session);
    try {
        if (QString::fromStdString(session->replica->getText()) != session->owner->toPlainText()) return false;
        QList<QByteArray> bytes;
        std::vector<LotusCoreTextEdit> operations;
        bytes.reserve(edit.edits.size());
        operations.reserve(edit.edits.size());
        for (const auto &part : edit.edits) {
            bytes.append(part.inserted.toUtf8());
            operations.push_back({uint32_t(part.position), uint32_t(part.removed),
                                  bytes.last().constData(), size_t(bytes.last().size())});
        }
        if (m_sync_worker) m_sync_worker->protectDocument(session->id, true);
        session->replica->applyLocalEdits(operations);
        session->local_edits = true;
        session->pending = true;
        {
            const QScopedValueRollback projecting(m_is_applying_remote_update, true);
            QTextCursor cursor(document);
            cursor.beginEditBlock();
            for (auto it = edit.edits.crbegin(); it != edit.edits.crend(); ++it) {
                cursor.setPosition(it->position);
                cursor.setPosition(it->position + it->removed, QTextCursor::KeepAnchor);
                cursor.insertText(it->inserted);
            }
            cursor.endEditBlock();
            document->setModified(true);
        }
        for (auto *view : m_views) if (view->session == session) view->pinned = true;
        scheduleAutosave(session);
        persistEditorChanges();
        refreshVaultSearch();
        refreshDocumentViews(session);
        refreshInspector();
        return true;
    } catch (const std::exception &error) {
        showPersistenceError(QString::fromUtf8(error.what()));
    }
    return false;
}

void MainWindow::activateView(WorkspaceView *view) {
    if (!view || !m_views.contains(view)) return;
    if (m_active_view && m_active_view != view) m_active_view->live->cancelTableDrag();
    if (m_active_view != view) dismissLinkCompletion();
    m_active_view = view;
    refreshSharingActions();
    m_active_group = groupForView(view);
    m_active_session = view->session;
    m_editor = m_active_session->owner;
    if (m_active_group && m_active_group->currentWidget() != view->page) m_active_group->setCurrentWidget(view->page);
    const auto relative = m_vault.relativePath(m_editor->filePath());
    m_plugin_manager.setActiveNote(relative, m_editor->toPlainText());
    if (!m_restoring_workspace && !view->session->id.isEmpty() && !relative.isEmpty()) {
        m_recent_note_ids.removeAll(view->session->id);
        m_recent_note_ids.prepend(view->session->id);
        if (m_recent_note_ids.size() > maxRecentNotes) m_recent_note_ids.removeLast();
    }
    if (!m_navigating && !m_restoring_workspace && !relative.isEmpty()
        && (m_history_position < 0 || m_history.value(m_history_position) != relative)) {
        while (m_history.size() > m_history_position + 1) m_history.removeLast();
        m_history.append(relative);
        m_history_position = m_history.size() - 1;
    }
    refreshWorkspace();
    queuePresence();
}
void MainWindow::focusView(WorkspaceView *view) {
    if (!view) return;
    if (view->mode == 3) view->live->setFocus();
    else if (view->mode == 2) view->preview->setFocus();
    else view->editor->setFocus();
}
void MainWindow::setViewMode(WorkspaceView *view, int mode) {
    if (!view) return;
    const auto previous = view->mode;
    const auto sourceCursor = view->editor->textCursor();
    const int anchor = previous == 3 ? view->live->sourceAnchor() : previous == 2
        ? view->readingMap.sourcePosition(view->preview->textCursor().anchor()) : sourceCursor.anchor();
    const int head = previous == 3 ? view->live->sourcePosition() : previous == 2
        ? view->readingMap.sourcePosition(view->preview->textCursor().position()) : sourceCursor.position();
    if (m_active_view == view && view->mode != mode) dismissLinkCompletion();
    const bool focused = view == m_active_view && QApplication::focusWidget() &&
        (view->page == QApplication::focusWidget() || view->page->isAncestorOf(QApplication::focusWidget()));
    view->mode = qBound(0, mode, 3);
    view->editor->setVisible(view->mode < 2);
    view->preview->setVisible(view->mode == 1 || view->mode == 2);
    view->live->setVisible(view->mode == 3);
    const auto inset = noteInset(view->mode == 1 ? view->editor->width() : view->page->width());
    view->title->setContentsMargins(inset, 0, inset, 0);
    refreshDocumentViews(view->session);
    if (previous != view->mode) {
        const int length = view->editor->document()->characterCount() - 1;
        const int begin = qBound(0, anchor, length), end = qBound(0, head, length);
        if (view->mode == 3) view->live->setSourceSelection(begin, end);
        else if (view->mode == 2) {
            auto cursor = view->preview->textCursor();
            cursor.setPosition(view->readingMap.documentPosition(begin));
            cursor.setPosition(view->readingMap.documentPosition(end), QTextCursor::KeepAnchor);
            view->preview->setTextCursor(cursor);
        } else {
            auto cursor = view->editor->textCursor();
            cursor.setPosition(begin);
            cursor.setPosition(end, QTextCursor::KeepAnchor);
            view->editor->setTextCursor(cursor);
        }
    }
    refreshWorkspace();
    if (focused) focusView(view);
    if (m_active_view == view) queuePresence();
}
void MainWindow::refreshDocumentViews(const std::shared_ptr<DocumentSession> &session) {
    for (auto *view : m_views) {
        if (view->session != session) continue;
        view->editor->setReadOnly(session->owner->isReadOnly());
        if (auto *group = groupForView(view)) {
            const auto index = group->indexOf(view->page);
            const auto path = session->owner->filePath();
            const auto title = QFileInfo(path).completeBaseName();
            view->title->setText(title);
            auto *close = qobject_cast<QToolButton *>(group->tabBar()->tabButton(index, QTabBar::RightSide));
            if (!close) {
                close = iconButton("close", "Close tab", group->tabBar());
                close->setFixedSize(20, 20);
                close->setMinimumSize(20, 20);
                close->setIconSize(QSize(14, 14));
                group->tabBar()->setTabButton(index, QTabBar::RightSide, close);
                connect(close, &QToolButton::clicked, view->page, [this, view] { closeView(view); });
            }
            group->setTabText(index, title + (session->failed ? QStringLiteral(" !") : session->owner->document()->isModified() ? QStringLiteral(" •") : QString()));
            group->setTabToolTip(index, (view->pinned ? QString() : QStringLiteral("Preview · double-click to pin\n")) + m_vault.relativePath(path));
            if (auto *close = qobject_cast<QAbstractButton *>(group->tabBar()->tabButton(index, QTabBar::RightSide))) close->setIcon(workspaceIcon("close"));
            group->tabBar()->setTabTextColor(index, QColor(session->failed ? WorkspaceTheme::error : view->pinned ? WorkspaceTheme::text : WorkspaceTheme::muted));
        }
        if (view->mode == 1 || view->mode == 2) {
            const auto markdown = session->owner->toPlainText();
            const auto path = session->owner->filePath();
            if (view->readingPath != path || view->readingMarkdown != markdown) {
                const int scroll = view->preview->verticalScrollBar()->value();
                static_cast<VaultPreviewBrowser *>(view->preview)->setNote(m_vault.rootPath(), m_vault.relativePath(path));
                view->readingMap = static_cast<VaultPreviewBrowser *>(view->preview)->renderMarkdown(markdown);
                view->readingMarkdown = markdown;
                view->readingPath = path;
                view->preview->verticalScrollBar()->setValue(scroll);
            }
        } else if (view->mode == 3) {
            view->live->setNote(m_vault.rootPath(), m_vault.relativePath(session->owner->filePath()));
            view->live->setEditable(!session->owner->isReadOnly());
            view->live->refresh();
        }
        refreshFind(view);
    }
    refreshPeers(session);
}
void MainWindow::queueEmbedRefresh() {
    if (m_embed_refresh_queued) return;
    m_embed_refresh_queued = true;
    QTimer::singleShot(0, this, [this] {
        m_embed_refresh_queued = false;
        QSet<DocumentSession *> reading;
        for (auto *view : m_views) {
            if (!view->session->owner->toPlainText().contains(QStringLiteral("![["))) continue;
            if (view->mode == 3) view->live->invalidateProjection();
            else if (view->mode == 1 || view->mode == 2) {
                view->readingPath.clear();
                reading.insert(view->session.get());
            }
        }
        for (const auto &session : m_sessions)
            if (reading.contains(session.get())) refreshDocumentViews(session);
    });
}

void MainWindow::refreshWorkspace() {
    if (!m_vault_name) return;
    if (m_sidebar_stack->currentIndex() == 3) refreshBookmarks();
    refreshLiveDocuments();
    for (auto *group : m_groups) if (auto *empty = group->findChild<QLabel *>(QStringLiteral("workspaceEmpty"), Qt::FindDirectChildrenOnly)) empty->setVisible(group->count() == 0);
    m_vault_name->setText(m_vault.isOpen() ? m_vault.name() : QStringLiteral("Open a vault · Ctrl+O"));
    const auto session = m_active_view ? m_active_view->session : m_active_session;
    if (!session) return;
    const auto relative = m_active_view ? m_vault.relativePath(session->owner->filePath()) : QString();
    m_breadcrumbs->setText(relative.isEmpty() ? QStringLiteral("Your workspace") : relative);
    m_source_button->setEnabled(m_active_view != nullptr);
    m_reading_button->setEnabled(m_active_view != nullptr);
    m_live_button->setEnabled(m_active_view != nullptr);
    if (auto *actions = findChild<QToolButton *>("noteActions")) actions->setEnabled(m_active_view != nullptr);
    if (auto *action = findChild<QAction *>("sourceModeAction")) action->setChecked(m_active_view && m_active_view->mode == 0);
    if (auto *action = findChild<QAction *>("readingModeAction")) action->setChecked(m_active_view && m_active_view->mode == 2);
    if (auto *action = findChild<QAction *>("livePreviewModeAction")) action->setChecked(m_active_view && m_active_view->mode == 3);
    if (m_active_view) {
        setWindowTitle(QStringLiteral("%1 — %2 · Lotus").arg(QFileInfo(relative).completeBaseName(), m_vault.name()));
        if (!session->warning.isEmpty()) { m_warning_banner->setText(session->warning); m_warning_banner->show(); }
        else if (!session->failed && m_projection_error.isEmpty()) m_warning_banner->hide();
        onCursorPositionChanged();
    }
    refreshInspector();
}
void MainWindow::refreshInspector() {
    if (!m_outline) return;
    m_outline->clear();
    scheduleNoteInspectorRefresh();
    if (!m_active_view) return;
    bool fenced = false;
    int position = 0;
    const QRegularExpression heading(QStringLiteral("^(#{1,6})\\s+(.+?)\\s*#*\\s*$"));
    for (const auto &line : m_active_view->editor->toPlainText().split('\n')) {
        if (line.trimmed().startsWith("```") || line.trimmed().startsWith("~~~")) fenced = !fenced;
        const auto match = heading.match(line);
        if (!fenced && match.hasMatch()) {
            auto *item = new QListWidgetItem(QString(match.captured(1).size() - 1, QLatin1Char(' ')) + match.captured(2), m_outline);
            item->setData(Qt::UserRole, position);
        }
        position += line.size() + 1;
    }
}
void MainWindow::showSidebar(int page) {
    if (auto *heading = findChild<QLabel *>(QStringLiteral("sidebarHeading")))
        heading->setText(page == 1 ? QStringLiteral("SEARCH") : page == 2 ? QStringLiteral("ATTACHMENTS") : page == 3 ? QStringLiteral("BOOKMARKS") : QStringLiteral("EXPLORER"));
    if (m_sidebar->isVisible() && m_sidebar_stack->currentIndex() == page && page == 0) m_sidebar->hide();
    else { m_sidebar->show(); m_sidebar_stack->setCurrentIndex(page); }
    if (page == 1) m_vault_search->focusQuery();
    if (page == 3) refreshBookmarks();
}
void MainWindow::refreshAttachments() {
    if (!m_attachment_entries) return;
    QString selected;
    if (auto *item = m_attachment_entries->currentItem()) selected = item->text(0);
    m_attachment_entries->clear();
    for (const auto &status : m_attachment_statuses) {
        auto *item = new QTreeWidgetItem(m_attachment_entries, {status.path, status.state, QStringLiteral("%1 / %2").arg(status.offset).arg(status.total_size)});
        item->setToolTip(0, status.error);
        if (status.path == selected) m_attachment_entries->setCurrentItem(item);
    }
}

QTabWidget *MainWindow::splitGroup(Qt::Orientation orientation) {
    if (!m_active_group) return nullptr;
    auto *old = m_active_group;
    auto *parentSplitter = qobject_cast<QSplitter *>(old->parentWidget());
    auto *next = createEditorGroup();
    if (parentSplitter && parentSplitter->orientation() == orientation) {
        parentSplitter->insertWidget(parentSplitter->indexOf(old) + 1, next);
    } else {
        auto *splitter = new QSplitter(orientation);
        splitter->setChildrenCollapsible(false);
        if (parentSplitter) parentSplitter->replaceWidget(parentSplitter->indexOf(old), splitter);
        else {
            m_right_stack->removeWidget(m_group_root);
            m_group_root = splitter;
            m_right_stack->insertWidget(0, splitter);
            m_right_stack->setCurrentIndex(0);
        }
        splitter->addWidget(old);
        splitter->addWidget(next);
        splitter->setSizes({500, 500});
    }
    old->show();
    next->show();
    if (auto *splitter = qobject_cast<QSplitter *>(old->parentWidget())) {
        QList<int> sizes;
        for (int i = 0; i < splitter->count(); ++i) sizes.append(500);
        splitter->setSizes(sizes);
    }
    return next;
}

bool MainWindow::splitEditor(Qt::Orientation orientation) {
    if (!m_active_view) return false;
    auto *source = m_active_view;
    auto *next = splitGroup(orientation);
    if (!next) return false;
    auto *view = addDocumentView(source->session, next, true);
    view->editor->setTextCursor(source->editor->textCursor());
    setViewMode(view, source->mode);
    if (source->mode == 3) view->live->setSourceSelection(source->live->sourceAnchor(), source->live->sourcePosition());
    focusView(view);
    saveWorkspace();
    return true;
}
bool MainWindow::moveCurrentTab(int group_index) {
    if (!m_active_view || group_index < 0 || group_index >= m_groups.size()) return false;
    auto *view = m_active_view;
    auto *source = groupForView(view);
    auto *target = m_groups[group_index];
    if (source == target) return true;
    const QSignalBlocker blockSource(source), blockTarget(target);
    source->removeTab(source->indexOf(view->page));
    target->addTab(view->page, QFileInfo(view->session->owner->filePath()).completeBaseName());
    target->setCurrentWidget(view->page);
    view->pinned = true;
    activateView(view);
    refreshDocumentViews(view->session);
    saveWorkspace();
    return true;
}
bool MainWindow::closeCurrentTab() { return closeView(m_active_view); }
bool MainWindow::closeView(WorkspaceView *view, bool prompt) {
    if (!view) return true;
    if (m_active_view == view) dismissLinkCompletion();
    auto session = view->session;
    const auto count = std::count_if(m_views.begin(), m_views.end(), [session](auto *other) { return other->session == session; });
    if (count == 1 && prompt) {
        DocumentScope scope(*this, session);
        if (!maybeSavePrompt()) return false;
    }
    auto *group = groupForView(view);
    if (view->editor == session->owner) { session->owner->setParent(this); session->owner->hide(); }
    delete view->sourcePeers;
    m_views.removeOne(view);
    if (m_active_view == view) m_active_view = nullptr;
    if (group) {
        const QSignalBlocker blocker(group);
        group->removeTab(group->indexOf(view->page));
    }
    delete view->page;
    delete view;
    if (!m_active_view && !m_views.isEmpty()) {
        auto *next = group ? viewForPage(group->currentWidget()) : nullptr;
        activateView(next ? next : m_views.last());
    }
    if (!m_active_view) { m_active_session = session; m_editor = session->owner; }
    refreshWorkspace();
    queuePresence();
    saveWorkspace();
    return true;
}
bool MainWindow::closeGroup(QTabWidget *group) {
    if (!group || m_groups.size() < 2) return false;
    while (group->count()) if (!closeView(viewForPage(group->widget(0)))) return false;
    m_groups.removeOne(group);
    if (m_active_group == group) m_active_group = m_groups.first();
    group->hide();
    group->setParent(nullptr);
    group->deleteLater();
    saveWorkspace();
    return true;
}
bool MainWindow::maybeSaveAll() {
    for (const auto &session : m_sessions) {
        DocumentScope scope(*this, session);
        if (!maybeSavePrompt()) return false;
    }
    return true;
}
bool MainWindow::persistAllEditors() {
    bool success = true;
    for (const auto &session : m_sessions) {
        if (session->owner->filePath().isEmpty()) continue;
        DocumentScope scope(*this, session);
        if (!persistEditorChanges()) success = false;
    }
    return success;
}
QSet<QString> MainWindow::ownedEditorPaths() const {
    QSet<QString> owned;
    for (const auto &session : m_sessions) if (!session->owner->filePath().isEmpty()
        && (session->owner->document()->isModified() || session->pending || session->failed || session->owner->isReadOnly()))
        owned.insert(session->owner->filePath());
    return owned;
}
void MainWindow::clearWorkspace() {
    dismissLinkCompletion();
    m_active_view = nullptr;
    for (const auto &session : m_sessions) { session->owner->setParent(this); session->owner->hide(); }
    for (auto *view : m_views) delete view;
    m_views.clear();
    m_groups.clear();
    m_active_group = nullptr;
    if (m_group_root) { m_right_stack->removeWidget(m_group_root); delete m_group_root; }
    for (const auto &session : m_sessions) {
        disconnect(session->owner->document(), nullptr, this, nullptr);
        delete session->owner;
    }
    m_sessions.clear();
    m_active_session = createDocumentSession();
    m_editor = m_active_session->owner;
    m_group_root = createEditorGroup();
    m_right_stack->insertWidget(0, m_group_root);
    m_right_stack->setCurrentIndex(0);
    m_history.clear();
    m_history_position = -1;
    m_recent_note_ids.clear();
    m_vault_search->setVault({});
    m_outline->clear();
    m_backlinks->clear();
    m_mentions->clear();
    m_properties->clear();
    m_tags->clear();
    scheduleNoteInspectorRefresh();
    m_attachment_entries->clear();
}

void MainWindow::navigateHistory(int offset) {
    const int position = m_history_position + offset;
    if (position < 0 || position >= m_history.size()) return;
    const QScopedValueRollback<bool> navigating(m_navigating, true);
    if (openFile(m_vault.absolutePath(m_history[position]))) m_history_position = position;
}
void MainWindow::createNote() {
    createNoteWithName(QStringLiteral("Untitled.md"));
}

void MainWindow::createNoteWithName(const QString &name) {
    if (vaultWriteRestricted()) return;
    if (!m_vault.isOpen()) { onActionOpenVault(); return; }
    bool accepted = false;
    auto relative = QInputDialog::getText(this, QStringLiteral("New note"), QStringLiteral("Note path"), QLineEdit::Normal, name, &accepted).trimmed();
    if (!accepted || relative.isEmpty()) return;
    if (!markdownPath(relative)) relative += QStringLiteral(".md");
    QString path, error;
    if (!m_vault.resolvePath(relative, &path, &error)) { onSyncFailed(error); return; }
    const auto result = core::AtomicFile::writeAtomicPreserving(path, {}, m_vault.rootPath() + QStringLiteral("/.lotus/recovery"), {}, false);
    if (!result.success) { onSyncFailed(result.error_message); return; }
    if (openFile(path) && m_active_view) { m_active_view->pinned = true; focusView(m_active_view); }
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event) {
    for (auto *view : m_views) {
        if ((watched == view->page || (view->mode == 1 && watched == view->editor)) && event->type() == QEvent::Resize) {
            const int margin = noteInset(view->mode == 1 ? view->editor->width() : view->page->width());
            view->title->setContentsMargins(margin, 0, margin, 0);
        }
        if (watched == view->editor || watched == view->editor->viewport() || watched == view->preview || watched == view->preview->viewport()
            || watched == view->live || watched == view->live->viewport() || watched == view->findQuery) {
            if (event->type() == QEvent::FocusIn || event->type() == QEvent::MouseButtonPress) activateView(view);
            if ((watched == view->editor || watched == view->editor->viewport() ||
                 watched == view->live || watched == view->live->viewport()) &&
                filterLinkCompletion(view, event)) return true;
            if (view->mode < 2 && watched == view->editor->viewport() && event->type() == QEvent::MouseButtonRelease) {
                const auto *mouse = static_cast<QMouseEvent *>(event);
                if (mouse->button() == Qt::LeftButton && mouse->modifiers() == Qt::ControlModifier) {
                    activateView(view);
                    if (openSourceLinkAt(view->editor->cursorForPosition(mouse->position().toPoint()).position())) return true;
                }
            }
            return QMainWindow::eventFilter(watched, event);
        }
    }
    for (auto *group : m_groups) if (watched == group || watched == group->tabBar()) {
        if (event->type() == QEvent::Resize && watched == group) {
            if (auto *empty = group->findChild<QLabel *>(QStringLiteral("workspaceEmpty"), Qt::FindDirectChildrenOnly))
                empty->setGeometry(group->rect().adjusted(0, 48, 0, 0));
        }
        if (event->type() == QEvent::MouseButtonPress && watched == group->tabBar()) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            const auto index = group->tabBar()->tabAt(mouse->position().toPoint());
            group->setProperty("dragStart", mouse->position().toPoint());
            group->setProperty("dragKey", viewForPage(group->widget(index)) ? viewForPage(group->widget(index))->key : QString());
        } else if (event->type() == QEvent::MouseMove && watched == group->tabBar()) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if ((mouse->buttons() & Qt::LeftButton) && !group->tabBar()->rect().contains(mouse->position().toPoint())
                && (mouse->position().toPoint() - group->property("dragStart").toPoint()).manhattanLength() >= QApplication::startDragDistance()
                && !group->property("dragKey").toString().isEmpty()) {
                auto *drag = new QDrag(group);
                auto *mime = new QMimeData;
                mime->setData("application/x-lotus-tab", group->property("dragKey").toString().toUtf8());
                drag->setMimeData(mime);
                drag->exec(Qt::MoveAction);
                group->setProperty("dragKey", QString());
                return true;
            }
        } else if (event->type() == QEvent::DragEnter) {
            auto *drag = static_cast<QDragEnterEvent *>(event);
            const auto key = QString::fromUtf8(drag->mimeData()->data("application/x-lotus-tab"));
            for (auto *view : m_views) if (view->key == key) { drag->acceptProposedAction(); return true; }
        } else if (event->type() == QEvent::Drop) {
            auto *drop = static_cast<QDropEvent *>(event);
            const auto key = QString::fromUtf8(drop->mimeData()->data("application/x-lotus-tab"));
            for (auto *view : m_views) if (view->key == key) {
                activateView(view); moveCurrentTab(m_groups.indexOf(group)); drop->acceptProposedAction(); return true;
            }
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

QJsonObject MainWindow::serializeLayout(QWidget *widget) const {
    if (auto *splitter = qobject_cast<QSplitter *>(widget)) {
        QJsonArray children, sizes;
        for (int i = 0; i < splitter->count(); ++i) { children.append(serializeLayout(splitter->widget(i))); sizes.append(splitter->sizes()[i]); }
        return {{"orientation", splitter->orientation() == Qt::Horizontal ? "horizontal" : "vertical"}, {"children", children}, {"sizes", sizes}};
    }
    QJsonArray tabs;
    auto *group = qobject_cast<QTabWidget *>(widget);
    if (!group) return {};
    for (int i = 0; i < group->count(); ++i) {
        auto *view = viewForPage(group->widget(i));
        if (!view || view->session->id.isEmpty()) continue;
        tabs.append(QJsonObject{{"id", view->session->id}, {"mode", view->mode}, {"pinned", view->pinned},
            {"cursor", view->editor->textCursor().position()}, {"anchor", view->editor->textCursor().anchor()},
            {"liveCursor", view->live->sourcePosition()}, {"liveAnchor", view->live->sourceAnchor()},
            {"liveScroll", view->live->verticalScrollBar()->value()},
            {"scroll", view->editor->verticalScrollBar()->value()}, {"readingScroll", view->preview->verticalScrollBar()->value()}});
    }
    return {{"tabs", tabs}, {"active", group->currentIndex()}, {"focused", group == m_active_group}};
}
void MainWindow::saveWorkspace() {
    if (!m_vault.isOpen() || m_restoring_workspace) return;
    QJsonArray sizes;
    for (int size : m_workspace_splitter->sizes()) sizes.append(size);
    const QJsonObject object{{"version", 1}, {"layout", serializeLayout(m_group_root)}, {"panels", sizes},
        {"recentNotes", QJsonArray::fromStringList(m_recent_note_ids)},
        {"sidebar", !m_sidebar->isHidden()}, {"inspector", !m_inspector->isHidden()}, {"sidebarPage", m_sidebar_stack->currentIndex()}};
    const auto result = core::AtomicFile::writeAtomic(m_vault.rootPath() + QStringLiteral("/.lotus/workspace.json"), QJsonDocument(object).toJson(QJsonDocument::Compact));
    if (!result.success) m_status_label->setText(QStringLiteral("Workspace layout could not be saved: ") + result.error_message);
}
QWidget *MainWindow::restoreLayout(const QJsonObject &object, int depth, int &views) {
    if (depth > 8 || views >= 100 || m_groups.size() >= 16) return nullptr;
    if (object.contains("children")) {
        const auto children = object.value("children").toArray();
        if (children.isEmpty() || children.size() > 16) return nullptr;
        auto *splitter = new QSplitter(object.value("orientation").toString() == "vertical" ? Qt::Vertical : Qt::Horizontal);
        splitter->setChildrenCollapsible(false);
        for (const auto &child : children) if (auto *widget = restoreLayout(child.toObject(), depth + 1, views)) splitter->addWidget(widget);
        QList<int> sizes;
        for (const auto &size : object.value("sizes").toArray()) sizes.append(qBound(1, size.toInt(1), 10000));
        if (sizes.size() == splitter->count()) splitter->setSizes(sizes);
        if (!splitter->count()) { delete splitter; return nullptr; }
        return splitter;
    }
    auto *group = createEditorGroup();
    for (const auto &tabValue : object.value("tabs").toArray()) {
        if (++views > 100) break;
        const auto tab = tabValue.toObject();
        const auto id = tab.value("id").toString();
        if (id.isEmpty()) continue;
        const auto record = m_change_queue.document(id);
        if (!record || record->deleted || !m_change_queue.lastError().isEmpty()) continue;
        QString path;
        if (!markdownPath(record->relative_path) || !m_vault.resolvePath(record->relative_path, &path)) continue;
        const auto session = sessionForId(id);
        WorkspaceView *view = nullptr;
        if (session) view = addDocumentView(session, group, tab.value("pinned").toBool(true));
        else {
            m_active_group = group;
            if (!openFile(path)) continue;
            view = m_active_view;
        }
        if (!view) continue;
        view->pinned = tab.value("pinned").toBool(true);
        setViewMode(view, qBound(0, tab.value("mode").toInt(), 3));
        auto cursor = view->editor->textCursor();
        const int length = view->editor->toPlainText().size();
        cursor.setPosition(qBound(0, tab.value("anchor").toInt(), length));
        cursor.setPosition(qBound(0, tab.value("cursor").toInt(), length), QTextCursor::KeepAnchor);
        view->editor->setTextCursor(cursor);
        view->editor->verticalScrollBar()->setValue(qMax(0, tab.value("scroll").toInt()));
        const int sourceScroll = qMax(0, tab.value("scroll").toInt());
        const int readingScroll = qMax(0, tab.value("readingScroll").toInt());
        const int liveScroll = qMax(0, tab.value("liveScroll").toInt());
        if (view->mode == 3) view->live->setSourceSelection(tab.value("liveAnchor").toInt(), tab.value("liveCursor").toInt());
        view->preview->verticalScrollBar()->setValue(readingScroll);
        // Reading is laid out only after the restored splitter enters the visible stack.
        QTimer::singleShot(0, view->page, [view, sourceScroll, readingScroll, liveScroll] {
            view->editor->verticalScrollBar()->setValue(sourceScroll);
            view->preview->verticalScrollBar()->setValue(readingScroll);
            view->live->verticalScrollBar()->setValue(liveScroll);
        });
    }
    group->setCurrentIndex(qBound(0, object.value("active").toInt(), qMax(0, group->count() - 1)));
    group->setProperty("restoreFocused", object.value("focused").toBool());
    return group;
}
void MainWindow::restoreWorkspace() {
    QByteArray bytes;
    QString error;
    if (!core::AtomicFile::readMetadata(m_vault.rootPath() + QStringLiteral("/.lotus/workspace.json"), &bytes, &error)) {
        m_status_label->setText(QStringLiteral("Workspace layout could not be read: ") + error);
        return;
    }
    if (bytes.isEmpty() || bytes.size() > 1024 * 1024) return;
    const auto object = QJsonDocument::fromJson(bytes).object();
    if (object.value("version").toInt() != 1 || !object.value("layout").isObject()) return;
    m_recent_note_ids.clear();
    for (const auto &value : object.value("recentNotes").toArray()) {
        const auto id = value.toString();
        if (!QUuid(id).isNull() && !m_recent_note_ids.contains(id)) m_recent_note_ids.append(id);
        if (m_recent_note_ids.size() >= maxRecentNotes) break;
    }
    const QScopedValueRollback<bool> restoring(m_restoring_workspace, true);
    auto *oldRoot = m_group_root;
    m_groups.clear();
    m_active_group = nullptr;
    int views = 0;
    auto *root = restoreLayout(object.value("layout").toObject(), 0, views);
    if (!root) root = createEditorGroup();
    m_right_stack->removeWidget(oldRoot);
    delete oldRoot;
    m_group_root = root;
    m_right_stack->insertWidget(0, root);
    m_right_stack->setCurrentIndex(0);
    for (auto *group : m_groups) if (group->property("restoreFocused").toBool()) {
        if (auto *view = viewForPage(group->currentWidget())) activateView(view);
        break;
    }
    QList<int> sizes;
    for (const auto &size : object.value("panels").toArray()) sizes.append(qBound(0, size.toInt(), 10000));
    if (sizes.size() == 3) m_workspace_splitter->setSizes(sizes);
    m_sidebar->setVisible(object.value("sidebar").toBool(true));
    m_inspector->setVisible(object.value("inspector").toBool(false));
    const auto sidebarPage = qBound(0, object.value("sidebarPage").toInt(), 3);
    if (sidebarPage == 3) {
        showSidebar(3);
        m_sidebar->setVisible(object.value("sidebar").toBool(true));
    } else {
        m_sidebar_stack->setCurrentIndex(sidebarPage);
    }
}

} // namespace ui
