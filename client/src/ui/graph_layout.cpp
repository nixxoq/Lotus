#include "ui/graph_layout.hpp"

#include <cmath>
#include <QVector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace ui {

GraphLayout::GraphLayout() = default;

void GraphLayout::setParams(const Params &params) {
    m_params = params;
}

const GraphLayout::Params &GraphLayout::params() const {
    return m_params;
}

void GraphLayout::clear() {
    m_nodes.clear();
    m_edges.clear();
    m_id_to_index.clear();
    m_energy = 0.0f;
    m_converged = true;
}

void GraphLayout::setData(const indexer::GraphData &data) {
    clear();

    int n = data.nodes.size();
    if (n == 0) return;

    m_nodes.reserve(n);
    m_id_to_index.reserve(n);

    // Initial positioning in a ring
    float base_radius = 40.0f * std::sqrt(static_cast<float>(n));
    if (base_radius < 50.0f) base_radius = 50.0f;

    for (int i = 0; i < n; ++i) {
        const auto &src_node = data.nodes[i];
        LayoutNode node;
        node.id = src_node.id;
        node.label = src_node.label;
        node.is_resolved = src_node.is_resolved;

        float angle = static_cast<float>(2.0 * M_PI * i / n);
        node.pos = QPointF(base_radius * std::cos(angle), base_radius * std::sin(angle));
        node.vel = QPointF(0.0, 0.0);
        node.pinned = false;

        m_id_to_index.insert(node.id, i);
        m_nodes.append(node);
    }

    for (const auto &edge : data.edges) {
        int u = m_id_to_index.value(edge.source, -1);
        int v = m_id_to_index.value(edge.target, -1);
        if (u != -1 && v != -1 && u != v) {
            m_edges.append(LayoutEdge{u, v});
        }
    }

    m_energy = 1.0f;
    m_converged = false;
}

float GraphLayout::step() {
    int n = m_nodes.size();
    if (n == 0) {
        m_energy = 0.0f;
        m_converged = true;
        return 0.0f;
    }

    QVector<QPointF> forces(n, QPointF(0.0, 0.0));

    // 1. Coulomb repulsion between all pairs of nodes
    for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
            float dx = static_cast<float>(m_nodes[i].pos.x() - m_nodes[j].pos.x());
            float dy = static_cast<float>(m_nodes[i].pos.y() - m_nodes[j].pos.y());
            float dist_sq = dx * dx + dy * dy;
            if (dist_sq < 1.0f) {
                dx = 1.0f;
                dy = 0.0f;
                dist_sq = 1.0f;
            }
            float dist = std::sqrt(dist_sq);
            float f = m_params.k_rep / dist_sq;
            float fx = f * (dx / dist);
            float fy = f * (dy / dist);

            forces[i].rx() += fx;
            forces[i].ry() += fy;
            forces[j].rx() -= fx;
            forces[j].ry() -= fy;
        }
    }

    // 2. Hooke's spring attraction along edges
    for (const auto &edge : m_edges) {
        int u = edge.source_idx;
        int v = edge.target_idx;
        if (u < 0 || u >= n || v < 0 || v >= n) continue;

        float dx = static_cast<float>(m_nodes[v].pos.x() - m_nodes[u].pos.x());
        float dy = static_cast<float>(m_nodes[v].pos.y() - m_nodes[u].pos.y());
        float dist = std::sqrt(dx * dx + dy * dy);
        if (dist < 0.1f) dist = 0.1f;

        float f = m_params.k_att * (dist - m_params.rest_length);
        float fx = f * (dx / dist);
        float fy = f * (dy / dist);

        forces[u].rx() += fx;
        forces[u].ry() += fy;
        forces[v].rx() -= fx;
        forces[v].ry() -= fy;
    }

    // 3. Center gravitational pull
    for (int i = 0; i < n; ++i) {
        forces[i].rx() -= m_params.k_grav * static_cast<float>(m_nodes[i].pos.x());
        forces[i].ry() -= m_params.k_grav * static_cast<float>(m_nodes[i].pos.y());
    }

    // 4. Numerical integration and damping
    float total_energy = 0.0f;
    for (int i = 0; i < n; ++i) {
        if (m_nodes[i].pinned) {
            m_nodes[i].vel = QPointF(0.0, 0.0);
            continue;
        }

        float vx = static_cast<float>(m_nodes[i].vel.x() + forces[i].x() * m_params.time_step) * m_params.damping;
        float vy = static_cast<float>(m_nodes[i].vel.y() + forces[i].y() * m_params.time_step) * m_params.damping;

        float v_mag = std::sqrt(vx * vx + vy * vy);
        if (v_mag > m_params.max_velocity) {
            vx = (vx / v_mag) * m_params.max_velocity;
            vy = (vy / v_mag) * m_params.max_velocity;
            v_mag = m_params.max_velocity;
        }

        m_nodes[i].vel = QPointF(vx, vy);
        m_nodes[i].pos.rx() += vx * m_params.time_step;
        m_nodes[i].pos.ry() += vy * m_params.time_step;

        total_energy += v_mag * v_mag;
    }

    m_energy = total_energy / static_cast<float>(n);
    m_converged = (m_energy < m_params.energy_threshold);
    return m_energy;
}

int GraphLayout::runUntilConverged(int max_steps) {
    int steps = 0;
    while (steps < max_steps && !m_converged) {
        step();
        ++steps;
    }
    return steps;
}

bool GraphLayout::isConverged() const {
    return m_converged;
}

float GraphLayout::currentEnergy() const {
    return m_energy;
}

const QList<LayoutNode> &GraphLayout::nodes() const {
    return m_nodes;
}

const QList<LayoutEdge> &GraphLayout::edges() const {
    return m_edges;
}

void GraphLayout::setNodePos(int index, const QPointF &pos) {
    if (index >= 0 && index < m_nodes.size()) {
        m_nodes[index].pos = pos;
        m_nodes[index].vel = QPointF(0.0, 0.0);
        m_converged = false;
    }
}

void GraphLayout::setNodePinned(int index, bool pinned) {
    if (index >= 0 && index < m_nodes.size()) {
        m_nodes[index].pinned = pinned;
        if (pinned) {
            m_nodes[index].vel = QPointF(0.0, 0.0);
        }
    }
}

int GraphLayout::findNodeIndex(const QString &id) const {
    return m_id_to_index.value(id, -1);
}

QSet<int> GraphLayout::getNeighbors(int index) const {
    QSet<int> neighbors;
    for (const auto &edge : m_edges) {
        if (edge.source_idx == index) {
            neighbors.insert(edge.target_idx);
        } else if (edge.target_idx == index) {
            neighbors.insert(edge.source_idx);
        }
    }
    return neighbors;
}

} // namespace ui
