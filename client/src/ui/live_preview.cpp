#include "ui/image_mime.hpp"
#include <QDropEvent>
#include <QDragEnterEvent>
#include "ui/editor_context_menu.hpp"
#include "ui/workspace_theme.hpp"
#include "core/geogebra_block.hpp"
#include <QPointer>
#include "ui/live_preview.hpp"
#include "index/markdown_parser.hpp"

#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTextBoundaryFinder>
#include <QTimer>

namespace ui {

LivePreview::LivePreview(QPlainTextEdit *source, QWidget *parent)
    : VaultPreviewBrowser(parent), m_source(source), m_preedit(new QLabel(viewport())), m_selection(source->document()) {
    setObjectName(QStringLiteral("workspaceLivePreview"));
    setOpenLinks(false);
    setOpenExternalLinks(false);
    setAcceptDrops(true);
    viewport()->setAcceptDrops(true);
    setUndoRedoEnabled(false);
    setGeoGebraLivePreviewMode(true);
    m_preedit->setTextFormat(Qt::PlainText);
    m_preedit->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_preedit->setStyleSheet(QStringLiteral("background: palette(base); border-bottom: 1px solid palette(highlight);"));
    m_preedit->hide();
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, &LivePreview::positionPreedit);
    connect(horizontalScrollBar(), &QScrollBar::valueChanged, this, &LivePreview::positionPreedit);
    setEditable(!source->isReadOnly());
    connect(this, &QTextEdit::selectionChanged, this, [this] {
        if (m_refreshing || m_markdown != m_source->toPlainText()) return;
        const auto cursor = textCursor();
        if (selectionTouchesEmbed(cursor.anchor(), cursor.position())) return;
        m_selection.setPosition(m_map.sourcePosition(cursor.anchor()));
        m_selection.setPosition(m_map.sourcePosition(cursor.position()), QTextCursor::KeepAnchor);
        updateImageSelection();
        queueRefresh();
        emit sourceSelectionChanged();
    });
    connect(this, &QTextEdit::cursorPositionChanged, this, [this] {
        if (m_refreshing || textCursor().hasSelection() || m_markdown != m_source->toPlainText()) return;
        if (selectionTouchesEmbed(textCursor().position(), textCursor().position())) return;
        const auto position = m_map.sourcePosition(textCursor().position());
        if (position == m_selection.position() && !m_selection.hasSelection()) return;
        m_selection.setPosition(position);
        updateImageSelection();
        queueRefresh();
        emit sourceSelectionChanged();
    });
    connect(this, &VaultPreviewBrowser::calloutFoldChanged, this, &LivePreview::invalidateProjection);
    connect(this, &VaultPreviewBrowser::geoGebraRevealCodeRequested, this, [this](qsizetype sourceBegin) {
        setSourceSelection(int(sourceBegin), int(sourceBegin));
        setFocus();
    });
    connect(this, &VaultPreviewBrowser::imageLayoutWidthChanged, this, &LivePreview::invalidateProjection);
    setupTableTools();
    setupImageTools();
}

void LivePreview::setEditable(bool editable) {
    if (isReadOnly() != !editable) setReadOnly(!editable);
    setGeoGebraEditable(editable);
    setTextInteractionFlags(editable ? Qt::TextEditorInteraction | Qt::LinksAccessibleByMouse : Qt::TextBrowserInteraction);
    if (!editable) { cancelTableDrag(); cancelImageResize(); }
    refreshTableTools();
    refreshImageTools();
}

int LivePreview::sourcePosition() const { return m_selection.position(); }
int LivePreview::sourceAnchor() const { return m_selection.anchor(); }
int LivePreview::renderedPosition(int source_position) const { return m_map.documentPosition(source_position); }
qsizetype LivePreview::sourcePositionForRendered(int position) const { return m_map.sourcePosition(position); }

void LivePreview::setSourceSelection(int anchor, int position) {
    const int end = m_source->document()->characterCount() - 1;
    m_selection.setPosition(qBound(0, anchor, end));
    m_selection.setPosition(qBound(0, position, end), QTextCursor::KeepAnchor);
    updateImageSelection();
    if (m_composing) return;
    const int vertical = verticalScrollBar()->value();
    const int horizontal = horizontalScrollBar()->value();
    refresh();
    restoreCursor();
    refreshImageTools();
    verticalScrollBar()->setValue(vertical);
    horizontalScrollBar()->setValue(horizontal);
    emit sourceSelectionChanged();
}

void LivePreview::restoreCursor() {
    const QScopedValueRollback restoring(m_refreshing, true);
    QTextCursor cursor(document());
    cursor.setPosition(renderedPosition(sourceAnchor()));
    cursor.setPosition(renderedPosition(sourcePosition()), QTextCursor::KeepAnchor);
    setTextCursor(cursor);
}

void LivePreview::queueRefresh() {
    if (m_refreshQueued) return;
    m_refreshQueued = true;
    QTimer::singleShot(0, this, [this] {
        m_refreshQueued = false;
        refresh();
    });
}

void LivePreview::invalidateProjection() {
    m_projectionInvalid = true;
    refresh();
}

void LivePreview::refresh() {
    if (m_refreshing || m_composing) return;
    const auto markdown = m_source->toPlainText();
    const auto base = document()->baseUrl();
    if (m_imageResize && m_source->document()->revision() != m_imageResize->revision) cancelImageResize();
    m_projectedRevision = m_source->document()->revision();
    const qsizetype reveal = hasFocus() && !m_selection.hasSelection() ? sourcePosition() : -1;
    if (!m_projectionInvalid && base == m_projectionBase && markdown == m_markdown && (reveal == m_revealed
        || (m_map.revealedBegin >= 0 && reveal >= m_map.revealedBegin && reveal <= m_map.revealedEnd))) return;
    const QScopedValueRollback rebuilding(m_refreshing, true);
    const int vertical = verticalScrollBar()->value(), horizontal = horizontalScrollBar()->value();
    const bool changed = markdown != m_markdown;
    m_markdown = markdown;
    m_projectionBase = base;
    m_revealed = reveal;
    m_projectionInvalid = false;
    m_map = renderMarkdown(m_markdown, reveal);
    restoreCursor();
    verticalScrollBar()->setValue(vertical);
    horizontalScrollBar()->setValue(horizontal);
    if (changed) m_selectedImage = -1;
    refreshImageTools();
    emit projectionChanged();
}

const core::MarkdownCellSpan *LivePreview::cellAt(int position) const {
    for (const auto &cell : m_map.cells)
        if (position >= cell.documentBegin && position <= cell.documentEnd) return &cell;
    return nullptr;
}

bool LivePreview::moveCell(bool backward) {
    const auto *cell = cellAt(textCursor().position());
    if (!cell) return false;
    const auto next = (cell - m_map.cells.constData()) + (backward ? -1 : 1);
    if (next >= 0 && next < m_map.cells.size() && m_map.cells[next].table == cell->table) {
        selectCell(m_map.cells[next]);
    } else {
        focusNextPrevChild(!backward);
    }
    return true;
}

bool LivePreview::selectionTouchesEmbed(int anchor, int position) const {
    const auto first = qMin(anchor, position), last = qMax(anchor, position);
    for (const auto &embed : m_map.embeddedPositions)
        if (first < embed.end && last >= embed.begin) return true;
    return false;
}

bool LivePreview::replaceSelection(QString replacement, int direction) {
    if (selectionTouchesEmbed(textCursor().anchor(), textCursor().position())) return false;
    if (isReadOnly() || m_source->isReadOnly()) return false;
    refresh();
    const auto visible = textCursor();
    const auto *visibleCell = cellAt(visible.position());
    int trailingDelimiter = 0;
    int begin = m_selection.selectionStart(), end = m_selection.selectionEnd();
    const core::MarkdownCellSpan *cell = nullptr;
    if (visibleCell && visibleCell->missingCells > 0 && begin == end &&
        cellAt(visible.anchor()) == visibleCell) {
        cell = visibleCell;
    } else {
        // The projection can map a hidden link delimiter to the previous cell.
        // The selection in Markdown determines whether the edit stays in one cell.
        for (const auto &span : m_map.cells) {
            if (span.missingCells == 0 && span.rawBegin >= 0 &&
                begin >= span.rawBegin && end <= span.rawEnd) {
                cell = &span;
                break;
            }
        }
    }
    if (!cell && (visibleCell || cellAt(visible.anchor()))) return false;
    if (cell) {
        const int cellBegin = cell->rawBegin >= 0 ? cell->rawBegin : cell->begin;
        const int cellEnd = cell->rawEnd >= 0 ? cell->rawEnd : cell->end;
        begin = qBound(cellBegin, begin, cellEnd);
        end = qBound(cellBegin, end, cellEnd);
        replacement.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
        replacement.replace(QChar('\r'), QChar('\n'));
        replacement.replace(QStringLiteral("\n"), QStringLiteral("<br>"));
        const auto link = begin == end && replacement == QStringLiteral("|")
            ? indexer::MarkdownParser::linkCompletion(m_markdown, begin) : std::nullopt;
        if (link && link->is_wikilink && link->kind != indexer::LinkCompletionKind::Alias) {
            // Closing the wikilink also keeps this pipe inside its table cell.
            if (link->needs_closer) {
                replacement += QStringLiteral("]]");
                trailingDelimiter = 2;
            }
        } else {
            bool escaped = false;
            QString encoded;
            for (const auto ch : replacement) {
                if (ch == QChar('|') && !escaped) encoded += QChar('\\');
                encoded += ch;
                escaped = ch == QChar('\\') && !escaped;
            }
            replacement = std::move(encoded);
        }
        if (cell->missingCells > 0 && !replacement.isEmpty()) {
            const bool afterPipe = begin > 0 && m_markdown[begin - 1] == u'|';
            const auto prefix = QStringLiteral(" |").repeated(cell->missingCells - int(afterPipe));
            replacement = prefix + u' ' + replacement + QStringLiteral(" |");
            trailingDelimiter = 2;
        }
    } else if (begin != end) {
        for (const auto &other : m_map.cells)
            if (begin < other.end && end > other.begin) return false;
    }
    if (begin == end && direction != 0) {
        QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, m_markdown);
        finder.setPosition(begin);
        auto boundary = direction < 0 ? finder.toPreviousBoundary() : finder.toNextBoundary();
        if (cell) {
            for (const auto &span : m_map.spans) {
                if (span.documentEnd - span.documentBegin != 1 ||
                    (direction < 0 ? span.end != begin : span.begin != begin)) continue;
                const auto length = span.end - span.begin;
                if (length > 1 && core::markdownBreakLength(QStringView(m_markdown).mid(span.begin, length)) == length) {
                    boundary = direction < 0 ? span.begin : span.end;
                    break;
                }
            }
        }
        if (boundary < 0 || (cell && (boundary < cell->begin || boundary > cell->end))) return false;
        if (direction < 0) begin = boundary;
        else end = boundary;
    }
    if (begin == end && replacement.isEmpty()) return false;
    {
        const QScopedValueRollback editing(m_refreshing, true);
        m_selection.setPosition(begin);
        m_selection.setPosition(end, QTextCursor::KeepAnchor);
        m_selection.insertText(replacement);
        if (trailingDelimiter) m_selection.movePosition(QTextCursor::PreviousCharacter, QTextCursor::MoveAnchor, trailingDelimiter);
    }
    refresh();
    ensureCursorVisible();
    emit sourceSelectionChanged();
    return true;
}

void LivePreview::keyPressEvent(QKeyEvent *event) {
    if (m_imageResize && event->key() == Qt::Key_Escape) { cancelImageResize(); event->accept(); }
    else if (m_imageResize && event->key() == Qt::Key_Shift && !event->isAutoRepeat()) {
        updateImageResizePreview(m_imageResize->lastPointer, true);
        scheduleImageResizePaint();
        event->accept();
    }
    else if (event->matches(QKeySequence::Copy) && m_selectedImage >= 0) copySelectedImage();
    else if (m_drag && event->key() == Qt::Key_Escape) cancelTableDrag();
    else if (event->matches(QKeySequence::Save)) emit saveRequested();
    else if (event->matches(QKeySequence::Undo)) { if (!isReadOnly()) emit undoRequested(false); }
    else if (event->matches(QKeySequence::Redo)) { if (!isReadOnly()) emit undoRequested(true); }
    else if (event->matches(QKeySequence::Cut)) { if (!isReadOnly()) { copy(); replaceSelection({}); } }
    else if (event->matches(QKeySequence::Paste)) insertFromMimeData(QApplication::clipboard()->mimeData());
    else if (event->key() == Qt::Key_Backspace) replaceSelection({}, -1);
    else if (event->key() == Qt::Key_Delete) replaceSelection({}, 1);
    else if (event->key() == Qt::Key_Enter || event->key() == Qt::Key_Return) {
        if (event->modifiers().testFlag(Qt::ShiftModifier) || !moveToNextTableRow())
            replaceSelection(QStringLiteral("\n"));
    }
    else if ((event->key() == Qt::Key_Tab || event->key() == Qt::Key_Backtab) &&
             moveCell(event->key() == Qt::Key_Backtab || event->modifiers().testFlag(Qt::ShiftModifier))) {}
    else if (!event->text().isEmpty() && (event->text().front().isPrint() || event->text().front().isHighSurrogate()) &&
             (!event->modifiers().testFlag(Qt::ControlModifier) || event->modifiers().testFlag(Qt::AltModifier)) &&
             !event->modifiers().testFlag(Qt::MetaModifier)) replaceSelection(event->text());
    else {
        // Qt handles navigation and selection. Editing always goes through the source document.
        const auto flags = textInteractionFlags();
        setTextInteractionFlags(flags & ~Qt::TextEditable);
        VaultPreviewBrowser::keyPressEvent(event);
        setTextInteractionFlags(flags);
        return;
    }
    event->accept();
}

void LivePreview::keyReleaseEvent(QKeyEvent *event) {
    if (m_imageResize && event->key() == Qt::Key_Shift && !event->isAutoRepeat()) {
        updateImageResizePreview(m_imageResize->lastPointer, false);
        scheduleImageResizePaint();
        event->accept();
        return;
    }
    VaultPreviewBrowser::keyReleaseEvent(event);
}

void LivePreview::inputMethodEvent(QInputMethodEvent *event) {
    if (isReadOnly()) return;
    m_composing = false;
    m_preedit->hide();
    if (!event->commitString().isEmpty() || event->replacementLength() != 0) {
        const int origin = sourcePosition();
        if (event->replacementLength() != 0 || event->replacementStart() != 0) {
            const int start = origin + event->replacementStart();
            setSourceSelection(start, start + event->replacementLength());
        }
        replaceSelection(event->commitString());
    }
    m_composing = !event->preeditString().isEmpty();
    if (m_composing) {
        m_preedit->setText(event->preeditString());
        m_preedit->adjustSize();
        positionPreedit();
        m_preedit->show();
        m_preedit->raise();
    } else queueRefresh();
    event->accept();
}

void LivePreview::positionPreedit() {
    if (m_composing) m_preedit->move(cursorRect().topLeft());
}

QVariant LivePreview::inputMethodQuery(Qt::InputMethodQuery query) const {
    switch (query) {
    case Qt::ImSurroundingText: return m_source->toPlainText();
    case Qt::ImCursorPosition: return sourcePosition();
    case Qt::ImAnchorPosition: return sourceAnchor();
    case Qt::ImCurrentSelection: return m_selection.selectedText();
    case Qt::ImTextBeforeCursor: return m_source->toPlainText().left(sourcePosition());
    case Qt::ImTextAfterCursor: return m_source->toPlainText().mid(sourcePosition());
    case Qt::ImAbsolutePosition: return sourcePosition();
    default: return VaultPreviewBrowser::inputMethodQuery(query);
    }
}

std::optional<QPair<qsizetype, qsizetype>> LivePreview::formulaRangeAtViewportPos(const QPoint &pos) const {
    const int docPos = cursorForPosition(pos).position();
    for (const int probe : {docPos, docPos - 1}) {
        if (probe < 0 || probe >= document()->characterCount()) continue;
        QTextCursor c(document());
        c.setPosition(probe);
        c.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor);
        const auto img = c.charFormat().toImageFormat();
        if (img.isValid() && img.name().startsWith(QStringLiteral("lotus-math:/"))) {
            for (const auto &span : m_map.spans) {
                if (span.documentBegin <= probe && probe < span.documentEnd) {
                    return qMakePair(span.begin, span.end);
                }
            }
        }
    }
    const qsizetype srcPos = m_map.sourcePosition(docPos);
    if (const auto match = core::findFormulaOrGeoGebraAt(m_markdown, srcPos)) {
        if (match->kind == core::FormulaSpanMatch::Kind::InlineMath ||
            match->kind == core::FormulaSpanMatch::Kind::DisplayMath) {
            return qMakePair(match->begin, match->end);
        }
    }
    return std::nullopt;
}

void LivePreview::mousePressEvent(QMouseEvent *event) {
    if (handleImageMousePress(event)) return;
    if (event->button() == Qt::LeftButton && !isReadOnly() && !m_composing) {
        const int maxDist = qMax(8, QApplication::startDragDistance());
        const bool withinInterval = m_clickTimer.isValid() && m_clickTimer.elapsed() <= QApplication::doubleClickInterval();
        const bool withinDist = (event->pos() - m_clickOrigin).manhattanLength() <= maxDist;
        if (m_clickStage == 2 && withinInterval && withinDist) {
            auto range = formulaRangeAtViewportPos(event->pos());
            if (!range && m_pendingFormulaBegin >= 0) {
                const qsizetype mid = (m_pendingFormulaBegin + m_pendingFormulaEnd) / 2;
                if (const auto fallback = core::findFormulaOrGeoGebraAt(m_markdown, mid)) {
                    if (fallback->kind == core::FormulaSpanMatch::Kind::InlineMath ||
                        fallback->kind == core::FormulaSpanMatch::Kind::DisplayMath) {
                        range = qMakePair(fallback->begin, fallback->end);
                    }
                }
            }
            m_clickStage = 0;
            m_pendingFormulaBegin = -1;
            m_pendingFormulaEnd = -1;
            if (range) {
                refresh();
                const auto fEdit = core::buildToggleFormulaGeoGebraEdit(m_markdown, range->first, range->second);
                if (fEdit.isValid()) {
                    emit tableEditRequested(m_projectedRevision,
                                            core::TableEdit{{{fEdit.position, fEdit.removed, fEdit.inserted}}, fEdit.caret});
                    event->accept();
                    return;
                }
            }
        } else {
            m_clickStage = 1;
            m_clickTimer.restart();
            m_clickOrigin = event->pos();
            const auto range = formulaRangeAtViewportPos(event->pos());
            m_pendingFormulaBegin = range ? range->first : -1;
            m_pendingFormulaEnd = range ? range->second : -1;
        }
    }
    VaultPreviewBrowser::mousePressEvent(event);
    refreshImageTools();
}

void LivePreview::mouseDoubleClickEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton && !isReadOnly() && !m_composing) {
        const int maxDist = qMax(8, QApplication::startDragDistance());
        if (m_clickStage == 1 && m_clickTimer.isValid() &&
            m_clickTimer.elapsed() <= QApplication::doubleClickInterval() &&
            (event->pos() - m_clickOrigin).manhattanLength() <= maxDist) {
            m_clickStage = 2;
            m_clickTimer.restart();
            if (m_pendingFormulaBegin < 0) {
                if (const auto range = formulaRangeAtViewportPos(event->pos())) {
                    m_pendingFormulaBegin = range->first;
                    m_pendingFormulaEnd = range->second;
                }
            }
        } else {
            m_clickStage = 0;
        }
    }
    VaultPreviewBrowser::mouseDoubleClickEvent(event);
}

void LivePreview::insertFromMimeData(const QMimeData *data) {
    if (!canInsertFromMimeData(data)) return;
    if (hasImageInput(data)) {
        if (cellAt(textCursor().position()) || selectionTouchesEmbed(textCursor().anchor(), textCursor().position())) return;
        emit imageInputRequested(data, m_selection.selectionStart(), m_selection.selectionEnd());
        return;
    }
    const QString text = data->text();
    if (const auto wrapped = core::tryWrapPastedFormula(
            text, m_source->toPlainText(), m_selection.selectionStart(), m_selection.selectionEnd())) {
        replaceSelection(*wrapped);
        return;
    }
    replaceSelection(text);
}

bool LivePreview::canInsertFromMimeData(const QMimeData *data) const {
    return !isReadOnly() && data && (hasImageInput(data) || data->hasText());
}

void LivePreview::contextMenuEvent(QContextMenuEvent *event) {
    QMenu menu;
    ui::applyWorkspaceTheme(&menu);
    if (!isReadOnly() && !m_composing) {
        refresh();
        const auto revision = m_projectedRevision;
        const auto source = m_markdown;
        const auto cursor = textCursor();
        const auto click = event->reason() == QContextMenuEvent::Keyboard ? cursor.position()
            : cursorForPosition(event->pos()).position();
        const QPointer<LivePreview> self(this);
        const auto submit = [self, revision](const core::TableEdit &edit) {
            if (self) emit self->tableEditRequested(revision, edit);
        };
        if (const auto *cell = cellAt(click)) {
            const auto table = m_map.tables[cell->table];
            addTableActions(menu, source, table, cell->row, cell->column, submit);
            menu.exec(event->globalPos());
            return;
        }
        const bool useSelection = cursor.hasSelection() && (event->reason() == QContextMenuEvent::Keyboard ||
            (click >= cursor.selectionStart() && click < cursor.selectionEnd()));
        const auto mapped = m_map.sourcePosition(click);
        const auto begin = useSelection ? m_selection.selectionStart() : mapped;
        const auto end = useSelection ? m_selection.selectionEnd() : mapped;
        if (!selectionTouchesEmbed(useSelection ? cursor.anchor() : click, useSelection ? cursor.position() : click))
            addMarkdownActions(menu, source, begin, end, submit, [self, revision, begin, end](bool external) {
                if (self) QTimer::singleShot(0, self, [self, revision, begin, end, external] {
                    if (self) emit self->insertLinkRequested(revision, begin, end, external);
                });
            });
    }
    if (!isReadOnly()) {
        menu.addAction(tr("Undo"), this, [this] { emit undoRequested(false); });
        menu.addAction(tr("Redo"), this, [this] { emit undoRequested(true); });
        menu.addSeparator();
        menu.addAction(tr("Cut"), this, [this] { copy(); replaceSelection({}); })->setEnabled(textCursor().hasSelection());
    }
    menu.addAction(tr("Copy"), this, &LivePreview::copy)->setEnabled(textCursor().hasSelection());
    if (!isReadOnly()) menu.addAction(tr("Paste"), this, [this] { insertFromMimeData(QApplication::clipboard()->mimeData()); });
    menu.addAction(tr("Select All"), this, &LivePreview::selectAll);
    menu.exec(event->globalPos());
}

void LivePreview::focusInEvent(QFocusEvent *event) {
    VaultPreviewBrowser::focusInEvent(event);
    queueRefresh();
    refreshTableTools();
}

void LivePreview::focusOutEvent(QFocusEvent *event) {
    cancelTableDrag();
    VaultPreviewBrowser::focusOutEvent(event);
    m_composing = false;
    m_preedit->hide();
    queueRefresh();
    refreshTableTools();
}

} // namespace ui
