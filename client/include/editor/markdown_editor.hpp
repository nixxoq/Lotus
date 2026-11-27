#pragma once

#include <QPlainTextEdit>
#include <functional>
#include "core/byte_preservation.hpp"
#include "core/table_edit.hpp"
#include "core/atomic_file.hpp"
#include "core/file_watcher.hpp"
#include "editor/syntax_highlighter.hpp"


namespace editor {

enum class SaveReason { Manual, Autosave, Projection, Restore };

class MarkdownEditor : public QPlainTextEdit {
    Q_OBJECT

public:
    explicit MarkdownEditor(QWidget *parent = nullptr);

    void setVaultReadOnly(bool readOnly);
    void shareWith(MarkdownEditor *owner);
    bool openFile(const QString &file_path);
    bool saveFile(SaveReason reason = SaveReason::Manual, const QByteArray *exactBytes = nullptr);
    bool reloadFromDisk();
    void closeFile();
    void setFilePath(const QString &file_path);
    void applySynchronizedText(const QString &text);
    void setBeforeSave(std::function<bool()> callback) { m_before_save = std::move(callback); }
    void setSessionUndo(std::function<void(bool)> callback);
    void setFileWriter(std::function<core::SaveResult(const QString &, const QByteArray &)> writer) {
        m_file_writer = std::move(writer);
    }
    void setFileReader(std::function<bool(const QString &, QByteArray *, QString *)> reader) {
        m_file_reader = std::move(reader);
    }

    QString filePath() const { return m_session_owner ? m_session_owner->filePath() : m_file_path; }
    bool isReadOnlyWarning() const { return m_session_owner ? m_session_owner->isReadOnlyWarning() : m_is_read_only_warning; }
    QString warningMessage() const { return m_session_owner ? m_session_owner->warningMessage() : m_warning_message; }
    core::FileEncodingInfo encodingInfo() const { return m_session_owner ? m_session_owner->encodingInfo() : m_encoding_info; }
    const QByteArray &savedBytes() const { return m_session_owner ? m_session_owner->savedBytes() : m_original_raw_bytes; }
    SaveReason saveReason() const { return m_save_reason; }
    QString statusDescription() const;

public slots:
    void undo();
    void redo();

signals:
    void imageInputRequested(const QMimeData *data, int begin, int end);
    void insertLinkRequested(int revision, qsizetype begin, qsizetype end, bool external);
    void markdownEditRequested(int revision, const core::TableEdit &edit);
    void fileOpened(const QString &file_path);
    void fileSaved(const QString &file_path);
    void statusChanged(const QString &message);
    void readOnlyStateChanged(bool read_only, const QString &reason);
    void externalConflictDetected(const QString &file_path);
    void fileDeletedExternally(const QString &file_path);

protected:
    void resizeEvent(QResizeEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void insertFromMimeData(const QMimeData *data) override;
    bool canInsertFromMimeData(const QMimeData *data) const override;
    void dropEvent(QDropEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;

private slots:
    void onWatcherFileModified(const QString &file_path);
    void onWatcherFileDeleted(const QString &file_path);

private:
    bool m_vault_read_only{};
    MarkdownEditor *m_session_owner{nullptr};
    bool readFileBytes(const QString &path, QByteArray *bytes, QString *error);
    std::function<bool()> m_before_save;
    std::function<void(bool)> m_session_undo;
    std::function<core::SaveResult(const QString &, const QByteArray &)> m_file_writer;
    std::function<bool(const QString &, QByteArray *, QString *)> m_file_reader;
    QString m_file_path{};
    core::FileEncodingInfo m_encoding_info{};
    QByteArray m_original_raw_bytes{};
    bool m_is_read_only_warning{false};
    SaveReason m_save_reason{SaveReason::Manual};
    QString m_warning_message{};
    MarkdownHighlighter *m_highlighter{nullptr};
    core::FileWatcher *m_file_watcher{nullptr};
};

} // namespace editor
