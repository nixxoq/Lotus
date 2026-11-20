#include <QTest>
#include <QTemporaryDir>
#include <QFileInfo>
#include <cmath>

#include "index/database.hpp"
#include "ui/graph_layout.hpp"

class TestGraph : public QObject {
    Q_OBJECT

private slots:
    void testDatabaseGraphExtraction();
    void testNestedAndAmbiguousTargets();
    void testAmbiguousExplicitExtensionDoesNotResolveRoot();
    void testGraphLayoutConvergence();
    void testConnectedNodesClustering();
    void testPinnedNodeDoesNotMove();
    void testEmptyGraphHandling();
};

void TestGraph::testDatabaseGraphExtraction() {
    QTemporaryDir temp_dir;
    QVERIFY(temp_dir.isValid());

    QString db_path = temp_dir.path() + QStringLiteral("/test_graph.db");
    indexer::Database db;
    QVERIFY(db.open(db_path));

    // Index 3 notes
    // Alpha links to Beta and Gamma
    QString body_alpha = QStringLiteral("# Alpha\nLinks to [[Beta]] and [[Gamma|Alias]].");
    QVERIFY(db.indexNote(QStringLiteral("Alpha.md"), body_alpha, "h1", body_alpha.size(), 100));

    // Beta links to Delta (uncreated note)
    QString body_beta = QStringLiteral("# Beta\nLinks to [[Delta#heading]].");
    QVERIFY(db.indexNote(QStringLiteral("Beta.md"), body_beta, "h2", body_beta.size(), 101));

    // Gamma has no links
    QString body_gamma = QStringLiteral("# Gamma\nStandalone content.");
    QVERIFY(db.indexNote(QStringLiteral("Gamma.md"), body_gamma, "h3", body_gamma.size(), 102));

    indexer::GraphData graph = db.getGraphData();

    // Verify nodes: Alpha.md, Beta.md, Gamma.md, and uncreated Delta
    QCOMPARE(graph.nodes.size(), 4);

    bool found_alpha = false;
    bool found_beta = false;
    bool found_gamma = false;
    bool found_delta = false;

    for (const auto &node : graph.nodes) {
        if (node.id == QStringLiteral("Alpha.md")) {
            found_alpha = true;
            QVERIFY(node.is_resolved);
            QCOMPARE(node.label, QStringLiteral("Alpha"));
        } else if (node.id == QStringLiteral("Beta.md")) {
            found_beta = true;
            QVERIFY(node.is_resolved);
            QCOMPARE(node.label, QStringLiteral("Beta"));
        } else if (node.id == QStringLiteral("Gamma.md")) {
            found_gamma = true;
            QVERIFY(node.is_resolved);
            QCOMPARE(node.label, QStringLiteral("Gamma"));
        } else if (node.id == QStringLiteral("Delta")) {
            found_delta = true;
            QVERIFY(!node.is_resolved); // Uncreated
        }
    }

    QVERIFY(found_alpha);
    QVERIFY(found_beta);
    QVERIFY(found_gamma);
    QVERIFY(found_delta);

    // Verify edges: Alpha.md -> Beta.md, Alpha.md -> Gamma.md, Beta.md -> Delta
    QCOMPARE(graph.edges.size(), 3);

    bool edge_alpha_beta = false;
    bool edge_alpha_gamma = false;
    bool edge_beta_delta = false;

    for (const auto &edge : graph.edges) {
        if (edge.source == QStringLiteral("Alpha.md") && edge.target == QStringLiteral("Beta.md")) {
            edge_alpha_beta = true;
        } else if (edge.source == QStringLiteral("Alpha.md") && edge.target == QStringLiteral("Gamma.md")) {
            edge_alpha_gamma = true;
        } else if (edge.source == QStringLiteral("Beta.md") && edge.target == QStringLiteral("Delta")) {
            edge_beta_delta = true;
        }
    }

    QVERIFY(edge_alpha_beta);
    QVERIFY(edge_alpha_gamma);
    QVERIFY(edge_beta_delta);
}

void TestGraph::testNestedAndAmbiguousTargets() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    indexer::Database db;
    QVERIFY(db.open(directory.filePath("graph.sqlite")));
    QVERIFY(db.indexNote("folder/Note.md", "# Note", "a", 1, 1));
    QVERIFY(db.indexNote("other/Note.md", "# Other", "b", 1, 1));
    const QString body = QStringLiteral("[[folder/Note]] [local](../folder/Note.md) [[Note]] "
        "[web](https://example.com/a.md) [mail](mailto:a@example.com) [escape](../../../escape.md)");
    QVERIFY(db.indexNote("refs/source.md", body, "source", body.size(), 1));
    const auto graph = db.getGraphData();
    QCOMPARE(graph.nodes.size(), 4);
    QCOMPARE(graph.edges.size(), 2);
    bool resolved = false, ambiguous = false;
    for (const auto &edge : graph.edges) {
        QCOMPARE(edge.source, QStringLiteral("refs/source.md"));
        QVERIFY(edge.target != QStringLiteral("other/Note.md"));
        resolved |= edge.target == QStringLiteral("folder/Note.md");
        ambiguous |= edge.target == QStringLiteral("Note");
    }
    QVERIFY(resolved);
    QVERIFY(ambiguous);
    for (const auto &node : graph.nodes) {
        QVERIFY(!node.id.startsWith(QStringLiteral("https:")));
        QVERIFY(!node.id.startsWith(QStringLiteral("mailto:")));
        if (node.id == QStringLiteral("Note")) QVERIFY(!node.is_resolved);
    }
}

void TestGraph::testAmbiguousExplicitExtensionDoesNotResolveRoot() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    indexer::Database db;
    QVERIFY(db.open(directory.filePath("graph.sqlite")));
    QVERIFY(db.indexNote("Target.md", "# Root", "a", 1, 1));
    QVERIFY(db.indexNote("folder/Target.md", "# Nested", "b", 1, 1));
    QVERIFY(db.indexNote("source.md", "[[Target.md]]", "source", 1, 1));
    const auto graph = db.getGraphData();
    QCOMPARE(graph.edges.size(), 1);
    QVERIFY(graph.edges[0].target != QStringLiteral("Target.md"));
    QVERIFY(graph.edges[0].target != QStringLiteral("folder/Target.md"));
    QCOMPARE(graph.nodes.size(), 4);
    bool unresolved = false;
    for (const auto &node : graph.nodes) {
        if (node.id == graph.edges[0].target) {
            QVERIFY(!node.is_resolved);
            unresolved = true;
        }
    }
    QVERIFY(unresolved);
}

void TestGraph::testGraphLayoutConvergence() {
    indexer::GraphData data;
    for (int i = 0; i < 6; ++i) {
        indexer::GraphNode n;
        n.id = QStringLiteral("Node_%1").arg(i);
        n.label = n.id;
        n.is_resolved = true;
        data.nodes.append(n);
    }
    // Edges: 0-1, 1-2, 2-3, 3-4, 4-5
    for (int i = 0; i < 5; ++i) {
        data.edges.append(indexer::GraphEdge{
            QStringLiteral("Node_%1").arg(i),
            QStringLiteral("Node_%1").arg(i + 1)
        });
    }

    ui::GraphLayout layout;
    layout.setData(data);

    QCOMPARE(layout.nodes().size(), 6);
    QCOMPARE(layout.edges().size(), 5);
    QVERIFY(!layout.isConverged());

    // Run steps and check valid numbers
    float initial_energy = layout.step();
    QVERIFY(!std::isnan(initial_energy));
    QVERIFY(!std::isinf(initial_energy));

    for (const auto &node : layout.nodes()) {
        QVERIFY(!std::isnan(node.pos.x()) && !std::isnan(node.pos.y()));
        QVERIFY(!std::isinf(node.pos.x()) && !std::isinf(node.pos.y()));
    }

    // Run until convergence
    int steps = layout.runUntilConverged(500);
    QVERIFY(steps > 0);
    QVERIFY(layout.isConverged());
    QVERIFY(layout.currentEnergy() <= layout.params().energy_threshold);
}

void TestGraph::testConnectedNodesClustering() {
    // 2 clusters: {A1, A2, A3} and {B1, B2, B3}
    // High connectivity within each cluster, 0 edges between clusters
    indexer::GraphData data;
    auto addNode = [&](const QString &id) {
        data.nodes.append(indexer::GraphNode{id, id, true});
    };
    addNode("A1"); addNode("A2"); addNode("A3");
    addNode("B1"); addNode("B2"); addNode("B3");

    data.edges.append(indexer::GraphEdge{"A1", "A2"});
    data.edges.append(indexer::GraphEdge{"A2", "A3"});
    data.edges.append(indexer::GraphEdge{"A3", "A1"});

    data.edges.append(indexer::GraphEdge{"B1", "B2"});
    data.edges.append(indexer::GraphEdge{"B2", "B3"});
    data.edges.append(indexer::GraphEdge{"B3", "B1"});

    ui::GraphLayout layout;
    layout.setData(data);
    layout.runUntilConverged(600);

    const auto &nodes = layout.nodes();
    int idxA1 = layout.findNodeIndex("A1");
    int idxA2 = layout.findNodeIndex("A2");
    int idxB1 = layout.findNodeIndex("B1");

    auto dist = [](const QPointF &p1, const QPointF &p2) {
        float dx = p1.x() - p2.x();
        float dy = p1.y() - p2.y();
        return std::sqrt(dx * dx + dy * dy);
    };

    float intra_cluster_dist = dist(nodes[idxA1].pos, nodes[idxA2].pos);
    float inter_cluster_dist = dist(nodes[idxA1].pos, nodes[idxB1].pos);

    // Intra cluster distance should be significantly smaller than distance between separated clusters
    QVERIFY(intra_cluster_dist < inter_cluster_dist);
}

void TestGraph::testPinnedNodeDoesNotMove() {
    indexer::GraphData data;
    data.nodes.append(indexer::GraphNode{"A", "A", true});
    data.nodes.append(indexer::GraphNode{"B", "B", true});
    data.edges.append(indexer::GraphEdge{"A", "B"});

    ui::GraphLayout layout;
    layout.setData(data);

    QPointF pinned_pos(300.0, 300.0);
    layout.setNodePos(0, pinned_pos);
    layout.setNodePinned(0, true);

    for (int i = 0; i < 50; ++i) {
        layout.step();
    }

    // Node 0 should remain exactly at pinned_pos
    QCOMPARE(layout.nodes()[0].pos, pinned_pos);
}

void TestGraph::testEmptyGraphHandling() {
    indexer::GraphData data;
    ui::GraphLayout layout;
    layout.setData(data);

    QCOMPARE(layout.step(), 0.0f);
    QVERIFY(layout.isConverged());
    QCOMPARE(layout.runUntilConverged(100), 0);
}

QTEST_MAIN(TestGraph)
#include "test_graph.moc"
