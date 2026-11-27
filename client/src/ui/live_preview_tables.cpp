#include "ui/live_preview.hpp"
#include "ui/workspace_theme.hpp"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QCursor>
#include <QLabel>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTextTable>
#include <QTimer>
#include <QToolButton>
#include <algorithm>
#include <limits>

namespace ui {
namespace {
constexpr int columnAddGutter = 16;
constexpr int rowAddGutter = 17;
constexpr int columnGripGutter = 15;
}

void LivePreview::selectCell(const core::MarkdownCellSpan &cell) {
    const auto target = cell;
    setSourceSelection(target.begin, target.begin);
    const auto it = std::find_if(m_map.cells.cbegin(), m_map.cells.cend(), [&](const auto &entry) {
        return entry.table == target.table && entry.row == target.row && entry.column == target.column;
    });
    if (it != m_map.cells.cend()) {
        // Empty cells can share a source offset. Use the grid position for the caret.
        const QScopedValueRollback moving(m_refreshing, true);
        QTextCursor cursor(document());
        cursor.setPosition(it->documentBegin);
        setTextCursor(cursor);
    }
    ensureCursorVisible();
    refreshTableTools();
}

const core::MarkdownCellSpan *LivePreview::currentCell() const {
    const auto position = m_selection.selectionStart(), end = m_selection.selectionEnd();
    const auto *visual = cellAt(textCursor().position());
    if (visual && visual->missingCells > 0 && position == end && position == visual->begin) return visual;
    for (const auto &span : m_map.cells)
        if (span.rawBegin >= 0 && position >= span.rawBegin && end <= span.rawEnd) return &span;
    return nullptr;
}

bool LivePreview::moveToNextTableRow() {
    refresh();
    const auto *cell = currentCell();
    if (!cell) return false;
    for (const auto &target : m_map.cells) {
        if (target.table == cell->table && target.row == cell->row + 1 && target.column == cell->column) {
            selectCell(target);
            return true;
        }
    }
    if (!isReadOnly() && !m_source->isReadOnly())
        emit tableEditRequested(m_source->document()->revision(),
                                core::appendTableRow(m_map.tables[cell->table], cell->column));
    return true;
}

QTextTable *LivePreview::renderedTable(int id) const {
    const auto it = std::find_if(m_map.cells.cbegin(), m_map.cells.cend(),
        [id](const auto &cell) { return cell.table == id; });
    if (it == m_map.cells.cend()) return nullptr;
    QTextCursor cursor(document());
    cursor.setPosition(it->documentBegin);
    return cursor.currentTable();
}

LivePreview::TableGrid LivePreview::tableGrid(const QTextTable *table) const {
    // The frame rect includes the table's margins. Cell layouts give the
    // allocated text widths, including the width of empty or short headers.
    const auto format = table->format();
    const auto leadingInset = format.cellPadding() + format.border();
    const auto x = horizontalScrollBar()->value();
    const auto y = verticalScrollBar()->value();
    const auto *layout = document()->documentLayout();
    qreal top = std::numeric_limits<qreal>::max();
    qreal bottom = std::numeric_limits<qreal>::lowest();
    TableGrid grid;
    int right = 0;
    for (int column = 0; column < table->columns(); ++column) {
        const auto header = layout->blockBoundingRect(table->cellAt(0, column).firstCursorPosition().block());
        const auto last = layout->blockBoundingRect(table->cellAt(table->rows() - 1, column).lastCursorPosition().block());
        top = qMin(top, header.top());
        bottom = qMax(bottom, last.bottom());
        grid.columnEdges.append(qFloor(header.left() - leadingInset) - x);
        right = qFloor(header.right() + format.cellPadding()) - x;
    }
    grid.columnEdges.append(right);
    grid.bounds.setCoords(grid.columnEdges.first(), qFloor(top - leadingInset) - y,
                          right, qFloor(bottom + format.cellPadding()) - y);
    return grid;
}

void LivePreview::setupTableTools() {
    const auto button = [this](const char *name, const QString &text, const QString &description) {
        auto *control = new QToolButton(viewport());
        control->setObjectName(QString::fromLatin1(name));
        control->setText(text);
        control->setToolTip(description);
        control->setAccessibleName(description);
        control->setFocusPolicy(Qt::NoFocus);
        control->setMouseTracking(true);
        control->setStyleSheet(QStringLiteral(
            "QToolButton {padding:0; border:1px solid %1; border-radius:3px; background:%2; color:%3;}"
            "QToolButton:hover,QToolButton:pressed {background:%4; color:%5;}"
        ).arg(QLatin1String(WorkspaceTheme::border), QLatin1String(WorkspaceTheme::raised),
              QLatin1String(WorkspaceTheme::muted), QLatin1String(WorkspaceTheme::selection),
              QLatin1String(WorkspaceTheme::text)));
        control->installEventFilter(this);
        control->hide();
        return control;
    };
    m_addRow = button("tableAddRow", QStringLiteral("+"), tr("Add row below"));
    m_addColumn = button("tableAddColumn", QStringLiteral("+"), tr("Add column to the right"));
    m_columnGrip = button("tableColumnGrip", QStringLiteral("⠿"), tr("Drag column · Shift+drag to move table"));
    m_columnGrip->setCursor(Qt::OpenHandCursor);
    m_dropMarker = new QWidget(viewport());
    m_dropMarker->setObjectName(QStringLiteral("tableDropMarker"));
    m_dropMarker->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_dropMarker->setStyleSheet(QStringLiteral("background:%1;").arg(QLatin1String(WorkspaceTheme::accent)));
    m_dropMarker->hide();
    m_dragSource = new QWidget(viewport());
    m_dragSource->setObjectName(QStringLiteral("tableDragSource"));
    m_dragSource->setAttribute(Qt::WA_TransparentForMouseEvents);
    const QColor accent{QLatin1String(WorkspaceTheme::accent)};
    m_dragSource->setStyleSheet(QStringLiteral(
        "QWidget#tableDragSource {background:rgba(%1,%2,%3,24); border:2px solid %4; border-radius:3px;}")
        .arg(accent.red()).arg(accent.green()).arg(accent.blue()).arg(accent.name()));
    m_dragSource->hide();
    m_dragHandle = new QLabel(viewport());
    m_dragHandle->setObjectName(QStringLiteral("tableDragHandle"));
    m_dragHandle->setAlignment(Qt::AlignCenter);
    m_dragHandle->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_dragHandle->setStyleSheet(QStringLiteral("background:%1; color:%2; border-radius:4px;")
        .arg(accent.name(), accent.lightness() > 140 ? QStringLiteral("#1e162b") : QStringLiteral("#fff")));
    m_dragHandle->hide();
    viewport()->setMouseTracking(true);
    viewport()->installEventFilter(this);
    m_dragScroll = new QTimer(this);
    m_dragScroll->setInterval(45);
    connect(m_dragScroll, &QTimer::timeout, this, [this] {
        if (!m_drag || m_drag->column >= 0 || !viewport()->rect().contains(m_tableMouse)) return;
        const int dy = m_tableMouse.y() < 24 ? -18 : m_tableMouse.y() > viewport()->height() - 24 ? 18 : 0;
        if (dy) verticalScrollBar()->setValue(verticalScrollBar()->value() + dy);
    });
    connect(this, &LivePreview::projectionChanged, this, &LivePreview::refreshTableTools);
    connect(this, &LivePreview::sourceSelectionChanged, this, &LivePreview::refreshTableTools);
    const auto scrolled = [this] {
        if (m_drag) proposeTableDrop(m_tableMouse);
        else refreshTableTools();
    };
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, scrolled);
    connect(horizontalScrollBar(), &QScrollBar::valueChanged, this, scrolled);
    connect(m_source->document(), &QTextDocument::contentsChange, this, [this](int, int removed, int added) {
        if (removed || added) cancelTableDrag();
    });
    connect(m_addRow, &QToolButton::clicked, this, [this] {
        const int table = m_toolTable, column = m_toolColumn;
        setFocus();
        emit tableInteractionStarted();
        if (table >= 0 && table < m_map.tables.size() && !m_source->isReadOnly() &&
            m_source->document()->revision() == m_projectedRevision)
            emit tableEditRequested(m_projectedRevision, core::appendTableRow(m_map.tables[table], column));
    });
    connect(m_addColumn, &QToolButton::clicked, this, [this] {
        const int table = m_toolTable;
        setFocus();
        emit tableInteractionStarted();
        const auto *cell = currentCell();
        const auto row = cell && cell->table == table ? cell->row : 0;
        if (table >= 0 && table < m_map.tables.size() && !m_source->isReadOnly() &&
            m_source->document()->revision() == m_projectedRevision)
            emit tableEditRequested(m_projectedRevision,
                                    core::appendTableColumn(m_markdown, m_map.tables[table], row));
    });
}

void LivePreview::refreshTableTools() {
    if (!m_addRow || m_drag) return;
    m_toolTable = -1;
    QToolButton *visible = nullptr;
    QRect geometry;
    if (!isReadOnly() && !m_source->isReadOnly() && isVisible() &&
        m_source->document()->revision() == m_projectedRevision &&
        viewport()->rect().contains(m_tableMouse)) {
        for (int i = 0; i < m_map.tables.size(); ++i) {
            const auto *table = renderedTable(i);
            if (!table) continue;
            const auto grid = tableGrid(table);
            const auto &rect = grid.bounds;
            const QRect top(rect.left(), rect.top() - columnGripGutter, rect.width(), columnGripGutter);
            const QRect right(rect.right() + 1, rect.top(), columnAddGutter, rect.height());
            const QRect bottom(rect.left(), rect.bottom() + 1, rect.width(), rowAddGutter);
            m_toolColumn = 0;
            if (top.contains(m_tableMouse)) {
                const auto &edges = grid.columnEdges;
                m_toolColumn = qBound(0, int(std::upper_bound(edges.cbegin(), edges.cend(), m_tableMouse.x())
                                    - edges.cbegin()) - 1, int(edges.size()) - 2);
                const int columnLeft = edges[m_toolColumn], columnRight = edges[m_toolColumn + 1];
                const int width = qMin(24, qMax(1, columnRight - columnLeft));
                visible = m_columnGrip;
                geometry = {(columnLeft + columnRight - width) / 2, top.top(), width, top.height()};
            } else if (right.contains(m_tableMouse)) {
                visible = m_addColumn;
                geometry = {right.left(), rect.center().y() - 8, right.intersected(viewport()->rect()).width(), 17};
            } else if (bottom.contains(m_tableMouse)) {
                visible = m_addRow;
                geometry = {rect.center().x() - 12, rect.bottom() + 2, 24, 15};
                if (const auto *cell = currentCell(); cell && cell->table == i) m_toolColumn = cell->column;
            } else {
                continue;
            }
            m_toolTable = i;
            break;
        }
    }
    for (auto *button : {m_addRow, m_addColumn, m_columnGrip}) {
        if (button != visible || geometry.isEmpty() || !viewport()->rect().contains(geometry)) {
            button->hide();
            continue;
        }
        button->setGeometry(geometry);
        button->show();
        button->raise();
    }
}

void LivePreview::proposeTableDrop(const QPoint &point) {
    if (!m_drag) return;
    auto &drag = *m_drag;
    drag.destination = -1;
    m_dropMarker->hide();
    if (!drag.started) {
        if ((point - drag.start).manhattanLength() < QApplication::startDragDistance()) return;
        drag.started = true;
    }
    const auto *table = renderedTable(drag.table);
    if (!table) return;
    const auto grid = tableGrid(table);
    const auto &bounds = grid.bounds;
    auto source = bounds;
    if (drag.column >= 0) {
        source.setLeft(grid.columnEdges[drag.column]);
        source.setRight(grid.columnEdges[drag.column + 1]);
    }
    m_addRow->hide();
    m_addColumn->hide();
    m_dragSource->setGeometry(source);
    m_dragSource->show();
    m_dragSource->raise();
    // Leave the pressed button in place to retain Qt's mouse grab.
    m_columnGrip->raise();
    if (!viewport()->rect().contains(point)) {
        m_dragHandle->hide();
        return;
    }
    if (drag.column >= 0) {
        const int width = qMin(viewport()->width(), qMax(24, source.width()));
        const int left = qBound(0, point.x() - width / 2, viewport()->width() - width);
        m_dragHandle->setGeometry(left, bounds.top() - 17, width, 16);
    } else {
        m_dragHandle->setGeometry(point.x() - 9, point.y() - 12, 18, 24);
    }
    m_dragHandle->setText(m_columnGrip->text());
    m_dragHandle->show();
    m_dragHandle->raise();

    QRect marker;
    if (drag.column >= 0) {
        if (!bounds.adjusted(-14, -19, 14, 10).contains(point)) return;
        const auto &edges = grid.columnEdges;
        const auto nearest = std::min_element(edges.cbegin(), edges.cend(), [&](int a, int b) {
            return qAbs(point.x() - a) < qAbs(point.x() - b);
        });
        const int boundary = nearest - edges.cbegin();
        const int to = boundary > drag.column ? boundary - 1 : boundary;
        if (to == drag.column) return;
        drag.destination = to;
        marker = {*nearest - 1, bounds.top(), 3, bounds.height()};
    } else {
        if (bounds.contains(point)) return;
        const auto &rows = m_map.tables[drag.table].rows;
        const auto from = rows.first().source.begin, end = rows.last().source.end;
        int distance = std::numeric_limits<int>::max();
        for (const auto offset : m_map.tableDropOffsets) {
            if (offset >= from && offset <= end + 1) continue;
            QTextCursor cursor(document());
            const auto next = std::lower_bound(m_map.spans.cbegin(), m_map.spans.cend(), offset,
                [](const auto &span, qsizetype position) { return span.begin < position; });
            cursor.setPosition(next == m_map.spans.cend() ? document()->characterCount() - 1 : next->documentBegin);
            const auto rect = cursorRect(cursor);
            const int y = next == m_map.spans.cend() ? rect.bottom() + 4 : rect.top() - 3;
            if (y < 0 || y >= viewport()->height() || qAbs(point.y() - y) >= distance) continue;
            distance = qAbs(point.y() - y);
            drag.destination = offset;
            marker = {document()->documentMargin() > 0 ? qRound(document()->documentMargin()) : 0,
                      y, viewport()->width() - 2 * qRound(document()->documentMargin()), 3};
        }
        if (distance > 26) drag.destination = -1;
    }
    if (drag.destination >= 0 && !marker.isEmpty()) {
        m_dropMarker->setGeometry(marker);
        m_dropMarker->show();
        m_dropMarker->raise();
    }
}

void LivePreview::cancelTableDrag() {
    if (!m_drag) return;
    m_drag.reset();
    m_tableMouse = {-1, -1};
    m_dragScroll->stop();
    m_dropMarker->hide();
    m_dragSource->hide();
    m_dragHandle->hide();
    m_columnGrip->setDown(false);
    refreshTableTools();
}

bool LivePreview::event(QEvent *event) {
    if ((m_drag || m_imageResize) && event->type() == QEvent::ShortcutOverride &&
        static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    return VaultPreviewBrowser::event(event);
}

bool LivePreview::eventFilter(QObject *watched, QEvent *event) {
    if (filterImageHandle(watched, event)) return true;
    const bool tableControl = watched == m_addColumn || watched == m_addRow ||
        watched == m_columnGrip;
    if (!m_drag && (watched == viewport() || tableControl)) {
        if (event->type() == QEvent::Enter || (tableControl && event->type() == QEvent::MouseMove)) {
            const auto point = event->type() == QEvent::Enter
                ? static_cast<QEnterEvent *>(event)->position()
                : static_cast<QMouseEvent *>(event)->position();
            m_tableMouse = static_cast<QWidget *>(watched)->mapTo(viewport(), point.toPoint());
            refreshTableTools();
        } else if (event->type() == QEvent::Leave) {
            // The viewport and the right-edge button are one hover surface.
            QTimer::singleShot(0, this, [this] {
                if (m_drag) return;
                m_tableMouse = viewport()->mapFromGlobal(QCursor::pos());
                refreshTableTools();
            });
        }
    }
    if (watched == m_columnGrip) {
        if (event->type() == QEvent::MouseButtonPress) {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() == Qt::LeftButton && m_toolTable >= 0 && !m_source->isReadOnly() &&
                m_source->document()->revision() == m_projectedRevision) {
                const int table = m_toolTable;
                const int column = mouse->modifiers().testFlag(Qt::ShiftModifier) ? -1 : m_toolColumn;
                setFocus();
                emit tableInteractionStarted();
                m_tableMouse = viewport()->mapFromGlobal(mouse->globalPosition().toPoint());
                m_drag = TableDrag{table, column, m_source->document()->revision(), m_tableMouse};
                static_cast<QToolButton *>(watched)->setDown(true);
                m_dragScroll->start();
                return true;
            }
        } else if (m_drag && event->type() == QEvent::MouseMove) {
            m_tableMouse = viewport()->mapFromGlobal(static_cast<QMouseEvent *>(event)->globalPosition().toPoint());
            proposeTableDrop(m_tableMouse);
            return true;
        } else if (m_drag && event->type() == QEvent::MouseButtonRelease) {
            const auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() != Qt::LeftButton) return true;
            proposeTableDrop(viewport()->mapFromGlobal(mouse->globalPosition().toPoint()));
            const auto drag = *m_drag;
            cancelTableDrag();
            if (drag.destination >= 0 && drag.revision == m_source->document()->revision() &&
                drag.table < m_map.tables.size() && !m_source->isReadOnly()) {
                const auto edit = drag.column < 0 ? core::moveTable(m_markdown, m_map, drag.table, drag.destination)
                    : core::moveTableColumn(m_markdown, m_map.tables[drag.table], drag.column, drag.destination);
                if (!edit.edits.isEmpty()) emit tableEditRequested(drag.revision, edit);
            }
            return true;
        }
    }
    return VaultPreviewBrowser::eventFilter(watched, event);
}

void LivePreview::mouseMoveEvent(QMouseEvent *event) {
    m_tableMouse = event->position().toPoint();
    refreshTableTools();
    VaultPreviewBrowser::mouseMoveEvent(event);
}

void LivePreview::hideEvent(QHideEvent *event) {
    cancelImageResize();
    m_tableMouse = {-1, -1};
    cancelTableDrag();
    VaultPreviewBrowser::hideEvent(event);
}

void LivePreview::resizeEvent(QResizeEvent *event) {
    VaultPreviewBrowser::resizeEvent(event);
    cancelImageResize();
    invalidateProjection();
    refreshImageTools();
    refreshTableTools();
}

} // namespace ui
