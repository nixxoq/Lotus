#include "ui/graph_view.hpp"

#include <QPainter>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QToolTip>
#include <cmath>

namespace ui {

GraphView::GraphView(QWidget *parent)
    : QWidget(parent)
{
    setMouseTracking(true);
    setAttribute(Qt::WA_OpaquePaintEvent, false);

    m_timer = new QTimer(this);
    m_timer->setInterval(16); // ~60 fps
    connect(m_timer, &QTimer::timeout, this, &GraphView::onTick);
}

GraphView::~GraphView() = default;

void GraphView::setGraphData(const indexer::GraphData &data) {
    m_layout.setData(data);
    resetView();
    m_hovered_idx = -1;
    m_hovered_neighbors.clear();
    m_dragged_idx = -1;
    m_is_panning = false;

    if (!m_layout.isConverged()) {
        m_timer->start();
    }
    update();
}

void GraphView::resetView() {
    m_pan = QPointF(0.0, 0.0);
    m_zoom = 1.0f;
    update();
}

void GraphView::centerOn(const QString &node_id) {
    int idx = m_layout.findNodeIndex(node_id);
    if (idx != -1 && idx < m_layout.nodes().size()) {
        const auto &node = m_layout.nodes()[idx];
        m_pan = -node.pos * m_zoom;
        update();
    }
}

void GraphView::onTick() {
    // Step simulation
    m_layout.step();
    update();

    if (m_layout.isConverged() && m_dragged_idx == -1) {
        m_timer->stop();
    }
}

QPointF GraphView::screenToGraph(const QPointF &screen_pt) const {
    float cx = width() / 2.0f;
    float cy = height() / 2.0f;
    float gx = static_cast<float>(screen_pt.x() - cx - m_pan.x()) / m_zoom;
    float gy = static_cast<float>(screen_pt.y() - cy - m_pan.y()) / m_zoom;
    return QPointF(gx, gy);
}

QPointF GraphView::graphToScreen(const QPointF &graph_pt) const {
    float cx = width() / 2.0f;
    float cy = height() / 2.0f;
    float sx = static_cast<float>(graph_pt.x()) * m_zoom + cx + static_cast<float>(m_pan.x());
    float sy = static_cast<float>(graph_pt.y()) * m_zoom + cy + static_cast<float>(m_pan.y());
    return QPointF(sx, sy);
}

int GraphView::findNodeAtScreenPos(const QPointF &screen_pt) const {
    const auto &nodes = m_layout.nodes();
    float hit_radius = 12.0f;

    for (int i = 0; i < nodes.size(); ++i) {
        QPointF spt = graphToScreen(nodes[i].pos);
        float dx = static_cast<float>(spt.x() - screen_pt.x());
        float dy = static_cast<float>(spt.y() - screen_pt.y());
        if (dx * dx + dy * dy <= hit_radius * hit_radius) {
            return i;
        }
    }
    return -1;
}

void GraphView::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    // Dark canvas background
    p.fillRect(rect(), QColor(24, 25, 29));

    const auto &nodes = m_layout.nodes();
    const auto &edges = m_layout.edges();

    if (nodes.isEmpty()) {
        p.setPen(QColor(120, 120, 130));
        p.drawText(rect(), Qt::AlignCenter, QStringLiteral("No notes or links in graph view"));
        return;
    }

    // 1. Draw edges
    for (const auto &edge : edges) {
        if (edge.source_idx < 0 || edge.source_idx >= nodes.size() ||
            edge.target_idx < 0 || edge.target_idx >= nodes.size()) {
            continue;
        }

        QPointF p1 = graphToScreen(nodes[edge.source_idx].pos);
        QPointF p2 = graphToScreen(nodes[edge.target_idx].pos);

        bool is_highlighted = (m_hovered_idx != -1 &&
                               (edge.source_idx == m_hovered_idx || edge.target_idx == m_hovered_idx));

        if (is_highlighted) {
            p.setPen(QPen(QColor(130, 177, 255, 220), 2.0));
        } else {
            p.setPen(QPen(QColor(70, 75, 90, 140), 1.0));
        }
        p.drawLine(p1, p2);
    }

    // 2. Draw nodes
    QFont font = p.font();
    font.setPointSize(9);
    p.setFont(font);

    for (int i = 0; i < nodes.size(); ++i) {
        const auto &node = nodes[i];
        QPointF pt = graphToScreen(node.pos);

        float r = 7.0f;
        QColor fill_color;
        QColor border_color;

        if (i == m_hovered_idx) {
            r = 10.0f;
            fill_color = QColor(255, 183, 77); // bright amber
            border_color = QColor(255, 255, 255);
        } else if (m_hovered_neighbors.contains(i)) {
            r = 8.5f;
            fill_color = QColor(130, 177, 255); // bright light blue
            border_color = QColor(200, 220, 255);
        } else if (node.is_resolved) {
            fill_color = QColor(100, 140, 240); // steel blue
            border_color = QColor(140, 170, 255, 180);
        } else {
            // Unresolved target note
            fill_color = QColor(70, 75, 85);
            border_color = QColor(130, 135, 145);
        }

        p.setBrush(fill_color);
        if (node.is_resolved) {
            p.setPen(QPen(border_color, 1.5));
        } else {
            // Dashed outline for unresolved notes
            p.setPen(QPen(border_color, 1.5, Qt::DashLine));
        }
        p.drawEllipse(pt, r, r);

        // Draw label if zoomed in or node is active
        bool show_label = (m_zoom >= 0.75f) || (i == m_hovered_idx) || m_hovered_neighbors.contains(i);
        if (show_label) {
            p.setPen(i == m_hovered_idx ? QColor(255, 255, 255) : QColor(210, 215, 225));
            QRectF text_rect(pt.x() - 80.0, pt.y() + r + 2.0, 160.0, 20.0);
            p.drawText(text_rect, Qt::AlignHCenter | Qt::AlignTop, node.label);
        }
    }
}

void GraphView::mousePressEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton) {
        int idx = findNodeAtScreenPos(event->position());
        if (idx != -1) {
            m_dragged_idx = idx;
            m_drag_start_screen_pos = event->position();
            m_layout.setNodePinned(idx, true);
            if (!m_timer->isActive()) {
                m_timer->start();
            }
        } else {
            m_is_panning = true;
            m_last_mouse_pos = event->position();
            setCursor(Qt::ClosedHandCursor);
        }
    } else if (event->button() == Qt::MiddleButton) {
        m_is_panning = true;
        m_last_mouse_pos = event->position();
        setCursor(Qt::ClosedHandCursor);
    }
}

void GraphView::mouseMoveEvent(QMouseEvent *event) {
    if (m_dragged_idx != -1) {
        QPointF gpt = screenToGraph(event->position());
        m_layout.setNodePos(m_dragged_idx, gpt);
        if (!m_timer->isActive()) {
            m_timer->start();
        }
        update();
    } else if (m_is_panning) {
        QPointF delta = event->position() - m_last_mouse_pos;
        m_pan += delta;
        m_last_mouse_pos = event->position();
        update();
    } else {
        int idx = findNodeAtScreenPos(event->position());
        if (idx != m_hovered_idx) {
            m_hovered_idx = idx;
            m_hovered_neighbors.clear();
            if (m_hovered_idx != -1) {
                m_hovered_neighbors = m_layout.getNeighbors(m_hovered_idx);
                const auto &node = m_layout.nodes()[m_hovered_idx];
                QToolTip::showText(event->globalPosition().toPoint(),
                                   node.label + (node.is_resolved ? QString() : QStringLiteral(" (uncreated)")),
                                   this);
                emit nodeHovered(node.id);
                setCursor(Qt::PointingHandCursor);
            } else {
                QToolTip::hideText();
                setCursor(Qt::ArrowCursor);
            }
            update();
        }
    }
}

void GraphView::mouseReleaseEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton) {
        if (m_dragged_idx != -1) {
            QPointF move_vec = event->position() - m_drag_start_screen_pos;
            float dist = static_cast<float>(std::sqrt(move_vec.x() * move_vec.x() + move_vec.y() * move_vec.y()));
            if (dist < 5.0f) {
                // Clicked
                const auto &node = m_layout.nodes()[m_dragged_idx];
                if (node.is_resolved) {
                    emit nodeClicked(node.id);
                }
            }
            m_layout.setNodePinned(m_dragged_idx, false);
            m_dragged_idx = -1;
        }
        if (m_is_panning) {
            m_is_panning = false;
            setCursor(Qt::ArrowCursor);
        }
    } else if (event->button() == Qt::MiddleButton) {
        m_is_panning = false;
        setCursor(Qt::ArrowCursor);
    }
}

void GraphView::wheelEvent(QWheelEvent *event) {
    float zoom_factor = (event->angleDelta().y() > 0) ? 1.12f : 0.89f;
    float new_zoom = m_zoom * zoom_factor;
    if (new_zoom < 0.15f) new_zoom = 0.15f;
    if (new_zoom > 4.0f) new_zoom = 4.0f;

    if (std::abs(new_zoom - m_zoom) > 0.001f) {
        QPointF mouse_screen = event->position();
        float cx = width() / 2.0f;
        float cy = height() / 2.0f;

        // Zoom anchored at mouse position
        float prev_ratio = new_zoom / m_zoom;
        m_pan.setX(mouse_screen.x() - cx - (mouse_screen.x() - cx - m_pan.x()) * prev_ratio);
        m_pan.setY(mouse_screen.y() - cy - (mouse_screen.y() - cy - m_pan.y()) * prev_ratio);

        m_zoom = new_zoom;
        update();
    }
    event->accept();
}

void GraphView::resizeEvent(QResizeEvent *) {
    update();
}

} // namespace ui
