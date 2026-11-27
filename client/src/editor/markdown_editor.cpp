#include "ui/image_mime.hpp"
#include <QDropEvent>
#include <QMimeData>
#include "ui/editor_context_menu.hpp"
#include <QPointer>
#include <QTimer>
#include "editor/markdown_editor.hpp"
#include "core/atomic_file.hpp"
#include "core/file_watcher.hpp"
#include "core/geogebra_block.hpp"
#include "ui/workspace_theme.hpp"

#include <QFile>
#include <QFileInfo>
#include <QKeyEvent>
#include <QMimeData>
#include <QFontDatabase>
#include <QCryptographicHash>
#include <QSignalBlocker>
#include <QResizeEvent>
#include <QScopedValueRollback>
#include <QContextMenuEvent>
#include <QMenu>

namespace editor {

MarkdownEditor::MarkdownEditor(QWidget *parent)
    : QPlainTextEdit(parent)
{
    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    font.setPixelSize(16);
    setFont(font);

    setTabStopDistance(fontMetrics().horizontalAdvance(QLatin1String("    ")));
    setLineWrapMode(QPlainTextEdit::WidgetWidth);
    document()->setDocumentMargin(ui::WorkspaceTheme::documentMargin);

    m_highlighter = new MarkdownHighlighter(document());

    m_file_watcher = new core::FileWatcher(this);
    connect(m_file_watcher, &core::FileWatcher::fileModifiedExternally, this, &MarkdownEditor::onWatcherFileModified);
    connect(m_file_watcher, &core::FileWatcher::fileDeletedExternally, this, &MarkdownEditor::onWatcherFileDeleted);
}

void MarkdownEditor::setVaultReadOnly(bool readOnly) {
    m_vault_read_only = readOnly;
    setReadOnly(readOnly || isReadOnlyWarning());
}

void MarkdownEditor::shareWith(MarkdownEditor *owner) {
    Q_ASSERT(owner && owner != this && m_file_path.isEmpty());
    delete m_highlighter;
    m_highlighter = nullptr;
    delete m_file_watcher;
    m_file_watcher = nullptr;
    m_session_owner = owner;
    setDocument(owner->document());
    setReadOnly(owner->isReadOnly());
}

void MarkdownEditor::setSessionUndo(std::function<void(bool)> callback) {
    m_session_undo = std::move(callback);
    setUndoRedoEnabled(!m_session_undo);
}

void MarkdownEditor::undo() {
    if (isReadOnly()) return;
    auto *owner = m_session_owner ? m_session_owner : this;
    if (owner->m_session_undo) owner->m_session_undo(false);
    else QPlainTextEdit::undo();
}

void MarkdownEditor::redo() {
    if (isReadOnly()) return;
    auto *owner = m_session_owner ? m_session_owner : this;
    if (owner->m_session_undo) owner->m_session_undo(true);
    else QPlainTextEdit::redo();
}

void MarkdownEditor::resizeEvent(QResizeEvent *event) {
    QPlainTextEdit::resizeEvent(event);
    const int margin = qMax(0, (width() - ui::WorkspaceTheme::noteWidth) / 2);
    setViewportMargins(margin, 0, margin, 0);
}

bool MarkdownEditor::readFileBytes(const QString &file_path, QByteArray *bytes, QString *error) {
    if (m_file_reader) return m_file_reader(file_path, bytes, error);
    QFile file(file_path);
    if (!file.open(QIODevice::ReadOnly)) {
        *error = file.errorString();
        return false;
    }
    *bytes = file.readAll();
    *error = file.errorString();
    return file.error() == QFileDevice::NoError;
}

bool MarkdownEditor::openFile(const QString &file_path) {
    QByteArray bytes;
    QString error;
    if (!readFileBytes(file_path, &bytes, &error)) {
        emit statusChanged(QStringLiteral("Failed to open file: %1").arg(error));
        return false;
    }

    if (!m_file_path.isEmpty() && m_file_watcher) {
        m_file_watcher->unwatchFile(m_file_path);
    }
    m_file_path = file_path;
    m_original_raw_bytes = bytes;

    if (m_file_watcher) {
        m_file_watcher->watchFile(m_file_path);
    }

    m_encoding_info = core::BytePreservation::analyze(m_original_raw_bytes);

    if (!m_encoding_info.is_valid_utf8) {
        m_is_read_only_warning = true;
        m_warning_message = m_encoding_info.error_message;
        setReadOnly(true);

        setPlainText(QString::fromLocal8Bit(m_original_raw_bytes));
        document()->setModified(false);

        emit readOnlyStateChanged(true, m_warning_message);
        emit fileOpened(m_file_path);
        emit statusChanged(QStringLiteral("READ-ONLY: ") + m_warning_message);
        return true;
    }

    m_is_read_only_warning = false;
    m_warning_message.clear();
    setReadOnly(m_vault_read_only);

    QString text = core::BytePreservation::decode(m_original_raw_bytes, m_encoding_info);
    setPlainText(text);
    document()->setModified(false);

    emit readOnlyStateChanged(false, QString());
    emit fileOpened(m_file_path);
    emit statusChanged(statusDescription());
    return true;
}

bool MarkdownEditor::reloadFromDisk() {
    if (m_file_path.isEmpty() || !QFile::exists(m_file_path)) {
        return false;
    }

    QByteArray bytes;
    QString error;
    if (!readFileBytes(m_file_path, &bytes, &error)) {
        emit statusChanged(QStringLiteral("Failed to reload file: %1").arg(error));
        return false;
    }
    m_original_raw_bytes = bytes;

    m_encoding_info = core::BytePreservation::analyze(m_original_raw_bytes);
    if (m_encoding_info.is_valid_utf8) {
        m_is_read_only_warning = false;
        m_warning_message.clear();
        setReadOnly(m_vault_read_only);
        QString text = core::BytePreservation::decode(m_original_raw_bytes, m_encoding_info);
        {
            // A disk reload is one replacement against the known replica, not Qt's reset operations.
            const QSignalBlocker blocker(this);
            setPlainText(text);
        }
        document()->setModified(false);
        emit readOnlyStateChanged(false, QString());
    } else {
        m_is_read_only_warning = true;
        m_warning_message = m_encoding_info.error_message;
        setReadOnly(true);
        {
            const QSignalBlocker blocker(this);
            setPlainText(QString::fromLocal8Bit(m_original_raw_bytes));
        }
        document()->setModified(false);
        emit readOnlyStateChanged(true, m_warning_message);
    }

    emit textChanged();
    emit statusChanged(statusDescription());
    return true;
}

bool MarkdownEditor::saveFile(SaveReason reason, const QByteArray *exactBytes) {
    if (m_session_owner) return m_session_owner->saveFile(reason, exactBytes);
    if (m_file_path.isEmpty()) {
        return false;
    }

    if (m_is_read_only_warning) {
        emit statusChanged(QStringLiteral("Refused save: File contains invalid UTF-8 bytes and is in read-only mode."));
        return false;
    }

    if (m_vault_read_only && reason != SaveReason::Projection) return false;

    const QScopedValueRollback saving(m_save_reason, reason);
    if (m_before_save && !m_before_save()) {
        document()->setModified(true);
        return false;
    }

    QByteArray bytes_to_write;

    if (!document()->isModified()) {
        bytes_to_write = m_original_raw_bytes;
    } else {
        bytes_to_write = core::BytePreservation::serializeEdited(toPlainText(), m_encoding_info);
    }
    if (reason == SaveReason::Restore && exactBytes) {
        const auto encoding = core::BytePreservation::analyze(*exactBytes);
        if (encoding.is_valid_utf8 && core::BytePreservation::decode(*exactBytes, encoding) == toPlainText())
            bytes_to_write = *exactBytes;
    }

    const auto res = m_file_writer ? m_file_writer(m_file_path, bytes_to_write)
                                  : core::AtomicFile::writeAtomic(m_file_path, bytes_to_write);
    if (!res.success) {
        if (reason == SaveReason::Restore && bytes_to_write != m_original_raw_bytes)
            document()->setModified(true);
        emit statusChanged(QStringLiteral("Save failed: ") + res.error_message);
        return false;
    }

    m_original_raw_bytes = bytes_to_write;
    m_encoding_info = core::BytePreservation::analyze(m_original_raw_bytes);
    document()->setModified(false);

    if (m_file_watcher) {
        QByteArray new_hash = QCryptographicHash::hash(bytes_to_write, QCryptographicHash::Sha256);
        m_file_watcher->markInternalSave(m_file_path, new_hash);
    }

    emit fileSaved(m_file_path);
    emit statusChanged(QStringLiteral("Saved %1 | %2").arg(QFileInfo(m_file_path).fileName(), statusDescription()));
    return true;
}

void MarkdownEditor::setFilePath(const QString &file_path) {
    if (!m_file_path.isEmpty()) m_file_watcher->unwatchFile(m_file_path);
    m_file_path = file_path;
    if (!m_file_path.isEmpty()) m_file_watcher->watchFile(m_file_path);
}

void MarkdownEditor::closeFile() {
    if (!m_file_path.isEmpty()) {
        m_file_watcher->unwatchFile(m_file_path);
    }
    m_file_path.clear();
    m_original_raw_bytes.clear();
    m_encoding_info = {};
    m_is_read_only_warning = false;
    m_warning_message.clear();
    setReadOnly(m_vault_read_only);
    clear();
    document()->setModified(false);
    emit readOnlyStateChanged(false, {});
}

void MarkdownEditor::applySynchronizedText(const QString &text) {
    if (isReadOnlyWarning() || text == toPlainText()) return;
    const QString previous = toPlainText();
    int prefix = 0;
    while (prefix < previous.size() && prefix < text.size() && previous[prefix] == text[prefix]) ++prefix;
    if (prefix > 0 && prefix < previous.size() && previous[prefix].isLowSurrogate()) --prefix;
    int previous_end = previous.size();
    int next_end = text.size();
    while (previous_end > prefix && next_end > prefix && previous[previous_end - 1] == text[next_end - 1]) {
        --previous_end;
        --next_end;
    }
    if (previous_end < previous.size() && previous[previous_end].isLowSurrogate()) {
        ++previous_end;
        ++next_end;
    }
    const QSignalBlocker blocker(this);
    QTextCursor edit(document());
    edit.setPosition(prefix);
    edit.setPosition(previous_end, QTextCursor::KeepAnchor);
    edit.insertText(text.mid(prefix, next_end - prefix));
    document()->setModified(true);
}

QString MarkdownEditor::statusDescription() const {
    if (m_session_owner) return m_session_owner->statusDescription();
    if (m_is_read_only_warning) {
        return QStringLiteral("READ-ONLY: ") + m_warning_message;
    }
    QString desc = m_encoding_info.status_description;
    if (document()->isModified()) {
        desc += QStringLiteral(" * [Unsaved Changes]");
    }
    return desc;
}

void MarkdownEditor::onWatcherFileModified(const QString &file_path) {
    if (file_path != m_file_path) return;

    if (m_vault_read_only) {
        emit statusChanged(QStringLiteral("External change detected in a shared read-only note."));
        return;
    }
    if (!document()->isModified()) {
        reloadFromDisk();
        emit statusChanged(QStringLiteral("Auto-reloaded: File was modified externally."));
    } else {
        emit externalConflictDetected(file_path);
        emit statusChanged(QStringLiteral("CONFLICT: File modified externally on disk while you have unsaved edits!"));
    }
}

void MarkdownEditor::onWatcherFileDeleted(const QString &file_path) {
    if (file_path != m_file_path) return;
    emit fileDeletedExternally(file_path);
    emit statusChanged(QStringLiteral("WARNING: File was deleted externally on disk!"));
}

void MarkdownEditor::keyPressEvent(QKeyEvent *event) {
    if (event->matches(QKeySequence::Undo)) {
        undo();
    } else if (event->matches(QKeySequence::Redo)) {
        redo();
    } else if (event->matches(QKeySequence::Save)) {
        saveFile();
    } else {
        QPlainTextEdit::keyPressEvent(event);
        return;
    }
    event->accept();
}

bool MarkdownEditor::canInsertFromMimeData(const QMimeData *data) const {
    return !isReadOnly() && (ui::hasImageInput(data) || QPlainTextEdit::canInsertFromMimeData(data));
}
void MarkdownEditor::insertFromMimeData(const QMimeData *data) {
    if (isReadOnly()) return;
    if (ui::hasImageInput(data)) {
        const auto cursor = textCursor();
        emit imageInputRequested(data, cursor.selectionStart(), cursor.selectionEnd());
    } else {
    if (!isReadOnly() && data && data->hasText()) {
        const QTextCursor cursor = textCursor();
        if (const auto wrapped = core::tryWrapPastedFormula(
                data->text(), toPlainText(), cursor.selectionStart(), cursor.selectionEnd())) {
            QTextCursor editCursor = textCursor();
            editCursor.insertText(*wrapped);
            setTextCursor(editCursor);
            return;
        }
    }
    QPlainTextEdit::insertFromMimeData(data);
    }
}
void MarkdownEditor::dropEvent(QDropEvent *event) {
    if (isReadOnly()) { event->ignore(); return; }
    if (ui::hasImageInput(event->mimeData())) {
        const auto position = cursorForPosition(event->position().toPoint()).position();
        emit imageInputRequested(event->mimeData(), position, position);
        event->acceptProposedAction();
    } else QPlainTextEdit::dropEvent(event);
}

void MarkdownEditor::contextMenuEvent(QContextMenuEvent *event) {
    auto *owner = m_session_owner ? m_session_owner : this;
    if (!owner->m_session_undo || isReadOnly()) {
        QPlainTextEdit::contextMenuEvent(event);
        return;
    }
    QMenu menu;
    ui::applyWorkspaceTheme(&menu);
    const auto source = toPlainText();
    const auto revision = document()->revision();
    const auto cursor = textCursor();
    const auto click = event->reason() == QContextMenuEvent::Keyboard ? cursor.position()
        : cursorForPosition(event->pos()).position();
    const bool useSelection = cursor.hasSelection() && (event->reason() == QContextMenuEvent::Keyboard ||
        (click >= cursor.selectionStart() && click < cursor.selectionEnd()));
    const QPointer<MarkdownEditor> self(this);
    const auto begin = useSelection ? cursor.selectionStart() : click;
    const auto end = useSelection ? cursor.selectionEnd() : click;
    ui::addMarkdownActions(menu, source, begin, end, [self, revision](const core::TableEdit &edit) {
        if (self) emit self->markdownEditRequested(revision, edit);
    }, [self, revision, begin, end](bool external) {
        if (self) QTimer::singleShot(0, self, [self, revision, begin, end, external] {
            if (self) emit self->insertLinkRequested(revision, begin, end, external);
        });
    });
    menu.addAction(tr("Undo"), QKeySequence::Undo, this, &MarkdownEditor::undo);
    menu.addAction(tr("Redo"), QKeySequence::Redo, this, &MarkdownEditor::redo);
    menu.addSeparator();
    menu.addAction(tr("Cut"), QKeySequence::Cut, this, &MarkdownEditor::cut)->setEnabled(textCursor().hasSelection());
    menu.addAction(tr("Copy"), QKeySequence::Copy, this, &MarkdownEditor::copy)->setEnabled(textCursor().hasSelection());
    menu.addAction(tr("Paste"), QKeySequence::Paste, this, &MarkdownEditor::paste)->setEnabled(canPaste());
    menu.addAction(tr("Select All"), QKeySequence::SelectAll, this, &MarkdownEditor::selectAll);
    menu.exec(event->globalPos());
}

} // namespace editor
