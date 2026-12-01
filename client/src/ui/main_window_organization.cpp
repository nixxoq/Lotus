#include "ui/main_window.hpp"

#include "index/markdown_parser.hpp"
#include "ui/live_preview.hpp"
#include "ui/vault_search.hpp"

#include <QDate>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QFormLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QRegularExpression>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <algorithm>

namespace ui {
namespace {

QString settingsPath(const core::Vault &vault) {
    return vault.rootPath() + QStringLiteral("/.lotus/note_organization.json");
}

bool readSettings(const core::Vault &vault, QJsonObject &result, QString &error) {
    if (!vault.isOpen()) { error = QObject::tr("Open a vault first."); return false; }
    QByteArray bytes;
    if (!core::AtomicFile::readMetadata(settingsPath(vault), &bytes, &error)) return false;
    if (bytes.isEmpty()) { result = {}; return true; }
    QJsonParseError parse;
    const auto document = QJsonDocument::fromJson(bytes, &parse);
    if (!document.isObject()) {
        error = QObject::tr("Cannot read note organization settings: %1").arg(parse.errorString());
        return false;
    }
    result = document.object();
    return true;
}

bool notePath(const QString &path) {
    return path.endsWith(u".md", Qt::CaseInsensitive) || path.endsWith(u".markdown", Qt::CaseInsensitive);
}

QString dateText(const QJsonObject &settings) {
    return QDate::currentDate().toString(settings.value("dateFormat").toString(QStringLiteral("yyyy-MM-dd")));
}

bool templateText(const core::Vault &vault, const QString &path, const QString &title,
                  const QString &date, QString &text, QString &error) {
    QByteArray bytes;
    if (!notePath(path)) { error = QObject::tr("Choose a Markdown template inside this vault."); return false; }
    if (!vault.readFile(path, &bytes, &error, 4 * 1024 * 1024)) return false;
    const auto encoding = core::BytePreservation::analyze(bytes);
    if (!encoding.is_valid_utf8) { error = QObject::tr("The template must be valid UTF-8."); return false; }
    text = core::BytePreservation::decode(bytes, encoding);
    static const QRegularExpression placeholders(QStringLiteral(R"(\{\{(title|date)\}\})"));
    auto matches = placeholders.globalMatch(text);
    QList<QRegularExpressionMatch> ranges;
    while (matches.hasNext()) ranges.append(matches.next());
    for (auto it = ranges.crbegin(); it != ranges.crend(); ++it)
        text.replace(it->capturedStart(), it->capturedLength(), it->captured(1) == u"title" ? title : date);
    return true;
}

} // namespace

void MainWindow::buildBookmarks() {
    auto *page = new QWidget(m_sidebar_stack);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    m_bookmarks = new QListWidget(page);
    m_bookmarks->setObjectName(QStringLiteral("vaultBookmarks"));
    layout->addWidget(m_bookmarks);
    auto *remove = new QPushButton(tr("Remove bookmark"), page);
    layout->addWidget(remove);
    connect(remove, &QPushButton::clicked, this, &MainWindow::removeBookmark);
    connect(m_bookmarks, &QListWidget::itemActivated, this, &MainWindow::openBookmark);
    m_sidebar_stack->addWidget(page);
}

void MainWindow::refreshBookmarks() {
    if (!m_bookmarks) return;
    m_bookmarks->clear();
    if (!m_vault.isOpen()) return;
    QJsonObject settings;
    QString error;
    if (!readSettings(m_vault, settings, error)) { onSyncFailed(error); return; }
    const auto bookmarks = settings.value("bookmarks").toArray();
    for (const auto &value : bookmarks) {
        const auto entry = value.toObject();
        const auto query = entry.value("query").toString();
        QString label = query;
        if (query.isEmpty()) {
            const auto record = m_change_queue.document(entry.value("id").toString());
            const auto path = record && !record->deleted ? record->relative_path : entry.value("path").toString();
            label = path;
            const auto heading = entry.value("heading").toString();
            if (!heading.isEmpty()) label += u'#' + heading;
            bool exists = false;
            if (!record || record->deleted || !m_vault.fileExists(path, &exists) || !exists)
                label += tr(" (unavailable)");
        }
        auto *item = new QListWidgetItem(label, m_bookmarks);
        item->setData(Qt::UserRole, entry);
        item->setToolTip(label);
    }
}

void MainWindow::addBookmark(bool heading, bool search) {
    QJsonObject settings;
    QString error;
    if (!readSettings(m_vault, settings, error)) { onSyncFailed(error); return; }
    QJsonObject entry;
    if (search) {
        const auto query = m_vault_search->query().trimmed();
        if (query.isEmpty()) { onSyncFailed(tr("Enter a vault search query first.")); return; }
        entry.insert("query", query);
    } else {
        auto *view = m_active_view;
        if (!view || view->session->id.isEmpty()) return;
        entry.insert("id", view->session->id);
        entry.insert("path", m_vault.relativePath(view->session->owner->filePath()));
        if (heading) {
            const auto position = view->mode == 3 ? view->live->sourcePosition()
                : view->mode == 2 ? view->readingMap.sourcePosition(view->preview->textCursor().position())
                : view->editor->textCursor().position();
            QString label;
            for (const auto &anchor : indexer::MarkdownParser::noteAnchors(view->session->owner->toPlainText())) {
                if (!anchor.is_block && anchor.position <= position) label = anchor.label;
            }
            if (label.isEmpty()) { onSyncFailed(tr("Move the cursor to a heading first.")); return; }
            entry.insert("heading", label);
        }
    }
    auto bookmarks = settings.value("bookmarks").toArray();
    const auto sameTarget = [&](const QJsonValue &value) {
        const auto old = value.toObject();
        return old.value("id") == entry.value("id") && old.value("heading") == entry.value("heading")
            && old.value("query") == entry.value("query");
    };
    if (std::none_of(bookmarks.begin(), bookmarks.end(), sameTarget)) bookmarks.append(entry);
    settings.insert("bookmarks", bookmarks);
    const auto result = core::AtomicFile::writeAtomic(settingsPath(m_vault), QJsonDocument(settings).toJson());
    if (!result.success) { onSyncFailed(result.error_message); return; }
    showSidebar(3);
}

void MainWindow::removeBookmark() {
    const int row = m_bookmarks->currentRow();
    if (row < 0) return;
    QJsonObject settings;
    QString error;
    if (!readSettings(m_vault, settings, error)) { onSyncFailed(error); return; }
    auto bookmarks = settings.value("bookmarks").toArray();
    if (row >= bookmarks.size() || bookmarks.at(row).toObject() != m_bookmarks->currentItem()->data(Qt::UserRole).toJsonObject()) {
        refreshBookmarks();
        return;
    }
    bookmarks.removeAt(row);
    settings.insert("bookmarks", bookmarks);
    const auto result = core::AtomicFile::writeAtomic(settingsPath(m_vault), QJsonDocument(settings).toJson());
    if (!result.success) { onSyncFailed(result.error_message); return; }
    refreshBookmarks();
}

void MainWindow::openBookmark(QListWidgetItem *item) {
    if (!item || !m_vault.isOpen()) return;
    const auto entry = item->data(Qt::UserRole).toJsonObject();
    const auto query = entry.value("query").toString();
    if (!query.isEmpty()) { showSidebar(1); m_vault_search->setQuery(query); return; }
    const auto record = m_change_queue.document(entry.value("id").toString());
    bool exists = false;
    QString path;
    if (!record || record->deleted || !m_vault.fileExists(record->relative_path, &exists) || !exists ||
        !m_vault.resolvePath(record->relative_path, &path)) {
        onSyncFailed(tr("The bookmarked note is unavailable."));
        return;
    }
    if (openFile(path)) navigateNoteAnchor(entry.value("heading").toString(), true);
}

void MainWindow::configureDailyNote() {
    QJsonObject settings;
    QString error;
    if (!readSettings(m_vault, settings, error)) { onSyncFailed(error); return; }
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Daily notes"));
    QFormLayout form(&dialog);
    auto *folder = new QLineEdit(settings.value("dailyFolder").toString(QStringLiteral("Daily")), &dialog);
    auto *format = new QLineEdit(settings.value("dateFormat").toString(QStringLiteral("yyyy-MM-dd")), &dialog);
    auto *noteTemplate = new QLineEdit(settings.value("dailyTemplate").toString(), &dialog);
    form.addRow(tr("Vault-relative folder"), folder);
    form.addRow(tr("Date format"), format);
    form.addRow(tr("Template path (optional)"), noteTemplate);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    form.addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    const auto generation = m_session_generation;
    if (dialog.exec() != QDialog::Accepted || generation != m_session_generation) return;
    const auto date = QDate::currentDate().toString(format->text());
    const auto daily = folder->text().trimmed().isEmpty() ? date + u".md"
        : folder->text().trimmed() + u'/' + date + u".md";
    QString absolute;
    if (date.trimmed().isEmpty() || date.contains(u'/') || date.contains(u'\\') ||
        !m_vault.resolvePath(daily, &absolute, &error)) {
        onSyncFailed(error.isEmpty() ? tr("Enter a date format that produces a single filename.") : error);
        return;
    }
    QString text;
    const auto templatePath = noteTemplate->text().trimmed();
    if (!templatePath.isEmpty() && !templateText(m_vault, templatePath, date, date, text, error)) {
        onSyncFailed(error);
        return;
    }
    settings.insert("dailyFolder", folder->text().trimmed());
    settings.insert("dateFormat", format->text());
    settings.insert("dailyTemplate", templatePath);
    const auto result = core::AtomicFile::writeAtomic(settingsPath(m_vault), QJsonDocument(settings).toJson());
    if (!result.success) onSyncFailed(result.error_message);
}

void MainWindow::openDailyNote() {
    if (vaultWriteRestricted()) return;
    QJsonObject settings;
    QString error;
    if (!readSettings(m_vault, settings, error)) { onSyncFailed(error); return; }
    const auto date = dateText(settings);
    const auto folder = settings.value("dailyFolder").toString(QStringLiteral("Daily"));
    const auto relative = folder.isEmpty() ? date + u".md" : folder + u'/' + date + u".md";
    QString path;
    bool exists = false;
    if (date.trimmed().isEmpty() || date.contains(u'/') || date.contains(u'\\')) {
        onSyncFailed(tr("The configured date format must produce a single filename."));
        return;
    }
    if (!m_vault.resolvePath(relative, &path, &error) || !m_vault.fileExists(relative, &exists, &error)) {
        onSyncFailed(error);
        return;
    }
    if (!exists) {
        QString text;
        const auto templatePath = settings.value("dailyTemplate").toString();
        if (!templatePath.isEmpty() && !templateText(m_vault, templatePath, date, date, text, error)) {
            onSyncFailed(error);
            return;
        }
        const auto result = core::AtomicFile::writeAtomicPreserving(path, text.toUtf8(),
            m_vault.rootPath() + QStringLiteral("/.lotus/recovery"), {}, false);
        if (!result.success && (!m_vault.fileExists(relative, &exists, &error) || !exists)) {
            onSyncFailed(result.error_message);
            return;
        }
    }
    if (openFile(path) && m_active_view) { m_active_view->pinned = true; focusView(m_active_view); }
}

void MainWindow::insertNoteTemplate() {
    auto *view = m_active_view;
    if (!view || view->mode == 2 || view->session->owner->isReadOnly()) return;
    const auto generation = m_session_generation;
    const auto viewKey = view->key;
    const auto revision = view->editor->document()->revision();
    const auto cursor = view->editor->textCursor();
    const auto begin = view->mode == 3 ? qMin(view->live->sourceAnchor(), view->live->sourcePosition()) : cursor.selectionStart();
    const auto end = view->mode == 3 ? qMax(view->live->sourceAnchor(), view->live->sourcePosition()) : cursor.selectionEnd();
    bool accepted = false;
    const auto path = QInputDialog::getText(this, tr("Insert template"), tr("Vault-relative Markdown template path"),
        QLineEdit::Normal, {}, &accepted).trimmed();
    if (!accepted || path.isEmpty() || generation != m_session_generation || !m_active_view || m_active_view->key != viewKey) return;
    QJsonObject settings;
    QString text, error;
    if (!readSettings(m_vault, settings, error) ||
        !templateText(m_vault, path, QFileInfo(view->editor->filePath()).completeBaseName(), dateText(settings), text, error)) {
        onSyncFailed(error);
        return;
    }
    applyMarkdownEdit(view, revision, {{{begin, end - begin, text}}, begin + text.size()});
}

} // namespace ui
