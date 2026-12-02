#include "index/database.hpp"
#include "core/atomic_file.hpp"
#include "index/markdown_parser.hpp"

#include <QDir>
#include <QUrl>
#include <QSqlQuery>
#include <QSqlError>
#include <QFileInfo>
#include <QUuid>
#include <QVariant>
#include <QDebug>
#include <QMap>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>

namespace indexer {

namespace {

class IndexTransaction {
public:
    explicit IndexTransaction(QSqlDatabase &db) : m_db(db), m_active(db.transaction()) {
        if (!m_active) qWarning() << "Index transaction failed:" << db.lastError().text();
    }

    ~IndexTransaction() {
        if (m_active && !m_db.rollback()) {
            qWarning() << "Index rollback failed:" << m_db.lastError().text();
        }
    }

    bool started() const { return m_active; }

    bool commit() {
        if (!m_db.commit()) {
            qWarning() << "Index commit failed:" << m_db.lastError().text();
            return false;
        }
        m_active = false;
        return true;
    }

private:
    QSqlDatabase &m_db;
    bool m_active;
};

bool execute(QSqlQuery &query) {
    if (query.exec()) return true;
    qWarning() << "Index operation failed:" << query.lastError().text();
    return false;
}

bool insertLinks(QSqlDatabase &db, const QString &source, const ParsedNoteMetadata &metadata) {
    QSqlQuery query(db);
    query.prepare(QStringLiteral(
        "INSERT OR REPLACE INTO links (source_path, target_path, target_anchor, alias, is_embed, is_wikilink) "
        "VALUES (?, ?, ?, ?, ?, ?);"));
    for (const auto &link : metadata.links) {
        query.bindValue(0, source);
        query.bindValue(1, link.target);
        query.bindValue(2, link.anchor);
        query.bindValue(3, link.alias);
        query.bindValue(4, link.is_embed ? 1 : 0);
        query.bindValue(5, link.is_wikilink ? 1 : 0);
        if (!execute(query)) return false;
    }
    return true;
}

QString indexedTargetSyntax(const QString &target, bool wiki) {
    if (!wiki) return QString::fromLatin1(QUrl::toPercentEncoding(target, QByteArray("/-._~")));
    QString escaped;
    for (const auto character : target) {
        if (QStringLiteral("[]#|").contains(character)) escaped += QLatin1Char('\\');
        escaped += character;
    }
    return escaped;
}

QString resolveIndexedLink(const QString &target, const QString &source,
                           const QStringList &paths, bool wiki) {
    return MarkdownParser::resolveNoteLink(indexedTargetSyntax(target, wiki), source, paths, wiki);
}

bool internalLink(const QString &target, const QString &source, bool wiki) {
    if (target.isEmpty() || target.contains(QLatin1Char(':')) || target.startsWith(QStringLiteral("//")) ||
        target.contains(QLatin1Char('\\')) || target.contains(QChar::Null) ||
        (!wiki && QDir::isAbsolutePath(target))) return false;
    auto candidate = target;
    if (wiki && candidate.startsWith(QLatin1Char('/'))) candidate.remove(0, 1);
    if (!wiki || candidate.startsWith(QStringLiteral("./")) || candidate.startsWith(QStringLiteral("../")))
        candidate = QFileInfo(source).path() + QLatin1Char('/') + candidate;
    candidate = QDir::cleanPath(candidate);
    if (!candidate.endsWith(QStringLiteral(".md"), Qt::CaseInsensitive) &&
        !candidate.endsWith(QStringLiteral(".markdown"), Qt::CaseInsensitive)) candidate += QStringLiteral(".md");
    return !resolveIndexedLink(target, source, {candidate}, wiki).isEmpty();
}

QString editorText(QString body) {
    // Search coordinates must use the same line and space characters as the editor.
    if (body.startsWith(QChar(0xfeff))) body.remove(0, 1);
    body.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    body.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    body.replace(QChar(QChar::Nbsp), QLatin1Char(' '));
    body.replace(QChar(QChar::LineSeparator), QLatin1Char('\n'));
    body.replace(QChar(QChar::ParagraphSeparator), QLatin1Char('\n'));
    return body;
}

QString literalCandidates(const QString &literal) {
    static const QRegularExpression words(QStringLiteral("[\\p{L}\\p{N}\\p{Co}]+"));
    auto matches = words.globalMatch(literal);
    QStringList tokens;
    while (matches.hasNext()) tokens.append(matches.next().captured());
    if (tokens.isEmpty()) return {};
    return QStringLiteral("body : \"%1\"*").arg(tokens.join(QLatin1Char(' ')));
}

SearchOccurrence makeOccurrence(const QString &body, qsizetype offset, qsizetype length) {
    const auto end = offset + length;
    auto left = offset;
    auto right = end;
    while (left > 0 && offset - left < 52 && body[left - 1] != u'\n') --left;
    while (right < body.size() && right - end < 52 && body[right] != u'\n') ++right;
    if (left < offset && body[left].isLowSurrogate()) ++left;
    if (right > end && right < body.size() && body[right].isLowSurrogate()) --right;
    auto before = body.mid(left, offset - left);
    auto after = body.mid(end, right - end);
    if (left > 0 && body[left - 1] != u'\n') before.prepend(u'…');
    if (right < body.size() && body[right] != u'\n') after.append(u'…');
    return {offset, before, body.mid(offset, length), after};
}

} // namespace

static QString fullCaseFold(const QString &str) {
    QString s = str.normalized(QString::NormalizationForm_C).toCaseFolded();
    s.replace(QStringLiteral("ß"), QStringLiteral("ss"));
    return s;
}

Database::Database() {
    m_connection_name = QStringLiteral("local_lotus_conn_%1").arg(reinterpret_cast<quintptr>(this));
}

Database::~Database() {
    close();
}

bool Database::open(const QString &db_path) {
    if (m_db.isOpen()) {
        close();
    }

    QString error;
    if (!core::AtomicFile::prepareDatabase(db_path, &error)) {
        qWarning() << error;
        return false;
    }
    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connection_name);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_NOFOLLOW"));
    m_db.setDatabaseName(db_path);

    if (!m_db.open()) {
        qWarning() << "Failed to open SQLite database:" << m_db.lastError().text();
        return false;
    }

    bool ready = false;
    {
        QSqlQuery q(m_db);
        ready = q.exec(QStringLiteral("PRAGMA journal_mode = WAL;"))
            && q.exec(QStringLiteral("PRAGMA synchronous = NORMAL;"))
            && q.exec(QStringLiteral("PRAGMA foreign_keys = ON;"));
        if (!ready) qWarning() << "Index setup failed:" << q.lastError().text();
    }
    if (!ready || !createSchema()) {
        close();
        return false;
    }
    return true;
}

void Database::close() {
    if (m_db.isOpen()) {
        m_db.close();
    }
    m_db = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connection_name);
}

bool Database::isOpen() const {
    return m_db.isOpen();
}

bool Database::createSchema() {
    IndexTransaction transaction(m_db);
    if (!transaction.started()) return false;
    QSqlQuery q(m_db);
    const auto create = [&q](const QString &sql) {
        if (q.exec(sql)) return true;
        qWarning() << "Index schema failed:" << q.lastError().text();
        return false;
    };

    bool ok = create(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS notes ("
        "  id TEXT PRIMARY KEY,"
        "  path TEXT UNIQUE NOT NULL,"
        "  path_casefolded TEXT NOT NULL,"
        "  title TEXT NOT NULL,"
        "  body TEXT NOT NULL,"
        "  content_hash TEXT NOT NULL,"
        "  size_bytes INTEGER NOT NULL,"
        "  mtime INTEGER NOT NULL"
        ");"
    ));
    if (!ok) {
        qWarning() << "Failed to create notes table:" << q.lastError().text();
        return false;
    }

    if (!create(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_notes_casefolded ON notes(path_casefolded);"))) return false;

    // Virtual table for FTS5 external content
    ok = create(QStringLiteral(
        "CREATE VIRTUAL TABLE IF NOT EXISTS notes_fts USING fts5("
        "  title,"
        "  body,"
        "  content='notes',"
        "  content_rowid='rowid'"
        ");"
    ));
    if (!ok) {
        qWarning() << "Failed to create notes_fts table:" << q.lastError().text();
        return false;
    }

    // FTS5 synchronization triggers
    if (!create(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS notes_ai AFTER INSERT ON notes BEGIN "
        "  INSERT INTO notes_fts(rowid, title, body) VALUES (new.rowid, new.title, new.body); "
        "END;"
    ))) return false;

    if (!create(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS notes_ad AFTER DELETE ON notes BEGIN "
        "  INSERT INTO notes_fts(notes_fts, rowid, title, body) VALUES('delete', old.rowid, old.title, old.body); "
        "END;"
    ))) return false;

    if (!create(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS notes_au AFTER UPDATE ON notes BEGIN "
        "  INSERT INTO notes_fts(notes_fts, rowid, title, body) VALUES('delete', old.rowid, old.title, old.body); "
        "  INSERT INTO notes_fts(rowid, title, body) VALUES (new.rowid, new.title, new.body); "
        "END;"
    ))) return false;

    // Links table
    const QString links_schema = QStringLiteral(
        "CREATE TABLE IF NOT EXISTS links ("
        "  source_path TEXT NOT NULL,"
        "  target_path TEXT NOT NULL,"
        "  target_anchor TEXT,"
        "  alias TEXT,"
        "  is_embed INTEGER DEFAULT 0,"
        "  is_wikilink INTEGER NOT NULL DEFAULT 1,"
        "  PRIMARY KEY (source_path, target_path, target_anchor, is_wikilink)"
        ");"
    );
    if (!create(links_schema)) return false;
    bool syntax_key = false;
    if (!q.exec(QStringLiteral("PRAGMA table_info(links);"))) return false;
    while (q.next()) {
        if (q.value(1).toString() == QStringLiteral("is_wikilink") && q.value(5).toInt() > 0)
            syntax_key = true;
    }
    if (!syntax_key) {
        if (!create(QStringLiteral("ALTER TABLE links RENAME TO links_before_syntax;")) || !create(links_schema)) return false;
        // Links are derived data: reparse authoritative note bodies so old code literals disappear too.
        QSqlQuery notes(m_db);
        if (!notes.exec(QStringLiteral("SELECT path, body FROM notes;"))) return false;
        while (notes.next()) {
            const auto path = notes.value(0).toString();
            if (!insertLinks(m_db, path, MarkdownParser::parse(notes.value(1).toString(), QFileInfo(path).completeBaseName())))
                return false;
        }
        if (notes.lastError().isValid() || !create(QStringLiteral("DROP TABLE links_before_syntax;"))) return false;
    }
    if (!create(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_links_target ON links(target_path);"))) return false;

    // Tags table
    if (!create(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS tags ("
        "  note_path TEXT NOT NULL,"
        "  tag TEXT NOT NULL,"
        "  is_frontmatter INTEGER DEFAULT 0,"
        "  PRIMARY KEY (note_path, tag)"
        ");"
    ))) return false;
    if (!create(QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tags_tag ON tags(tag);"))) return false;

    return transaction.commit();
}

bool Database::indexNote(const QString &rel_path,
                         const QString &body,
                         const QByteArray &content_hash,
                         qint64 size_bytes,
                         qint64 mtime)
{
    if (!m_db.isOpen()) return false;

    QString norm_path = rel_path.normalized(QString::NormalizationForm_C);
    QString casefolded = fullCaseFold(norm_path);
    QString default_title = QFileInfo(norm_path).completeBaseName();

    ParsedNoteMetadata meta = MarkdownParser::parse(body, default_title);

    IndexTransaction transaction(m_db);
    if (!transaction.started()) return false;

    // Check if note exists
    QSqlQuery check(m_db);
    check.prepare(QStringLiteral("SELECT id FROM notes WHERE path = :path;"));
    check.bindValue(QStringLiteral(":path"), norm_path);
    if (!execute(check)) return false;

    QString safe_title = meta.title.isNull() ? QStringLiteral("") : meta.title;
    QString safe_body = body.isNull() ? QStringLiteral("") : body;

    if (check.next()) {
        QSqlQuery update(m_db);
        update.prepare(QStringLiteral(
            "UPDATE notes SET path_casefolded = :cf, title = :title, body = :body, "
            "content_hash = :hash, size_bytes = :size, mtime = :mtime "
            "WHERE path = :path;"
        ));
        update.bindValue(QStringLiteral(":cf"), casefolded);
        update.bindValue(QStringLiteral(":title"), safe_title);
        update.bindValue(QStringLiteral(":body"), safe_body);
        update.bindValue(QStringLiteral(":hash"), QString::fromLatin1(content_hash.toHex()));
        update.bindValue(QStringLiteral(":size"), size_bytes);
        update.bindValue(QStringLiteral(":mtime"), mtime);
        update.bindValue(QStringLiteral(":path"), norm_path);
        if (!update.exec()) {
            qWarning() << "Update note failed:" << update.lastError().text();
            return false;
        }
    } else {
        QString new_id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QSqlQuery insert(m_db);
        insert.prepare(QStringLiteral(
            "INSERT INTO notes (id, path, path_casefolded, title, body, content_hash, size_bytes, mtime) "
            "VALUES (:id, :path, :cf, :title, :body, :hash, :size, :mtime);"
        ));
        insert.bindValue(QStringLiteral(":id"), new_id);
        insert.bindValue(QStringLiteral(":path"), norm_path);
        insert.bindValue(QStringLiteral(":cf"), casefolded);
        insert.bindValue(QStringLiteral(":title"), safe_title);
        insert.bindValue(QStringLiteral(":body"), safe_body);
        insert.bindValue(QStringLiteral(":hash"), QString::fromLatin1(content_hash.toHex()));
        insert.bindValue(QStringLiteral(":size"), size_bytes);
        insert.bindValue(QStringLiteral(":mtime"), mtime);
        if (!insert.exec()) {
            qWarning() << "Insert note failed:" << insert.lastError().text();
            return false;
        }
    }

    // Refresh links
    QSqlQuery del_links(m_db);
    del_links.prepare(QStringLiteral("DELETE FROM links WHERE source_path = :path;"));
    del_links.bindValue(QStringLiteral(":path"), norm_path);
    if (!execute(del_links)) return false;

    if (!insertLinks(m_db, norm_path, meta)) return false;

    // Refresh tags
    QSqlQuery del_tags(m_db);
    del_tags.prepare(QStringLiteral("DELETE FROM tags WHERE note_path = :path;"));
    del_tags.bindValue(QStringLiteral(":path"), norm_path);
    if (!execute(del_tags)) return false;

    QSqlQuery ins_tag(m_db);
    ins_tag.prepare(QStringLiteral(
        "INSERT OR REPLACE INTO tags (note_path, tag, is_frontmatter) VALUES (:path, :tag, :fm);"
    ));
    for (const auto &tag : meta.tags) {
        ins_tag.bindValue(QStringLiteral(":path"), norm_path);
        ins_tag.bindValue(QStringLiteral(":tag"), tag);
        ins_tag.bindValue(QStringLiteral(":fm"), 0);
        if (!execute(ins_tag)) return false;
    }

    return transaction.commit();
}

bool Database::notePaths(QStringList *paths) {
    paths->clear();
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("SELECT path FROM notes"))) return false;
    while (query.next()) paths->append(query.value(0).toString());
    if (query.lastError().isValid()) {
        paths->clear();
        return false;
    }
    return true;
}

bool Database::removeNote(const QString &rel_path) {
    if (!m_db.isOpen()) return false;

    QString norm_path = rel_path.normalized(QString::NormalizationForm_C);
    IndexTransaction transaction(m_db);
    if (!transaction.started()) return false;

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("DELETE FROM notes WHERE path = :path;"));
    q.bindValue(QStringLiteral(":path"), norm_path);
    if (!execute(q)) return false;

    QSqlQuery q_links(m_db);
    q_links.prepare(QStringLiteral("DELETE FROM links WHERE source_path = :path;"));
    q_links.bindValue(QStringLiteral(":path"), norm_path);
    if (!execute(q_links)) return false;

    QSqlQuery q_tags(m_db);
    q_tags.prepare(QStringLiteral("DELETE FROM tags WHERE note_path = :path;"));
    q_tags.bindValue(QStringLiteral(":path"), norm_path);
    if (!execute(q_tags)) return false;

    return transaction.commit();
}

bool Database::rebuildSearchIndex() {
    if (!m_db.isOpen()) return false;
    QSqlQuery q(m_db);
    return q.exec(QStringLiteral("INSERT INTO notes_fts(notes_fts) VALUES('rebuild');"));
}

QList<SearchResult> Database::search(const QString &query_text, int limit) {
    QList<SearchResult> results;
    if (!m_db.isOpen() || query_text.trimmed().isEmpty()) return results;

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "SELECT n.path, n.title, snippet(notes_fts, 1, '<b>', '</b>', '...', 10) as snip, bm25(notes_fts) as rank "
        "FROM notes_fts "
        "JOIN notes n ON n.rowid = notes_fts.rowid "
        "WHERE notes_fts MATCH :query "
        "ORDER BY rank LIMIT :limit;"
    ));
    q.bindValue(QStringLiteral(":query"), query_text.trimmed());
    q.bindValue(QStringLiteral(":limit"), limit);

    if (q.exec()) {
        while (q.next()) {
            SearchResult item;
            item.path = q.value(0).toString();
            item.title = q.value(1).toString();
            item.snippet = q.value(2).toString();
            item.rank = q.value(3).toDouble();
            results.append(item);
        }
    } else {
        qWarning() << "Search query failed:" << q.lastError().text();
    }

    return results;
}

VaultSearchResults Database::searchVault(const QString &db_path, const QString &literal,
                                         const QList<SearchBuffer> &buffers,
                                         const std::function<bool()> &cancelled) {
    VaultSearchResults results;
    const auto query = literal.trimmed();
    if (query.isEmpty()) return results;
    const bool filterTag = query.startsWith(u"tag:", Qt::CaseInsensitive);
    const auto tag = filterTag ? query.mid(4).trimmed().normalized(QString::NormalizationForm_C).toCaseFolded()
                               : QString();

    constexpr int noteLimit = 50;
    constexpr int occurrenceLimit = 8;
    const auto stale = [&] { return cancelled && cancelled(); };
    const auto addMatches = [&](const QString &path, const QString &title, const QString &body) {
        SearchNote note{path, title.isEmpty() ? QFileInfo(path).completeBaseName() : title, {}};
        qsizetype from = 0;
        while (from < body.size() && !stale()) {
            const auto offset = body.indexOf(query, from, Qt::CaseInsensitive);
            if (offset < 0) break;
            if (results.notes.size() == noteLimit) {
                results.limited = true;
                return;
            }
            if (note.occurrences.size() == occurrenceLimit) {
                note.limited = true;
                results.limited = true;
                break;
            }
            note.occurrences.append(makeOccurrence(body, offset, query.size()));
            from = offset + query.size();
        }
        if (!note.occurrences.isEmpty()) results.notes.append(std::move(note));
    };
    const auto addTagNote = [&](const QString &path, const QString &title) {
        if (results.notes.size() == noteLimit) results.limited = true;
        else results.notes.append(SearchNote{path, title, {}});
    };

    QSet<QString> openPaths;
    for (const auto &buffer : buffers) {
        if (buffer.path.isEmpty() || openPaths.contains(buffer.path)) continue;
        if (stale()) return {};
        openPaths.insert(buffer.path);
        if (!filterTag) addMatches(buffer.path, buffer.title, buffer.body);
        else {
            const auto metadata = MarkdownParser::parse(buffer.body, buffer.title);
            if (metadata.tags.contains(tag)) addTagNote(buffer.path, metadata.title);
        }
    }
    if (stale()) return {};
    if (db_path.isEmpty()) return results;

    // A connection and all its queries belong to the caller's worker thread.
    QString error;
    if (!core::AtomicFile::prepareDatabase(db_path, &error)) {
        results.indexUnavailable = true;
        return results;
    }
    const auto connection = QStringLiteral("vault_search_%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    const auto removeConnection = qScopeGuard([&] { QSqlDatabase::removeDatabase(connection); });
    auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_OPEN_NOFOLLOW;QSQLITE_BUSY_TIMEOUT=250"));
    db.setDatabaseName(db_path);
    if (!db.open()) {
        results.indexUnavailable = true;
        return results;
    }

    const auto candidates = literalCandidates(query);
    QSqlQuery rows(db);
    rows.setForwardOnly(true);
    const bool prepared = rows.prepare(filterTag
        ? QStringLiteral("SELECT n.path, n.title FROM tags t JOIN notes n ON n.path = t.note_path "
                         "WHERE t.tag = :query ORDER BY n.path")
        : candidates.isEmpty()
        ? QStringLiteral("SELECT path, title, body FROM notes WHERE instr(body, :query) > 0 ORDER BY path")
        : QStringLiteral("SELECT n.path, n.title, n.body FROM notes_fts "
                         "JOIN notes n ON n.rowid = notes_fts.rowid "
                         "WHERE notes_fts MATCH :query ORDER BY bm25(notes_fts), n.path"));
    rows.bindValue(QStringLiteral(":query"), filterTag ? tag : candidates.isEmpty() ? query : candidates);
    if (!prepared || !rows.exec()) {
        results.indexUnavailable = true;
        return results;
    }
    while (!stale() && rows.next()) {
        const auto path = rows.value(0).toString();
        if (openPaths.contains(path)) continue;
        const auto full = results.notes.size() == noteLimit;
        if (filterTag) addTagNote(path, rows.value(1).toString());
        else addMatches(path, rows.value(1).toString(), editorText(rows.value(2).toString()));
        if (full && results.limited) break;
    }
    if (stale()) return {};
    results.indexUnavailable = rows.lastError().isValid();
    return results;
}

QList<QString> Database::getBacklinks(const QString &target_note_name) {
    QList<QString> backlinks;
    if (!m_db.isOpen()) return backlinks;
    QStringList paths;
    if (!notePaths(&paths)) return backlinks;
    const auto requested = target_note_name.normalized(QString::NormalizationForm_C);
    const auto target = paths.contains(requested) ? requested : resolveIndexedLink(requested, {}, paths, true);
    if (target.isEmpty()) {
        // Keep unresolved-name queries useful, but never choose among duplicate basenames.
        for (const auto &path : paths) {
            if (QFileInfo(path).fileName() == requested || QFileInfo(path).completeBaseName() == requested)
                return backlinks;
        }
    }
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("SELECT source_path, target_path, is_wikilink FROM links ORDER BY source_path;")))
        return backlinks;
    while (query.next()) {
        const auto source = query.value(0).toString();
        const auto raw = query.value(1).toString();
        const bool wiki = query.value(2).toBool();
        if (!internalLink(raw, source, wiki)) continue;
        const auto resolved = resolveIndexedLink(raw, source, paths, wiki);
        if ((!target.isEmpty() && resolved == target) ||
            (target.isEmpty() && resolved.isEmpty() && raw == requested && wiki)) {
            if (!backlinks.contains(source)) backlinks.append(source);
        }
    }
    return backlinks;
}

QList<NoteReference> Database::noteReferences(const QString &target, const QStringList &names,
                                              const QList<SearchBuffer> &buffers,
                                              const std::function<bool()> &cancelled) {
    QList<NoteReference> results;
    QStringList paths;
    if (!m_db.isOpen() || !notePaths(&paths)) return results;
    const auto stale = [&] { return cancelled && cancelled(); };
    if (stale()) return {};
    for (const auto &item : buffers)
        if (!paths.contains(item.path)) paths.append(item.path);
    const auto linkedPaths = getBacklinks(target);
    const auto terms = MarkdownParser::mentionPattern(names);
    int linkedCount = 0;
    int mentionCount = 0;
    constexpr int referenceLimit = 250;
    const auto addSource = [&](const QString &path, const QString &source, bool checkLinks) {
        if (checkLinks && linkedCount < referenceLimit) {
            for (const auto &link : MarkdownParser::inlineLinks(source)) {
                if (linkedCount == referenceLimit) break;
                // Relative and anchored spellings are resolved from the source note.
                if (resolveIndexedLink(link.target, path, paths, link.is_wikilink) == target) {
                    results.append({path, makeOccurrence(source, link.position, link.length), true});
                    ++linkedCount;
                }
            }
        }
        if (mentionCount == referenceLimit || path == target || !terms.match(source).hasMatch()) return;
        for (const auto &[position, length] : MarkdownParser::unlinkedMentions(source, terms)) {
            if (mentionCount == referenceLimit) break;
            results.append({path, makeOccurrence(source, position, length), false});
            ++mentionCount;
        }
    };

    QSet<QString> openPaths;
    for (const auto &buffer : buffers) {
        if (stale()) return {};
        if (openPaths.contains(buffer.path)) continue;
        openPaths.insert(buffer.path);
        addSource(buffer.path, buffer.body, true);
    }
    QSqlQuery notes(m_db);
    notes.setForwardOnly(true);
    if (!notes.exec(QStringLiteral("SELECT path, body FROM notes ORDER BY path"))) return results;
    while (!stale() && notes.next()) {
        const auto path = notes.value(0).toString();
        if (!openPaths.contains(path))
            addSource(path, editorText(notes.value(1).toString()), linkedPaths.contains(path));
        if (linkedCount == referenceLimit && mentionCount == referenceLimit) break;
    }
    return stale() ? QList<NoteReference>{} : results;
}

QList<NoteReference> Database::readNoteReferences(const QString &db_path, const QString &target,
                                                 const QStringList &names, const QList<SearchBuffer> &buffers,
                                                 const std::function<bool()> &cancelled) {
    QString error;
    if (!core::AtomicFile::prepareDatabase(db_path, &error)) return {};
    Database reader;
    reader.m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), reader.m_connection_name);
    reader.m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_OPEN_NOFOLLOW;QSQLITE_BUSY_TIMEOUT=250"));
    reader.m_db.setDatabaseName(db_path);
    if (!reader.m_db.open() || !reader.m_db.transaction()) return {};
    return reader.noteReferences(target, names, buffers, cancelled);
}

QList<TagCount> Database::tagsByNoteCount(const QList<SearchBuffer> &buffers) {
    if (!m_db.isOpen()) return {};
    QMap<QString, int> counts;
    QSqlQuery query(m_db);
    if (query.exec(QStringLiteral("SELECT tag, COUNT(*) FROM tags GROUP BY tag ORDER BY tag")))
        while (query.next()) counts.insert(query.value(0).toString(), query.value(1).toInt());
    QSet<QString> seen;
    for (const auto &buffer : buffers) {
        if (seen.contains(buffer.path)) continue;
        seen.insert(buffer.path);
        for (const auto &tag : getTagsForNote(buffer.path)) --counts[tag];
        for (const auto &tag : MarkdownParser::parse(buffer.body, {}).tags) ++counts[tag];
    }
    QList<TagCount> result;
    for (auto i = counts.cbegin(); i != counts.cend(); ++i)
        if (i.value() > 0) result.append({i.key(), i.value()});
    return result;
}

QList<QString> Database::getForwardLinks(const QString &source_path) {
    QList<QString> forward_links;
    if (!m_db.isOpen()) return forward_links;

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "SELECT DISTINCT target_path FROM links WHERE source_path = :src ORDER BY target_path ASC;"
    ));
    q.bindValue(QStringLiteral(":src"), source_path);
    if (q.exec()) {
        while (q.next()) {
            forward_links.append(q.value(0).toString());
        }
    }
    return forward_links;
}

QList<QString> Database::getTagsForNote(const QString &note_path) {
    QList<QString> tags;
    if (!m_db.isOpen()) return tags;

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "SELECT tag FROM tags WHERE note_path = :path ORDER BY tag ASC;"
    ));
    q.bindValue(QStringLiteral(":path"), note_path);
    if (q.exec()) {
        while (q.next()) {
            tags.append(q.value(0).toString());
        }
    }
    return tags;
}

QList<QString> Database::getNotesForTag(const QString &tag) {
    QList<QString> notes;
    if (!m_db.isOpen()) return notes;

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "SELECT note_path FROM tags WHERE tag = :tag ORDER BY note_path ASC;"
    ));
    q.bindValue(QStringLiteral(":tag"), tag);
    if (q.exec()) {
        while (q.next()) {
            notes.append(q.value(0).toString());
        }
    }
    return notes;
}

GraphData Database::getGraphData() {
    GraphData data;
    if (!m_db.isOpen()) return data;
    QStringList paths;
    QSet<QString> existing_node_ids;
    QSqlQuery notes(m_db);
    if (!notes.exec(QStringLiteral("SELECT path, title FROM notes ORDER BY path ASC;"))) return data;
    while (notes.next()) {
        const auto path = notes.value(0).toString();
        const auto title = notes.value(1).toString();
        data.nodes.append({path, title.isEmpty() ? QFileInfo(path).completeBaseName() : title, true});
        paths.append(path);
        existing_node_ids.insert(path);
    }
    QSqlQuery links(m_db);
    if (!links.exec(QStringLiteral("SELECT source_path, target_path, is_wikilink FROM links WHERE is_embed = 0;"))) return data;
    QSet<QPair<QString, QString>> seen_edges;
    while (links.next()) {
        const auto source = links.value(0).toString();
        const auto raw = links.value(1).toString();
        const bool wiki = links.value(2).toBool();
        if (!paths.contains(source) || !internalLink(raw, source, wiki)) continue;
        auto target = resolveIndexedLink(raw, source, paths, wiki);
        if (target.isEmpty()) {
            target = paths.contains(raw) ? QStringLiteral("unresolved:") + raw : raw;
            if (!existing_node_ids.contains(target)) {
                existing_node_ids.insert(target);
                data.nodes.append({target, raw, false});
            }
        }
        const QPair<QString, QString> edge(source, target);
        if (!seen_edges.contains(edge)) {
            seen_edges.insert(edge);
            data.edges.append({source, target});
        }
    }
    return data;
}

bool Database::checkCaseCollision(const QString &candidate_path, QString &colliding_path) {
    if (!m_db.isOpen()) return false;

    QString norm = candidate_path.normalized(QString::NormalizationForm_C);
    QString casefolded = fullCaseFold(norm);

    QSqlQuery q(m_db);
    q.prepare(QStringLiteral(
        "SELECT path FROM notes WHERE path_casefolded = :cf AND path != :orig LIMIT 1;"
    ));
    q.bindValue(QStringLiteral(":cf"), casefolded);
    q.bindValue(QStringLiteral(":orig"), norm);

    if (q.exec() && q.next()) {
        colliding_path = q.value(0).toString();
        return true;
    }
    return false;
}

} // namespace indexer
