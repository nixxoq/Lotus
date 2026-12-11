#pragma once

#include <QMainWindow>
#include <QTreeView>
#include <QFileSystemModel>
#include <QSortFilterProxyModel>
#include <QDir>
#include <QLabel>
#include <QSplitter>
#include <QSet>
#include <QTabWidget>
#include <QJsonObject>

#include "core/vault.hpp"
#include "core/markdown_renderer.hpp"
#include "editor/markdown_editor.hpp"
#include "index/database.hpp"
#include "plugin/plugin_manager.hpp"
#include "sync/change_queue.hpp"
#include "sync/document_handle.hpp"
#include "sync/http_transport.hpp"
#include "sync/sync_worker.hpp"

class QTextBrowser;
class QStackedWidget;
class QCloseEvent;
class QDialog;
class QListWidget;
class QListWidgetItem;
class QLineEdit;
class QMimeData;
class QToolButton;
class QTreeWidget;
class QTimer;
class QCheckBox;
class QShortcut;
class QFrame;
class QVBoxLayout;
class QListWidgetItem;

namespace lotus_sync { class LiveChannel; }
namespace core { struct TableEdit; }

namespace ui {

class GraphView;
class LivePreview;
class PeerOverlay;
class VaultSearch;
class NoteInspectorReferences;
class CommandPalette;

class VaultExplorerProxyModel final : public QSortFilterProxyModel {
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

    void setVaultRoot(const QString &root) {
        const auto normalized = root.isEmpty() ? QString{} : QDir::cleanPath(QDir::fromNativeSeparators(root));
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        beginFilterChange();
        m_vault_root = normalized;
        endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
        m_vault_root = normalized;
        invalidateFilter();
#endif
    }

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override {
        const auto *fs = qobject_cast<const QFileSystemModel *>(sourceModel());
        if (!fs) return true;
        const auto idx = fs->index(sourceRow, 0, sourceParent);
        if (!idx.isValid()) return false;
        if (m_vault_root.isEmpty()) return true;
        const auto path = QDir::cleanPath(QDir::fromNativeSeparators(fs->filePath(idx)));
        const Qt::CaseSensitivity cs =
#ifdef Q_OS_WIN
            Qt::CaseInsensitive;
#else
            Qt::CaseSensitive;
#endif
        const QString prefix = m_vault_root.endsWith(QLatin1Char('/')) ? m_vault_root : m_vault_root + QLatin1Char('/');
        if (!path.startsWith(prefix, cs)) return true;
        return !fs->fileName(idx).startsWith(QLatin1Char('.'));
    }

private:
    QString m_vault_root;
};

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(const QString &initial_vault_path = QString(), QWidget *parent = nullptr);
    ~MainWindow() override;

    bool openVault(const QString &vault_path);
    bool openFile(const QString &file_path);
    bool renameDocument(const QString &document_id, const QString &destination, QString *error = nullptr);
    bool resolveExternalMove(const QString &document_id, const QString &destination, QString *error = nullptr);
    bool keepExternalFilesSeparate(const QString &document_id, QString *error = nullptr);
    bool confirmExternalDeletion(const QString &document_id, QString *error = nullptr);

    bool configureSync(const QUrl &server_url, const QString &auth_token, const QString &server_vault_id,
                       const QString &account = {}, const QString &role = {}, const QString &vault_name = {});
    void joinSharedVault(const QString &link = {});
    void triggerSync();
    [[nodiscard]] lotus_sync::SyncWorker* syncWorker() const { return m_sync_worker.get(); }
    [[nodiscard]] lotus_sync::ChangeQueue& changeQueue() { return m_change_queue; }
    [[nodiscard]] editor::MarkdownEditor* editor() const;
    bool splitEditor(Qt::Orientation orientation);
    bool closeCurrentTab();
    bool moveCurrentTab(int group_index);
    int editorGroupCount() const { return m_groups.size(); }

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onActionOpenVault();
    void onActionSave();
    void onActionNoteHistory();
    void onActionRecoveryStorage();
    void onActionInsertGeoGebra();
    void onActionAddAttachment();
    void onActionAttachments();
    void onActionRenameNote();
    void onActionResolveExternalMove();
    void onActionSearch();
    void onActionFind();
    void onActionRebuildIndex();
    void onActionImportObsidian();
    void onActionLoadPlugin();
    void onActionTogglePreview();
    void onActionToggleGraph();
    void onActionCommandPalette();
    void onActionQuickSwitcher();
    void onActionSyncSettings();
    void onActionSyncNow();
    void onSyncStarted();
    void onSyncCompleted(int flushed, int pulled);
    void onSyncFailed(const QString &error_message);
    void onRemoteDeltasApplied(const QString &document_id);
    void onDocumentMetadataChanged(const QString &document_id, const QString &old_path,
                                   const QString &new_path, bool deleted);
    void onGraphNodeClicked(const QString &node_id);
    void onFileTreeClicked(const QModelIndex &index);
    void onEditorStatusChanged(const QString &message);
    void onReadOnlyStateChanged(bool read_only, const QString &reason);
    void onExternalConflictDetected(const QString &file_path);
    void onFileDeletedExternally(const QString &file_path);
    void onCursorPositionChanged();
    void onFileSaved(const QString &file_path);
    void onEditorTextChanged();
    void onEditorContentsChanged(int position, int removed, int added);
    void onPreviewLinkClicked(const QUrl &url);

private:
    struct DocumentSession {
        editor::MarkdownEditor *owner{};
        std::shared_ptr<lotus_sync::SynchronizedDocument> replica;
        QString id;
        bool pending{false};
        bool local_edits{false};
        bool failed{false};
        QTimer *autosaveIdle{};
        QTimer *autosaveDeadline{};
        bool autosaveBlocked{false};
        QString warning;
    };
    struct WorkspaceView {
        std::shared_ptr<DocumentSession> session;
        QWidget *page{};
        editor::MarkdownEditor *editor{};
        QTextBrowser *preview{};
        LivePreview *live{};
        core::MarkdownRenderMap readingMap;
        QString readingMarkdown;
        QString readingPath;
        PeerOverlay *sourcePeers{};
        PeerOverlay *readingPeers{};
        PeerOverlay *livePeers{};
        QWidget *findBar{};
        QLineEdit *findQuery{};
        QLabel *findCount{};
        QCheckBox *findCase{};
        QShortcut *findEscape{};
        QTextCursor findAnchor;
        QLabel *title{};
        QSplitter *splitter{};
        int mode{0};
        bool pinned{true};
        QString key;
    };
    class DocumentScope {
    public:
        DocumentScope(MainWindow &window, const std::shared_ptr<DocumentSession> &session);
        ~DocumentScope();
    private:
        MainWindow &window;
        std::shared_ptr<DocumentSession> previous;
    };
    std::shared_ptr<DocumentSession> createDocumentSession();
    void setupAutosave(const std::shared_ptr<DocumentSession> &session);
    void scheduleAutosave(const std::shared_ptr<DocumentSession> &session);
    void stopAutosave(const std::shared_ptr<DocumentSession> &session);
    void setAutosaveEnabled(bool enabled);
    void loadAutosaveSetting();
    bool finishHistoryRecovery();
    core::SaveResult saveDocumentRevision(const std::shared_ptr<DocumentSession> &session,
                                          const lotus_sync::LocalDocument &document, const QByteArray &bytes);
    QTabWidget *createEditorGroup();
    QTabWidget *splitGroup(Qt::Orientation orientation);
    bool openNoteView(const QString &file_path, bool new_tab);
    WorkspaceView *addDocumentView(const std::shared_ptr<DocumentSession> &session, QTabWidget *group, bool pinned);
    void activateView(WorkspaceView *view);
    void focusView(WorkspaceView *view);
    void applyMarkdownEdit(WorkspaceView *view, int revision, const core::TableEdit &edit);
    bool openSourceLinkAt(int position);
    void populateNotePicker(CommandPalette &palette, const QStringList &paths);
    void insertEditorLink(WorkspaceView *view, int revision, qsizetype begin, qsizetype end, bool external);
    void navigateNoteOffset(qsizetype position);
    void navigateNoteAnchor(const QString &fragment, bool wikilink);
    QWidget *createFindBar(WorkspaceView *view);
    void refreshFind(WorkspaceView *view, int step = 0, bool scroll = false);
    void jumpToVaultHit(const QString &path, const QString &query, qsizetype offset);
    void refreshVaultSearch();
    bool filterLinkCompletion(WorkspaceView *view, QEvent *event);
    void refreshLinkCompletion(WorkspaceView *view);
    void acceptLinkCompletion();
    void dismissLinkCompletion();
    void refreshWorkspace();
    void refreshDocumentViews(const std::shared_ptr<DocumentSession> &session);
    void setViewMode(WorkspaceView *view, int mode);
    bool closeView(WorkspaceView *view, bool prompt = true);
    bool closeGroup(QTabWidget *group);
    void clearWorkspace();
    bool maybeSaveAll();
    bool persistAllEditors();
    QSet<QString> ownedEditorPaths() const;
    std::shared_ptr<DocumentSession> sessionForId(const QString &id) const;
    WorkspaceView *viewForPage(QWidget *page) const;
    QTabWidget *groupForView(WorkspaceView *view) const;
    void saveWorkspace();
    void restoreWorkspace();
    QJsonObject serializeLayout(QWidget *widget) const;
    QWidget *restoreLayout(const QJsonObject &object, int depth, int &views);
    void showSidebar(int page);
    void refreshInspector();
    void buildBookmarks();
    void refreshBookmarks();
    void queueEmbedRefresh();
    void addBookmark(bool heading, bool search);
    void removeBookmark();
    void openBookmark(QListWidgetItem *item);
    void openDailyNote();
    void configureDailyNote();
    void insertNoteTemplate();
    void buildNoteInspector(QVBoxLayout *layout);
    void scheduleNoteInspectorRefresh();
    void refreshNoteInspector();
    void activateNoteReference(QListWidgetItem *item, bool makeLink);
    void refreshAttachments();
    void navigateHistory(int offset);
    void createNote();
    void createNoteWithName(const QString &name);
    bool eventFilter(QObject *watched, QEvent *event) override;
    void setupUi();
    void createMenus();
    bool maybeSavePrompt();
    void indexVaultNotes();
    void updatePreview();
    void loadSyncConfig();
    bool saveSyncConfig();
    void showSharing();
    void editPersonalCopy();
    bool sharesPersonalStorage() const;
    void refreshSharingActions();
    bool viewerVault() const { return m_server_role == u"viewer"; }
    void connectVaultAccount(const QString &link);
    void stopSyncSession();
    void resetVault();
    void checkVaultMembership();
    void handleAccessRemoved();
    bool closeRemovedVault();
    bool saveRemovedVaultEdits(const QString &directory, QString *error);
    bool vaultWriteRestricted() const { return viewerVault() || m_access_revoked; }
    void refreshLiveDocuments();
    void refreshLiveStatus();
    void publishPending(const QString &id, bool save);
    void queuePresence();
    void sendPresence();
    void refreshPeers(const std::shared_ptr<DocumentSession> &session);
    void clearPresence();
    void runEditorUndo(const std::shared_ptr<DocumentSession> &session, bool redo);
    void mergeEditorReplica(const std::vector<uint8_t> &update);
    bool attachEditorDocument();
    bool persistEditorChanges();
    bool recoverPendingPathChanges(QString *error);
    bool prepareLocalSync();
    bool saveRecoveredEditor();
    bool materializeDocumentCheckpoint(const lotus_sync::LocalDocument &document);
    void showPersistenceError(const QString &message);
    void showProjectionError(const QString &message);
    void clearResolvedProjectionError();
    void reviewRecoveryArchive(const QString &root, const QString &directory, const QString &destination,
                               quint64 generation, QDialog *storage_dialog);
    void showRecoveryArchiveResult(bool success, const QString &message, const QString &destination);
    void importAttachment(const QString &source);
    void onActionToggleGeoGebra();
    void convertGeoGebraToLatex(WorkspaceView *view, const core::GeoGebraSpec &spec);
    void saveGeoGebraState(WorkspaceView *view, const core::GeoGebraSpec &spec, const QByteArray &ggbBytes);
    void exportGeoGebraAttachment(WorkspaceView *view, const core::GeoGebraSpec &spec, const QByteArray &ggbBytes);
    void updateGeoGebraMetadata(WorkspaceView *view, const core::GeoGebraSpec &spec);
    void importImages(WorkspaceView *view, const QMimeData *data, int begin, int end);
    bool applySessionEdit(const std::shared_ptr<DocumentSession> &session, int revision, const core::TableEdit &edit);
    enum class PathAction { Rename, Associate, KeepBoth, ConfirmDeletion };
    bool changeDocumentPath(const QString &document_id, const QString &destination,
                            PathAction action, QString *error);

    core::Vault m_vault{};
    indexer::Database m_index_db{};
    lotus_sync::ChangeQueue m_change_queue{};
    QMap<QString, std::shared_ptr<lotus_sync::SynchronizedDocument>> m_open_docs;
    QSet<QString> m_failed_checkpoint_projections;
    QSet<QString> m_pending_viewer_rebases;
    QSet<QString> m_failed_index_removals;
    plugin::PluginManager m_plugin_manager;
    std::shared_ptr<DocumentSession> m_active_session;
    QList<std::shared_ptr<DocumentSession>> m_sessions;
    QList<WorkspaceView *> m_views;
    QList<QTabWidget *> m_groups;
    WorkspaceView *m_active_view{};
    QFrame *m_link_popup{};
    QListWidget *m_link_items{};
    QString m_link_view_key;
    QStringList m_link_paths;
    int m_link_revision{-1};
    int m_link_caret{-1};
    quint64 m_link_request{};
    QTabWidget *m_active_group{};
    QSplitter *m_workspace_splitter{};
    QWidget *m_group_root{};
    QWidget *m_sidebar{};
    QWidget *m_inspector{};
    QStackedWidget *m_sidebar_stack{};
    VaultSearch *m_vault_search{};
    bool m_embed_refresh_queued{false};
    QListWidget *m_bookmarks{};
    QListWidget *m_outline{};
    QListWidget *m_backlinks{};
    QListWidget *m_mentions{};
    QListWidget *m_properties{};
    QListWidget *m_tags{};
    QTabWidget *m_inspector_tabs{};
    QTimer *m_inspector_refresh{};
    NoteInspectorReferences *m_inspector_references{};
    QTreeWidget *m_attachment_entries{};
    QLabel *m_vault_name{};
    QLabel *m_breadcrumbs{};
    QLabel *m_live_status{};
    QString m_live_connection_status;
    QHash<QString, QString> m_live_documents;
    std::unique_ptr<lotus_sync::LiveChannel> m_live;
    struct PeerAnchor { QString name; QByteArray anchor, head; qint64 expires; };
    QHash<QString, QHash<QString, PeerAnchor>> m_peers;
    QTimer *m_presence_debounce{};
    QTimer *m_presence_heartbeat{};
    QString m_presence_document;
    QToolButton *m_source_button{};
    QToolButton *m_reading_button{};
    QToolButton *m_live_button{};
    QStringList m_history;
    static constexpr qsizetype maxRecentNotes = 60;
    QStringList m_recent_note_ids;
    int m_history_position{-1};
    bool m_navigating{false};
    bool m_restoring_workspace{false};

    QTreeView *m_file_tree{nullptr};
    QFileSystemModel *m_fs_model{nullptr};
    VaultExplorerProxyModel *m_fs_proxy{nullptr};
    QStackedWidget *m_right_stack{nullptr};
    GraphView *m_graph_view{nullptr};
    editor::MarkdownEditor *m_editor{nullptr};
    QLabel *m_status_label{nullptr};
    QLabel *m_cursor_label{nullptr};
    QLabel *m_warning_banner{nullptr};

    std::shared_ptr<lotus_sync::HttpSyncTransport> m_sync_transport;
    std::unique_ptr<lotus_sync::SyncWorker> m_sync_worker;
    QString m_server_vault_id;
    QString m_auth_token;
    QString m_account_id;
    QString m_server_role;
    QString m_server_vault_name;
    bool m_access_revoked{false};
    bool m_removal_in_progress{false};
    bool m_saving_removed_vault{false};
    QString m_sync_error;
    QList<lotus_sync::AttachmentStatus> m_attachment_statuses;
    QUrl m_server_url;
    bool m_is_applying_remote_update{false};
    QString m_local_vault_id;
    bool m_path_resolution_pending{false};
    bool m_autosave_enabled{true};
    bool m_history_recovery_pending{false};
    QString m_projection_error;
    quint64 m_session_generation{0};
    QThread *m_credentials_thread{nullptr};
};

} // namespace ui
