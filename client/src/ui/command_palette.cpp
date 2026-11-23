#include "ui/command_palette.hpp"
#include "core/fuzzy_matcher.hpp"
#include "ui/workspace_theme.hpp"

#include <QApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QScreen>
#include <QStyledItemDelegate>
#include <QStyle>
#include <QTextLayout>
#include <QTextCharFormat>
#include <QVBoxLayout>
#include <utility>

namespace ui {
namespace {

constexpr int shortcutRole = Qt::UserRole;
constexpr int matchesRole = Qt::UserRole + 1;

QString displayText(const PaletteItem &item) {
    if (item.kind == PaletteItem::Kind::Note && !item.detail.isEmpty())
        return item.detail + QLatin1Char('/') + item.title;
    return item.title;
}

class PaletteDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        auto size = QStyledItemDelegate::sizeHint(option, index);
        size.setHeight(option.fontMetrics.height() + 14);
        return size;
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override {
        auto background = option;
        initStyleOption(&background, index);
        background.text.clear();
        const auto *style = option.widget ? option.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &background, painter, option.widget);
        // The item view paints selection; draw the title and shortcut in their own columns.
        const QRect row = option.rect.adjusted(11, 0, -11, 0);
        const auto shortcut = index.data(shortcutRole).toString();
        const int shortcutWidth = option.fontMetrics.horizontalAdvance(shortcut);
        const int available = row.width() - (shortcut.isEmpty() ? 0 : shortcutWidth + 20);
        const auto text = option.fontMetrics.elidedText(index.data().toString(), Qt::ElideRight, qMax(0, available));

        QList<QTextLayout::FormatRange> formats;
        QTextCharFormat matchFormat;
        matchFormat.setForeground(QColor(WorkspaceTheme::accent));
        matchFormat.setFontWeight(QFont::DemiBold);
        for (const auto &value : index.data(matchesRole).toList()) {
            const int at = value.toInt();
            if (at >= text.size() || text[at] == QChar(0x2026)) break;
            if (!formats.isEmpty() && formats.last().start + formats.last().length == at) ++formats.last().length;
            else formats.append({at, 1, matchFormat});
        }
        QTextLayout layout(text, option.font);
        layout.setFormats(formats);
        layout.beginLayout();
        const auto line = layout.createLine();
        layout.endLayout();

        painter->save();
        painter->setClipRect(row);
        painter->setPen(QColor(WorkspaceTheme::text));
        if (line.isValid()) layout.draw(painter, QPointF(row.x(), row.center().y() - line.height() / 2));
        if (!shortcut.isEmpty()) {
            painter->setPen(QColor(WorkspaceTheme::muted));
            painter->drawText(row, Qt::AlignRight | Qt::AlignVCenter, shortcut);
        }
        painter->restore();
    }
};

} // namespace

CommandPalette::CommandPalette(PaletteItem::Kind kind, QWidget *parent)
    : QDialog(parent, Qt::Dialog | Qt::FramelessWindowHint), m_kind(kind),
      m_previous_focus(parent ? parent->focusWidget() : nullptr) {
    const bool notes = kind == PaletteItem::Kind::Note;
    setObjectName(notes ? QStringLiteral("quickSwitcher") : QStringLiteral("commandPalette"));
    setWindowTitle(notes ? tr("Quick switcher") : tr("Command palette"));
    setStyleSheet(QStringLiteral(
        "QDialog { background: %1; border: 1px solid %2; border-radius: 10px; }"
        "QLineEdit { background: %3; border: 1px solid %2; border-radius: 6px; padding: 8px 10px; }"
        "QLineEdit:focus { border-color: %4; }"
        "QListWidget { background: transparent; border: none; outline: none; }"
        "QListWidget::item:selected { background: %5; border-radius: 4px; }"
        "QLabel#paletteHint, QLabel#paletteEmpty { color: %6; }"
    ).arg(QLatin1String(WorkspaceTheme::canvas), QLatin1String(WorkspaceTheme::border),
          QLatin1String(WorkspaceTheme::sidebar), QLatin1String(WorkspaceTheme::accent),
          QLatin1String(WorkspaceTheme::selection), QLatin1String(WorkspaceTheme::muted)));

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(13, 13, 13, 10);
    layout->setSpacing(8);
    m_search_input = new QLineEdit(this);
    m_search_input->setObjectName(QStringLiteral("paletteQuery"));
    const auto prompt = notes ? tr("Find or create a note…") : tr("Select a command…");
    m_search_input->setPlaceholderText(prompt);
    m_search_input->setAccessibleName(prompt);
    m_search_input->setClearButtonEnabled(true);
    m_search_input->installEventFilter(this);
    layout->addWidget(m_search_input);

    m_list = new QListWidget(this);
    m_list->setObjectName(QStringLiteral("paletteResults"));
    m_list->setAccessibleName(notes ? tr("Matching notes") : tr("Matching commands"));
    m_list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_list->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Ignored);
    m_list->setItemDelegate(new PaletteDelegate(m_list));
    m_list->installEventFilter(this);
    layout->addWidget(m_list, 1);

    m_empty = new QLabel(notes ? tr("No matching notes") : tr("No matching commands"), this);
    m_empty->setObjectName(QStringLiteral("paletteEmpty"));
    m_empty->setAlignment(Qt::AlignCenter);
    m_empty->hide();
    layout->addWidget(m_empty, 1);

    if (notes) {
        m_hint = new QLabel(tr("Enter opens · Ctrl+Enter new tab · Ctrl+Alt+Enter right · Shift+Enter create"), this);
        m_hint->setObjectName(QStringLiteral("paletteHint"));
        m_hint->setWordWrap(true);
        layout->addWidget(m_hint);
    }

    connect(m_search_input, &QLineEdit::textChanged, this, &CommandPalette::updateList);
    connect(m_list, &QListWidget::itemActivated, this, [this](QListWidgetItem *item) { activate(m_list->row(item)); });
}

void CommandPalette::setNoteLinkMode() {
    m_note_link_mode = true;
    setWindowTitle(tr("Add note link"));
    setObjectName(QStringLiteral("noteLinkPicker"));
    const auto prompt = tr("Find a note to link…");
    m_search_input->setPlaceholderText(prompt);
    m_search_input->setAccessibleName(prompt);
    if (m_hint) m_hint->setText(tr("Enter inserts link"));
}

void CommandPalette::showEvent(QShowEvent *event) {
    const auto area = parentWidget() ? parentWidget()->screen()->availableGeometry() : screen()->availableGeometry();
    const auto bounds = parentWidget() ? QRect(parentWidget()->mapToGlobal(QPoint(0, 0)), parentWidget()->size()).intersected(area)
                                       : area;
    m_max_height = qMin(m_kind == PaletteItem::Kind::Note ? 370 : 560, qMax(140, bounds.height() - 70));
    resize(qMin(660, qMax(250, bounds.width() - 34)), m_max_height);
    move(bounds.center() - rect().center());
    resizeToRows();
    QDialog::showEvent(event);
    m_search_input->setFocus(Qt::OtherFocusReason);
}

void CommandPalette::done(int result) {
    QPointer<QWidget> host(parentWidget());
    const auto previous = m_previous_focus;
    QDialog::done(result);
    if (host && host->isVisible()) {
        host->activateWindow();
        if (previous && previous->isVisible()) previous->setFocus(Qt::OtherFocusReason);
    }
}

void CommandPalette::setItems(const QList<PaletteItem> &items) {
    m_all_items.clear();
    m_all_items.reserve(items.size());
    for (const auto &item : items)
        if (item.kind == m_kind) m_all_items.append(item);
    updateList(m_search_input->text());
}

const PaletteItem *CommandPalette::selectedItem() const {
    if (m_selected_index < 0 || m_selected_index >= m_filtered_items.size()) return nullptr;
    return &m_filtered_items[m_selected_index];
}

void CommandPalette::updateList(const QString &query) {
    m_selected_index = -1;
    m_list->clear();
    if (query.trimmed().isEmpty() && m_kind == PaletteItem::Kind::Note) {
        m_filtered_items.clear();
        for (const auto &item : std::as_const(m_all_items))
            if (item.recent) m_filtered_items.append(item);
        if (m_filtered_items.isEmpty()) m_filtered_items = m_all_items;
    } else {
        m_filtered_items = core::FuzzyMatcher::rank(query, m_all_items, displayText);
    }

    const int limit = qMin<qsizetype>(60, m_filtered_items.size());
    for (int i = 0; i < limit; ++i) {
        const auto &entry = m_filtered_items[i];
        const auto title = displayText(entry);
        auto *item = new QListWidgetItem(title, m_list);
        if (m_kind == PaletteItem::Kind::Command && !entry.detail.isEmpty()) {
            item->setData(shortcutRole, entry.detail);
            item->setData(Qt::AccessibleDescriptionRole, entry.detail);
        }
        if (!query.trimmed().isEmpty()) {
            QList<int> positions;
            core::FuzzyMatcher::match(query, title, &positions);
            QVariantList matches;
            for (const int position : positions) matches.append(position);
            item->setData(matchesRole, matches);
        }
    }
    m_list->setVisible(limit > 0);
    m_empty->setVisible(limit == 0);
    if (limit > 0) m_list->setCurrentRow(0);
    resizeToRows();
}

void CommandPalette::resizeToRows() {
    if (m_max_height == 0) return;
    const auto margins = layout()->contentsMargins();
    int height = margins.top() + margins.bottom() + m_search_input->sizeHint().height() + layout()->spacing();
    if (m_hint) {
        const int textWidth = qMax(1, width() - margins.left() - margins.right());
        height += m_hint->heightForWidth(textWidth) + layout()->spacing();
    }
    height += m_list->count() == 0 ? m_empty->sizeHint().height() + 16
                                 : m_list->sizeHintForRow(0) * m_list->count() + 2;
    resize(width(), qMin(height, m_max_height));
}

void CommandPalette::activate(int row, Activation activation) {
    if (activation == Activation::Create) {
        if (query().isEmpty()) return;
    } else if (row < 0 || row >= m_list->count()) {
        return;
    }
    m_selected_index = activation == Activation::Create ? -1 : row;
    m_activation = activation;
    accept();
}

bool CommandPalette::eventFilter(QObject *watched, QEvent *event) {
    if ((watched == m_search_input || watched == m_list) && event->type() == QEvent::KeyPress) {
        const auto *key = static_cast<QKeyEvent *>(event);
        if (key->key() == Qt::Key_Down || key->key() == Qt::Key_Up) {
            if (m_list->count() > 0) {
                const int delta = key->key() == Qt::Key_Down ? 1 : -1;
                m_list->setCurrentRow(qBound(0, m_list->currentRow() + delta, m_list->count() - 1));
                m_list->scrollToItem(m_list->currentItem());
            }
            return true;
        }
        if (key->key() == Qt::Key_Enter || key->key() == Qt::Key_Return) {
            auto action = Activation::Open;
            const auto modifiers = key->modifiers() & ~Qt::KeypadModifier;
            if (m_kind == PaletteItem::Kind::Note && !m_note_link_mode) {
                if (modifiers == Qt::ControlModifier) action = Activation::NewTab;
                else if (modifiers == (Qt::ControlModifier | Qt::AltModifier)) action = Activation::OpenRight;
                else if (modifiers == Qt::ShiftModifier) action = Activation::Create;
                else if (modifiers != Qt::NoModifier) return true;
            } else if (modifiers != Qt::NoModifier) {
                return true;
            }
            activate(m_list->currentRow(), action);
            return true;
        }
        if (key->key() == Qt::Key_Escape) {
            reject();
            return true;
        }
    }
    return QDialog::eventFilter(watched, event);
}

} // namespace ui
