#include "core/vault.hpp"
#include "core/atomic_file.hpp"
#include "sync/change_queue.hpp"
#include "sync/document_handle.hpp"
#include "sync/sync_session.hpp"
#include "sync/checkpoint_recovery.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopedValueRollback>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <functional>
#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <fcntl.h>
#include <utility>
#include <sys/types.h>
extern "C" uid_t geteuid(void) noexcept;
#include <cerrno>

using namespace lotus_sync;

namespace {
std::function<void()> beforeNoteOpen;
std::function<int(const char *)> failOpenAt;
}

extern "C" int __real_openat(int directory, const char *path, int flags, ...);
extern "C" int __wrap_openat(int directory, const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list arguments;
        va_start(arguments, flags);
        mode = static_cast<mode_t>(va_arg(arguments, int));
        va_end(arguments);
    }
    if (failOpenAt) {
        const auto failure = failOpenAt(path);
        if (failure) { errno = failure; return -1; }
    }
    if (beforeNoteOpen && std::strcmp(path, "raced.md") == 0) {
        auto hook = std::exchange(beforeNoteOpen, {});
        hook();
    }
    return (flags & O_CREAT) ? __real_openat(directory, path, flags, mode)
                             : __real_openat(directory, path, flags);
}

namespace {
const QString remoteVault = QStringLiteral("00000000-0000-4000-8000-000000000001");
const QString otherVault = QStringLiteral("00000000-0000-4000-8000-000000000002");
const QString remoteDocument = QStringLiteral("00000000-0000-4000-8000-000000000003");
const QUrl endpoint(QStringLiteral("https://sync.example"));

QByteArray bytes(const std::vector<uint8_t> &value) {
    return {reinterpret_cast<const char *>(value.data()), qsizetype(value.size())};
}

bool writeFile(const QString &path, const QByteArray &contents) {
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

class EnrollmentTransport final : public HttpSyncTransport {
public:
    explicit EnrollmentTransport(const QUrl &url = endpoint) : HttpSyncTransport(url) {}
    [[nodiscard]] ServerState serverState() const override { return {}; }

    struct Attempt {
        QString vault;
        QString path;
        QString id;
    };
    QList<Attempt> attempts;
    QMap<QString, DocumentInfo> stored;
    bool loseFirstResponse{false};
    QString conflictCode{QStringLiteral("PATH_CONFLICT")};
    std::function<void()> duringPathLookup;
    std::function<void()> duringRegistration;
    bool loseFirstPush{false};
    QMap<QString, QPair<QString, QByteArray>> pushed;

    PushResult pushDelta(const QString &, const QString &id, quint64, qint64,
                         const QByteArray &delta, const QString &key) override {
        if (pushed.contains(key) && pushed.value(key) != qMakePair(id, delta))
            return {false, 0, 409, "IDEMPOTENCY_KEY_REUSED"};
        pushed.insert(key, {id, delta});
        if (std::exchange(loseFirstPush, false)) return {false, 0, 0, "Response lost after commit"};
        return {true, 1, 200, {}};
    }

    DocumentsResult listDocuments(const QString &, const QString &) override {
        return {true, 200, stored.values(), {}};
    }
    DocumentResult renameDocument(const QString &, const QString &id, const QString &path,
                                  qint64 version, const QString &) override {
        for (auto it = stored.begin(); it != stored.end(); ++it) {
            if (it->document_id != id) continue;
            if (it->version != version) return {false, 409, {}, "VERSION_CONFLICT", {}};
            auto info = it.value();
            stored.erase(it);
            info.path = path;
            ++info.version;
            stored.insert(path, info);
            return {true, 200, id, {}, info};
        }
        return {false, 404, {}, "NOT_FOUND", {}};
    }
    DocumentResult deleteDocument(const QString &, const QString &id, qint64 version, const QString &) override {
        for (auto &info : stored) {
            if (info.document_id != id) continue;
            if (info.version != version) return {false, 409, {}, "VERSION_CONFLICT", {}};
            info.deleted = true;
            ++info.version;
            return {true, 200, id, {}, info};
        }
        return {false, 404, {}, "NOT_FOUND", {}};
    }

    DocumentResult upsertDocument(const QString &, const QString &vault,
                                  const QString &path, const QString &id = QString()) override {
        attempts.append({vault, path, id});
        auto existing = stored.constFind(path);
        if (existing != stored.cend() && !id.isEmpty() && existing->document_id != id)
            return {false, 409, {}, conflictCode, {}};
        if (existing == stored.cend()) {
            const QString documentId = id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : id;
            stored.insert(path, {documentId, vault, path, 1, false});
        }
        if (id.isEmpty() && duringPathLookup) duringPathLookup();
        if (!id.isEmpty() && duringRegistration) duringRegistration();
        const auto info = stored.value(path);
        if (loseFirstResponse) {
            loseFirstResponse = false;
            return {false, 0, {}, QStringLiteral("Response lost after commit"), {}};
        }
        return {true, 201, info.document_id, {}, info};
    }
};

struct Fixture {
    QTemporaryDir directory;
    QString connection{QUuid::createUuid().toString(QUuid::WithoutBraces)};
    ChangeQueue queue{connection};
    core::Vault vault{directory.path()};

    bool open() { return directory.isValid() && queue.open(directory.filePath(QStringLiteral("queue.sqlite"))); }
    bool prepare(const QSet<QString> &owned = {}, QString *error = nullptr) {
        return SyncSession::prepareLocalDocuments(queue, vault, QStringLiteral("offline-vault"), owned, error);
    }
    QSqlDatabase database() const { return QSqlDatabase::database(connection); }
};

QSet<QString> changeIds(const QList<QueuedChange> &rows) {
    QSet<QString> ids;
    for (const auto &row : rows) ids.insert(row.change_id);
    return ids;
}
} // namespace

class TestSyncSession : public QObject {
    Q_OBJECT

private slots:
    void fileCreatedBeforeInitialPullKeepsIndependentHistory();
    void discoveryPreservesUntrackedInvalidUtf8();
    void pendingDeleteConflictMoveRecoversBeforeProjection();
    void inaccessibleTreeNeverPublishesDeletion_data();
    void inaccessibleTreeNeverPublishesDeletion();
    void republishAfterLostDeltaAckUsesNewRemoteNamespace();
    void ambiguousRenameNeverGuessesIdentity();
    void renamedEditedFileWaitsForExplicitAssociation();
    void explicitAssociationPreservesQueueAndRollsBack_data();
    void explicitAssociationPreservesQueueAndRollsBack();
    void explicitRenameRecoversMetadataFailure();
    void renameLinksResumeAfterFailure_data();
    void renameLinksResumeAfterFailure();
    void renameIncludesUntrackedAndExternalReferences();
    void editedPendingRenameResumesIncomingLinks();
    void editedPendingRenameRequiresExplicitAssociation();
    void explicitResolutionRejectsUnsafeDestinations_data();
    void explicitResolutionRejectsUnsafeDestinations();
    void restoreMissingKeepsIndependentHistory();
    void restoreMissingRetriesBaselineFailure();
    void ambiguityPreflightLeavesAllDocumentsUntouched();
    void confirmDeletionRequiresMissingSource();
    void duplicateKnownContentNeedsExplicitAssociation();
    void associationRejectsLegacyNormalizedOccupant();
    void moveCandidateInspectionNeverMaterializesOrMutates_data();
    void moveCandidateInspectionNeverMaterializesOrMutates();
    void externalAssociationRequiresNativeRecovery();
    void remoteImportRollsBackAllStateOnFailure();
    void deletedPathCanBeDiscoveredAgain();
    void republishingKeepsNamespaceImmutable();
    void discoveryHasNoIndependentOutboundHistory();
    void independentPathConflictPublishesPreservedCopy();
    void filesystemRenameAndDeleteKeepIdentity();
    void remoteRenameRetriesAfterMetadataFailure();
    void remoteDeletionRepublishesPendingHistory();
    void protectedRemoteDeletionIsDeferred();
    void changedBindingCannotConfirmInflightRegistration();
    void qtWhitespaceBaselineDoesNotRewriteUneditedFile();
    void unopenedUnicodeNoteKeepsBytesAndPublishesFullState();
    void lostRegistrationResponseRetriesStableIdentity();
    void sqliteEnrollmentFailure_data();
    void sqliteEnrollmentFailure();
    void initialSnapshotFailureKeepsFileAndRetries();
    void bootstrapBlocksEditsUntilAcknowledged();
    void unconfirmedDocumentsDoNotStarveConfirmedChanges();
    void namespaceMismatchMakesNoRequests_data();
    void namespaceMismatchMakesNoRequests();
    void unconfirmedInitialEndpointCanBeCorrected();
    void unsafeLegacyQueueCannotBind_data();
    void unsafeLegacyQueueCannotBind();
    void confirmationCannotRebindOrReviveDocument();
    void ownedPathsKeepEditorBaseline();
    void invalidUtf8AndSymlinksAreNotEnrolled();
    void lateSymlinkCannotSeedExternalContents();
    void pathCollisionRequiresActualEmptyOwnedDocument_data();
    void pathCollisionRequiresActualEmptyOwnedDocument();
    void textChangedDuringEmptyJoinKeepsMappingUnconfirmed();
    void legacyQueueMigrationPreservesChanges();
};

void TestSyncSession::fileCreatedBeforeInitialPullKeepsIndependentHistory() {
    Fixture fixture;
    QVERIFY(fixture.open());
    auto transport = std::make_shared<EnrollmentTransport>();
    transport->stored.insert("remote.md", {remoteDocument, remoteVault, "remote.md", 1, false});
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    const auto independent = QByteArray::fromHex("efbbbf") + QByteArray("external before pull\r\n");
    QVERIFY(writeFile(fixture.directory.filePath("remote.md"), independent));
    QVERIFY(fixture.prepare());
    QCOMPARE(fixture.queue.totalCount(), 0);
    auto source = SynchronizedDocument::create();
    const auto snapshot = fixture.queue.getDocumentSnapshot(remoteDocument);
    source.applyUpdate({snapshot.begin(), snapshot.end()});
    QCOMPARE(source.getText(), std::string());
    const auto preserved = QDir(fixture.directory.path()).entryList({"remote (conflict untracked-*).md"}, QDir::Files);
    QCOMPARE(preserved.size(), 1);
    QCOMPARE(readFile(fixture.directory.filePath(preserved.first())), independent);
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QVERIFY(changed.contains(remoteDocument));
}

void TestSyncSession::discoveryPreservesUntrackedInvalidUtf8() {
    Fixture fixture;
    QVERIFY(fixture.open());
    const QByteArray invalid = QByteArray::fromHex("fffe8000");
    QVERIFY(writeFile(fixture.directory.filePath("remote.md"), invalid));
    QVERIFY(fixture.prepare());
    auto transport = std::make_shared<EnrollmentTransport>();
    transport->stored.insert("remote.md", {remoteDocument, remoteVault, "remote.md", 1, false});
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    QCOMPARE(fixture.queue.getServerDocumentId("remote.md"), remoteDocument);
    QVERIFY(!QFileInfo::exists(fixture.directory.filePath("remote.md")));
    const auto preserved = QDir(fixture.directory.path()).entryList({"remote (conflict untracked-*).md"}, QDir::Files);
    QCOMPARE(preserved.size(), 1);
    QCOMPARE(readFile(fixture.directory.filePath(preserved.first())), invalid);
}

void TestSyncSession::pendingDeleteConflictMoveRecoversBeforeProjection() {
    Fixture fixture;
    QVERIFY(fixture.open());
    const auto original = QByteArray::fromHex("efbbbf") + QByteArray("local text\r\n");
    QVERIFY(writeFile(fixture.directory.filePath("note.md"), original));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("note.md");
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    transport->stored["note.md"].deleted = true;
    ++transport->stored["note.md"].version;
    const auto destination = QStringLiteral("note (conflict %1).md").arg(id);
    {
        QSqlQuery query(fixture.database());
        QVERIFY(query.exec("CREATE TRIGGER reject_move BEFORE UPDATE OF relative_path ON sync_local_documents "
                           "BEGIN SELECT RAISE(ABORT, 'injected move completion failure'); END"));
        QVERIFY(!session.reconcile("token", documents, &changed, &errors));
        QCOMPARE(fixture.queue.pendingDocumentMoves().size(), 1);
        QVERIFY(!QFileInfo::exists(fixture.directory.filePath("note.md")));
        QCOMPARE(readFile(fixture.directory.filePath(destination)), original);
        QVERIFY(query.exec("DROP TRIGGER reject_move"));
    }
    fixture.queue.close();
    QVERIFY(fixture.queue.open(fixture.directory.filePath("queue.sqlite")));
    QString error;
    QVERIFY2(SyncSession::recoverLocalMetadata(fixture.queue, fixture.vault, &error), qPrintable(error));
    QVERIFY(fixture.queue.pendingDocumentMoves().isEmpty());
    QCOMPARE(fixture.queue.document(id)->relative_path, destination);
    QVERIFY(!QFileInfo::exists(fixture.directory.filePath("note.md")));
    QVERIFY(fixture.prepare());
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QCOMPARE(fixture.queue.documents().size(), 1);
    QCOMPARE(fixture.queue.document(id)->relative_path, destination);
    QVERIFY(!fixture.queue.document(id)->deleted);
    QCOMPARE(readFile(fixture.directory.filePath(destination)), original);
}

void TestSyncSession::inaccessibleTreeNeverPublishesDeletion_data() {
    QTest::addColumn<int>("failure");
    QTest::newRow("permission-denied") << EACCES;
    QTest::newRow("io-error") << EIO;
}

void TestSyncSession::inaccessibleTreeNeverPublishesDeletion() {
    QFETCH(int, failure);
    if (::geteuid() == 0) QSKIP("The traversal omission requires an unprivileged test user");
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("hidden/note.md"), "durable text"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("hidden/note.md");
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    const auto directory = fixture.directory.filePath("hidden");
    QVERIFY(QFile::setPermissions(directory, {}));
    const bool omitted = !fixture.vault.scanMarkdownFiles().contains("hidden/note.md");
    QScopedValueRollback fault(failOpenAt, std::function<int(const char *)>([failure](const char *path) {
        return std::strcmp(path, "hidden") == 0 ? failure : 0;
    }));
    QString error;
    const bool prepared = fixture.prepare({}, &error);
    QVERIFY(QFile::setPermissions(directory, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    QVERIFY(omitted);
    QVERIFY(!prepared);
    QVERIFY(!error.isEmpty());
    QVERIFY(!fixture.queue.document(id)->deleted);
    QVERIFY(!transport->stored.value("hidden/note.md").deleted);
    failOpenAt = {};
    QVERIFY(fixture.prepare());
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QVERIFY(!transport->stored.value("hidden/note.md").deleted);
}

void TestSyncSession::republishAfterLostDeltaAckUsesNewRemoteNamespace() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("note.md"), "durable local text"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("note.md");
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    const auto original_rows = fixture.queue.peekPending();
    const auto original_remote = fixture.queue.document(id)->server_id;
    transport->loseFirstPush = true;
    SyncEngine engine(fixture.queue, transport);
    QString error;
    QCOMPARE(engine.flushPendingQueue(50, false, &error), 0);
    QVERIFY(!error.isEmpty());
    QCOMPARE(transport->pushed.size(), 1);
    transport->stored["note.md"].deleted = true;
    ++transport->stored["note.md"].version;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    const auto new_remote = fixture.queue.document(id)->server_id;
    QVERIFY(new_remote != original_remote);
    const auto recovered_rows = fixture.queue.peekPending();
    for (const auto &row : original_rows) QVERIFY(changeIds(recovered_rows).contains(row.change_id));
    QVERIFY(engine.flushPendingQueue(50, false, &error) > 0);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(fixture.queue.totalCount(), 0);
    bool recovered_key = false;
    for (auto it = transport->pushed.cbegin(); it != transport->pushed.cend(); ++it)
        recovered_key |= it->first == new_remote && it.key().startsWith(QStringLiteral("republished:"));
    QVERIFY(recovered_key);
}

void TestSyncSession::ambiguousRenameNeverGuessesIdentity() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("one.md"), "same bytes"));
    QVERIFY(writeFile(fixture.directory.filePath("two.md"), "same bytes"));
    QVERIFY(fixture.prepare());
    const auto one = fixture.queue.getLocalDocumentId("one.md");
    const auto two = fixture.queue.getLocalDocumentId("two.md");
    QVERIFY(QFile::remove(fixture.directory.filePath("one.md")));
    QVERIFY(QFile::remove(fixture.directory.filePath("two.md")));
    QVERIFY(writeFile(fixture.directory.filePath("renamed.md"), "same bytes"));
    QString error;
    QVERIFY(!fixture.prepare({}, &error));
    QVERIFY(error.contains("Ambiguous rename"));
    QCOMPARE(fixture.queue.getLocalDocumentId("one.md"), one);
    QCOMPARE(fixture.queue.getLocalDocumentId("two.md"), two);
    QVERIFY(!fixture.queue.document(one)->deleted);
    QVERIFY(!fixture.queue.document(two)->deleted);
    QCOMPARE(readFile(fixture.directory.filePath("renamed.md")), QByteArray("same bytes"));
}

void TestSyncSession::renamedEditedFileWaitsForExplicitAssociation() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "original history"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto original = fixture.queue.getDocumentSnapshot(id);
    const auto changes = changeIds(fixture.queue.peekPending());
    QVERIFY(QFile::rename(fixture.directory.filePath("before.md"), fixture.directory.filePath("after.md")));
    QVERIFY(writeFile(fixture.directory.filePath("after.md"), "original history with external edits"));
    QString error;
    QVERIFY(!fixture.prepare({}, &error));
    QVERIFY(error.contains("Ambiguous rename"));
    QCOMPARE(fixture.queue.getLocalDocumentId("before.md"), id);
    QVERIFY(fixture.queue.getLocalDocumentId("after.md").isEmpty());
    QVERIFY(!fixture.queue.document(id)->deleted);
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), original);
    QCOMPARE(changeIds(fixture.queue.peekPending()), changes);
}

void TestSyncSession::explicitAssociationPreservesQueueAndRollsBack_data() {
    QTest::addColumn<QString>("trigger");
    QTest::newRow("metadata") << QStringLiteral("BEFORE UPDATE OF relative_path ON sync_local_documents");
    QTest::newRow("snapshot") << QStringLiteral("BEFORE UPDATE ON sync_document_snapshots");
    QTest::newRow("queued-delta") << QStringLiteral("BEFORE INSERT ON sync_change_queue");
    QTest::newRow("file-baseline") << QStringLiteral("BEFORE UPDATE ON sync_document_files");
}

void TestSyncSession::explicitAssociationPreservesQueueAndRollsBack() {
    QFETCH(QString, trigger);
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "original history"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    QVERIFY(fixture.queue.setDocumentCursor(id, 17));
    const auto previous = fixture.queue.getDocumentSnapshot(id);
    const auto previous_hash = fixture.queue.getDocumentFileHash(id);
    const auto changes = fixture.queue.peekPending();
    const auto edited = QByteArray::fromHex("efbbbf") + QByteArray("original history with external edits\r\n");
    QVERIFY(QFile::rename(fixture.directory.filePath("before.md"), fixture.directory.filePath("after.md")));
    QVERIFY(writeFile(fixture.directory.filePath("after.md"), edited));
    {
        QSqlQuery query(fixture.database());
        QVERIFY(query.exec("CREATE TRIGGER reject_association " + trigger
                           + " BEGIN SELECT RAISE(ABORT, 'injected association failure'); END"));
        QString error;
        QVERIFY(!SyncSession::associateExternalMove(fixture.queue, fixture.vault, id, "after.md", &error));
        QVERIFY(error.contains("injected association failure"));
        QCOMPARE(fixture.queue.document(id)->relative_path, QString("before.md"));
        QCOMPARE(fixture.queue.getDocumentSnapshot(id), previous);
        QCOMPARE(fixture.queue.getDocumentFileHash(id), previous_hash);
        QCOMPARE(changeIds(fixture.queue.peekPending()), changeIds(changes));
        QCOMPARE(readFile(fixture.directory.filePath("after.md")), edited);
        QVERIFY(query.exec("DROP TRIGGER reject_association"));
    }
    fixture.queue.close();
    QVERIFY(fixture.queue.open(fixture.directory.filePath("queue.sqlite")));
    QString error;
    QVERIFY2(SyncSession::associateExternalMove(fixture.queue, fixture.vault, id, "after.md", &error), qPrintable(error));
    QCOMPARE(fixture.queue.getLocalDocumentId("after.md"), id);
    QVERIFY(fixture.queue.getLocalDocumentId("before.md").isEmpty());
    QCOMPARE(fixture.queue.getDocumentCursor(id), int64_t(17));
    const auto rows = fixture.queue.peekPending();
    QCOMPARE(rows.size(), changes.size() + 1);
    for (const auto &change : changes) {
        const auto retained = std::find_if(rows.begin(), rows.end(), [&](const auto &row) { return row.change_id == change.change_id; });
        QVERIFY(retained != rows.end());
        QCOMPARE(retained->delta_blob, change.delta_blob);
        QCOMPARE(retained->document_id, id);
    }
    auto replica = SynchronizedDocument::create();
    replica.applyUpdate({previous.begin(), previous.end()});
    const auto delta = rows.last().delta_blob;
    replica.applyUpdate({delta.begin(), delta.end()});
    QCOMPARE(replica.getText(), std::string("original history with external edits\n"));
    fixture.queue.close();
    QVERIFY(fixture.queue.open(fixture.directory.filePath("queue.sqlite")));
    QVERIFY2(fixture.prepare({}, &error), qPrintable(error));
    QCOMPARE(fixture.queue.documents().size(), 1);
    QCOMPARE(fixture.queue.totalCount(), rows.size());
    QCOMPARE(readFile(fixture.directory.filePath("after.md")), edited);
}

void TestSyncSession::explicitRenameRecoversMetadataFailure() {
    Fixture fixture;
    QVERIFY(fixture.open());
    const auto original = QByteArray::fromHex("efbbbf") + QByteArray("original\r\n");
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), original));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto snapshot = fixture.queue.getDocumentSnapshot(id);
    const auto changes = changeIds(fixture.queue.peekPending());
    {
        QSqlQuery query(fixture.database());
        QVERIFY(query.exec("CREATE TRIGGER reject_rename BEFORE UPDATE OF relative_path ON sync_local_documents "
                           "BEGIN SELECT RAISE(ABORT, 'injected rename failure'); END"));
        QString error;
        QVERIFY(!SyncSession::renameLocalDocument(fixture.queue, fixture.vault, id, QString::fromUtf8("notes/caf\xc3\xa9.md"), &error));
        QVERIFY(error.contains("injected rename failure"));
        QCOMPARE(fixture.queue.pendingDocumentMoves().size(), 1);
        QVERIFY(!QFileInfo::exists(fixture.directory.filePath("before.md")));
        QCOMPARE(readFile(fixture.directory.filePath(QString::fromUtf8("notes/caf\xc3\xa9.md"))), original);
        QVERIFY(query.exec("DROP TRIGGER reject_rename"));
    }
    fixture.queue.close();
    QVERIFY(fixture.queue.open(fixture.directory.filePath("queue.sqlite")));
    QString error;
    QVERIFY2(SyncSession::recoverLocalMetadata(fixture.queue, fixture.vault, &error), qPrintable(error));
    QCOMPARE(fixture.queue.getLocalDocumentId(QString::fromUtf8("notes/caf\xc3\xa9.md")), id);
    QVERIFY(fixture.queue.pendingDocumentMoves().isEmpty());
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), snapshot);
    QCOMPARE(changeIds(fixture.queue.peekPending()), changes);
}

void TestSyncSession::renameLinksResumeAfterFailure_data() {
    QTest::addColumn<bool>("projection_failure");
    QTest::newRow("metadata-commit") << false;
    QTest::newRow("projection-acknowledgement") << true;
}

void TestSyncSession::renameLinksResumeAfterFailure() {
    QFETCH(bool, projection_failure);
    Fixture fixture;
    QVERIFY(fixture.open());
    const auto original = QByteArray::fromHex("efbbbf") + QByteArray("unchanged\r\n[[before]]\nlast\r\n");
    auto expected = original;
    expected.replace("[[before]]", "[[after]]");
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "target"));
    QVERIFY(writeFile(fixture.directory.filePath("reference.md"), original));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto ref = fixture.queue.getLocalDocumentId("reference.md");
    const auto snapshot = fixture.queue.getDocumentSnapshot(ref);
    const auto old_changes = changeIds(fixture.queue.peekPending());
    {
        QSqlQuery query(fixture.database());
        const auto statement = projection_failure
            ? "CREATE TRIGGER fail_rename_links BEFORE DELETE ON sync_rename_link_updates BEGIN SELECT RAISE(ABORT, 'projection ack'); END"
            : "CREATE TRIGGER fail_rename_links BEFORE UPDATE OF relative_path ON sync_local_documents BEGIN SELECT RAISE(ABORT, 'rename commit'); END";
        QVERIFY(query.exec(statement));
        QString error;
        QVERIFY(!SyncSession::renameLocalDocument(fixture.queue, fixture.vault, id, "after.md", &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(readFile(fixture.directory.filePath("after.md")), QByteArray("target"));
        QCOMPARE(readFile(fixture.directory.filePath("reference.md")), projection_failure ? expected : original);
        if (!projection_failure) {
            QCOMPARE(fixture.queue.getDocumentSnapshot(ref), snapshot);
            QCOMPARE(changeIds(fixture.queue.peekPending()), old_changes);
            QCOMPARE(fixture.queue.pendingDocumentMoves().size(), 1);
        } else QCOMPARE(fixture.queue.pendingRenameLinkProjections().size(), 1);
        QVERIFY(query.exec("DROP TRIGGER fail_rename_links"));
    }
    fixture.queue.close();
    QVERIFY(fixture.queue.open(fixture.directory.filePath("queue.sqlite")));
    QString error;
    QVERIFY2(SyncSession::recoverLocalMetadata(fixture.queue, fixture.vault, &error), qPrintable(error));
    QCOMPARE(fixture.queue.getLocalDocumentId("after.md"), id);
    QCOMPARE(readFile(fixture.directory.filePath("reference.md")), expected);
    QVERIFY(fixture.queue.pendingDocumentMoves().isEmpty());
    QVERIFY(fixture.queue.pendingRenameLinkProjections(true).isEmpty());
    const auto committed_changes = changeIds(fixture.queue.peekPending());
    QCOMPARE(committed_changes.size(), old_changes.size() + 1);
    QVERIFY((old_changes - committed_changes).isEmpty());
    QVERIFY2(SyncSession::recoverLocalMetadata(fixture.queue, fixture.vault, &error), qPrintable(error));
    QCOMPARE(changeIds(fixture.queue.peekPending()), committed_changes);
    auto state = SynchronizedDocument::create();
    const auto final_snapshot = fixture.queue.getDocumentSnapshot(ref);
    state.applyUpdate({final_snapshot.begin(), final_snapshot.end()});
    QCOMPARE(QString::fromStdString(state.getText()), QString("unchanged\n[[after]]\nlast\n"));
}

void TestSyncSession::renameIncludesUntrackedAndExternalReferences() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "target"));
    QVERIFY(writeFile(fixture.directory.filePath("reference.md"), "[[before]]\nbase"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto ref = fixture.queue.getLocalDocumentId("reference.md");
    QVERIFY(writeFile(fixture.directory.filePath("reference.md"), "[[before]]\nexternal edit"));
    QVERIFY(writeFile(fixture.directory.filePath("untracked.md"), "[[before]]\nnew note"));
    const auto invalid = QByteArray("\xff[[before]]");
    QVERIFY(writeFile(fixture.directory.filePath("invalid.md"), invalid));
    QString error;
    QVERIFY2(SyncSession::renameLocalDocument(fixture.queue, fixture.vault, id, "after.md", &error), qPrintable(error));
    QCOMPARE(readFile(fixture.directory.filePath("reference.md")), QByteArray("[[after]]\nexternal edit"));
    QCOMPARE(readFile(fixture.directory.filePath("untracked.md")), QByteArray("[[after]]\nnew note"));
    QCOMPARE(readFile(fixture.directory.filePath("invalid.md")), invalid);
    QCOMPARE(fixture.queue.getLocalDocumentId("reference.md"), ref);
    const auto new_id = fixture.queue.getLocalDocumentId("untracked.md");
    QVERIFY(!new_id.isEmpty());
    QVERIFY(new_id != ref && new_id != id);
}

void TestSyncSession::editedPendingRenameResumesIncomingLinks() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "[[before]]\noriginal"));
    QVERIFY(writeFile(fixture.directory.filePath("reference.md"), "[[before]]\nreference"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    {
        QSqlQuery query(fixture.database());
        QVERIFY(query.exec("CREATE TRIGGER reject_rename BEFORE UPDATE OF relative_path ON sync_local_documents "
                           "BEGIN SELECT RAISE(ABORT, 'rename commit'); END"));
        QString error;
        QVERIFY(!SyncSession::renameLocalDocument(fixture.queue, fixture.vault, id, "after.md", &error));
        QVERIFY(query.exec("DROP TRIGGER reject_rename"));
    }
    QVERIFY(writeFile(fixture.directory.filePath("after.md"), "[[before]]\nexternal edit"));
    QString error;
    QVERIFY2(SyncSession::associateExternalMove(fixture.queue, fixture.vault, id, "after.md", &error), qPrintable(error));
    QCOMPARE(readFile(fixture.directory.filePath("reference.md")), QByteArray("[[after]]\nreference"));
    QCOMPARE(readFile(fixture.directory.filePath("after.md")), QByteArray("[[after]]\nexternal edit"));
    QVERIFY(fixture.queue.pendingDocumentMoves().isEmpty());
    QVERIFY(fixture.queue.pendingRenameLinkProjections(true).isEmpty());
    QCOMPARE(fixture.queue.getLocalDocumentId("after.md"), id);
    const auto committed = changeIds(fixture.queue.peekPending());
    QVERIFY2(SyncSession::recoverLocalMetadata(fixture.queue, fixture.vault, &error), qPrintable(error));
    QCOMPARE(changeIds(fixture.queue.peekPending()), committed);
}

void TestSyncSession::editedPendingRenameRequiresExplicitAssociation() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "original"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto original = fixture.queue.getDocumentSnapshot(id);
    {
        QSqlQuery query(fixture.database());
        QVERIFY(query.exec("CREATE TRIGGER reject_rename BEFORE UPDATE OF relative_path ON sync_local_documents "
                           "BEGIN SELECT RAISE(ABORT, 'injected rename failure'); END"));
        QString error;
        QVERIFY(!SyncSession::renameLocalDocument(fixture.queue, fixture.vault, id, "after.md", &error));
        QVERIFY(writeFile(fixture.directory.filePath("after.md"), "original with late edits"));
        QVERIFY(query.exec("DROP TRIGGER reject_rename"));
    }
    fixture.queue.close();
    QVERIFY(fixture.queue.open(fixture.directory.filePath("queue.sqlite")));
    QString error;
    QSet<QString> blocked{QStringLiteral("stale-output")};
    QVERIFY(!SyncSession::recoverLocalMetadata(fixture.queue, fixture.vault, &error, &blocked));
    QVERIFY(error.contains("differs"));
    QCOMPARE(blocked, QSet<QString>{id});
    QVERIFY(!SyncSession::confirmLocalDeletion(fixture.queue, fixture.vault, id, &error));
    QCOMPARE(fixture.queue.pendingDocumentMoves().size(), 1);
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), original);
    QVERIFY2(SyncSession::associateExternalMove(fixture.queue, fixture.vault, id, "after.md", &error), qPrintable(error));
    QCOMPARE(fixture.queue.getLocalDocumentId("after.md"), id);
    QVERIFY(fixture.queue.pendingDocumentMoves().isEmpty());
    QVERIFY(SyncSession::recoverLocalMetadata(fixture.queue, fixture.vault, &error, &blocked));
    QVERIFY(blocked.isEmpty());
    QVERIFY(fixture.prepare());
    QCOMPARE(readFile(fixture.directory.filePath("after.md")), QByteArray("original with late edits"));
    auto replica = SynchronizedDocument::create();
    const auto snapshot = fixture.queue.getDocumentSnapshot(id);
    replica.applyUpdate({snapshot.begin(), snapshot.end()});
    QCOMPARE(replica.getText(), std::string("original with late edits"));
}

void TestSyncSession::explicitResolutionRejectsUnsafeDestinations_data() {
    QTest::addColumn<QString>("destination");
    QTest::newRow("traversal") << QStringLiteral("../outside.md");
    QTest::newRow("metadata") << QStringLiteral(".lotus/secret.md");
    QTest::newRow("non-markdown") << QStringLiteral("note.txt");
    QTest::newRow("occupied") << QStringLiteral("occupied.md");
    QTest::newRow("normalized-equivalent") << QString::fromUtf8("cafe\xcc\x81.md");
    QTest::newRow("symlink") << QStringLiteral("linked.md");
}

void TestSyncSession::explicitResolutionRejectsUnsafeDestinations() {
    QFETCH(QString, destination);
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "source"));
    QVERIFY(writeFile(fixture.directory.filePath("occupied.md"), "independent"));
    QVERIFY(writeFile(fixture.directory.filePath(QString::fromUtf8("caf\xc3\xa9.md")), "unicode independent"));
    QVERIFY(fixture.prepare());
    QVERIFY(QFile::link(fixture.directory.filePath("occupied.md"), fixture.directory.filePath("linked.md")));
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto count = fixture.queue.totalCount();
    QString error;
    QVERIFY(!SyncSession::renameLocalDocument(fixture.queue, fixture.vault, id, destination, &error));
    QVERIFY(!error.isEmpty());
    QCOMPARE(fixture.queue.document(id)->relative_path, QString("before.md"));
    QCOMPARE(fixture.queue.totalCount(), count);
    QCOMPARE(readFile(fixture.directory.filePath("before.md")), QByteArray("source"));
    QCOMPARE(readFile(fixture.directory.filePath("occupied.md")), QByteArray("independent"));
    QVERIFY(fixture.queue.pendingDocumentMoves().isEmpty());
}

void TestSyncSession::restoreMissingKeepsIndependentHistory() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "durable original"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto snapshot = fixture.queue.getDocumentSnapshot(id);
    const auto changes = changeIds(fixture.queue.peekPending());
    QVERIFY(QFile::rename(fixture.directory.filePath("before.md"), fixture.directory.filePath("after.md")));
    QVERIFY(writeFile(fixture.directory.filePath("after.md"), "separate external history"));
    QString error;
    QVERIFY2(SyncSession::restoreMissingDocument(fixture.queue, fixture.vault, id, &error), qPrintable(error));
    QCOMPARE(readFile(fixture.directory.filePath("before.md")), QByteArray("durable original"));
    QCOMPARE(readFile(fixture.directory.filePath("after.md")), QByteArray("separate external history"));
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), snapshot);
    QCOMPARE(changeIds(fixture.queue.peekPending()), changes);
    QVERIFY(SyncSession::restoreMissingDocument(fixture.queue, fixture.vault, id, &error));
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "late replacement"));
    QVERIFY(!SyncSession::restoreMissingDocument(fixture.queue, fixture.vault, id, &error));
    QVERIFY(fixture.prepare());
    const auto independent_id = fixture.queue.getLocalDocumentId("after.md");
    QVERIFY(!independent_id.isEmpty());
    QVERIFY(independent_id != id);
    QCOMPARE(fixture.queue.getLocalDocumentId("before.md"), id);
}

void TestSyncSession::restoreMissingRetriesBaselineFailure() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "durable original"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto changes = changeIds(fixture.queue.peekPending());
    QVERIFY(QFile::rename(fixture.directory.filePath("before.md"), fixture.directory.filePath("after.md")));
    QVERIFY(writeFile(fixture.directory.filePath("after.md"), "separate external version"));
    {
        QSqlQuery query(fixture.database());
        QVERIFY(query.exec("CREATE TRIGGER reject_restore BEFORE UPDATE ON sync_document_files "
                           "BEGIN SELECT RAISE(ABORT, 'injected restore failure'); END"));
        QString error;
        QVERIFY(!SyncSession::restoreMissingDocument(fixture.queue, fixture.vault, id, &error));
        QVERIFY(error.contains("injected restore failure"));
        QCOMPARE(readFile(fixture.directory.filePath("before.md")), QByteArray("durable original"));
        QCOMPARE(readFile(fixture.directory.filePath("after.md")), QByteArray("separate external version"));
        QVERIFY(query.exec("DROP TRIGGER reject_restore"));
    }
    fixture.queue.close();
    QVERIFY(fixture.queue.open(fixture.directory.filePath("queue.sqlite")));
    QString error;
    QVERIFY2(SyncSession::restoreMissingDocument(fixture.queue, fixture.vault, id, &error), qPrintable(error));
    QCOMPARE(changeIds(fixture.queue.peekPending()), changes);
    QCOMPARE(fixture.queue.getDocumentFileHash(id), QCryptographicHash::hash(QByteArray("durable original"), QCryptographicHash::Sha256));
    QVERIFY(fixture.prepare());
    QVERIFY(fixture.queue.getLocalDocumentId("after.md") != id);
}

void TestSyncSession::ambiguityPreflightLeavesAllDocumentsUntouched() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("a.md"), "first missing"));
    QVERIFY(writeFile(fixture.directory.filePath("b.md"), "duplicate"));
    QVERIFY(writeFile(fixture.directory.filePath("c.md"), "duplicate"));
    QVERIFY(fixture.prepare());
    const auto records = fixture.queue.documents();
    const auto changes = changeIds(fixture.queue.peekPending());
    QVERIFY(QFile::remove(fixture.directory.filePath("a.md")));
    QVERIFY(QFile::remove(fixture.directory.filePath("b.md")));
    QVERIFY(QFile::remove(fixture.directory.filePath("c.md")));
    QVERIFY(writeFile(fixture.directory.filePath("renamed.md"), "duplicate"));
    QString error;
    QVERIFY(!fixture.prepare({}, &error));
    for (const auto &record : records) {
        const auto current = fixture.queue.document(record.local_id);
        QVERIFY(current.has_value());
        QVERIFY(!current->deleted);
        QCOMPARE(current->relative_path, record.relative_path);
    }
    QCOMPARE(changeIds(fixture.queue.peekPending()), changes);
    QVERIFY(fixture.queue.getLocalDocumentId("renamed.md").isEmpty());
}

void TestSyncSession::confirmDeletionRequiresMissingSource() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "original"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto snapshot = fixture.queue.getDocumentSnapshot(id);
    QString error;
    QVERIFY(!SyncSession::confirmLocalDeletion(fixture.queue, fixture.vault, id, &error));
    QVERIFY(!fixture.queue.document(id)->deleted);
    QVERIFY(QFile::rename(fixture.directory.filePath("before.md"), fixture.directory.filePath("after.md")));
    QVERIFY(writeFile(fixture.directory.filePath("after.md"), "independent"));
    QVERIFY2(SyncSession::confirmLocalDeletion(fixture.queue, fixture.vault, id, &error), qPrintable(error));
    QVERIFY(fixture.queue.document(id)->deleted);
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), snapshot);
    QVERIFY(fixture.prepare());
    QVERIFY(fixture.queue.getLocalDocumentId("after.md") != id);
    QCOMPARE(readFile(fixture.directory.filePath("after.md")), QByteArray("independent"));
}

void TestSyncSession::duplicateKnownContentNeedsExplicitAssociation() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "same"));
    QVERIFY(writeFile(fixture.directory.filePath("existing.md"), "same"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    QVERIFY(QFile::rename(fixture.directory.filePath("before.md"), fixture.directory.filePath("after.md")));
    QString error;
    QVERIFY(!fixture.prepare({}, &error));
    QVERIFY(error.contains("Ambiguous rename"));
    QVERIFY(!fixture.queue.document(id)->deleted);
    QCOMPARE(fixture.queue.document(id)->relative_path, QString("before.md"));
    QVERIFY2(SyncSession::associateExternalMove(fixture.queue, fixture.vault, id, "after.md", &error), qPrintable(error));
    QCOMPARE(fixture.queue.getLocalDocumentId("after.md"), id);
    QVERIFY(fixture.prepare());
}

void TestSyncSession::associationRejectsLegacyNormalizedOccupant() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "source"));
    const auto occupied = QString::fromUtf8("caf\xc3\xa9.md");
    const auto legacy = QString::fromUtf8("cafe\xcc\x81.md");
    QVERIFY(writeFile(fixture.directory.filePath(occupied), "independent history"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto occupant = fixture.queue.getLocalDocumentId(occupied);
    QVERIFY(fixture.queue.updateDocumentMetadata(occupant, legacy, false, 0));
    QVERIFY(QFile::remove(fixture.directory.filePath("before.md")));
    const auto changes = changeIds(fixture.queue.peekPending());
    QString error;
    QVERIFY(!SyncSession::associateExternalMove(fixture.queue, fixture.vault, id, occupied, &error));
    QVERIFY(error.contains("tracked document"));
    QCOMPARE(fixture.queue.document(id)->relative_path, QString("before.md"));
    QCOMPARE(fixture.queue.document(occupant)->relative_path, legacy);
    QCOMPARE(changeIds(fixture.queue.peekPending()), changes);
    QCOMPARE(readFile(fixture.directory.filePath(occupied)), QByteArray("independent history"));
}

void TestSyncSession::moveCandidateInspectionNeverMaterializesOrMutates_data() {
    QTest::addColumn<QByteArray>("candidate");
    QTest::newRow("same-bytes") << QByteArray("original history");
    QTest::newRow("edited") << QByteArray("original history with external edits");
}

void TestSyncSession::moveCandidateInspectionNeverMaterializesOrMutates() {
    QFETCH(QByteArray, candidate);
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "original history"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto snapshot = fixture.queue.getDocumentSnapshot(id);
    const auto changes = changeIds(fixture.queue.peekPending());
    QVERIFY(QFile::rename(fixture.directory.filePath("before.md"), fixture.directory.filePath("after.markdown")));
    QVERIFY(writeFile(fixture.directory.filePath("after.markdown"), candidate));
    fixture.queue.close();
    QVERIFY(fixture.queue.open(fixture.directory.filePath("queue.sqlite")));
    QSet<QString> missing;
    QStringList untracked;
    QString error;
    QVERIFY2(SyncSession::externalMoveCandidates(fixture.queue, fixture.vault, &missing, &untracked, &error), qPrintable(error));
    QCOMPARE(missing, QSet<QString>{id});
    QCOMPARE(untracked, QStringList{"after.markdown"});
    QVERIFY(!QFileInfo::exists(fixture.directory.filePath("before.md")));
    QCOMPARE(readFile(fixture.directory.filePath("after.markdown")), candidate);
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), snapshot);
    QCOMPARE(changeIds(fixture.queue.peekPending()), changes);
    QVERIFY(!fixture.queue.document(id)->deleted);
    QCOMPARE(fixture.queue.document(id)->relative_path, QString("before.md"));
    QVERIFY(QFile::remove(fixture.directory.filePath("after.markdown")));
    QVERIFY2(SyncSession::externalMoveCandidates(fixture.queue, fixture.vault, &missing, &untracked, &error), qPrintable(error));
    QVERIFY(missing.isEmpty());
    QVERIFY(untracked.isEmpty());
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), snapshot);
    QVERIFY(!fixture.queue.document(id)->deleted);
}

void TestSyncSession::externalAssociationRequiresNativeRecovery() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("before.md"), "original history"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("before.md");
    const auto snapshot = fixture.queue.getDocumentSnapshot(id);
    const auto hash = fixture.queue.getDocumentFileHash(id);
    const auto changes = changeIds(fixture.queue.peekPending());
    QVERIFY(fixture.queue.stageDocumentMove(id, "before.md", "after.md"));
    const auto moved = core::AtomicFile::movePreserving(fixture.directory.filePath("before.md"),
        fixture.directory.filePath("after.md"), fixture.directory.path(),
        fixture.directory.filePath(".lotus/recovery"));
    QVERIFY2(moved.success, qPrintable(moved.error_message));
    const QByteArray edited("original history with external edits");
    QVERIFY(writeFile(fixture.directory.filePath("after.md"), edited));
    bool reached_recovery = false;
    {
        const QScopedValueRollback<std::function<int(const char *)>> failure(failOpenAt,
            [&](const char *path) {
                if (std::strcmp(path, ".lock") != 0) return 0;
                reached_recovery = true;
                return EIO;
            });
        QString error;
        QVERIFY(!SyncSession::associateExternalMove(fixture.queue, fixture.vault, id, "after.md", &error));
        QVERIFY(reached_recovery);
        QVERIFY(error.contains("open recovery lock"));
    }
    QCOMPARE(fixture.queue.document(id)->relative_path, QString("before.md"));
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), snapshot);
    QCOMPARE(fixture.queue.getDocumentFileHash(id), hash);
    QCOMPARE(changeIds(fixture.queue.peekPending()), changes);
    QCOMPARE(fixture.queue.pendingDocumentMoves().size(), 1);
    QCOMPARE(readFile(fixture.directory.filePath("after.md")), edited);
    QString error;
    QVERIFY2(SyncSession::associateExternalMove(fixture.queue, fixture.vault, id, "after.md", &error), qPrintable(error));
    QCOMPARE(fixture.queue.getLocalDocumentId("after.md"), id);
}

void TestSyncSession::remoteImportRollsBackAllStateOnFailure() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QSqlQuery query(fixture.database());
    QVERIFY(query.exec("CREATE TRIGGER reject_import BEFORE INSERT ON sync_initial_snapshots "
                       "BEGIN SELECT RAISE(ABORT, 'injected import failure'); END"));
    auto transport = std::make_shared<EnrollmentTransport>();
    transport->stored.insert("remote.md", {remoteDocument, remoteVault, "remote.md", 1, false});
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(!session.reconcile("token", documents, &changed, &errors));
    QVERIFY(fixture.queue.documents().isEmpty());
    QVERIFY(fixture.queue.getDocumentSnapshot(remoteDocument).isEmpty());
    QCOMPARE(fixture.queue.totalCount(), 0);
    QVERIFY(query.exec("DROP TRIGGER reject_import"));
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QCOMPARE(fixture.queue.documents().size(), 1);
}

void TestSyncSession::deletedPathCanBeDiscoveredAgain() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("reused.md"), "original"));
    QVERIFY(fixture.prepare());
    const auto original = fixture.queue.getLocalDocumentId("reused.md");
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    for (;;) {
        const auto batch = fixture.queue.claimPendingBatch();
        if (batch.isEmpty()) break;
        for (const auto &row : batch) QVERIFY(fixture.queue.markAcknowledged(row.change_id));
    }
    auto tombstone = transport->stored.take("reused.md");
    tombstone.deleted = true;
    ++tombstone.version;
    // The mock can expose both tombstone and fresh live document at the same path.
    transport->stored.insert("tombstone-key", tombstone);
    transport->stored.insert("reused.md", {remoteDocument, remoteVault, "reused.md", 1, false});
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    QCOMPARE(fixture.queue.getServerDocumentId("reused.md"), remoteDocument);
    QVERIFY(fixture.queue.document(original)->deleted);
    QVERIFY(fixture.queue.document(original)->remote_deleted);
    QVERIFY(fixture.queue.document(original)->relative_path.startsWith(".lotus/deleted/"));
}

void TestSyncSession::republishingKeepsNamespaceImmutable() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("note.md"), "local text"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("note.md");
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    QVERIFY(session.enroll("token", {}, &errors));
    QVERIFY(fixture.queue.republishDocument(id, "conflict.md"));
    QString error;
    QVERIFY(!fixture.queue.bindRemoteVault("https://elsewhere.example", remoteVault, &error));
    QVERIFY(!error.isEmpty());
}

void TestSyncSession::discoveryHasNoIndependentOutboundHistory() {
    Fixture fixture;
    QVERIFY(fixture.open());
    auto transport = std::make_shared<EnrollmentTransport>();
    transport->stored.insert("remote.md", {remoteDocument, remoteVault, "remote.md", 4, false});
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    QCOMPARE(fixture.queue.getServerDocumentId("remote.md"), remoteDocument);
    QCOMPARE(fixture.queue.totalCount(), 0);
    QVERIFY(documents.contains(remoteDocument));
    QCOMPARE(documents.value(remoteDocument)->getText(), std::string());
    // A crash before the first pull must not turn an unmaterialized discovery into a local deletion.
    QVERIFY(fixture.prepare());
    QVERIFY(!fixture.queue.document(remoteDocument)->deleted);
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QCOMPARE(fixture.queue.totalCount(), 0);
}

void TestSyncSession::independentPathConflictPublishesPreservedCopy() {
    Fixture fixture;
    QVERIFY(fixture.open());
    const QByteArray original = QByteArray::fromHex("efbbbf") + "local history\r\n";
    QVERIFY(writeFile(fixture.directory.filePath("note.md"), original));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("note.md");
    const auto before = fixture.queue.peekPending();
    auto transport = std::make_shared<EnrollmentTransport>();
    transport->stored.insert("note.md", {remoteDocument, remoteVault, "note.md", 1, false});
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    const auto conflict = QStringLiteral("note (conflict %1).md").arg(id);
    QCOMPARE(fixture.queue.document(id)->relative_path, conflict);
    QCOMPARE(readFile(fixture.directory.filePath(conflict)), original);
    QCOMPARE(fixture.queue.getServerDocumentId("note.md"), remoteDocument);
    QCOMPARE(transport->stored.size(), 2);
    const auto after = fixture.queue.peekPending();
    for (const auto &prior : before) {
        bool found = false;
        for (const auto &row : after) if (row.change_id == prior.change_id) {
            QCOMPARE(row.document_id, prior.document_id);
            QCOMPARE(row.delta_blob, prior.delta_blob);
            found = true;
        }
        QVERIFY(found);
    }
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QCOMPARE(transport->stored.size(), 2);
}

void TestSyncSession::filesystemRenameAndDeleteKeepIdentity() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("old.md"), "stable contents"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("old.md");
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QVERIFY(changed.contains(id));
    QVERIFY(QFile::rename(fixture.directory.filePath("old.md"), fixture.directory.filePath("new.md")));
    QVERIFY(fixture.prepare());
    QCOMPARE(fixture.queue.getLocalDocumentId("new.md"), id);
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QCOMPARE(transport->stored.value("new.md").document_id, id);
    QVERIFY(QFile::remove(fixture.directory.filePath("new.md")));
    QVERIFY(fixture.prepare());
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QVERIFY(transport->stored.value("new.md").deleted);
    QVERIFY(fixture.queue.document(id)->remote_deleted);
}

void TestSyncSession::remoteRenameRetriesAfterMetadataFailure() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("old.md"), "stable contents"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("old.md");
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    auto info = transport->stored.take("old.md");
    info.path = "nested/new.md";
    ++info.version;
    transport->stored.insert(info.path, info);
    QSqlQuery query(fixture.database());
    QVERIFY(query.exec("CREATE TRIGGER reject_metadata BEFORE UPDATE OF relative_path ON sync_local_documents "
                       "WHEN NEW.relative_path = 'nested/new.md' BEGIN SELECT RAISE(ABORT, 'injected metadata error'); END"));
    session.reconcile("token", documents, &changed, &errors);
    QVERIFY(!errors.isEmpty());
    QVERIFY(QFileInfo::exists(fixture.directory.filePath("nested/new.md")));
    QCOMPARE(fixture.queue.document(id)->relative_path, QString("old.md"));
    QVERIFY(query.exec("DROP TRIGGER reject_metadata"));
    query = QSqlQuery();
    fixture.queue.close();
    QVERIFY(fixture.queue.open(fixture.directory.filePath("queue.sqlite")));
    QString recovery_error;
    QVERIFY2(SyncSession::recoverLocalMetadata(fixture.queue, fixture.vault, &recovery_error), qPrintable(recovery_error));
    QVERIFY(fixture.prepare());
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QCOMPARE(fixture.queue.document(id)->relative_path, QString("nested/new.md"));
    QCOMPARE(readFile(fixture.directory.filePath("nested/new.md")), QByteArray("stable contents"));
}

void TestSyncSession::remoteDeletionRepublishesPendingHistory() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("note.md"), "unsent local history"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("note.md");
    const auto before = fixture.queue.peekPending();
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    const auto old_remote = fixture.queue.document(id)->server_id;
    transport->stored["note.md"].deleted = true;
    ++transport->stored["note.md"].version;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    const auto record = fixture.queue.document(id);
    QCOMPARE(record->relative_path, QStringLiteral("note (conflict %1).md").arg(id));
    QVERIFY(!record->deleted);
    QVERIFY(record->server_id != old_remote);
    QCOMPARE(readFile(fixture.directory.filePath(record->relative_path)), QByteArray("unsent local history"));
    const auto after = fixture.queue.peekPending();
    QVERIFY(changeIds(after).contains(before.first().change_id));
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    QCOMPARE(fixture.queue.document(id)->server_id, record->server_id);
    QCOMPARE(transport->stored.size(), 2);
}

void TestSyncSession::protectedRemoteDeletionIsDeferred() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("note.md"), "local text"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId("note.md");
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    SyncSession::Documents documents;
    QStringList changed, errors;
    QVERIFY(session.reconcile("token", documents, &changed, &errors));
    transport->stored["note.md"].deleted = true;
    ++transport->stored["note.md"].version;
    QVERIFY(session.reconcile("token", documents, &changed, &errors, {}, [&](const QString &candidate) { return candidate == id; }));
    QVERIFY(!errors.isEmpty());
    QVERIFY(QFileInfo::exists(fixture.directory.filePath("note.md")));
    QVERIFY(!fixture.queue.document(id)->deleted);
    QCOMPARE(fixture.queue.document(id)->relative_path, QString("note.md"));
}

void TestSyncSession::unopenedUnicodeNoteKeepsBytesAndPublishesFullState() {
    Fixture fixture;
    QVERIFY(fixture.open());
    const QString relative = QString::fromUtf8("notes/Привет 😀.md");
    const QString path = fixture.directory.filePath(relative);
    const QByteArray original = QByteArray::fromHex("efbbbf") + QString::fromUtf8("Привет 😀\r\n\r\nконец\r\n").toUtf8();
    QVERIFY(writeFile(path, original));
    QVERIFY(fixture.prepare());
    const QString id = fixture.queue.getLocalDocumentId(relative);
    QVERIFY(!QUuid(id).isNull());
    const auto before = fixture.queue.peekPending();
    QCOMPARE(before.size(), 1);
    const QByteArray saved = fixture.queue.getDocumentSnapshot(id);
    auto peer = SynchronizedDocument::create(301);
    peer.applyUpdate({saved.begin(), saved.end()});
    QCOMPARE(peer.getText(), std::string("Привет 😀\n\nконец\n"));
    QCOMPARE(readFile(path), original);
    QCOMPARE(fixture.queue.getDocumentFileHash(id), QCryptographicHash::hash(original, QCryptographicHash::Sha256));
    QVERIFY(fixture.prepare());
    QCOMPARE(changeIds(fixture.queue.peekPending()), changeIds(before));
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    QVERIFY(session.enroll(QStringLiteral("token"), {}, &errors));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    QCOMPARE(transport->attempts.size(), 1);
    QCOMPARE(transport->attempts.first().id, id);
    QCOMPARE(fixture.queue.getServerDocumentId(relative), id);
    auto claimed = fixture.queue.claimPendingBatch();
    QCOMPARE(claimed.size(), 1);
    QVERIFY(claimed.first().is_initial);
    QCOMPARE(claimed.first().delta_blob, saved);
    QVERIFY(fixture.queue.markAcknowledged(claimed.first().change_id));
    claimed = fixture.queue.claimPendingBatch();
    QCOMPARE(claimed.size(), 1);
    QCOMPARE(claimed.first().change_id, before.first().change_id);
    QCOMPARE(claimed.first().document_id, id);
    QCOMPARE(claimed.first().vault_id, before.first().vault_id);
    QCOMPARE(readFile(path), original);
}

void TestSyncSession::lostRegistrationResponseRetriesStableIdentity() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("offline.md"), "offline text"));
    QVERIFY(fixture.prepare());
    const auto original = fixture.queue.peekPending();
    const QString id = fixture.queue.getLocalDocumentId("offline.md");
    auto transport = std::make_shared<EnrollmentTransport>();
    transport->loseFirstResponse = true;
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    session.enroll("token", {}, &errors);
    QVERIFY(!errors.isEmpty());
    QVERIFY(fixture.queue.document(id)->server_id.isEmpty());
    QCOMPARE(changeIds(fixture.queue.peekPending()), changeIds(original));
    QCOMPARE(transport->stored.size(), 1);
    QVERIFY(session.enroll("token", {}, &errors));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    QCOMPARE(transport->stored.size(), 1);
    QCOMPARE(transport->attempts.size(), 2);
    QCOMPARE(transport->attempts[0].id, id);
    QCOMPARE(transport->attempts[1].id, id);
    const auto enrolled = fixture.queue.peekPending();
    QCOMPARE(enrolled.size(), original.size() + 1);
    QVERIFY(changeIds(enrolled).contains(original.first().change_id));
    QVERIFY(session.enroll("token", {}, &errors));
    QCOMPARE(changeIds(fixture.queue.peekPending()), changeIds(enrolled));
    QCOMPARE(transport->attempts.size(), 2);
}

void TestSyncSession::sqliteEnrollmentFailure_data() {
    QTest::addColumn<QString>("trigger");
    QTest::addColumn<int>("extraRowsAfterFailure");
    QTest::newRow("bootstrap-insert") << QStringLiteral(
        "CREATE TRIGGER enrollment_failure BEFORE INSERT ON sync_change_queue WHEN NEW.is_initial = 1 "
        "BEGIN SELECT RAISE(ABORT, 'bootstrap failed'); END") << 0;
    QTest::newRow("bootstrap-marker") << QStringLiteral(
        "CREATE TRIGGER enrollment_failure BEFORE INSERT ON sync_initial_snapshots "
        "BEGIN SELECT RAISE(ABORT, 'marker failed'); END") << 0;
    QTest::newRow("confirmation") << QStringLiteral(
        "CREATE TRIGGER enrollment_failure BEFORE UPDATE OF server_id ON sync_local_documents "
        "BEGIN SELECT RAISE(ABORT, 'confirmation failed'); END") << 1;
}

void TestSyncSession::sqliteEnrollmentFailure() {
    QFETCH(QString, trigger);
    QFETCH(int, extraRowsAfterFailure);
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("durable.md"), "durable text"));
    QVERIFY(fixture.prepare());
    const QString id = fixture.queue.getLocalDocumentId("durable.md");
    const auto original = fixture.queue.peekPending();
    const auto snapshot = fixture.queue.getDocumentSnapshot(id);
    QSqlQuery query(fixture.database());
    QVERIFY2(query.exec(trigger), qPrintable(query.lastError().text()));
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    QVERIFY(!session.enroll("token", {}, &errors));
    QVERIFY(!errors.isEmpty());
    QVERIFY(fixture.queue.document(id)->server_id.isEmpty());
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), snapshot);
    QCOMPARE(fixture.queue.totalCount(), original.size() + extraRowsAfterFailure);
    QVERIFY(changeIds(fixture.queue.peekPending()).contains(original.first().change_id));
    QVERIFY(fixture.queue.claimPendingBatch().isEmpty());
    QCOMPARE(transport->stored.size(), 1);
    QVERIFY(query.exec("DROP TRIGGER enrollment_failure"));
    QVERIFY(session.enroll("token", {}, &errors));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    QCOMPARE(fixture.queue.totalCount(), original.size() + 1);
    QCOMPARE(transport->stored.size(), 1);
    QCOMPARE(transport->attempts.size(), 2);
    QCOMPARE(transport->attempts[0].id, transport->attempts[1].id);
    QCOMPARE(fixture.queue.document(id)->server_id, id);
}

void TestSyncSession::initialSnapshotFailureKeepsFileAndRetries() {
    Fixture fixture;
    QVERIFY(fixture.open());
    const QByteArray original("untouched\r\n");
    const QString path = fixture.directory.filePath("initial.md");
    QVERIFY(writeFile(path, original));
    QSqlQuery query(fixture.database());
    QVERIFY(query.exec("CREATE TRIGGER snapshot_failure BEFORE INSERT ON sync_document_snapshots "
                       "BEGIN SELECT RAISE(ABORT, 'snapshot failed'); END"));
    QString error;
    QVERIFY(!fixture.prepare({}, &error));
    QVERIFY(!error.isEmpty());
    const auto id = fixture.queue.getLocalDocumentId("initial.md");
    QVERIFY(!id.isEmpty());
    QCOMPARE(fixture.queue.totalCount(), 0);
    QVERIFY(fixture.queue.getDocumentSnapshot(id).isEmpty());
    QCOMPARE(readFile(path), original);
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    QVERIFY(!session.enroll("token", {}, &errors));
    QVERIFY(!errors.isEmpty());
    QVERIFY(transport->attempts.isEmpty());
    QVERIFY(query.exec("DROP TRIGGER snapshot_failure"));
    QVERIFY2(fixture.prepare({}, &error), qPrintable(error));
    QCOMPARE(fixture.queue.getLocalDocumentId("initial.md"), id);
    QCOMPARE(fixture.queue.totalCount(), 1);
    QVERIFY(!fixture.queue.getDocumentSnapshot(id).isEmpty());
    QCOMPARE(readFile(path), original);
}

void TestSyncSession::bootstrapBlocksEditsUntilAcknowledged() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("ordered.md"), "base"));
    QVERIFY(fixture.prepare());
    const QString id = fixture.queue.getLocalDocumentId("ordered.md");
    auto source = SynchronizedDocument::create(302);
    const auto baseline = fixture.queue.getDocumentSnapshot(id);
    source.applyUpdate({baseline.begin(), baseline.end()});
    const auto edit = bytes(source.editText(4, 0, " edit 😀"));
    QVERIFY(fixture.queue.commitLocalChange("offline-vault", id, edit, bytes(source.encodeUpdate()), source.clientId()));
    const auto originals = fixture.queue.peekPending();
    QCOMPARE(originals.size(), 2);
    QVERIFY(fixture.queue.confirmRemoteDocument(id, id, remoteVault, 1));
    QVERIFY(fixture.queue.ensureInitialSnapshot(remoteVault, id, source.clientId()));
    auto batch = fixture.queue.claimPendingBatch();
    QCOMPARE(batch.size(), 1);
    QVERIFY(batch.first().is_initial);
    const auto initial = batch.first();
    QVERIFY(fixture.queue.claimPendingBatch().isEmpty());
    QVERIFY(fixture.queue.markFailed(initial.change_id, "backoff"));
    QVERIFY(fixture.queue.claimPendingBatch(50, true).isEmpty());
    QVERIFY(fixture.queue.markFailed(initial.change_id, "terminal", 1));
    QVERIFY(fixture.queue.claimPendingBatch().isEmpty());
    QCOMPARE(changeIds(fixture.queue.peekPending()), changeIds(originals));
    QVERIFY(fixture.queue.retryFailedChanges());
    batch = fixture.queue.claimPendingBatch();
    QCOMPARE(batch.size(), 1);
    QCOMPARE(batch.first().change_id, initial.change_id);
    QCOMPARE(batch.first().retry_count, 0);
    auto peer = SynchronizedDocument::create(303);
    peer.applyUpdate({initial.delta_blob.begin(), initial.delta_blob.end()});
    QVERIFY(fixture.queue.markAcknowledged(initial.change_id));
    QVERIFY(fixture.queue.ensureInitialSnapshot(remoteVault, id, 304));
    batch = fixture.queue.claimPendingBatch();
    QCOMPARE(changeIds(batch), changeIds(originals));
    for (qsizetype index = 0; index < batch.size(); ++index) {
        QCOMPARE(batch[index].document_id, originals[index].document_id);
        QCOMPARE(batch[index].vault_id, originals[index].vault_id);
        QCOMPARE(batch[index].delta_blob, originals[index].delta_blob);
        peer.applyUpdate({batch[index].delta_blob.begin(), batch[index].delta_blob.end()});
        QVERIFY(fixture.queue.markAcknowledged(batch[index].change_id));
    }
    QCOMPARE(peer.getText(), source.getText());
    const QString database = fixture.queue.databasePath();
    fixture.queue.close();
    QVERIFY(fixture.queue.open(database));
    QVERIFY(fixture.queue.ensureInitialSnapshot(remoteVault, id, 305));
    QCOMPARE(fixture.queue.totalCount(), 0);
}

void TestSyncSession::unconfirmedDocumentsDoNotStarveConfirmedChanges() {
    Fixture fixture;
    QVERIFY(fixture.open());
    for (int index = 0; index < 105; ++index) {
        const QString id = QStringLiteral("unconfirmed-%1").arg(index);
        QVERIFY(fixture.queue.ensureLocalDocument(id + ".md", id, "local"));
        QVERIFY(fixture.queue.enqueueChange("local", id, "edit", 306));
    }
    QVERIFY(fixture.queue.ensureLocalDocument("deleted.md", "deleted", "local"));
    QVERIFY(fixture.queue.confirmRemoteDocument("deleted", "deleted-remote", remoteVault, 1));
    QVERIFY(fixture.queue.updateDocumentMetadata("deleted", "deleted.md", true, 1));
    QVERIFY(fixture.queue.enqueueChange(remoteVault, "deleted", "edit", 306));
    QVERIFY(fixture.queue.ensureLocalDocument("ready.md", "ready", "local"));
    QVERIFY(fixture.queue.confirmRemoteDocument("ready", "ready-remote", remoteVault, 1));
    QString original;
    QVERIFY(fixture.queue.enqueueChange(remoteVault, "ready", "ready edit", 306, &original));
    const auto batch = fixture.queue.claimPendingBatch();
    QCOMPARE(batch.size(), 1);
    QCOMPARE(batch.first().change_id, original);
    QCOMPARE(fixture.queue.peekPending(100).size(), 100);
}

void TestSyncSession::namespaceMismatchMakesNoRequests_data() {
    QTest::addColumn<QUrl>("url");
    QTest::addColumn<QString>("vault");
    QTest::newRow("endpoint") << QUrl("https://other.example") << remoteVault;
    QTest::newRow("vault") << endpoint << otherVault;
}

void TestSyncSession::namespaceMismatchMakesNoRequests() {
    QFETCH(QUrl, url);
    QFETCH(QString, vault);
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("private.md"), "private text"));
    QVERIFY(fixture.prepare());
    QVERIFY(fixture.queue.bindRemoteVault(endpoint.toString(), remoteVault));
    const QString id = fixture.queue.getLocalDocumentId("private.md");
    QVERIFY(fixture.queue.confirmRemoteDocument(id, id, remoteVault, 1));
    const auto original = fixture.queue.peekPending();
    auto transport = std::make_shared<EnrollmentTransport>(url);
    SyncSession session(fixture.queue, transport, fixture.directory.path(), vault);
    QStringList errors;
    QVERIFY(!session.enroll("token", {}, &errors));
    QVERIFY(!errors.isEmpty());
    QVERIFY(transport->attempts.isEmpty());
    QCOMPARE(changeIds(fixture.queue.peekPending()), changeIds(original));
}

void TestSyncSession::unconfirmedInitialEndpointCanBeCorrected() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("correctable.md"), "offline text"));
    QVERIFY(fixture.prepare());
    const QString id = fixture.queue.getLocalDocumentId("correctable.md");
    const auto original = fixture.queue.peekPending();
    auto mistaken = std::make_shared<EnrollmentTransport>(QUrl("https://mistyped.example"));
    mistaken->loseFirstResponse = true;
    SyncSession first(fixture.queue, mistaken, fixture.directory.path(), otherVault);
    QStringList errors;
    first.enroll("token", {}, &errors);
    QVERIFY(!errors.isEmpty());
    QCOMPARE(mistaken->stored.size(), 1);
    QVERIFY(fixture.queue.document(id)->server_id.isEmpty());
    QVERIFY(fixture.queue.claimPendingBatch().isEmpty());
    auto corrected = std::make_shared<EnrollmentTransport>();
    SyncSession second(fixture.queue, corrected, fixture.directory.path(), remoteVault);
    QVERIFY(second.enroll("token", {}, &errors));
    QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
    QCOMPARE(corrected->attempts.size(), 1);
    QCOMPARE(corrected->attempts.first().id, id);
    QCOMPARE(fixture.queue.document(id)->server_vault_id, remoteVault);
    QVERIFY(changeIds(fixture.queue.peekPending()).contains(original.first().change_id));
}

void TestSyncSession::unsafeLegacyQueueCannotBind_data() {
    QTest::addColumn<bool>("orphan");
    QTest::newRow("orphan-change") << true;
    QTest::newRow("confirmed-other-vault") << false;
}

void TestSyncSession::unsafeLegacyQueueCannotBind() {
    QFETCH(bool, orphan);
    Fixture fixture;
    QVERIFY(fixture.open());
    if (orphan) {
        QVERIFY(fixture.queue.enqueueChange("old-vault", "missing", "retained", 307));
    } else {
        QVERIFY(fixture.queue.ensureLocalDocument("bound.md", "bound", "local"));
        QVERIFY(fixture.queue.confirmRemoteDocument("bound", remoteDocument, otherVault, 1));
    }
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    QVERIFY(!session.enroll("token", {}, &errors));
    QVERIFY(!errors.isEmpty());
    QVERIFY(transport->attempts.isEmpty());
    fixture.queue.clear();
    QVERIFY(fixture.queue.bindRemoteVault("https://new.example", otherVault));
}

void TestSyncSession::confirmationCannotRebindOrReviveDocument() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(fixture.queue.ensureLocalDocument("stable.md", "stable", "local"));
    QVERIFY(fixture.queue.confirmRemoteDocument("stable", remoteDocument, remoteVault, 1));
    QVERIFY(fixture.queue.confirmRemoteDocument("stable", remoteDocument, remoteVault, 2));
    QVERIFY(!fixture.queue.confirmRemoteDocument("stable", "other-document", remoteVault, 3));
    QVERIFY(!fixture.queue.lastError().isEmpty());
    QVERIFY(!fixture.queue.confirmRemoteDocument("stable", remoteDocument, otherVault, 3));
    QCOMPARE(fixture.queue.document("stable")->server_id, remoteDocument);
    QCOMPARE(fixture.queue.document("stable")->server_vault_id, remoteVault);
    QVERIFY(!fixture.queue.confirmRemoteDocument("missing", remoteDocument, remoteVault, 1));
    QVERIFY(fixture.queue.updateDocumentMetadata("stable", "stable.md", true, 2));
    QVERIFY(!fixture.queue.confirmRemoteDocument("stable", remoteDocument, remoteVault, 3));
    QVERIFY(fixture.queue.document("stable")->deleted);
}

void TestSyncSession::ownedPathsKeepEditorBaseline() {
    Fixture fixture;
    QVERIFY(fixture.open());
    const QString path = fixture.directory.filePath("owned.md");
    QVERIFY(writeFile(path, "disk baseline"));
    auto owned = SynchronizedDocument::createShared(308);
    (void)owned->replaceText("unsaved editor text 😀");
    QVERIFY(fixture.prepare({path}));
    QVERIFY(fixture.queue.getLocalDocumentId("owned.md").isEmpty());
    QCOMPARE(fixture.queue.totalCount(), 0);
    QCOMPARE(owned->getText(), std::string("unsaved editor text 😀"));
    QVERIFY(fixture.queue.ensureLocalDocument("owned.md", "owned", "local"));
    QVERIFY(fixture.prepare({path}));
    QVERIFY(fixture.queue.getDocumentSnapshot("owned").isEmpty());
    QCOMPARE(fixture.queue.totalCount(), 0);
    QCOMPARE(readFile(path), QByteArray("disk baseline"));
}

void TestSyncSession::invalidUtf8AndSymlinksAreNotEnrolled() {
    Fixture fixture;
    QTemporaryDir external;
    QVERIFY(fixture.open());
    QVERIFY(external.isValid());
    const QString outside = external.filePath("private.md");
    QVERIFY(writeFile(outside, "external secret"));
    QVERIFY(QFile::link(outside, fixture.directory.filePath("linked.md")));
    const QByteArray invalid = QByteArray::fromHex("74657874fffe");
    QVERIFY(writeFile(fixture.directory.filePath("invalid.md"), invalid));
    QVERIFY(fixture.prepare());
    QVERIFY(fixture.queue.documents().isEmpty());
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    QVERIFY(session.enroll("token", {}, &errors));
    QVERIFY(errors.isEmpty());
    QVERIFY(transport->attempts.isEmpty());
    QCOMPARE(readFile(outside), QByteArray("external secret"));
    QCOMPARE(readFile(fixture.directory.filePath("invalid.md")), invalid);
}

void TestSyncSession::lateSymlinkCannotSeedExternalContents() {
    Fixture fixture;
    QTemporaryDir external;
    QVERIFY(fixture.open());
    QVERIFY(external.isValid());
    const QString path = fixture.directory.filePath("raced.md");
    const QString outside = external.filePath("secret.md");
    QVERIFY(writeFile(path, "safe local text"));
    QVERIFY(writeFile(outside, "external secret must never sync"));
    bool swapped = false;
    const QScopedValueRollback<std::function<void()>> restoreHook(beforeNoteOpen);
    beforeNoteOpen = [&] { swapped = QFile::remove(path) && QFile::link(outside, path); };
    QString error;
    QVERIFY(!fixture.prepare({}, &error));
    QVERIFY(swapped);
    QVERIFY(!error.isEmpty());
    QCOMPARE(fixture.queue.totalCount(), 0);
    for (const auto &document : fixture.queue.documents()) {
        QVERIFY(fixture.queue.getDocumentSnapshot(document.local_id).isEmpty());
        QVERIFY(document.server_id.isEmpty());
    }
    auto transport = std::make_shared<EnrollmentTransport>();
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    session.enroll("token", {}, &errors);
    QVERIFY(transport->attempts.isEmpty());
    QCOMPARE(readFile(outside), QByteArray("external secret must never sync"));
}

void TestSyncSession::pathCollisionRequiresActualEmptyOwnedDocument_data() {
    QTest::addColumn<bool>("empty");
    QTest::addColumn<bool>("owned");
    QTest::addColumn<QString>("conflict");
    QTest::newRow("nonempty-owned") << false << true << QString("PATH_CONFLICT");
    QTest::newRow("empty-unowned") << true << false << QString("PATH_CONFLICT");
    QTest::newRow("empty-owned") << true << true << QString("PATH_CONFLICT");
    QTest::newRow("empty-tombstone") << true << true << QString("DOCUMENT_DELETED");
    QTest::newRow("empty-id-conflict") << true << true << QString("DOCUMENT_ID_CONFLICT");
}

void TestSyncSession::pathCollisionRequiresActualEmptyOwnedDocument() {
    QFETCH(bool, empty);
    QFETCH(bool, owned);
    QFETCH(QString, conflict);
    Fixture fixture;
    QVERIFY(fixture.open());
    const QByteArray local = empty ? QByteArray() : QByteArray("local text");
    QVERIFY(writeFile(fixture.directory.filePath("collision.md"), local));
    QVERIFY(fixture.prepare());
    const QString id = fixture.queue.getLocalDocumentId("collision.md");
    const auto original = fixture.queue.peekPending();
    const auto saved = fixture.queue.getDocumentSnapshot(id);
    auto registered = SynchronizedDocument::createShared(309);
    registered->applyUpdate({saved.begin(), saved.end()});
    SyncSession::Documents documents;
    if (owned) documents.insert(id, registered);
    auto transport = std::make_shared<EnrollmentTransport>();
    transport->conflictCode = conflict;
    transport->stored.insert("collision.md", {remoteDocument, remoteVault, "collision.md", 4, false});
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    session.enroll("token", documents, &errors);
    if (empty && owned && conflict == "PATH_CONFLICT") {
        QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
        QCOMPARE(transport->attempts.size(), 2);
        QVERIFY(transport->attempts[1].id.isEmpty());
        QCOMPARE(fixture.queue.document(id)->server_id, remoteDocument);
    } else {
        QVERIFY(!errors.isEmpty());
        QCOMPARE(transport->attempts.size(), 1);
        QVERIFY(fixture.queue.document(id)->server_id.isEmpty());
        QCOMPARE(changeIds(fixture.queue.peekPending()), changeIds(original));
    }
    QCOMPARE(readFile(fixture.directory.filePath("collision.md")), local);
    QCOMPARE(fixture.queue.getDocumentSnapshot(id), saved);
    QCOMPARE(registered->getText(), local.toStdString());
}

void TestSyncSession::textChangedDuringEmptyJoinKeepsMappingUnconfirmed() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath("race.md"), {}));
    QVERIFY(fixture.prepare());
    const QString id = fixture.queue.getLocalDocumentId("race.md");
    const auto original = fixture.queue.peekPending();
    auto owned = SynchronizedDocument::createShared(310);
    const auto snapshot = fixture.queue.getDocumentSnapshot(id);
    owned->applyUpdate({snapshot.begin(), snapshot.end()});
    auto transport = std::make_shared<EnrollmentTransport>();
    transport->stored.insert("race.md", {remoteDocument, remoteVault, "race.md", 1, false});
    transport->duringPathLookup = [&] { (void)owned->replaceText("typed during connection 😀"); };
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    QVERIFY(!session.enroll("token", {{id, owned}}, &errors));
    QVERIFY(!errors.isEmpty());
    QCOMPARE(transport->attempts.size(), 2);
    QVERIFY(fixture.queue.document(id)->server_id.isEmpty());
    QCOMPARE(changeIds(fixture.queue.peekPending()), changeIds(original));
    QCOMPARE(owned->getText(), std::string("typed during connection 😀"));
}

void TestSyncSession::legacyQueueMigrationPreservesChanges() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath("legacy.sqlite");
    const QString connection = QUuid::createUuid().toString(QUuid::WithoutBraces);
    {
        auto database = QSqlDatabase::addDatabase("QSQLITE", connection);
        database.setDatabaseName(path);
        QVERIFY(database.open());
        QSqlQuery query(database);
        QVERIFY(query.exec("CREATE TABLE sync_change_queue (id INTEGER PRIMARY KEY AUTOINCREMENT, "
                           "change_id TEXT NOT NULL UNIQUE, vault_id TEXT NOT NULL, document_id TEXT NOT NULL, "
                           "delta_blob BLOB NOT NULL, client_id INTEGER NOT NULL, created_at INTEGER NOT NULL, "
                           "status TEXT NOT NULL DEFAULT 'pending', retry_count INTEGER NOT NULL DEFAULT 0, "
                           "next_retry_at INTEGER NOT NULL DEFAULT 0, last_error TEXT)"));
        QVERIFY(query.exec("INSERT INTO sync_change_queue "
                           "(change_id, vault_id, document_id, delta_blob, client_id, created_at) "
                           "VALUES ('original-change', 'offline-vault', 'legacy', X'62617365', 311, 1)"));
        database.close();
    }
    QSqlDatabase::removeDatabase(connection);
    ChangeQueue queue;
    QVERIFY(queue.open(path));
    auto original = queue.peekPending();
    QCOMPARE(original.size(), 1);
    QCOMPARE(original.first().change_id, QString("original-change"));
    QCOMPARE(original.first().delta_blob, QByteArray("base"));
    QVERIFY(!original.first().is_initial);
    QVERIFY(queue.ensureLocalDocument("legacy.md", "legacy", "offline-vault"));
    QVERIFY(queue.setDocumentSnapshot("legacy", "full baseline"));
    QVERIFY(queue.ensureInitialSnapshot(remoteVault, "legacy", 311));
    QVERIFY(queue.confirmRemoteDocument("legacy", remoteDocument, remoteVault, 1));
    auto batch = queue.claimPendingBatch();
    QCOMPARE(batch.size(), 1);
    QVERIFY(batch.first().is_initial);
    QVERIFY(queue.markAcknowledged(batch.first().change_id));
    batch = queue.claimPendingBatch();
    QCOMPARE(batch.size(), 1);
    QCOMPARE(batch.first().change_id, original.first().change_id);
    QCOMPARE(batch.first().document_id, original.first().document_id);
    QCOMPARE(batch.first().vault_id, original.first().vault_id);
    QCOMPARE(batch.first().delta_blob, original.first().delta_blob);
}

void TestSyncSession::qtWhitespaceBaselineDoesNotRewriteUneditedFile() {
    QTemporaryDir dir;
    const auto path = dir.filePath(QStringLiteral("note.md"));
    const auto original = QString::fromUtf8("one\u00a0two\u2028three\u2029four\r\n").toUtf8();
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(original), original.size());
    file.close();
    core::Vault vault(dir.path());
    lotus_sync::ChangeQueue queue;
    QVERIFY(queue.open(dir.filePath(QStringLiteral(".lotus/queue.sqlite"))));
    QString error;
    QVERIFY2(lotus_sync::SyncSession::prepareLocalDocuments(queue, vault, QStringLiteral("offline"), {}, &error), qPrintable(error));
    const auto id = queue.getLocalDocumentId(QStringLiteral("note.md"));
    const auto snapshot = queue.getDocumentSnapshot(id);
    auto replica = lotus_sync::SynchronizedDocument::create();
    replica.applyUpdate({snapshot.begin(), snapshot.end()});
    QCOMPARE(QString::fromStdString(replica.getText()), QStringLiteral("one two\nthree\nfour\n"));
    indexer::Database index;
    QVERIFY(index.open(dir.filePath(QStringLiteral(".lotus/index.db"))));
    const auto metadata = queue.document(id);
    QVERIFY(metadata.has_value());
    const auto result = lotus_sync::materializeCheckpoint(queue, vault, index, *metadata);
    QVERIFY2(result.success, qPrintable(result.error));
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), original);
}

void TestSyncSession::changedBindingCannotConfirmInflightRegistration() {
    Fixture fixture;
    QVERIFY(fixture.open());
    QVERIFY(writeFile(fixture.directory.filePath(QStringLiteral("note.md")), "private local text"));
    QVERIFY(fixture.prepare());
    const auto id = fixture.queue.getLocalDocumentId(QStringLiteral("note.md"));
    auto transport = std::make_shared<EnrollmentTransport>();
    bool switched = false;
    transport->duringRegistration = [&] {
        switched = fixture.queue.bindRemoteVault(QStringLiteral("https://changed.example"), remoteVault);
    };
    SyncSession session(fixture.queue, transport, fixture.directory.path(), remoteVault);
    QStringList errors;
    QVERIFY(!session.enroll(QStringLiteral("token"), {}, &errors));
    QVERIFY(switched);
    QVERIFY(!errors.isEmpty());
    QCOMPARE(transport->attempts.size(), 1);
    QVERIFY(fixture.queue.getServerDocumentId(QStringLiteral("note.md")).isEmpty());
    QVERIFY(fixture.queue.claimPendingBatch().isEmpty());
    QVERIFY(!fixture.queue.getDocumentSnapshot(id).isEmpty());
}

QTEST_GUILESS_MAIN(TestSyncSession)
#include "test_sync_session.moc"
