#include "ui/vault_search.hpp"
#include "ui/workspace_theme.hpp"

#include <QApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QRunnable>
#include <QSet>
#include <QStyledItemDelegate>
#include <QTextLayout>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace ui {
namespace {

enum ItemRole {
    PathRole = Qt::UserRole,
    OffsetRole,
    BeforeRole,
    MatchRole,
    AfterRole,
    TitleRole
};

QString tooltip(const QString &text) {
    return QStringLiteral("<qt>%1</qt>").arg(text.toHtmlEscaped());
}

class ResultDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        const auto line = option.fontMetrics.lineSpacing();
        return QSize(0, index.parent().isValid() ? line + 8 : 2 * line + 10);
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        auto item = option;
        initStyleOption(&item, index);
        item.text.clear();
        const auto *style = item.widget ? item.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &item, painter, item.widget);

        const auto rect = option.rect.adjusted(5, 0, -5, 0);
        if (rect.width() < 1) return;
        painter->save();
        painter->setClipRect(rect);
        painter->setPen(QColor(QLatin1String(WorkspaceTheme::text)));
        painter->setFont(option.font);
        const auto &metrics = option.fontMetrics;
        if (!index.parent().isValid()) {
            const auto top = rect.top() + 5 + metrics.ascent();
            painter->drawText(rect.left(), top,
                metrics.elidedText(index.data(TitleRole).toString(), Qt::ElideRight, rect.width()));
            painter->setPen(QColor(QLatin1String(WorkspaceTheme::muted)));
            painter->drawText(rect.left(), top + metrics.lineSpacing(),
                metrics.elidedText(index.data(PathRole).toString(), Qt::ElideMiddle, rect.width()));
        } else {
            auto match = index.data(MatchRole).toString();
            auto bold = option.font;
            bold.setBold(true);
            const QFontMetrics boldMetrics(bold);
            match = boldMetrics.elidedText(match, Qt::ElideRight, rect.width());
            const auto contextWidth = qMax(0, rect.width() - boldMetrics.horizontalAdvance(match));
            auto before = index.data(BeforeRole).toString();
            auto after = index.data(AfterRole).toString();
            const auto beforeWidth = qMax(contextWidth / 2, contextWidth - metrics.horizontalAdvance(after));
            before = metrics.elidedText(before, Qt::ElideLeft, beforeWidth);
            after = metrics.elidedText(after, Qt::ElideRight, qMax(0, contextWidth - metrics.horizontalAdvance(before)));

            QTextLayout text(before + match + after, option.font, painter->device());
            QTextCharFormat format;
            format.setForeground(QColor(QLatin1String(WorkspaceTheme::accent)));
            format.setFontWeight(QFont::Bold);
            text.setFormats({{int(before.size()), int(match.size()), format}});
            text.beginLayout();
            auto line = text.createLine();
            if (line.isValid()) line.setLineWidth(rect.width());
            text.endLayout();
            if (line.isValid()) text.draw(painter, QPointF(rect.left(), rect.center().y() - line.height() / 2));
        }
        painter->restore();
    }
};

} // namespace

VaultSearch::VaultSearch(QWidget *parent) : QWidget(parent) {
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    m_input = new QLineEdit(this);
    m_input->setObjectName(QStringLiteral("workspaceSearch"));
    m_input->setPlaceholderText(tr("Search vault…"));
    m_input->setAccessibleName(tr("Search vault"));
    m_input->setClearButtonEnabled(true);
    m_input->setMaxLength(512);
    layout->addWidget(m_input);

    m_status = new QLabel(tr("Open a vault to search notes."), this);
    m_status->setWordWrap(true);
    m_status->setStyleSheet(QStringLiteral("color: %1").arg(QLatin1String(WorkspaceTheme::muted)));
    layout->addWidget(m_status);

    m_tree = new QTreeWidget(this);
    m_tree->setObjectName(QStringLiteral("workspaceSearchResults"));
    m_tree->setAccessibleName(tr("Vault search results"));
    m_tree->setHeaderHidden(true);
    m_tree->setIndentation(14);
    m_tree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_tree->setItemDelegate(new ResultDelegate(m_tree));
    m_tree->installEventFilter(this);
    layout->addWidget(m_tree, 1);

    m_worker.setMaxThreadCount(1);
    m_debounce.setInterval(140);
    m_debounce.setSingleShot(true);
    connect(&m_debounce, &QTimer::timeout, this, &VaultSearch::startSearch);
    connect(m_input, &QLineEdit::textChanged, this, [this] {
        m_tree->clear();
        refresh();
    });
    connect(m_input, &QLineEdit::returnPressed, this, [this] {
        activate(m_tree->currentItem() ? m_tree->currentItem() : m_tree->topLevelItem(0));
    });
    connect(m_tree, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem *item, int) {
        if (item->parent() || item->childCount() == 0) activate(item);
    });
}

VaultSearch::~VaultSearch() {
    ++m_generation;
    m_worker.clear();
    m_worker.waitForDone();
}

void VaultSearch::setVault(const QString &indexPath) {
    m_indexPath = indexPath;
    m_resultsQuery.clear();
    m_tree->clear();
    m_input->clear();
    refresh();
}

void VaultSearch::setOpenNotesProvider(std::function<QList<indexer::SearchBuffer>()> provider) {
    m_openNotes = std::move(provider);
}

void VaultSearch::focusQuery() {
    m_input->setFocus();
    m_input->selectAll();
}

QString VaultSearch::query() const { return m_input->text(); }

void VaultSearch::setQuery(const QString &query) { m_input->setText(query); }

void VaultSearch::refresh() {
    ++m_generation;
    m_debounce.stop();
    m_worker.clear();
    if (m_indexPath.isEmpty() || m_input->text().trimmed().isEmpty()) {
        m_resultsQuery.clear();
        m_tree->clear();
        m_status->setText(m_indexPath.isEmpty() ? tr("Open a vault to search notes.") : tr("Type to search notes."));
        return;
    }
    m_status->setText(tr("Searching…"));
    m_debounce.start();
}

void VaultSearch::startSearch() {
    const auto generation = m_generation.load();
    const auto path = m_indexPath;
    const auto query = m_input->text().trimmed();
    const auto buffers = m_openNotes ? m_openNotes() : QList<indexer::SearchBuffer>{};
    m_worker.start(QRunnable::create([this, generation, path, query, buffers] {
        const auto stale = [this, generation] { return m_generation.load() != generation; };
        auto results = indexer::Database::searchVault(path, query, buffers, stale);
        if (stale()) return;
        // The destructor cancels and joins the worker before the receiver is destroyed.
        QMetaObject::invokeMethod(this, [this, results = std::move(results), generation, query] {
            if (m_generation.load() == generation) showResults(query, results);
        }, Qt::QueuedConnection);
    }));
}

void VaultSearch::showResults(const QString &query, const indexer::VaultSearchResults &results) {
    QSet<QString> collapsed;
    if (m_resultsQuery == query)
        for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
            const auto *item = m_tree->topLevelItem(i);
            if (!item->isExpanded()) collapsed.insert(item->data(0, PathRole).toString());
        }
    m_resultsQuery = query;
    m_resultsGeneration = m_generation.load();
    m_tree->clear();
    for (const auto &note : results.notes) {
        auto *group = new QTreeWidgetItem(m_tree);
        QString title = note.title;
        if (note.occurrences.size() > 1) {
            title += QStringLiteral(" (%1%2)").arg(note.occurrences.size()).arg(
                note.limited ? QStringLiteral("+") : QString());
        }
        group->setText(0, title + QLatin1Char('\n') + note.path);
        group->setData(0, TitleRole, title);
        group->setData(0, PathRole, note.path);
        group->setToolTip(0, tooltip(note.path));
        for (const auto &match : note.occurrences) {
            auto *item = new QTreeWidgetItem(group);
            item->setData(0, PathRole, note.path);
            item->setData(0, OffsetRole, qlonglong(match.offset));
            item->setData(0, BeforeRole, match.before);
            item->setData(0, MatchRole, match.text);
            item->setData(0, AfterRole, match.after);
            item->setText(0, match.before + match.text + match.after);
            item->setToolTip(0, tooltip(item->text(0)));
        }
        group->setExpanded(!collapsed.contains(note.path));
    }
    if (results.indexUnavailable) m_status->setText(tr("Index unavailable. Showing matches in open notes."));
    else if (results.notes.isEmpty()) m_status->setText(tr("No matches found."));
    else if (results.limited) m_status->setText(tr("Showing the first matches. Refine the search for more specific results."));
    else if (results.notes.size() == 1) m_status->setText(tr("1 note found."));
    else m_status->setText(tr("%1 notes found.").arg(results.notes.size()));
}

void VaultSearch::activate(QTreeWidgetItem *item) {
    if (!item || m_resultsGeneration != m_generation.load() || m_resultsQuery != m_input->text().trimmed()) return;
    if (!item->parent() && !item->childCount()) {
        emit hitActivated(item->data(0, PathRole).toString(), m_resultsQuery, -1);
        return;
    }
    if (!item->parent()) item = item->child(0);
    if (!item) return;
    emit hitActivated(item->data(0, PathRole).toString(), m_resultsQuery,
                      qsizetype(item->data(0, OffsetRole).toLongLong()));
}

bool VaultSearch::eventFilter(QObject *object, QEvent *event) {
    if (object == m_tree && event->type() == QEvent::KeyPress) {
        const auto key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Return || key == Qt::Key_Enter) {
            activate(m_tree->currentItem());
            return true;
        }
    }
    return QWidget::eventFilter(object, event);
}

} // namespace ui
