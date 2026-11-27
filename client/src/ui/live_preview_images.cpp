#include "ui/live_preview.hpp"
#include "ui/image_mime.hpp"
#include "ui/workspace_theme.hpp"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QClipboard>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPen>
#include <QPlainTextEdit>
#include <QPointer>
#include <QScreen>
#include <QScrollBar>
#include <QTextBlock>
#include <QTimer>
#include <QToolButton>
#include <QWindow>
#include <QtMath>

namespace ui {
namespace {
class ImageResizeOverlay final : public QWidget {
public:
    explicit ImageResizeOverlay(QWidget *parent) : QWidget(parent) {
        setObjectName(QStringLiteral("imageResizeFrame"));
        setAttribute(Qt::WA_TransparentForMouseEvents);
        hide();
    }

    void setFrameRect(const QRectF &viewportRect, const QPixmap &pixmap) {
        m_pixmap = pixmap;
        const int left = qFloor(viewportRect.left()) - 1;
        const int top = qFloor(viewportRect.top()) - 1;
        const int right = qCeil(viewportRect.right()) + 1;
        const int bottom = qCeil(viewportRect.bottom()) + 1;
        const QRect outer(left, top, qMax(2, right - left), qMax(2, bottom - top));
        m_imageRect = QRectF(viewportRect.topLeft() - QPointF(outer.topLeft()), viewportRect.size());
        if (geometry() != outer) setGeometry(outer);
        update();
    }

    void clearPreview() {
        m_pixmap = {};
        update();
    }

    [[nodiscard]] int paintCount() const { return m_paintCount; }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        if (!m_pixmap.isNull()) {
            painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
            painter.drawPixmap(m_imageRect, m_pixmap, QRectF(m_pixmap.rect()));
            ++m_paintCount;
        }
        QPen pen(QColor(WorkspaceTheme::accent), 1.0);
        pen.setCosmetic(true);
        pen.setJoinStyle(Qt::MiterJoin);
        painter.setPen(pen);
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(m_imageRect.adjusted(-0.5, -0.5, 0.5, 0.5));
    }

private:
    QPixmap m_pixmap;
    QRectF m_imageRect;
    int m_paintCount{0};
};
} // namespace

void LivePreview::dragEnterEvent(QDragEnterEvent *event) {
    if (canInsertFromMimeData(event->mimeData()) && hasImageInput(event->mimeData())) event->acceptProposedAction();
    else event->ignore();
}
void LivePreview::dragMoveEvent(QDragMoveEvent *event) {
    if (!isReadOnly() && hasImageInput(event->mimeData())) event->acceptProposedAction();
    else event->ignore();
}
void LivePreview::dropEvent(QDropEvent *event) {
    if (isReadOnly() || !hasImageInput(event->mimeData())) { event->ignore(); return; }
    const auto rendered = cursorForPosition(event->position().toPoint()).position();
    if (selectionTouchesEmbed(rendered, rendered) || cellAt(rendered)) { event->ignore(); return; }
    const int position = m_map.sourcePosition(rendered);
    emit imageInputRequested(event->mimeData(), position, position);
    event->acceptProposedAction();
}
int LivePreview::imageAt(int position) const {
    for (int i = 0; i < m_map.images.size(); ++i)
        if (m_map.images[i].documentPosition == position) return i;
    return -1;
}
QRectF LivePreview::imageRect(int index) const {
    if (index < 0 || index >= m_map.images.size()) return {};
    const auto &image = m_map.images[index];
    QTextCursor cursor(document());
    cursor.setPosition(image.documentPosition);
    const auto block = cursor.block();
    const auto layout = block.layout();
    const auto bounds = document()->documentLayout()->blockBoundingRect(block);
    const auto line = layout->lineForTextPosition(cursor.positionInBlock());
    if (!line.isValid()) return {};
    return {bounds.left() + line.cursorToX(cursor.positionInBlock()) - horizontalScrollBar()->value(),
            bounds.top() + line.y() + line.ascent() - image.size.height() - verticalScrollBar()->value(),
            image.size.width(), image.size.height()};
}
void LivePreview::mousePressEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton) {
        for (int i = 0; i < m_map.images.size(); ++i) {
            if (!imageRect(i).contains(event->position())) continue;
            setFocus();
            m_selectedImage = i;
            const auto image = m_map.images[i];
            setSourceSelection(image.begin, image.end);
            cancelTableDrag();
            refreshImageTools();
            event->accept();
            return;
        }
        cancelImageResize();
        m_selectedImage = -1;
        refreshImageTools();
    }
    VaultPreviewBrowser::mousePressEvent(event);
    refreshImageTools();
}
void LivePreview::setupImageTools() {
    m_imageCover = new QWidget(viewport());
    m_imageCover->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_imageCover->setStyleSheet(QStringLiteral("background:%1;").arg(WorkspaceTheme::canvas));
    m_imageCover->hide();
    m_imageFrame = new ImageResizeOverlay(viewport());
    m_resizePaintTimer = new QTimer(this);
    m_resizePaintTimer->setSingleShot(true);
    m_resizePaintTimer->setTimerType(Qt::PreciseTimer);
    connect(m_resizePaintTimer, &QTimer::timeout, this, &LivePreview::flushImageResizePaint);
    const QList<Qt::CursorShape> shapes{Qt::SizeFDiagCursor, Qt::SizeVerCursor, Qt::SizeBDiagCursor,
        Qt::SizeHorCursor, Qt::SizeFDiagCursor, Qt::SizeVerCursor, Qt::SizeBDiagCursor, Qt::SizeHorCursor};
    const QStringList labels{tr("Resize top left"), tr("Resize top"), tr("Resize top right"), tr("Resize right"),
        tr("Resize bottom right"), tr("Resize bottom"), tr("Resize bottom left"), tr("Resize left")};
    for (int i = 0; i < 8; ++i) {
        auto *handle = new QToolButton(viewport());
        handle->setObjectName(QStringLiteral("imageResizeHandle%1").arg(i));
        handle->setAccessibleName(labels[i]);
        handle->setToolTip(labels[i]);
        handle->setCursor(shapes[i]);
        handle->setFocusPolicy(Qt::NoFocus);
        handle->setStyleSheet(QStringLiteral("background:%1; border:2px solid %2; padding:0;").arg(
            WorkspaceTheme::accent, WorkspaceTheme::canvas));
        handle->installEventFilter(this);
        handle->hide();
        m_imageHandles.append(handle);
    }
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { cancelImageResize(); refreshImageTools(); });
    connect(horizontalScrollBar(), &QScrollBar::valueChanged, this, [this] { cancelImageResize(); refreshImageTools(); });
}
int LivePreview::imageResizePaintCount() const {
    const auto *overlay = static_cast<const ImageResizeOverlay *>(m_imageFrame);
    return overlay ? overlay->paintCount() : 0;
}
int LivePreview::imageResizeFrameIntervalMs() const {
    if (const auto *win = window()) {
        if (const auto *handle = win->windowHandle()) {
            if (const auto *screen = handle->screen()) {
                const qreal hz = screen->refreshRate();
                if (hz >= 24.0 && hz <= 240.0) return qBound(4, qRound(1000.0 / hz), 33);
            }
        }
    }
    return 16;
}
void LivePreview::updateImageSelection() {
    if (m_selectedImage >= 0) {
        if (m_selectedImage >= m_map.images.size() ||
            m_selection.selectionStart() != m_map.images[m_selectedImage].begin ||
            m_selection.selectionEnd() != m_map.images[m_selectedImage].end) {
            m_selectedImage = -1;
            cancelImageResize();
        }
    }
    refreshImageTools();
}
void LivePreview::refreshImageTools() {
    if (!m_imageFrame) return;
    const bool show = m_selectedImage >= 0 && m_selectedImage < m_map.images.size() &&
        !isReadOnly() && m_map.images[m_selectedImage].editable && isVisible();
    if (!show) {
        m_imageFrame->hide();
        m_imageCover->hide();
        for (auto *handle : m_imageHandles) handle->hide();
        return;
    }
    m_imageCover->setVisible(m_imageResize.has_value());
    if (m_imageResize) {
        m_imageCover->setGeometry(imageRect(m_selectedImage).toAlignedRect());
        m_imageCover->raise();
    }
    const auto rect = m_imageResize ? m_imageResize->preview : imageRect(m_selectedImage);
    static_cast<ImageResizeOverlay *>(m_imageFrame)->setFrameRect(
        rect, m_imageResize ? m_imageResize->pixmap : QPixmap{});
    m_imageFrame->show();
    m_imageFrame->raise();
    const QList<QPointF> points{rect.topLeft(), {rect.center().x(),rect.top()},rect.topRight(),
        {rect.right(),rect.center().y()},rect.bottomRight(),{rect.center().x(),rect.bottom()},rect.bottomLeft(),
        {rect.left(),rect.center().y()}};
    const QRect visibleArea = viewport()->rect().adjusted(-1, -1, 1, 1);
    for (int i = 0; i < points.size(); ++i) {
        auto *handle = m_imageHandles[i];
        handle->setGeometry(qRound(points[i].x()) - 6, qRound(points[i].y()) - 6, 12, 12);
        handle->setVisible(visibleArea.contains(points[i].toPoint()));
        handle->raise();
    }
}
void LivePreview::cancelImageResize() {
    if (m_resizePaintTimer) m_resizePaintTimer->stop();
    m_resizePaintPending = false;
    m_resizeFrameTimer.invalidate();
    if (!m_imageResize) return;
    setCursorWidth(m_imageResize->cursorWidth);
    m_imageResize.reset();
    m_imageCover->hide();
    static_cast<ImageResizeOverlay *>(m_imageFrame)->clearPreview();
    refreshImageTools();
}
void LivePreview::updateImageResizePreview(const QPointF &globalPos, bool proportional) {
    if (!m_imageResize) return;
    auto &drag = *m_imageResize;
    drag.lastPointer = globalPos;
    if (proportional != drag.proportional) {
        drag.start = globalPos;
        drag.initial = drag.preview;
        drag.proportional = proportional;
    }
    const auto delta = globalPos - drag.start;
    const int handle = drag.handle;
    const bool left = handle == 0 || handle == 6 || handle == 7;
    const bool right = handle == 2 || handle == 3 || handle == 4;
    const bool top = handle <= 2;
    const bool bottom = handle >= 4 && handle <= 6;
    const bool isCorner = (left || right) && (top || bottom);
    const qreal w0 = qMax(1.0, drag.initial.width());
    const qreal h0 = qMax(1.0, drag.initial.height());
    if (drag.proportional) {
        const qreal minScale = qMax(1.0 / w0, 1.0 / h0);
        const qreal maxScale = qMax(minScale, qMin(drag.maxWidth / w0, drag.maxHeight / h0));
        qreal rawScale = 1.0;
        if (isCorner) {
            const qreal dw = left ? -delta.x() : delta.x();
            const qreal dh = top ? -delta.y() : delta.y();
            rawScale = qMax((w0 + dw) / w0, (h0 + dh) / h0);
        } else if (left || right) {
            const qreal dw = left ? -delta.x() : delta.x();
            rawScale = (w0 + dw) / w0;
        } else {
            const qreal dh = top ? -delta.y() : delta.y();
            rawScale = (h0 + dh) / h0;
        }
        const qreal scale = qBound(minScale, rawScale, maxScale);
        const qreal width = w0 * scale;
        const qreal height = h0 * scale;
        const qreal x = left ? drag.initial.right() - width
            : right ? drag.initial.left()
            : drag.initial.center().x() - width / 2.0;
        const qreal y = top ? drag.initial.bottom() - height
            : bottom ? drag.initial.top()
            : drag.initial.center().y() - height / 2.0;
        drag.preview = QRectF(x, y, width, height);
    } else {
        const qreal width = qBound(1.0, w0 + (left ? -delta.x() : right ? delta.x() : 0.0), drag.maxWidth);
        const qreal height = qBound(1.0, h0 + (top ? -delta.y() : bottom ? delta.y() : 0.0), drag.maxHeight);
        const QPointF origin(left ? drag.initial.right() - width : drag.initial.left(),
                             top ? drag.initial.bottom() - height : drag.initial.top());
        drag.preview = QRectF(origin, QSizeF(width, height));
    }
}
void LivePreview::scheduleImageResizePaint() {
    if (!m_imageResize) return;
    const int interval = imageResizeFrameIntervalMs();
    if (!m_resizeFrameTimer.isValid() || m_resizeFrameTimer.elapsed() >= interval) {
        if (m_resizePaintTimer) m_resizePaintTimer->stop();
        flushImageResizePaint();
        return;
    }
    m_resizePaintPending = true;
    if (m_resizePaintTimer && !m_resizePaintTimer->isActive()) {
        const int remaining = qMax(1, interval - int(m_resizeFrameTimer.elapsed()));
        m_resizePaintTimer->start(remaining);
    }
}
void LivePreview::flushImageResizePaint() {
    m_resizePaintPending = false;
    if (!m_imageResize) return;
    m_resizeFrameTimer.restart();
    ++m_resizeFlushCount;
    refreshImageTools();
}
bool LivePreview::filterImageHandle(QObject *watched, QEvent *event) {
    const int handle = m_imageHandles.indexOf(qobject_cast<QWidget *>(watched));
    if (handle < 0) return false;
    if (event->type() != QEvent::MouseButtonPress && event->type() != QEvent::MouseMove &&
        event->type() != QEvent::MouseButtonRelease) return false;
    auto *mouse = static_cast<QMouseEvent *>(event);
    if (event->type() == QEvent::MouseButtonPress) {
        if (mouse->button() != Qt::LeftButton || isReadOnly() || m_selectedImage < 0 ||
            m_selectedImage >= m_map.images.size() ||
            m_source->document()->revision() != m_projectedRevision) return true;
        if (!hasFocus()) setFocus();
        const auto &image = m_map.images[m_selectedImage];
        const auto initial = imageRect(m_selectedImage);
        if (initial.isEmpty()) return true;
        QImage pixels;
        {
            QTextCursor cursor(document());
            cursor.setPosition(image.documentPosition);
            cursor.movePosition(QTextCursor::Right, QTextCursor::KeepAnchor);
            const auto paintName = cursor.charFormat().toImageFormat().name();
            if (!paintName.isEmpty())
                pixels = qvariant_cast<QImage>(document()->resource(QTextDocument::ImageResource, QUrl(paintName)));
        }
        if (pixels.isNull())
            pixels = qvariant_cast<QImage>(document()->resource(QTextDocument::ImageResource, image.url));
        const qreal maxWidth = image.maxWidth > 0 ? image.maxWidth : qreal(imageLayoutWidth());
        m_imageResize = ImageResize{
            m_selectedImage, handle, m_projectedRevision,
            mouse->globalPosition(), mouse->globalPosition(),
            initial, initial,
            qMax(1.0, maxWidth), 16384.0,
            mouse->modifiers().testFlag(Qt::ShiftModifier),
            cursorWidth(),
            pixels.isNull() ? QPixmap() : QPixmap::fromImage(pixels)
        };
        m_resizeFrameTimer.invalidate();
        m_resizePaintPending = false;
        setCursorWidth(0);
        refreshImageTools();
        return true;
    }
    if (!m_imageResize) return true;
    if (m_source->document()->revision() != m_imageResize->revision || isReadOnly()) { cancelImageResize(); return true; }
    if (event->type() == QEvent::MouseMove) {
        updateImageResizePreview(mouse->globalPosition(), mouse->modifiers().testFlag(Qt::ShiftModifier));
        scheduleImageResizePaint();
        return true;
    }
    if (m_resizePaintTimer) m_resizePaintTimer->stop();
    m_resizePaintPending = false;
    const auto saved = *m_imageResize;
    const auto image = m_map.images[saved.index];
    const QSize size(qMax(1, qRound(saved.preview.width())), qMax(1, qRound(saved.preview.height())));
    cancelImageResize();
    if (size != image.size.toSize()) {
        const auto token = (image.addSizeSeparator ? QStringLiteral("|") : QString{}) +
            QStringLiteral("%1x%2").arg(size.width()).arg(size.height());
        const QPointer<LivePreview> self(this);
        emit tableEditRequested(saved.revision, {{{image.sizeOffset,image.sizeLength,token}},image.begin});
        if (!self) return true;
        for (int i = 0; i < m_map.images.size(); ++i) {
            const auto selected = m_map.images[i];
            if (selected.begin != image.begin || selected.url != image.url) continue;
            m_selectedImage = i;
            setSourceSelection(selected.begin, selected.end);
            break;
        }
    }
    return true;
}
void LivePreview::copySelectedImage() {
    if (m_selectedImage < 0 || m_selectedImage >= m_map.images.size()) return;
    const auto &image = m_map.images[m_selectedImage];
    if (!image.editable) return;
    const auto pixels = qvariant_cast<QImage>(document()->resource(QTextDocument::ImageResource,image.url));
    if (pixels.isNull()) return;
    auto *mime = new QMimeData;
    mime->setImageData(pixels);
    mime->setText(m_markdown.mid(image.begin,image.end - image.begin));
    auto size = image.size.toSize();
    if (image.sizeLength > 0) {
        const auto dimensions = m_markdown.mid(image.sizeOffset, image.sizeLength).toLower().split(u'x');
        bool valid = false;
        const auto width = dimensions.first().toInt(&valid);
        if (valid && width > 0 && width <= 16384) {
            const auto height = dimensions.size() == 2 ? dimensions.last().toInt() :
                qRound(double(width) * pixels.height() / pixels.width());
            if (height > 0 && height <= 16384) size = QSize(width, height);
        }
    }
    emit imageCopyRequested(mime, image.url, size);
    QApplication::clipboard()->setMimeData(mime);
}
} // namespace ui
