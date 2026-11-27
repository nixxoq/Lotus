#pragma once

#include "core/table_edit.hpp"
#include "ui/vault_preview.hpp"
#include <QElapsedTimer>
#include <QPair>
#include <QPixmap>
#include <optional>

class QMimeData;
class QLabel;
class QPlainTextEdit;
class QTextTable;
class QToolButton;
class QTimer;

namespace ui {

class LivePreview final : public VaultPreviewBrowser {
    Q_OBJECT

public:
    LivePreview(QPlainTextEdit *source, QWidget *parent);
    void refresh();
    void invalidateProjection();
    void setEditable(bool editable);
    void setSourceSelection(int anchor, int position);
    int sourcePosition() const;
    int sourceAnchor() const;
    int renderedPosition(int source_position) const;
    qsizetype sourcePositionForRendered(int position) const;
    void cancelTableDrag();
    void copySelectedImage();
    [[nodiscard]] int imageResizeFlushCount() const { return m_resizeFlushCount; }
    [[nodiscard]] int imageResizePaintCount() const;

signals:
    void imageCopyRequested(QMimeData *data, const QUrl &url, const QSize &size);
    void imageInputRequested(const QMimeData *data, int begin, int end);
    void sourceSelectionChanged();
    void projectionChanged();
    void saveRequested();
    void undoRequested(bool redo);
    void insertLinkRequested(int revision, qsizetype begin, qsizetype end, bool external);
    void tableEditRequested(int revision, const core::TableEdit &edit);
    void tableInteractionStarted();

protected:
    bool event(QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void inputMethodEvent(QInputMethodEvent *event) override;
    QVariant inputMethodQuery(Qt::InputMethodQuery query) const override;
    void insertFromMimeData(const QMimeData *data) override;
    bool canInsertFromMimeData(const QMimeData *data) const override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void focusInEvent(QFocusEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    std::optional<QPair<qsizetype, qsizetype>> formulaRangeAtViewportPos(const QPoint &pos) const;
    void setupImageTools();
    void refreshImageTools();
    void updateImageSelection();
    void cancelImageResize();
    void updateImageResizePreview(const QPointF &globalPos, bool proportional);
    void scheduleImageResizePaint();
    void flushImageResizePaint();
    int imageResizeFrameIntervalMs() const;
    bool filterImageHandle(QObject *watched, QEvent *event);
    QRectF imageRect(int image) const;
    int imageAt(int documentPosition) const;
    int m_selectedImage{-1};
    QWidget *m_imageFrame{};
    QWidget *m_imageCover{};
    QList<QWidget *> m_imageHandles;
    QTimer *m_resizePaintTimer{};
    QElapsedTimer m_resizeFrameTimer;
    bool m_resizePaintPending{false};
    int m_resizeFlushCount{0};
    struct ImageResize {
        int index, handle, revision;
        QPointF start, lastPointer;
        QRectF initial, preview;
        qreal maxWidth{0.0}, maxHeight{16384.0};
        bool proportional{false};
        int cursorWidth{};
        QPixmap pixmap;
    };
    std::optional<ImageResize> m_imageResize;
    bool selectionTouchesEmbed(int anchor, int position) const;
    bool replaceSelection(QString replacement, int direction = 0);
    bool moveCell(bool backward);
    bool moveToNextTableRow();
    void selectCell(const core::MarkdownCellSpan &cell);
    const core::MarkdownCellSpan *currentCell() const;
    QTextTable *renderedTable(int id) const;
    struct TableGrid {
        QRect bounds;
        QList<int> columnEdges;
    };
    TableGrid tableGrid(const QTextTable *table) const;
    void setupTableTools();
    void refreshTableTools();
    void proposeTableDrop(const QPoint &point);
    void queueRefresh();
    void restoreCursor();
    void positionPreedit();
    const core::MarkdownCellSpan *cellAt(int document_position) const;

    QPlainTextEdit *m_source;
    QLabel *m_preedit;
    QTextCursor m_selection;
    core::MarkdownRenderMap m_map;
    QString m_markdown;
    QUrl m_projectionBase;
    int m_projectedRevision{-1};
    qsizetype m_revealed{-2};
    bool m_refreshing{false};
    bool m_projectionInvalid{true};
    bool m_refreshQueued{false};
    bool m_composing{false};
    QToolButton *m_addRow{}, *m_addColumn{}, *m_columnGrip{};
    QWidget *m_dropMarker{};
    QWidget *m_dragSource{};
    QLabel *m_dragHandle{};
    QTimer *m_dragScroll{};
    QPoint m_tableMouse{-1, -1};
    int m_toolTable{-1}, m_toolColumn{0};
    struct TableDrag {
        int table, column, revision;
        QPoint start;
        qsizetype destination{-1};
        bool started{false};
    };
    std::optional<TableDrag> m_drag;
    QElapsedTimer m_clickTimer;
    QPoint m_clickOrigin;
    int m_clickStage{0};
    qsizetype m_pendingFormulaBegin{-1};
    qsizetype m_pendingFormulaEnd{-1};
};

} // namespace ui
