#include <QtTest>
#include <QTemporaryDir>
#include <QFile>
#include <QSqlError>
#include <QSqlQuery>

#include "index/database.hpp"

class TestFtsSync : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void testInsertSync();
    void vaultSearchFindsExactOccurrences();
    void vaultSearchUsesUnsavedBuffers();
    void vaultSearchDoesNotCreateOrFollowAnIndex();
    void testUpdateSyncAndStaleTermRemoval();
    void testDeleteSync();
    void testRebuildRecovery();
    void testBacklinksAndTags();
    void repeatedBacklinksAndTagFiltering();
    void testCanonicalBacklinksAfterNestedRename();
    void testSyntaxDisambiguatesIdenticalLinkText();
    void testLegacyLinksSchemaMigration();
    void testUnicodeCaseCollision();
    void testMetadataFailureRollsBack_data();
    void testMetadataFailureRollsBack();
    void testCommitFailureRollsBack();
    void testNestedTransactionIsNotCommitted();
    void testSchemaFailureClosesDatabase();

private:
    QTemporaryDir m_temp_dir;
    indexer::Database m_db;
    QString m_db_path;
    QSqlDatabase connection() const;
};

QSqlDatabase TestFtsSync::connection() const {
    for (const auto &name : QSqlDatabase::connectionNames()) {
        auto db = QSqlDatabase::database(name);
        if (db.databaseName() == m_db_path) return db;
    }
    return {};
}

void TestFtsSync::repeatedBacklinksAndTagFiltering() {
    QVERIFY(m_db.indexNote("Target.md", "---\ntags:\n  - alpha\n---\n#alpha", "x", 1, 1));
    QVERIFY(m_db.indexNote("Source.md", "[[Target]] [second](Target.md) Target\n#alphabet", "x", 1, 1));
    const auto refs = m_db.noteReferences("Target.md", {"Target"}, {});
    QCOMPARE(refs.size(), 3);
    QVERIFY(refs[0].linked && refs[1].linked && !refs[2].linked);
    QVERIFY(refs[0].occurrence.offset < refs[1].occurrence.offset);
    QVERIFY(refs[1].occurrence.offset < refs[2].occurrence.offset);
    const auto counts = m_db.tagsByNoteCount();
    QCOMPARE(counts.size(), 2);
    QCOMPARE(counts.first().tag, QStringLiteral("alpha"));
    QCOMPARE(counts.first().count, 1);

    const auto stored = indexer::Database::searchVault(m_db_path, "tag:alpha", {});
    QCOMPARE(stored.notes.size(), 1);
    QCOMPARE(stored.notes.first().path, QStringLiteral("Target.md"));
    const auto replaced = indexer::Database::searchVault(m_db_path, "tag:alpha",
        {{"Target.md", {}, "#other"}, {"Draft.md", {}, "---\ntags: [Alpha]\n---\n"}});
    QCOMPARE(replaced.notes.size(), 1);
    QCOMPARE(replaced.notes.first().path, QStringLiteral("Draft.md"));
}

void TestFtsSync::init() {
    QVERIFY(m_temp_dir.isValid());
    m_db_path = m_temp_dir.path() + QStringLiteral("/test_index.db");
    QVERIFY(m_db.open(m_db_path));
}

void TestFtsSync::cleanup() {
    m_db.close();
    QFile::remove(m_db_path);
}

void TestFtsSync::testInsertSync() {
    QString path = QStringLiteral("recipes/pizza.md");
    QString body = QStringLiteral("# Pineapple Pizza\n\nA controversial debate regarding fruit on baked dough.");
    QByteArray hash = "hash1";

    QVERIFY(m_db.indexNote(path, body, hash, body.size(), 1000));

    // Search query
    auto results = m_db.search(QStringLiteral("Pineapple"));
    QCOMPARE(results.size(), 1);
    QCOMPARE(results[0].path, path);
    QCOMPARE(results[0].title, QStringLiteral("Pineapple Pizza"));
    QVERIFY(results[0].snippet.contains("<b>Pineapple</b>"));
}

void TestFtsSync::vaultSearchFindsExactOccurrences() {
    const auto path = QStringLiteral("one/Checklist.md");
    const auto raw = QStringLiteral("# Checklist\r\n😀 CHECK one and check two.\r\nПроверка [x] <b>.");
    const auto normalized = QStringLiteral("# Checklist\n😀 CHECK one and check two.\nПроверка [x] <b>.");
    QVERIFY(m_db.indexNote(path, raw, "hash1", raw.size(), 1000));

    const auto prefixed = indexer::Database::searchVault(m_db_path, QStringLiteral("check"), {});
    QVERIFY(!prefixed.indexUnavailable);
    QCOMPARE(prefixed.notes.size(), 1);
    QCOMPARE(prefixed.notes.front().path, path);
    const auto &hits = prefixed.notes.front().occurrences;
    QCOMPARE(hits.size(), 3);
    QCOMPARE(hits[1].offset, normalized.indexOf(QStringLiteral("CHECK one")));
    QCOMPARE(hits[1].text, QStringLiteral("CHECK"));
    QCOMPARE(hits[2].offset, normalized.indexOf(QStringLiteral("check two")));
    QVERIFY(hits[2].after.contains(QStringLiteral("two")));

    const auto unicode = indexer::Database::searchVault(m_db_path, QStringLiteral("пров"), {});
    QCOMPARE(unicode.notes.size(), 1);
    QCOMPARE(unicode.notes.front().occurrences.front().text, QStringLiteral("Пров"));
    const auto punctuation = indexer::Database::searchVault(m_db_path, QStringLiteral("] <"), {});
    QCOMPARE(punctuation.notes.size(), 1);
    QCOMPARE(punctuation.notes.front().occurrences.front().offset, normalized.indexOf(QStringLiteral("] <")));
    const auto syntax = indexer::Database::searchVault(m_db_path, QStringLiteral("[x]"), {});
    QCOMPARE(syntax.notes.size(), 1);
    QCOMPARE(syntax.notes.front().occurrences.front().text, QStringLiteral("[x]"));
    const auto phrase = indexer::Database::searchVault(m_db_path, QStringLiteral("one and che"), {});
    QCOMPARE(phrase.notes.size(), 1);
    QCOMPARE(phrase.notes.front().occurrences.front().text, QStringLiteral("one and che"));
    const auto noResults = indexer::Database::searchVault(m_db_path, QStringLiteral("check OR nope"), {});
    QVERIFY(!noResults.indexUnavailable);
    QVERIFY(noResults.notes.isEmpty());
}

void TestFtsSync::vaultSearchUsesUnsavedBuffers() {
    const auto open = QStringLiteral("One/Checklist.md");
    const auto closed = QStringLiteral("Two/Checklist.md");
    QVERIFY(m_db.indexNote(open, QStringLiteral("# Checklist\ncheck stale"), "old1", 23, 1000));
    QVERIFY(m_db.indexNote(closed, QStringLiteral("# Checklist\ncheck saved"), "old2", 23, 1000));
    const QList<indexer::SearchBuffer> buffers{{open, QStringLiteral("Checklist"), QStringLiteral("check draft"),}};
    const auto all = indexer::Database::searchVault(m_db_path, QStringLiteral("check"), buffers);
    QCOMPARE(all.notes.size(), 2);
    QCOMPARE(all.notes.front().path, open);
    QCOMPARE(all.notes.front().occurrences.size(), 1);
    QCOMPARE(all.notes.front().occurrences.front().after, QStringLiteral(" draft"));
    QCOMPARE(all.notes.last().path, closed);
    const auto stale = indexer::Database::searchVault(m_db_path, QStringLiteral("stale"), buffers);
    QVERIFY(stale.notes.isEmpty());
    const auto draft = indexer::Database::searchVault(m_db_path, QStringLiteral("draft"), buffers);
    QCOMPARE(draft.notes.size(), 1);
    QCOMPARE(draft.notes.front().path, open);
}

void TestFtsSync::vaultSearchDoesNotCreateOrFollowAnIndex() {
    const auto missing = m_temp_dir.filePath(QStringLiteral("missing.db"));
    QVERIFY(indexer::Database::searchVault(missing, QStringLiteral("check"), {}).indexUnavailable);
    QVERIFY(!QFile::exists(missing));
    const auto link = m_temp_dir.filePath(QStringLiteral("linked.db"));
#ifdef Q_OS_WIN
    if (QFile::link(m_db_path, link)) {
        QVERIFY(indexer::Database::searchVault(link, QStringLiteral("check"), {}).indexUnavailable);
    }
#else
    QVERIFY(QFile::link(m_db_path, link));
    QVERIFY(indexer::Database::searchVault(link, QStringLiteral("check"), {}).indexUnavailable);
#endif
}

void TestFtsSync::testUpdateSyncAndStaleTermRemoval() {
    QString path = QStringLiteral("recipes/pizza.md");
    QString body1 = QStringLiteral("# Pineapple Pizza\nA controversial debate.");
    QVERIFY(m_db.indexNote(path, body1, "hash1", body1.size(), 1000));

    // Confirm initial state
    QCOMPARE(m_db.search(QStringLiteral("Pineapple")).size(), 1);
    QCOMPARE(m_db.search(QStringLiteral("Pepperoni")).size(), 0);

    // Update note to completely remove Pineapple and replace with Pepperoni
    QString body2 = QStringLiteral("# Pepperoni Pizza\nA traditional spicy sausage favorite.");
    QVERIFY(m_db.indexNote(path, body2, "hash2", body2.size(), 2000));

    // Stale term test: "Pineapple" MUST return 0 results
    auto stale_results = m_db.search(QStringLiteral("Pineapple"));
    QCOMPARE(stale_results.size(), 0);

    // New term test: "Pepperoni" MUST return 1 result
    auto new_results = m_db.search(QStringLiteral("Pepperoni"));
    QCOMPARE(new_results.size(), 1);
    QCOMPARE(new_results[0].title, QStringLiteral("Pepperoni Pizza"));
    QVERIFY(new_results[0].snippet.contains("<b>Pepperoni</b>"));
}

void TestFtsSync::testDeleteSync() {
    QString path = QStringLiteral("recipes/pizza.md");
    QString body = QStringLiteral("# Pepperoni Pizza\nA traditional spicy sausage favorite.");
    QVERIFY(m_db.indexNote(path, body, "hash2", body.size(), 2000));

    QCOMPARE(m_db.search(QStringLiteral("Pepperoni")).size(), 1);

    // Delete note
    QVERIFY(m_db.removeNote(path));

    // Search must return 0 results
    QCOMPARE(m_db.search(QStringLiteral("Pepperoni")).size(), 0);
    QCOMPARE(m_db.search(QStringLiteral("Pizza")).size(), 0);
}

void TestFtsSync::testRebuildRecovery() {
    QString path = QStringLiteral("notes/architecture.md");
    QString body = QStringLiteral("# Local First Architecture\nOffline storage with deterministic convergence.");
    QVERIFY(m_db.indexNote(path, body, "hash3", body.size(), 3000));

    // Execute rebuild
    QVERIFY(m_db.rebuildSearchIndex());

    // Search after rebuild
    auto results = m_db.search(QStringLiteral("deterministic"));
    QCOMPARE(results.size(), 1);
    QCOMPARE(results[0].path, path);
    QVERIFY(results[0].snippet.contains("<b>deterministic</b>"));
}

void TestFtsSync::testBacklinksAndTags() {
    QString path_a = QStringLiteral("work/ProjectA.md");
    QString body_a = QStringLiteral(
        "---\n"
        "tags: [finance, q4]\n"
        "---\n"
        "# Project Alpha\n"
        "This project depends on [[Architecture]] and links to [[Team Guide|Guidelines]].\n"
        "Status: #in-progress\n"
    );

    QVERIFY(m_db.indexNote(path_a, body_a, "hashA", body_a.size(), 1000));

    // Backlink checks
    auto backlinks_arch = m_db.getBacklinks(QStringLiteral("Architecture"));
    QCOMPARE(backlinks_arch.size(), 1);
    QCOMPARE(backlinks_arch[0], path_a);

    auto backlinks_team = m_db.getBacklinks(QStringLiteral("Team Guide"));
    QCOMPARE(backlinks_team.size(), 1);
    QCOMPARE(backlinks_team[0], path_a);

    // Forward link checks
    auto forward_links = m_db.getForwardLinks(path_a);
    QCOMPARE(forward_links.size(), 2);
    QVERIFY(forward_links.contains(QStringLiteral("Architecture")));
    QVERIFY(forward_links.contains(QStringLiteral("Team Guide")));

    // Tag checks
    auto tags = m_db.getTagsForNote(path_a);
    QVERIFY(tags.contains(QStringLiteral("finance")));
    QVERIFY(tags.contains(QStringLiteral("q4")));
    QVERIFY(tags.contains(QStringLiteral("in-progress")));

    auto notes_finance = m_db.getNotesForTag(QStringLiteral("finance"));
    QCOMPARE(notes_finance.size(), 1);
    QCOMPARE(notes_finance[0], path_a);
}

void TestFtsSync::testCanonicalBacklinksAfterNestedRename() {
    QVERIFY(m_db.indexNote("notes/Новое.md", "# Target", "target", 1, 1));
    const QString body = QStringLiteral("[[notes/Новое#heading|alias]] [local](../notes/Новое.md#block)");
    QVERIFY(m_db.indexNote("refs/source.md", body, "source", body.size(), 1));
    QCOMPARE(m_db.getBacklinks("notes/Новое.md"), QList<QString>{QStringLiteral("refs/source.md")});
    QCOMPARE(m_db.getBacklinks("Новое"), QList<QString>{QStringLiteral("refs/source.md")});
    QVERIFY(m_db.getBacklinks("notes/Old.md").isEmpty());
    QVERIFY(m_db.indexNote("other/Новое.md", "# Other", "other", 1, 1));
    QVERIFY(m_db.getBacklinks("Новое").isEmpty());
    QVERIFY(m_db.getBacklinks("other/Новое.md").isEmpty());
    QCOMPARE(m_db.getBacklinks("notes/Новое.md"), QList<QString>{QStringLiteral("refs/source.md")});
}

void TestFtsSync::testSyntaxDisambiguatesIdenticalLinkText() {
    QVERIFY(m_db.indexNote("a/Target.md", "A", "a", 1, 1));
    QVERIFY(m_db.indexNote("b/Target.md", "B", "b", 1, 1));
    const QString body = QStringLiteral("[[Target.md]] [local](Target.md)");
    QVERIFY(m_db.indexNote("a/source.md", body, "source", body.size(), 1));
    QCOMPARE(m_db.getBacklinks("a/Target.md"), QList<QString>{QStringLiteral("a/source.md")});
    QVERIFY(m_db.getBacklinks("b/Target.md").isEmpty());
    QVERIFY(m_db.getBacklinks("Target").isEmpty());
    QSqlQuery query(connection());
    QVERIFY(query.exec(QStringLiteral("SELECT count(*) FROM links WHERE source_path = 'a/source.md';")));
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toInt(), 2);
}

void TestFtsSync::testLegacyLinksSchemaMigration() {
    QVERIFY(m_db.indexNote("notes/Target.md", "# Target", "target", 1, 1));
    const QString body = QStringLiteral("# Source\n[[notes/Target]] [local](../notes/Target.md) `[[literal]]`");
    QVERIFY(m_db.indexNote("refs/source.md", body, "source", body.size(), 1));
    m_db.close();
    const QString legacy_name = QStringLiteral("legacy-links");
    {
        auto legacy = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), legacy_name);
        legacy.setDatabaseName(m_db_path);
        QVERIFY(legacy.open());
        QSqlQuery query(legacy);
        QVERIFY(query.exec(QStringLiteral("DROP TABLE links;")));
        QVERIFY(query.exec(QStringLiteral("CREATE TABLE links(source_path TEXT NOT NULL, target_path TEXT NOT NULL, "
            "target_anchor TEXT, alias TEXT, is_embed INTEGER DEFAULT 0, PRIMARY KEY(source_path,target_path,target_anchor));")));
        QVERIFY(query.exec(QStringLiteral("INSERT INTO links VALUES('refs/source.md','notes/Target','','',0);")));
        QVERIFY(query.exec(QStringLiteral("INSERT INTO links VALUES('refs/source.md','literal','','',0);")));
    }
    QSqlDatabase::removeDatabase(legacy_name);
    QVERIFY(m_db.open(m_db_path));
    QCOMPARE(m_db.getBacklinks("notes/Target.md"), QList<QString>{QStringLiteral("refs/source.md")});
    QVERIFY(m_db.getBacklinks("literal").isEmpty());
    QCOMPARE(m_db.search("Source").size(), 1);
    QSqlQuery query(connection());
    QVERIFY(query.exec(QStringLiteral("SELECT is_wikilink FROM links WHERE source_path = 'refs/source.md' ORDER BY is_wikilink;")));
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toInt(), 0);
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toInt(), 1);
    QVERIFY(!query.next());
}

void TestFtsSync::testUnicodeCaseCollision() {
    QString path_french = QStringLiteral("notes/résumé.md");
    QString body = QStringLiteral("# Mon Résumé\nTexte en français.");
    QVERIFY(m_db.indexNote(path_french, body, "hashF", body.size(), 1000));

    QString colliding;
    // Check uppercase Latin accent collision: RÉSUMÉ.md -> résumé.md
    QVERIFY(m_db.checkCaseCollision(QStringLiteral("notes/RÉSUMÉ.md"), colliding));
    QCOMPARE(colliding, path_french);

    // Check German collision: Straße.md vs STRASSE.md
    QString path_german = QStringLiteral("geo/Straße.md");
    QVERIFY(m_db.indexNote(path_german, "Straße", "hashG", 6, 2000));

    QString colliding_de;
    QVERIFY(m_db.checkCaseCollision(QStringLiteral("geo/STRASSE.md"), colliding_de));
    QCOMPARE(colliding_de, path_german);

    // Non-colliding path
    QString colliding_other;
    QCOMPARE(m_db.checkCaseCollision(QStringLiteral("notes/other.md"), colliding_other), false);
}

void TestFtsSync::testMetadataFailureRollsBack_data() {
    QTest::addColumn<QString>("operation");
    QTest::addColumn<bool>("remove");
    for (const auto &operation : {"DELETE ON links", "INSERT ON links", "DELETE ON tags", "INSERT ON tags"}) {
        QTest::newRow(operation) << QString::fromLatin1(operation) << false;
    }
    for (const auto &operation : {"DELETE ON notes", "DELETE ON links", "DELETE ON tags"}) {
        QTest::newRow(qPrintable(QStringLiteral("remove %1").arg(operation)))
            << QString::fromLatin1(operation) << true;
    }
}

void TestFtsSync::testMetadataFailureRollsBack() {
    QFETCH(QString, operation);
    QFETCH(bool, remove);
    const QString path = QStringLiteral("durable.md");
    const QString before = QStringLiteral("# Originalword\n[[OldTarget]] #oldtag");
    const QString after = QStringLiteral("# Replacementword\n[[NewTarget]] #newtag");
    QVERIFY(m_db.indexNote(path, before, "before", before.size(), 1));
    QSqlQuery fault(connection());
    QVERIFY2(fault.exec(QStringLiteral("CREATE TRIGGER fail_metadata BEFORE %1 BEGIN "
                                      "SELECT RAISE(ABORT, 'injected metadata failure'); END;").arg(operation)),
             qPrintable(fault.lastError().text()));

    const bool success = remove ? m_db.removeNote(path)
                                : m_db.indexNote(path, after, "after", after.size(), 2);
    QVERIFY(!success);
    QCOMPARE(m_db.search(QStringLiteral("Originalword")).size(), 1);
    QCOMPARE(m_db.search(QStringLiteral("Replacementword")).size(), 0);
    QCOMPARE(m_db.getForwardLinks(path), QList<QString>{QStringLiteral("OldTarget")});
    QCOMPARE(m_db.getTagsForNote(path), QList<QString>{QStringLiteral("oldtag")});

    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER fail_metadata;")));
    QVERIFY(m_db.indexNote(path, after, "after", after.size(), 2));
    QCOMPARE(m_db.search(QStringLiteral("Replacementword")).size(), 1);
}

void TestFtsSync::testCommitFailureRollsBack() {
    const QString path = QStringLiteral("durable.md");
    QVERIFY(m_db.indexNote(path, "Originalword [[OldTarget]] #oldtag", "before", 1, 1));
    QSqlQuery fault(connection());
    QVERIFY(fault.exec(QStringLiteral("CREATE TABLE commit_fault(value TEXT REFERENCES notes(id) "
                                     "DEFERRABLE INITIALLY DEFERRED);")));
    QVERIFY(fault.exec(QStringLiteral("CREATE TRIGGER fail_commit AFTER UPDATE ON notes BEGIN "
                                     "INSERT INTO commit_fault VALUES('missing-note'); END;")));
    QVERIFY(!m_db.indexNote(path, "Replacementword [[NewTarget]] #newtag", "after", 2, 2));
    QCOMPARE(m_db.search(QStringLiteral("Originalword")).size(), 1);
    QCOMPARE(m_db.getForwardLinks(path), QList<QString>{QStringLiteral("OldTarget")});
    QCOMPARE(m_db.getTagsForNote(path), QList<QString>{QStringLiteral("oldtag")});
    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER fail_commit;")));
    QVERIFY(m_db.indexNote(path, "Replacementword", "after", 2, 2));
}

void TestFtsSync::testNestedTransactionIsNotCommitted() {
    auto db = connection();
    QVERIFY(db.transaction());
    QVERIFY(!m_db.indexNote("nested.md", "Nestedword", "hash", 1, 1));
    QVERIFY(!m_db.removeNote("nested.md"));
    QVERIFY(db.rollback());
    QCOMPARE(m_db.search(QStringLiteral("Nestedword")).size(), 0);
    QVERIFY(m_db.indexNote("nested.md", "Nestedword", "hash", 1, 1));
}

void TestFtsSync::testSchemaFailureClosesDatabase() {
    m_db.close();
    QVERIFY(QFile::remove(m_db_path));
    const QString name = QStringLiteral("schema-fault");
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(m_db_path);
        QVERIFY(db.open());
        QSqlQuery q(db);
        QVERIFY(q.exec(QStringLiteral("CREATE VIEW links AS SELECT '' AS target_path;")));
    }
    QSqlDatabase::removeDatabase(name);
    QVERIFY(!m_db.open(m_db_path));
    QVERIFY(!m_db.isOpen());
    {
        auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(m_db_path);
        QVERIFY(db.open());
        QSqlQuery q(db);
        QVERIFY(q.exec(QStringLiteral("SELECT count(*) FROM sqlite_master WHERE name = 'notes';")));
        QVERIFY(q.next());
        QCOMPARE(q.value(0).toInt(), 0);
    }
    QSqlDatabase::removeDatabase(name);
}

QTEST_MAIN(TestFtsSync)
#include "test_fts_sync.moc"
