#pragma once

#include <QString>
#include <QList>
#include <QSqlDatabase>
#include <functional>

namespace indexer {

struct SearchResult {
    QString path;
    QString title;
    QString snippet;
    double rank{0.0};
};

struct SearchBuffer {
    QString path;
    QString title;
    QString body;
};

struct SearchOccurrence {
    qsizetype offset{};
    QString before;
    QString text;
    QString after;
};

struct SearchNote {
    QString path;
    QString title;
    QList<SearchOccurrence> occurrences;
    bool limited{false};
};

struct VaultSearchResults {
    QList<SearchNote> notes;
    bool limited{false};
    bool indexUnavailable{false};
};

struct NoteReference {
    QString path;
    SearchOccurrence occurrence;
    bool linked{};
};

struct TagCount {
    QString tag;
    int count{};
};

struct GraphNode {
    QString id;       // Note relative path
    QString label;    // Note title / display name
    bool is_resolved{true};
};

struct GraphEdge {
    QString source;   // Source note path
    QString target;   // Target note path
};

struct GraphData {
    QList<GraphNode> nodes;
    QList<GraphEdge> edges;
};

class Database {
public:
    Database();
    ~Database();

    bool open(const QString &db_path);
    void close();
    bool isOpen() const;

    bool indexNote(const QString &rel_path,
                   const QString &body,
                   const QByteArray &content_hash,
                   qint64 size_bytes,
                   qint64 mtime);

    bool removeNote(const QString &rel_path);
    bool notePaths(QStringList *paths);
    bool rebuildSearchIndex();

    QList<SearchResult> search(const QString &query_text, int limit = 50);
    static VaultSearchResults searchVault(const QString &db_path, const QString &literal,
                                          const QList<SearchBuffer> &buffers,
                                          const std::function<bool()> &cancelled = {});

    QList<QString> getBacklinks(const QString &target_note_path);
    QList<NoteReference> noteReferences(const QString &target, const QStringList &names,
                                        const QList<SearchBuffer> &buffers,
                                        const std::function<bool()> &cancelled = {});
    static QList<NoteReference> readNoteReferences(const QString &db_path, const QString &target,
                                                    const QStringList &names, const QList<SearchBuffer> &buffers,
                                                    const std::function<bool()> &cancelled);
    QList<TagCount> tagsByNoteCount(const QList<SearchBuffer> &buffers = {});
    QList<QString> getForwardLinks(const QString &source_path);
    QList<QString> getTagsForNote(const QString &note_path);
    QList<QString> getNotesForTag(const QString &tag);

    GraphData getGraphData();

    bool checkCaseCollision(const QString &candidate_path, QString &colliding_path);

private:
    bool createSchema();

    QString m_connection_name;
    QSqlDatabase m_db;
};

} // namespace indexer
