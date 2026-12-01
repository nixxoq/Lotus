#include "ui/main_window.hpp"

#include "core/atomic_file.hpp"
#include "core/byte_preservation.hpp"
#include "sync/checkpoint_recovery.hpp"
#include "sync/note_history.hpp"
#include "ui/vault_preview.hpp"

#include <QAction>
#include <QApplication>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QJsonDocument>
#include <QListWidget>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTimer>
#include <QVBoxLayout>

namespace ui {
namespace {
QString autosavePath(const core::Vault &vault) {
    return vault.rootPath() + QStringLiteral("/.lotus/autosave.json");
}

QString kindLabel(lotus_sync::RevisionKind kind) {
    switch (kind) {
    case lotus_sync::RevisionKind::Autosave: return QObject::tr("Autosave");
    case lotus_sync::RevisionKind::Restore: return QObject::tr("Restore");
    case lotus_sync::RevisionKind::Save: return QObject::tr("Save");
    }
    return {};
}
} // namespace

void MainWindow::setupAutosave(const std::shared_ptr<DocumentSession> &session) {
    session->autosaveIdle = new QTimer(session->owner);
    session->autosaveIdle->setObjectName(QStringLiteral("autosaveIdleTimer"));
    session->autosaveIdle->setSingleShot(true);
    session->autosaveIdle->setInterval(2000);
    session->autosaveDeadline = new QTimer(session->owner);
    session->autosaveDeadline->setObjectName(QStringLiteral("autosaveDeadlineTimer"));
    session->autosaveDeadline->setSingleShot(true);
    session->autosaveDeadline->setInterval(30000);
    const auto save = [this, session] {
        stopAutosave(session);
        if (!m_autosave_enabled || !session->local_edits || session->autosaveBlocked ||
            session->owner->isReadOnly() || m_path_resolution_pending || !m_vault.isOpen()) return;
        if (QApplication::activeModalWidget()) {
            session->autosaveIdle->start();
            return;
        }
        DocumentScope scope(*this, session);
        if (!session->owner->saveFile(editor::SaveReason::Autosave)) session->autosaveBlocked = true;
    };
    connect(session->autosaveIdle, &QTimer::timeout, this, save);
    connect(session->autosaveDeadline, &QTimer::timeout, this, save);
}

void MainWindow::scheduleAutosave(const std::shared_ptr<DocumentSession> &session) {
    if (!m_autosave_enabled || !session->local_edits || session->autosaveBlocked ||
        session->owner->isReadOnly() || m_path_resolution_pending) return;
    session->autosaveIdle->start();
    if (!session->autosaveDeadline->isActive()) session->autosaveDeadline->start();
}

void MainWindow::stopAutosave(const std::shared_ptr<DocumentSession> &session) {
    session->autosaveIdle->stop();
    session->autosaveDeadline->stop();
}

void MainWindow::loadAutosaveSetting() {
    QByteArray bytes;
    QString error;
    m_autosave_enabled = true;
    if (!core::AtomicFile::readMetadata(autosavePath(m_vault), &bytes, &error)) {
        m_autosave_enabled = false;
        showProjectionError(error);
    } else if (!bytes.isEmpty()) {
        const auto enabled = QJsonDocument::fromJson(bytes).object().value("enabled");
        m_autosave_enabled = enabled.isBool() && enabled.toBool();
        if (!enabled.isBool()) showProjectionError(tr("Invalid autosave setting. Autosave is disabled for this vault."));
    }
    auto *action = findChild<QAction *>("autosaveAction");
    const QSignalBlocker blocked(action);
    action->setChecked(m_autosave_enabled);
    action->setEnabled(true);
}

void MainWindow::setAutosaveEnabled(bool enabled) {
    if (!m_vault.isOpen() || m_autosave_enabled == enabled) return;
    const auto result = core::AtomicFile::writeAtomic(autosavePath(m_vault),
        QJsonDocument(QJsonObject{{"enabled", enabled}}).toJson(QJsonDocument::Compact));
    if (!result.success) {
        auto *action = findChild<QAction *>("autosaveAction");
        const QSignalBlocker blocked(action);
        action->setChecked(m_autosave_enabled);
        showProjectionError(result.error_message);
        return;
    }
    m_autosave_enabled = enabled;
    for (const auto &session : m_sessions) {
        if (enabled) scheduleAutosave(session);
        else stopAutosave(session);
    }
}

bool MainWindow::finishHistoryRecovery() {
    if (!m_history_recovery_pending) return true;
    const auto native = lotus_sync::recoverPendingFileWrites(m_vault);
    QString error = native.error;
    if (!native.success || !lotus_sync::recoverRevisionIntents(m_change_queue, m_vault, &error)) {
        showProjectionError(error);
        return false;
    }
    m_history_recovery_pending = false;
    clearResolvedProjectionError();
    return true;
}

core::SaveResult MainWindow::saveDocumentRevision(const std::shared_ptr<DocumentSession> &session,
                                                  const lotus_sync::LocalDocument &document, const QByteArray &bytes) {
    const auto native = lotus_sync::recoverPendingFileWrites(m_vault);
    if (!native.success) return {false, native.error, native.preserved_path};
    if (!finishHistoryRecovery()) return {false, m_projection_error, {}};
    QString error;
    if (!lotus_sync::recoverRevisionIntent(m_change_queue, m_vault, document.local_id, &error))
        return {false, error, {}};

    const auto reason = session->owner->saveReason();
    QByteArray current;
    bool exists = false;
    if (!m_vault.fileExists(document.relative_path, &exists, &error) ||
        (exists && !m_vault.readFile(document.relative_path, &current, &error)))
        return {false, error, {}};
    if (reason == editor::SaveReason::Autosave && (!exists || current != session->owner->savedBytes()))
        return {false, tr("Autosave paused because the file changed outside the editor. Review the file and save manually."), {}};
    if (exists && current == bytes) return {true, {}, native.preserved_path};

    QString revisionId;
    if (reason != editor::SaveReason::Projection) {
        const auto kind = reason == editor::SaveReason::Autosave ? lotus_sync::RevisionKind::Autosave :
            reason == editor::SaveReason::Restore ? lotus_sync::RevisionKind::Restore : lotus_sync::RevisionKind::Save;
        if (!m_change_queue.beginRevision(document.local_id, kind, bytes, &revisionId, false))
            return {false, m_change_queue.lastError(), {}};
    }
    const auto written = lotus_sync::writeDocumentFile(m_change_queue, m_vault, document, bytes);
    const auto preserved = written.preserved_path.isEmpty() ? native.preserved_path : written.preserved_path;
    if (!written.success) return {false, written.error, preserved};
    if (!m_change_queue.finishRevision(revisionId))
        return {false, m_change_queue.lastError(), preserved};
    return {true, {}, preserved};
}

void MainWindow::onActionNoteHistory() {
    if (!m_active_view || m_active_view->session->id.isEmpty()) return;
    const auto session = m_active_view->session;
    const auto id = session->id;
    const auto root = m_vault.rootPath();
    const QPointer<editor::MarkdownEditor> owner(session->owner);
    const auto stillOpen = [&] {
        return owner && session->id == id && m_vault.rootPath() == root &&
            m_active_view && m_active_view->session == session;
    };

    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("noteHistoryDialog"));
    dialog.setWindowTitle(tr("Note History — %1").arg(QFileInfo(owner->filePath()).completeBaseName()));
    dialog.resize(880, 570);
    auto *layout = new QVBoxLayout(&dialog);
    auto *splitter = new QSplitter(&dialog);
    auto *list = new QListWidget(splitter);
    list->setObjectName(QStringLiteral("noteHistoryList"));
    list->setAccessibleName(tr("Saved revisions"));
    auto *preview = new VaultPreviewBrowser(splitter);
    preview->setObjectName(QStringLiteral("noteHistoryPreview"));
    preview->setOpenLinks(false);
    preview->setOpenExternalLinks(false);
    preview->setNote(root, m_vault.relativePath(owner->filePath()));
    splitter->setSizes({245, 635});
    layout->addWidget(splitter, 1);
    auto *status = new QLabel(&dialog);
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    layout->addWidget(status);
    auto *actions = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *restore = actions->addButton(tr("Restore Version…"), QDialogButtonBox::ActionRole);
    restore->setObjectName(QStringLiteral("restoreRevisionAction"));
    restore->setEnabled(false);
    layout->addWidget(actions);
    connect(actions, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    QList<lotus_sync::RevisionInfo> remote;
    QString selected;
    std::optional<QByteArray> loaded;
    const auto display = [&](const QByteArray &bytes) {
        const auto encoding = core::BytePreservation::analyze(bytes);
        if (!encoding.is_valid_utf8) {
            status->setText(tr("This revision is not valid UTF-8."));
            return;
        }
        loaded = bytes;
        core::MarkdownRenderer::renderDocument(*preview->document(), core::BytePreservation::decode(bytes, encoding));
        restore->setEnabled(stillOpen() && !owner->isReadOnly() && !m_path_resolution_pending);
        status->clear();
    };
    const auto choose = [&] {
        loaded.reset();
        restore->setEnabled(false);
        preview->clear();
        selected = list->currentItem() ? list->currentItem()->data(Qt::UserRole).toString() : QString();
        if (selected.isEmpty() || !stillOpen()) return;
        if (const auto bytes = m_change_queue.revisionBody(id, selected)) display(*bytes);
        else if (const auto it = std::find_if(remote.cbegin(), remote.cend(), [&](const auto &entry) {
            return entry.id == selected;
        }); m_sync_worker && it != remote.cend()) {
            status->setText(tr("Loading revision…"));
            m_sync_worker->requestRevisionBody(id, *it);
        } else {
            status->setText(tr("Connect to the server to read this revision."));
        }
    };
    const auto populate = [&] {
        QList<lotus_sync::RevisionInfo> rows = remote;
        QSet<QString> seen;
        for (const auto &entry : std::as_const(remote)) seen.insert(entry.id);
        for (const auto &entry : m_change_queue.listRevisions(id)) {
            if (!seen.contains(entry.id)) rows.append(entry);
        }
        std::stable_sort(rows.begin(), rows.end(), [](const auto &lhs, const auto &rhs) {
            return lhs.created_at > rhs.created_at;
        });
        QListWidgetItem *keep = nullptr;
        {
            const QSignalBlocker blocker(list);
            list->clear();
            for (const auto &entry : std::as_const(rows)) {
                const auto date = QDateTime::fromMSecsSinceEpoch(entry.created_at).toLocalTime().toString(Qt::ISODate);
                const auto author = entry.author.isEmpty() ? tr("Local copy") : entry.author;
                auto *item = new QListWidgetItem(tr("%1 · %2\n%3").arg(date, kindLabel(entry.kind), author), list);
                item->setData(Qt::UserRole, entry.id);
                if (entry.id == selected) keep = item;
            }
        }
        if (keep) list->setCurrentItem(keep);
        else if (list->count()) list->setCurrentRow(0);
        else status->setText(tr("Save a change to create the first version."));
    };
    connect(list, &QListWidget::currentItemChanged, &dialog, choose);
    if (m_sync_worker) {
        connect(m_sync_worker.get(), &lotus_sync::SyncWorker::revisionHistoryChanged, &dialog,
            [&](const QString &document) { if (document == id && stillOpen()) populate(); });
        connect(m_sync_worker.get(), &lotus_sync::SyncWorker::revisionHistoryReady, &dialog,
                [&](const QString &document, const QList<lotus_sync::RevisionInfo> &entries, const QString &error) {
            if (document != id || !stillOpen()) return;
            remote = entries;
            populate();
            if (!error.isEmpty()) status->setText(error);
        });
        connect(m_sync_worker.get(), &lotus_sync::SyncWorker::revisionBodyReady, &dialog,
                [&](const QString &document, const QString &revision, const QByteArray &bytes, const QString &error) {
            if (document != id || revision != selected || !stillOpen()) return;
            if (!error.isEmpty()) status->setText(error);
            else display(bytes);
        });
        m_sync_worker->requestRevisionHistory(id);
    }
    populate();

    connect(restore, &QPushButton::clicked, &dialog, [&] {
        if (!loaded || !stillOpen()) return;
        const auto bytes = *loaded;
        const auto text = core::BytePreservation::decode(bytes, core::BytePreservation::analyze(bytes));
        while (stillOpen() && !owner->isReadOnly() && !m_path_resolution_pending) {
            const auto before = owner->toPlainText();
            const auto generation = owner->document()->revision();
            QMessageBox confirm(QMessageBox::Question, tr("Restore Version"),
                tr("Restore this version? The current note will be kept in history."),
                QMessageBox::Yes | QMessageBox::Cancel, &dialog);
            confirm.setDefaultButton(QMessageBox::Cancel);
            confirm.setDetailedText(tr("Current note\n%1\n\nSelected version\n%2")
                .arg(before.left(4000), text.left(4000)));
            if (confirm.exec() != QMessageBox::Yes || !stillOpen()) return;
            if (owner->document()->revision() != generation || owner->toPlainText() != before) continue;

            DocumentScope scope(*this, session);
            if (!owner->saveFile()) { status->setText(tr("Could not save the current note before restoring.")); return; }
            if (owner->toPlainText() != before) continue;
            if (owner->savedBytes() == bytes) { dialog.accept(); return; }
            QString returnPoint;
            if (!m_change_queue.beginRevision(id, lotus_sync::RevisionKind::Save, owner->savedBytes(), &returnPoint) ||
                !m_change_queue.finishRevision(returnPoint)) {
                status->setText(m_change_queue.lastError());
                return;
            }
            if (before != text) {
                QTextCursor edit(owner->document());
                edit.select(QTextCursor::Document);
                edit.insertText(text);
            }
            if (owner->saveFile(editor::SaveReason::Restore, &bytes)) publishPending(id, true);
            else stopAutosave(session);
            dialog.accept();
            return;
        }
    });
    dialog.exec();
}

} // namespace ui
