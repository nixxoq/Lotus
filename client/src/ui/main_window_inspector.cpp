#include "ui/main_window.hpp"

#include "core/frontmatter.hpp"
#include "core/table_edit.hpp"
#include "index/markdown_parser.hpp"
#include "ui/live_preview.hpp"
#include "ui/vault_search.hpp"
#include "ui/workspace_theme.hpp"

#include <QFileInfo>
#include <QInputDialog>
#include <QListWidget>
#include <QPushButton>
#include <QRegularExpression>
#include <QRunnable>
#include <QStatusBar>
#include <QTextBrowser>
#include <QThreadPool>
#include <QTimer>
#include <QVBoxLayout>
#include <atomic>

namespace ui {
namespace {

enum ReferenceRole { PathRole = Qt::UserRole, OffsetRole, MatchRole, TargetRole, NamesRole };

void fillReference(QListWidget *list, const indexer::NoteReference &reference,
                   const QString &target, const QStringList &names) {
    const auto &match = reference.occurrence;
    auto *item = new QListWidgetItem(list);
    const auto context = match.before + match.text + match.after;
    item->setData(Qt::AccessibleTextRole, reference.path + QStringLiteral(": ") + context);
    item->setData(PathRole, reference.path);
    item->setData(OffsetRole, qlonglong(match.offset));
    item->setData(MatchRole, match.text);
    item->setData(TargetRole, target);
    if (!reference.linked) item->setData(NamesRole, names);
    item->setToolTip(QStringLiteral("<qt>%1<br>%2</qt>").arg(reference.path.toHtmlEscaped(), context.toHtmlEscaped()));
    auto *label = new QLabel(list);
    label->setTextFormat(Qt::RichText);
    label->setAttribute(Qt::WA_TransparentForMouseEvents);
    label->setText(QStringLiteral("<b>%1</b><br>%2<b style=\"color:%3\">%4</b>%5")
        .arg(QFileInfo(reference.path).completeBaseName().toHtmlEscaped(),
             match.before.toHtmlEscaped(), QLatin1String(WorkspaceTheme::accent).toString(),
             match.text.toHtmlEscaped(), match.after.toHtmlEscaped()));
    item->setSizeHint(QSize(0, label->sizeHint().height() + 6));
    list->setItemWidget(item, label);
}

} // namespace

class NoteInspectorReferences final : public QWidget {
public:
    explicit NoteInspectorReferences(QWidget *parent) : QWidget(parent) {
        m_worker.setMaxThreadCount(1);
    }

    ~NoteInspectorReferences() override {
        cancel();
        m_worker.waitForDone();
    }

    void cancel() {
        ++m_generation;
        m_worker.clear();
    }

    void request(const QString &database, const QString &path, const QStringList &names,
                 const QList<indexer::SearchBuffer> &buffers, QListWidget *backlinks, QListWidget *mentions) {
        cancel();
        const auto generation = m_generation.load();
        m_worker.start(QRunnable::create([this, generation, database, path, names, buffers, backlinks, mentions] {
            const auto stale = [this, generation] { return m_generation.load() != generation; };
            auto results = indexer::Database::readNoteReferences(database, path, names, buffers, stale);
            if (stale()) return;
            QMetaObject::invokeMethod(this,
                [this, generation, path, names, backlinks, mentions, results = std::move(results)] {
                    if (m_generation.load() != generation) return;
                    backlinks->clear();
                    mentions->clear();
                    for (const auto &reference : results)
                        fillReference(reference.linked ? backlinks : mentions, reference, path, names);
                }, Qt::QueuedConnection);
        }));
    }

private:
    QThreadPool m_worker;
    std::atomic<quint64> m_generation{0};
};

void MainWindow::buildNoteInspector(QVBoxLayout *layout) {
    m_inspector_tabs = new QTabWidget(m_inspector);
    m_inspector_tabs->setElideMode(Qt::ElideRight);
    layout->addWidget(m_inspector_tabs);
    m_outline = new QListWidget(m_inspector_tabs);
    m_outline->setObjectName(QStringLiteral("workspaceOutline"));
    m_inspector_tabs->addTab(m_outline, tr("Outline"));

    auto *references = new NoteInspectorReferences(m_inspector_tabs);
    m_inspector_references = references;
    auto *referenceLayout = new QVBoxLayout(references);
    referenceLayout->setContentsMargins(0, 6, 0, 0);
    referenceLayout->addWidget(new QLabel(tr("Backlinks"), references));
    m_backlinks = new QListWidget(references);
    m_backlinks->setObjectName(QStringLiteral("workspaceBacklinks"));
    referenceLayout->addWidget(m_backlinks);
    referenceLayout->addWidget(new QLabel(tr("Unlinked mentions"), references));
    m_mentions = new QListWidget(references);
    m_mentions->setObjectName(QStringLiteral("workspaceUnlinkedMentions"));
    referenceLayout->addWidget(m_mentions);
    auto *linkButton = new QPushButton(tr("Link mention"), references);
    linkButton->setObjectName(QStringLiteral("linkMentionButton"));
    linkButton->setEnabled(false);
    referenceLayout->addWidget(linkButton);
    m_inspector_tabs->addTab(references, tr("Links"));
    for (auto *list : {m_backlinks, m_mentions})
        connect(list, &QListWidget::itemActivated, this, [this](auto *item) { activateNoteReference(item, false); });
    connect(m_mentions, &QListWidget::currentItemChanged, this, [linkButton](auto *item) { linkButton->setEnabled(item); });
    connect(linkButton, &QPushButton::clicked, this, [this] { activateNoteReference(m_mentions->currentItem(), true); });

    m_properties = new QListWidget(m_inspector_tabs);
    m_properties->setObjectName(QStringLiteral("workspaceProperties"));
    m_inspector_tabs->addTab(m_properties, tr("Properties"));
    m_tags = new QListWidget(m_inspector_tabs);
    m_tags->setObjectName(QStringLiteral("workspaceTags"));
    m_inspector_tabs->addTab(m_tags, tr("Tags"));
    connect(m_tags, &QListWidget::itemActivated, this, [this](auto *item) {
        showSidebar(1);
        m_vault_search->setQuery(QStringLiteral("tag:") + item->data(Qt::UserRole).toString());
        m_vault_search->focusQuery();
    });
    connect(m_properties, &QListWidget::itemActivated, this, [this](auto *item) {
        auto *view = m_active_view;
        if (!view) return;
        auto *owner = view->session->owner;
        const auto valueKey = item->data(Qt::UserRole).toInt();
        const auto revision = owner->document()->revision();
        const auto viewKey = view->key;
        const auto source = owner->toPlainText();
        const auto parsed = core::parseFrontmatter(source);
        const auto reveal = [&](qsizetype position) {
            setViewMode(view, 0);
            auto cursor = view->editor->textCursor();
            cursor.setPosition(qBound(0, int(position), view->editor->document()->characterCount() - 1));
            view->editor->setTextCursor(cursor);
            view->editor->ensureCursorVisible();
            focusView(view);
        };
        if (valueKey < 0 || !parsed.error.isEmpty()) {
            reveal(parsed.errorOffset);
            return;
        }
        const auto property = core::Property(valueKey);
        const auto &field = parsed.value(property);
        if (!field.editable) {
            reveal(qMax(qsizetype(0), field.begin));
            return;
        }
        if (owner->isReadOnly() || view->mode == 2) return;
        const auto name = core::propertyName(property);
        bool accepted = false;
        QStringList values;
        if (property == core::Property::Title) {
            const auto title = QInputDialog::getText(this, tr("Edit property"), name, QLineEdit::Normal,
                                                      field.values.value(0), &accepted);
            if (!title.isEmpty()) values.append(title);
        } else {
            auto input = QInputDialog::getMultiLineText(this, tr("Edit property"),
                tr("%1 (one value per line)").arg(name), field.values.join(u'\n'), &accepted);
            for (const auto &value : input.split(u'\n', Qt::SkipEmptyParts))
                if (!value.trimmed().isEmpty()) values.append(value.trimmed());
        }
        if (!accepted || values == field.values) return;
        if (!m_active_view || m_active_view->key != viewKey || m_active_view->session->owner->document()->revision() != revision) {
            statusBar()->showMessage(tr("The note changed. Open the property again."), 5000);
            return;
        }
        const auto edit = core::editProperty(source, parsed, property, values);
        if (!edit) {
            statusBar()->showMessage(tr("This property can be edited in Source."), 5000);
            reveal(qMax(qsizetype(0), field.begin));
            return;
        }
        const auto caret = view->mode == 3 ? view->live->sourcePosition() : view->editor->textCursor().position();
        const auto adjusted = caret >= edit->end ? caret + edit->text.size() - (edit->end - edit->begin)
                                                 : qMin(qsizetype(caret), edit->begin);
        applyMarkdownEdit(view, revision, {{{edit->begin, edit->end - edit->begin, edit->text}}, adjusted});
    });

    m_inspector_refresh = new QTimer(m_inspector);
    m_inspector_refresh->setSingleShot(true);
    m_inspector_refresh->setInterval(120);
    connect(m_inspector_refresh, &QTimer::timeout, this, &MainWindow::refreshNoteInspector);
    connect(m_inspector_tabs, &QTabWidget::currentChanged, this, &MainWindow::scheduleNoteInspectorRefresh);
}

void MainWindow::scheduleNoteInspectorRefresh() {
    if (!m_inspector_references) return;
    m_inspector_references->cancel();
    if (!m_inspector->isHidden()) m_inspector_refresh->start();
}

void MainWindow::refreshNoteInspector() {
    if (m_inspector->isHidden()) return;
    const auto *page = m_inspector_tabs->currentWidget();
    if (page == m_outline) return;
    if (page == m_properties) {
        m_properties->clear();
        if (!m_active_view) return;
        const auto parsed = core::parseFrontmatter(m_active_view->session->owner->toPlainText());
        if (!parsed.error.isEmpty()) {
            auto *item = new QListWidgetItem(tr("%1 Open in Source").arg(parsed.error), m_properties);
            item->setData(Qt::UserRole, -1);
            item->setToolTip(parsed.error.toHtmlEscaped());
        } else {
            for (const auto property : {core::Property::Title, core::Property::Aliases, core::Property::Tags}) {
                const auto &value = parsed.value(property);
                auto *item = new QListWidgetItem(core::propertyName(property) + QStringLiteral(": ") +
                    (value.values.isEmpty() ? QStringLiteral("—") : value.values.join(QStringLiteral(", "))), m_properties);
                item->setData(Qt::UserRole, int(property));
                item->setToolTip(value.editable ? tr("Activate to edit this property.") : tr("Open this property in Source."));
            }
        }
        return;
    }

    QList<indexer::SearchBuffer> buffers;
    QSet<QString> seen;
    for (const auto *view : m_views) {
        const auto *owner = view->session->owner;
        if (!owner->document()->isModified() && !view->session->pending) continue;
        const auto path = m_vault.relativePath(owner->filePath());
        if (path.isEmpty() || seen.contains(path)) continue;
        seen.insert(path);
        buffers.append({path, {}, owner->toPlainText()});
    }
    if (page == m_tags) {
        m_tags->clear();
        for (const auto &tag : m_index_db.tagsByNoteCount(buffers)) {
            auto *item = new QListWidgetItem(QStringLiteral("#%1  %2").arg(tag.tag).arg(tag.count), m_tags);
            item->setData(Qt::UserRole, tag.tag);
        }
        return;
    }

    if (!m_active_view) {
        m_backlinks->clear();
        m_mentions->clear();
        return;
    }
    auto *owner = m_active_view->session->owner;
    const auto path = m_vault.relativePath(owner->filePath());
    if (path.isEmpty()) return;
    const auto name = QFileInfo(path).completeBaseName();
    const auto metadata = indexer::MarkdownParser::parse(owner->toPlainText(), name);
    auto names = metadata.aliases;
    names << name << metadata.title;
    m_inspector_references->request(m_vault.rootPath() + QStringLiteral("/.lotus/index.db"),
                                   path, names, buffers, m_backlinks, m_mentions);
}

void MainWindow::activateNoteReference(QListWidgetItem *item, bool makeLink) {
    if (!item) return;
    const auto path = item->data(PathRole).toString();
    const auto target = item->data(TargetRole).toString();
    const auto position = qsizetype(item->data(OffsetRole).toLongLong());
    const auto match = item->data(MatchRole).toString();
    const auto names = item->data(NamesRole).toStringList();
    if (!m_active_view || m_vault.relativePath(m_active_view->session->owner->filePath()) != target) return;
    if (!openFile(m_vault.absolutePath(path)) || !m_active_view) return;
    auto *view = m_active_view;
    const auto source = view->session->owner->toPlainText();
    if (position < 0 || position + match.size() > source.size() || QStringView(source).mid(position, match.size()) != match) {
        statusBar()->showMessage(tr("This occurrence moved. Use the updated list."), 5000);
        refreshInspector();
        return;
    }
    if (makeLink) {
        if (view->mode == 2 || view->session->owner->isReadOnly()) return;
        bool exists = false;
        if (!m_vault.fileExists(target, &exists) || !exists) return;
        const auto current = indexer::MarkdownParser::unlinkedMentions(source, indexer::MarkdownParser::mentionPattern(names));
        if (!current.contains({position, match.size()})) {
            statusBar()->showMessage(tr("This occurrence is no longer an unlinked mention."), 5000);
            refreshInspector();
            return;
        }
        const auto link = indexer::MarkdownParser::noteMentionLink(target, match);
        applyMarkdownEdit(view, view->session->owner->document()->revision(),
                          {{{position, match.size(), link}}, position + link.size()});
    } else if (view->mode == 3) {
        view->live->setSourceSelection(position, position + match.size());
        view->live->ensureCursorVisible();
    } else if (view->mode == 2) {
        auto cursor = view->preview->textCursor();
        cursor.setPosition(view->readingMap.documentPosition(position));
        cursor.setPosition(view->readingMap.documentPosition(position + match.size()), QTextCursor::KeepAnchor);
        view->preview->setTextCursor(cursor);
        view->preview->ensureCursorVisible();
    } else {
        auto cursor = view->editor->textCursor();
        cursor.setPosition(position);
        cursor.setPosition(position + match.size(), QTextCursor::KeepAnchor);
        view->editor->setTextCursor(cursor);
        view->editor->ensureCursorVisible();
    }
    focusView(view);
}

} // namespace ui
