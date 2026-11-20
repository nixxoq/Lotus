#pragma once

#include <QWidget>
#include <QTimer>
#include <QPointF>
#include <QSet>
#include "ui/graph_layout.hpp"
#include "index/database.hpp"

namespace ui {

class GraphView : public QWidget {
    Q_OBJECT

public:
    explicit GraphView(QWidget *parent = nullptr);
    ~GraphView() override;

    void setGraphData(const indexer::GraphData &data);
    void resetView();
    void centerOn(const QString &node_id);

signals:
    void nodeClicked(const QString &node_id);
    void nodeHovered(const QString &node_id);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private slots:
    void onTick();

private:
    QPointF screenToGraph(const QPointF &screen_pt) const;
    QPointF graphToScreen(const QPointF &graph_pt) const;
    int findNodeAtScreenPos(const QPointF &screen_pt) const;

    GraphLayout m_layout;
    QTimer *m_timer{nullptr};

    QPointF m_pan{0.0, 0.0};
    float m_zoom{1.0f};

    int m_hovered_idx{-1};
    QSet<int> m_hovered_neighbors;

    int m_dragged_idx{-1};
    QPointF m_drag_start_screen_pos;
    bool m_is_panning{false};
    QPointF m_last_mouse_pos;
};

} // namespace ui
