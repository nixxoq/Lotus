#pragma once

#include <QString>
#include <QList>
#include <QPointF>
#include <QHash>
#include <QSet>
#include <cmath>

#include "index/database.hpp"

namespace ui {

struct LayoutNode {
    QString id;
    QString label;
    bool is_resolved{true};
    QPointF pos{0.0, 0.0};
    QPointF vel{0.0, 0.0};
    bool pinned{false};
};

struct LayoutEdge {
    int source_idx{-1};
    int target_idx{-1};
};

class GraphLayout {
public:
    struct Params {
        float k_rep{3500.0f};          // Coulomb repulsion strength
        float k_att{0.04f};           // Hooke spring attraction strength
        float rest_length{70.0f};     // Rest length of springs
        float k_grav{0.008f};         // Center gravitational pull
        float damping{0.82f};         // Velocity damping (friction)
        float max_velocity{20.0f};    // Velocity cap
        float time_step{0.5f};        // Integration time step
        float energy_threshold{0.05f};// Kinetic energy convergence threshold
    };

    GraphLayout();

    void setParams(const Params &params);
    const Params &params() const;

    void setData(const indexer::GraphData &data);
    void clear();

    // Runs a single step of the simulation. Returns the mean kinetic energy.
    float step();

    // Runs up to max_steps or until converged. Returns number of steps executed.
    int runUntilConverged(int max_steps = 300);

    bool isConverged() const;
    float currentEnergy() const;

    const QList<LayoutNode> &nodes() const;
    const QList<LayoutEdge> &edges() const;

    void setNodePos(int index, const QPointF &pos);
    void setNodePinned(int index, bool pinned);

    int findNodeIndex(const QString &id) const;
    QSet<int> getNeighbors(int index) const;

private:
    Params m_params;
    QList<LayoutNode> m_nodes;
    QList<LayoutEdge> m_edges;
    QHash<QString, int> m_id_to_index;
    float m_energy{1.0f};
    bool m_converged{false};
};

} // namespace ui
