#include "sync/attachment_sync.hpp"
#include "sync/http_transport.hpp"
#include "sync/sync_session.hpp"
#include "core/vault.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <utility>
#include <cerrno>
#include <sys/stat.h>
extern "C" int link(const char *,const char *) noexcept;

using namespace lotus_sync;
namespace { std::function<bool(int)> failFsync; }
extern "C" int __real_fsync(int fd);
extern "C" int __wrap_fsync(int fd) {
    if (failFsync && failFsync(fd)) { errno = EIO; return -1; }
    return __real_fsync(fd);
}
namespace {
const QString vault = QStringLiteral("30000000-0000-4000-8000-000000000001");
constexpr quint64 chunkSize = 1024 * 1024;
QString sha(const QByteArray &bytes) { return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()); }
bool write(const QString &path,const QByteArray &bytes) {
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QFile f(path); return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}
QByteArray read(const QString &path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }
class MemoryTransport final : public HttpSyncTransport {
public:
    MemoryTransport() : HttpSyncTransport(QUrl("http://127.0.0.1:8080/")) {}
    struct File { AttachmentInfo info; QByteArray bytes; };
    QMap<QString,File> files;
    QList<quint64> puts, gets;
    bool loseUpload{false}, denied{false}, corrupt{false}, loseCancel{false};
    int failDownloadAfter{-1};
    std::function<void()> duringUpload;
    AttachmentInfo publish(const QString &path,const QByteArray &bytes) {
        AttachmentInfo info{QUuid::createUuid().toString(QUuid::WithoutBraces),vault,path,sha(bytes),"published",quint64(bytes.size()),quint64(bytes.size())};
        files.insert(info.id,{info,bytes}); return info;
    }
    AttachmentsResult listAttachments(const QString &,const QString &id) override {
        if (denied || id != vault) return {false,401,{},"Permission denied"};
        QList<AttachmentInfo> result;
        for (const auto &f : files) if (f.info.state == "published") result.append(f.info);
        return {true,200,result,{}};
    }
    AttachmentResult startAttachment(const QString &,const QString &v,const QString &id,const QString &path,quint64 size,const QString &hash) override {
        if (denied || v != vault) return {false,401,{},"Permission denied"};
        if (files.contains(id)) {
            if (files[id].info.state == "cancelled") return {false,409,{},"UPLOAD_CANCELLED"};
            return {true,200,files[id].info,{}};
        }
        for (const auto &f : files) if (f.info.path == path && f.info.state != "cancelled") return {false,409,{},"Path conflict"};
        AttachmentInfo info{id,v,path,hash,size ? "uploading" : "published",size,0};
        files.insert(id,{info,{}}); return {true,202,info,{}};
    }
    AttachmentResult attachmentMetadata(const QString &,const QString &,const QString &id) override {
        if (!files.contains(id)) return {false,404,{},"Not found"};
        return {true,200,files[id].info,{}};
    }
    AttachmentResult uploadAttachmentChunk(const QString &,const QString &,const QString &id,quint64 offset,const QByteArray &bytes) override {
        puts.append(offset);
        if (duringUpload) std::exchange(duringUpload,{})();
        auto &f = files[id];
        if (f.info.state == "cancelled") return {false,409,{},"Cancelled"};
        if (offset != f.info.next_offset) return {false,409,{},"Offset conflict"};
        f.bytes.append(bytes); f.info.next_offset = quint64(f.bytes.size());
        if (f.info.next_offset == f.info.total_size) {
            if (sha(f.bytes) != f.info.sha256) { f.bytes.chop(bytes.size()); f.info.next_offset -= quint64(bytes.size()); return {false,400,{},"Hash mismatch"}; }
            f.info.state = "published";
        }
        if (std::exchange(loseUpload,false)) return {false,0,{},"Lost reply"};
        return {true,200,f.info,{}};
    }
    AttachmentChunkResult downloadAttachmentChunk(const QString &,const QString &,const QString &id,quint64 offset) override {
        if (denied) return {false,401,{},0,0,0,{},"Permission denied"};
        if (failDownloadAfter >= 0 && gets.size() >= failDownloadAfter) return {false,0,{},0,0,0,{},"Network interrupted"};
        gets.append(offset);
        auto &f = files[id]; auto bytes = f.bytes.mid(qsizetype(offset),qsizetype(chunkSize));
        if (corrupt && !bytes.isEmpty()) bytes[0] = char(bytes[0] ^ 0x33);
        return {true,200,bytes,offset,offset+quint64(bytes.size()),f.info.total_size,f.info.sha256,{}};
    }
    AttachmentResult cancelAttachment(const QString &,const QString &,const QString &id) override {
        if (denied) return {false,401,{},"Permission denied"};
        if (!files.contains(id)) return {false,404,{},"Not found"};
        auto &f = files[id];
        if (f.info.state == "published") return {false,409,{},"Published"};
        f.info.state = "cancelled"; f.bytes.clear();
        if (std::exchange(loseCancel,false)) return {false,0,{},"Lost cancel reply"};
        return {true,204,f.info,{}};
    }
};
bool sql(const QString &root,const QString &statement) {
    const auto name = QUuid::createUuid().toString(); bool result;
    { auto db = QSqlDatabase::addDatabase("QSQLITE",name); db.setDatabaseName(root+"/.lotus/attachments/transfers.sqlite");
      result = db.open(); if (result) { QSqlQuery q(db); result = q.exec(statement); if (!result) qWarning() << q.lastError(); } db.close(); }
    QSqlDatabase::removeDatabase(name); return result;
}
}
class TestAttachmentSync : public QObject {
    Q_OBJECT
private slots:
    void binaryRoundTripAndReferences() {
        QTemporaryDir a,b; QVERIFY(a.isValid() && b.isValid());
        auto http = std::make_shared<MemoryTransport>();
        QByteArray bytes(2*qsizetype(chunkSize)+87,'\0'); for(qsizetype i=0;i<bytes.size();++i) bytes[i]=char(i%251);
        QVERIFY(write(a.path()+"/assets/Фото 😀.bin",bytes));
        QVERIFY(write(a.path()+"/attachments/table.csv","a,b\n1,2\n"));
        QVERIFY(write(a.path()+"/assets/empty.bin",{}));
        QVERIFY(write(a.path()+"/Note.md","![[assets/Фото 😀.bin]]\n[CSV](attachments/table.csv)\n`[[missing.bin]]`\n```\n![[not-real.bin]]\n```\n"));
        QString error; AttachmentSync source(a.path(),vault,http); QVERIFY2(source.open(&error),qPrintable(error));
        QVERIFY2(source.synchronize("token",&error),qPrintable(error)); QCOMPARE(source.statuses().size(),3);
        for (const auto &s : source.statuses()) { QCOMPARE(s.state,QString("published")); QCOMPARE(s.reference_count,s.path.endsWith("empty.bin")?0:1); }
        AttachmentSync destination(b.path(),vault,http); QVERIFY(destination.open(&error));
        QVERIFY2(destination.synchronize("token",&error),qPrintable(error));
        QCOMPARE(read(b.path()+"/assets/Фото 😀.bin"),bytes); QCOMPARE(read(b.path()+"/attachments/table.csv"),QByteArray("a,b\n1,2\n"));
        QVERIFY(QFileInfo::exists(b.path()+"/assets/empty.bin")); QCOMPARE(http->puts,QList<quint64>({0,chunkSize,2*chunkSize,0}));
        QVERIFY(write(a.path()+"/Note.md","# Unreferenced\n")); QVERIFY(source.synchronize("token",&error));
        QCOMPARE(source.statuses().first().reference_count,0); QVERIFY(QFileInfo::exists(a.path()+"/attachments/table.csv"));
    }
    void uploadLostReplyAndRestart() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        const QByteArray bytes(2*qsizetype(chunkSize)+2,'x'); QVERIFY(write(dir.path()+"/assets/data.bin",bytes));
        QString id;
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); http->loseUpload=true;
          QVERIFY(!sync.synchronize("token",&error)); QCOMPARE(sync.statuses().first().offset,quint64(0)); id=sync.statuses().first().id;
          QCOMPARE(http->files[id].info.next_offset,chunkSize); }
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); QVERIFY2(sync.synchronize("token",&error),qPrintable(error));
          QCOMPARE(sync.statuses().first().id,id); QCOMPARE(sync.statuses().first().state,QString("published")); }
        QCOMPARE(http->puts,QList<quint64>({0,chunkSize,2*chunkSize})); QCOMPARE(http->files[id].bytes,bytes);
    }
    void downloadRestartAndPartTamper() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        const QByteArray bytes(2*qsizetype(chunkSize)+7,'z'); const auto info=http->publish("assets/data.bin",bytes);
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); http->failDownloadAfter=1;
          QVERIFY(!sync.synchronize("token",&error)); QCOMPARE(sync.statuses().first().offset,chunkSize); }
        QVERIFY(!QFileInfo::exists(dir.path()+"/assets/data.bin"));
        const auto part=dir.path()+"/.lotus/attachments/"+info.id+".part";
        QVERIFY(write(part,QByteArray(qsizetype(chunkSize),'!'))); http->failDownloadAfter=-1;
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); QVERIFY(!sync.synchronize("token",&error));
          QVERIFY(error.contains("SHA-256")); QCOMPARE(sync.statuses().first().offset,quint64(0));
          QVERIFY(!QFileInfo::exists(dir.path()+"/assets/data.bin"));
          QVERIFY2(sync.synchronize("token",&error),qPrintable(error)); }
        QCOMPARE(read(dir.path()+"/assets/data.bin"),bytes);
        QCOMPARE(http->gets,QList<quint64>({0,chunkSize,2*chunkSize,0,chunkSize,2*chunkSize}));
    }
    void corruptNetworkNeverPublishes() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        http->publish("assets/data.bin",QByteArray(55,'z')); http->corrupt=true;
        AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); QVERIFY(!sync.synchronize("token",&error));
        QVERIFY(error.contains("SHA-256")); QVERIFY(!QFileInfo::exists(dir.path()+"/assets/data.bin"));
        http->corrupt=false; QVERIFY2(sync.synchronize("token",&error),qPrintable(error)); QCOMPARE(read(dir.path()+"/assets/data.bin"),QByteArray(55,'z'));
    }
    void localConflictsAndImmutableMutation() {
        QTemporaryDir a,b; auto http=std::make_shared<MemoryTransport>(); QString error;
        http->publish("assets/data.bin","remote"); QVERIFY(write(b.path()+"/assets/data.bin","independent"));
        AttachmentSync destination(b.path(),vault,http); QVERIFY(destination.open(&error)); QVERIFY(!destination.synchronize("token",&error));
        QCOMPARE(read(b.path()+"/assets/data.bin"),QByteArray("independent")); QVERIFY(error.contains("independent"));
        QVERIFY(write(a.path()+"/assets/ours.bin","original")); AttachmentSync source(a.path(),vault,http); QVERIFY(source.open(&error));
        QVERIFY2(source.synchronize("token",&error),qPrintable(error)); QVERIFY(write(a.path()+"/assets/ours.bin","changed"));
        QVERIFY(!source.synchronize("token",&error)); QVERIFY(error.contains("immutable")); QCOMPARE(read(a.path()+"/assets/ours.bin"),QByteArray("changed"));
    }
    void cancellationSurvivesLostReplyAndDiscovery() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error,id;
        QVERIFY(write(dir.path()+"/assets/data.bin",QByteArray(2*qsizetype(chunkSize),'q')));
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); http->loseUpload=true; QVERIFY(!sync.synchronize("token",&error));
          id=sync.statuses().first().id; http->loseCancel=true; QVERIFY(!sync.cancel("assets/data.bin","token",&error));
          QCOMPARE(sync.statuses().first().state,QString("cancel_pending")); }
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); QVERIFY2(sync.synchronize("token",&error),qPrintable(error));
          QCOMPARE(sync.statuses().first().state,QString("cancelled")); QCOMPARE(sync.statuses().first().id,id);
          QVERIFY(sync.synchronize("token",&error)); QCOMPARE(http->files.size(),1); }
    }
    void sourceMutationCancelsMixedReservation() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        const auto file=dir.path()+"/assets/data.bin"; QVERIFY(write(file,QByteArray(2*qsizetype(chunkSize)+3,'q')));
        AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error));
        http->duringUpload=[&]{ QVERIFY(write(file,QByteArray(2*qsizetype(chunkSize)+3,'r'))); };
        QVERIFY(!sync.synchronize("token",&error)); QCOMPARE(http->files.size(),1); QCOMPARE(http->files.first().info.state,QString("cancelled"));
        QVERIFY2(sync.synchronize("token",&error),qPrintable(error)); QCOMPARE(http->files.size(),2);
        for(const auto &f:http->files) if(f.info.state=="published") QCOMPARE(f.bytes,QByteArray(2*qsizetype(chunkSize)+3,'r'));
    }
    void sqliteOffsetFailurePreservesPrefix() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        const QByteArray bytes(2*qsizetype(chunkSize)+8,'q'); http->publish("assets/data.bin",bytes);
        AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error));
        QVERIFY(sql(dir.path(),"CREATE TRIGGER deny_offset BEFORE UPDATE ON attachments WHEN NEW.offset > 0 BEGIN SELECT RAISE(FAIL,'injected offset failure'); END"));
        QVERIFY(!sync.synchronize("token",&error)); QCOMPARE(sync.statuses().first().offset,quint64(0)); QVERIFY(!QFileInfo::exists(dir.path()+"/assets/data.bin"));
        QVERIFY(sql(dir.path(),"DROP TRIGGER deny_offset")); QVERIFY2(sync.synchronize("token",&error),qPrintable(error));
        QCOMPARE(read(dir.path()+"/assets/data.bin"),bytes); QCOMPARE(http->gets,QList<quint64>({0,0,chunkSize,2*chunkSize}));
    }
    void publicationBeforeSqliteAckReconciles() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        http->publish("assets/data.bin","bytes");
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error));
          QVERIFY(sql(dir.path(),"CREATE TRIGGER deny_publish BEFORE UPDATE ON attachments WHEN NEW.state='published' BEGIN SELECT RAISE(FAIL,'injected publication failure'); END"));
          QVERIFY(!sync.synchronize("token",&error)); QCOMPARE(read(dir.path()+"/assets/data.bin"),QByteArray("bytes")); }
        QVERIFY(sql(dir.path(),"DROP TRIGGER deny_publish")); const auto count=http->gets.size();
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); QVERIFY2(sync.synchronize("token",&error),qPrintable(error));
          QCOMPARE(sync.statuses().first().state,QString("published")); QCOMPARE(http->gets.size(),count); }
    }
    void pathAttacksMissingReferencesAndBinding() {
        QTemporaryDir dir,outside; auto http=std::make_shared<MemoryTransport>(); QString error;
        QVERIFY(write(outside.path()+"/secret.bin","secret")); QVERIFY(QDir().mkpath(dir.path()+"/assets"));
        QVERIFY(QFile::link(outside.path()+"/secret.bin",dir.path()+"/assets/link.bin"));
        QVERIFY(write(dir.path()+"/Note.md","[missing](files/missing.pdf)\n"));
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); QVERIFY(!sync.synchronize("token",&error));
          QCOMPARE(sync.statuses().size(),1); QCOMPARE(sync.statuses().first().state,QString("missing")); QVERIFY(http->files.isEmpty()); }
        { AttachmentSync other(dir.path(),"30000000-0000-4000-8000-000000000002",http); QVERIFY(!other.open(&error)); QVERIFY(error.contains("another")); }
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); http->setBaseUrl(QUrl("http://different.invalid")); QVERIFY(!sync.synchronize("token",&error)); }
        http->setBaseUrl(QUrl("http://127.0.0.1:8080/")); http->publish("../outside.bin","bad");
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); QVERIFY(!sync.synchronize("token",&error)); QVERIFY(!QFileInfo::exists(dir.path()+"/outside.bin")); }
    }
    void fsyncFailureNeverAcknowledgesUncommittedBytes() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        http->publish("assets/data.bin","durable bytes");
        {
            AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error));
            failFsync=[](int fd) {
                const QFileInfo info(QFileInfo(QString("/proc/self/fd/%1").arg(fd)).symLinkTarget());
                return info.fileName().endsWith(".part") && info.size() > 0;
            };
            const bool synced=sync.synchronize("token",&error); failFsync={};
            QVERIFY(!synced); QVERIFY(error.contains("sync partial"));
            QCOMPARE(sync.statuses().first().offset,quint64(0)); QVERIFY(!QFileInfo::exists(dir.path()+"/assets/data.bin"));
        }
        AttachmentSync reopened(dir.path(),vault,http); QVERIFY(reopened.open(&error));
        QVERIFY2(reopened.synchronize("token",&error),qPrintable(error));
        QCOMPARE(read(dir.path()+"/assets/data.bin"),QByteArray("durable bytes")); QCOMPARE(http->gets,QList<quint64>({0,0}));
    }
    void uploadSqliteAckFailureResumesAuthoritativeServerOffset() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error,id;
        const QByteArray bytes(2*qsizetype(chunkSize)+4,'j'); QVERIFY(write(dir.path()+"/assets/data.bin",bytes));
        {
            AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error));
            QVERIFY(sql(dir.path(),"CREATE TRIGGER deny_offset BEFORE UPDATE ON attachments WHEN NEW.offset > 0 BEGIN SELECT RAISE(FAIL,'injected upload ack failure'); END"));
            QVERIFY(!sync.synchronize("token",&error)); QCOMPARE(sync.statuses().first().offset,quint64(0));
            id=sync.statuses().first().id; QCOMPARE(http->files[id].info.next_offset,chunkSize);
        }
        QVERIFY(sql(dir.path(),"DROP TRIGGER deny_offset"));
        AttachmentSync reopened(dir.path(),vault,http); QVERIFY(reopened.open(&error));
        QVERIFY2(reopened.synchronize("token",&error),qPrintable(error));
        QCOMPARE(reopened.statuses().first().id,id); QCOMPARE(http->files[id].bytes,bytes);
        QCOMPARE(http->puts,QList<quint64>({0,chunkSize,2*chunkSize}));
    }
    void expiredTransferGetsNewIdentity() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error,id;
        const QByteArray bytes(2*qsizetype(chunkSize)+4,'e'); QVERIFY(write(dir.path()+"/assets/data.bin",bytes));
        {
            AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); http->loseUpload=true;
            QVERIFY(!sync.synchronize("token",&error)); id=sync.statuses().first().id;
        }
        http->files[id].info.state="cancelled"; http->files[id].bytes.clear(); http->files[id].info.next_offset=0;
        AttachmentSync reopened(dir.path(),vault,http); QVERIFY(reopened.open(&error));
        QVERIFY2(reopened.synchronize("token",&error),qPrintable(error));
        QVERIFY(reopened.statuses().first().id != id); QCOMPARE(http->files.size(),2);
        QCOMPARE(http->files[id].info.state,QString("cancelled"));
    }
    void mutationCancellationLostReplyRestartsWithNewIdentity() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error,id;
        const auto path=dir.path()+"/assets/data.bin"; QVERIFY(write(path,QByteArray(2*qsizetype(chunkSize)+4,'a')));
        {
            AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); http->loseCancel=true;
            http->duringUpload=[&]{ QVERIFY(write(path,QByteArray(2*qsizetype(chunkSize)+4,'b'))); };
            QVERIFY(!sync.synchronize("token",&error)); id=sync.statuses().first().id;
            QCOMPARE(sync.statuses().first().state,QString("cancel_pending"));
        }
        AttachmentSync reopened(dir.path(),vault,http); QVERIFY(reopened.open(&error));
        QVERIFY2(reopened.synchronize("token",&error),qPrintable(error)); QVERIFY(reopened.statuses().first().id != id);
        QCOMPARE(reopened.statuses().first().state,QString("published")); QCOMPARE(http->files[id].info.state,QString("cancelled"));
    }
    void lostPublicationReplyThenCancellationDoesNotBlockSync() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        QVERIFY(write(dir.path()+"/assets/data.bin","final chunk"));
        {
            AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); http->loseUpload=true;
            QVERIFY(!sync.synchronize("token",&error)); QCOMPARE(sync.statuses().first().state,QString("uploading"));
            QVERIFY(!sync.cancel("assets/data.bin","token",&error)); QCOMPARE(sync.statuses().first().state,QString("published"));
        }
        AttachmentSync reopened(dir.path(),vault,http); QVERIFY(reopened.open(&error));
        QVERIFY2(reopened.synchronize("token",&error),qPrintable(error)); QVERIFY(reopened.statuses().first().error.isEmpty());
        QVERIFY(write(dir.path()+"/assets/another.bin","another"));
        QVERIFY2(reopened.synchronize("token",&error),qPrintable(error)); QCOMPARE(reopened.statuses().size(),2);
    }
    void metadataAndDownloadParentSymlinksFailClosed() {
        QTemporaryDir dir,outside; auto http=std::make_shared<MemoryTransport>(); QString error;
        QVERIFY(QFile::link(outside.path(),dir.path()+"/.lotus"));
        { AttachmentSync sync(dir.path(),vault,http); QVERIFY(!sync.open(&error)); }
        QVERIFY(QFile::remove(dir.path()+"/.lotus"));
        http->publish("assets/sub/data.bin","secret"); QVERIFY(QDir().mkpath(dir.path()+"/assets"));
        QVERIFY(QFile::link(outside.path(),dir.path()+"/assets/sub"));
        AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); QVERIFY(!sync.synchronize("token",&error));
        QVERIFY(!QFileInfo::exists(outside.path()+"/data.bin")); QVERIFY(http->gets.isEmpty());
    }
    void hardlinkedPartNeverMutatesIndependentBytes() {
        QTemporaryDir dir,outside; auto http=std::make_shared<MemoryTransport>(); QString error;
        const auto info=http->publish("assets/data.bin",QByteArray(2*qsizetype(chunkSize)+4,'e'));
        {
            AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); http->failDownloadAfter=1;
            QVERIFY(!sync.synchronize("token",&error));
        }
        const auto part=dir.path()+"/.lotus/attachments/"+info.id+".part";
        QVERIFY(QFile::remove(part)); const auto sentinel=outside.path()+"/keep.bin"; QVERIFY(write(sentinel,"unchanged"));
        QVERIFY(QFile::setPermissions(sentinel,QFile::ReadOwner|QFile::WriteOwner|QFile::ReadGroup));
        const auto permissions=QFileInfo(sentinel).permissions();
        QVERIFY(::link(QFile::encodeName(sentinel).constData(),QFile::encodeName(part).constData())==0);
        http->failDownloadAfter=-1; AttachmentSync reopened(dir.path(),vault,http); QVERIFY(reopened.open(&error));
        QVERIFY(!reopened.synchronize("token",&error)); QVERIFY(error.contains("hardlinks"));
        QCOMPARE(read(sentinel),QByteArray("unchanged")); QCOMPARE(QFileInfo(sentinel).permissions(),permissions);
        QVERIFY(!QFileInfo::exists(dir.path()+"/assets/data.bin"));
    }
    void explicitCancellationSupersedesMutationRestart() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        const auto path=dir.path()+"/assets/data.bin"; QVERIFY(write(path,QByteArray(2*qsizetype(chunkSize),'a')));
        AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); http->loseCancel=true;
        http->duringUpload=[&]{ QVERIFY(write(path,QByteArray(2*qsizetype(chunkSize),'b'))); };
        QVERIFY(!sync.synchronize("token",&error)); QCOMPARE(sync.statuses().first().state,QString("cancel_pending"));
        QVERIFY(sync.cancel("assets/data.bin","token",&error)); QCOMPARE(sync.statuses().first().state,QString("cancelled"));
        QVERIFY(sync.synchronize("token",&error)); QCOMPARE(http->files.size(),1);
    }
    void rootWikiRelativeMarkdownAndHiddenAssets() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        QVERIFY(write(dir.path()+"/docs/Note.md","![[/images/photo.bin]]\n[photo](../images/photo.bin)\n"));
        QVERIFY(write(dir.path()+"/images/photo.bin","photo")); QVERIFY(write(dir.path()+"/assets/.hidden.bin","hidden"));
        AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error)); QVERIFY2(sync.synchronize("token",&error),qPrintable(error));
        QCOMPARE(sync.statuses().size(),2); for(const auto &s:sync.statuses()) if(s.path=="images/photo.bin") QCOMPARE(s.reference_count,2);
    }
    void pendingCancellationStopsBeforeAnotherAttachmentStarts() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        const QByteArray a(2*qsizetype(chunkSize)+4,'a');
        QVERIFY(write(dir.path()+"/assets/A.bin",a)); QVERIFY(write(dir.path()+"/assets/B.bin","cancel me"));
        AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error));
        bool pendingCancel=false; http->duringUpload=[&]{ pendingCancel=true; };
        QVERIFY(!sync.synchronize("token",&error,{},[&]{return pendingCancel;}));
        QVERIFY(error.contains("pending cancellation")); QCOMPARE(http->files.size(),1);
        QCOMPARE(http->files.first().info.path,QString("assets/A.bin")); QCOMPARE(http->puts,QList<quint64>({0}));
        // The stop callback is scoped to synchronize. Deferred cancellation must work while its flag stays true.
        QVERIFY2(sync.cancel("assets/B.bin","token",&error),qPrintable(error));
        QVERIFY2(sync.synchronize("token",&error),qPrintable(error)); QCOMPARE(http->files.size(),1);
        QCOMPARE(http->files.first().bytes,a); QCOMPARE(http->files.first().info.state,QString("published"));
        for(const auto &status:sync.statuses()) if(status.path=="assets/B.bin") QCOMPARE(status.state,QString("cancelled"));
    }
    void movingNoteRebasesAttachmentsWithoutChangingPublishedIdentity() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        const auto note = QByteArray::fromHex("efbbbf") + QByteArray(
            "[pdf](assets/report.pdf#page=2 \"Report\")\r\n"
            "![image](<assets/image one.png#detail> 'Caption')\n"
            "![[assets/report.pdf#page=3|alias]] ![[/assets/image one.png|100]]\r\n"
            "`[code](assets/report.pdf)`\n```\n![code](assets/image.png)\n```\n");
        const QByteArray pdf("%PDF-1.4\n\0binary",17), image("\x89PNG\r\n\x1a\n",8);
        QVERIFY(write(dir.path()+"/guide.md",note)); QVERIFY(write(dir.path()+"/assets/report.pdf",pdf));
        QVERIFY(write(dir.path()+"/assets/image one.png",image));
        AttachmentSync attachments(dir.path(),vault,http); QVERIFY(attachments.open(&error));
        QVERIFY2(attachments.synchronize("token",&error),qPrintable(error));
        const auto files=http->files; const auto uploads=http->puts;
        ChangeQueue queue; QVERIFY(queue.open(dir.path()+"/.lotus/sync_queue.sqlite")); core::Vault local(dir.path());
        QVERIFY2(SyncSession::prepareLocalDocuments(queue,local,"offline-vault",{},&error),qPrintable(error));
        const auto id=queue.getLocalDocumentId("guide.md"); QVERIFY(!id.isEmpty());
        QVERIFY2(SyncSession::renameLocalDocument(queue,local,id,"notes/guide.md",&error),qPrintable(error));
        auto expected=note;
        expected.replace("](assets/report.pdf#", "](../assets/report.pdf#");
        expected.replace("](<assets/image one.png#", "](<../assets/image one.png#");
        // Literal code keeps its original bytes; only the two live link targets move.
        expected.replace("`[code](../assets/report.pdf)`","`[code](assets/report.pdf)`");
        QCOMPARE(read(dir.path()+"/notes/guide.md"),expected);
        QCOMPARE(read(dir.path()+"/assets/report.pdf"),pdf); QCOMPARE(read(dir.path()+"/assets/image one.png"),image);
        QVERIFY2(attachments.synchronize("token",&error),qPrintable(error));
        QCOMPARE(http->files.keys(),files.keys()); QCOMPARE(http->puts,uploads);
        for(auto it=files.begin();it!=files.end();++it) {
            QCOMPARE(http->files[it.key()].info.path,it->info.path); QCOMPARE(http->files[it.key()].bytes,it->bytes);
        }
        for(const auto &status:attachments.statuses()) QCOMPARE(status.reference_count,2);
    }
    void membershipRevocationStopsTransfers() {
        QTemporaryDir dir; auto http=std::make_shared<MemoryTransport>(); QString error;
        QVERIFY(write(dir.path()+"/assets/data.bin","secret")); AttachmentSync sync(dir.path(),vault,http); QVERIFY(sync.open(&error));
        http->denied=true; QVERIFY(!sync.synchronize("token",&error)); QVERIFY(http->files.isEmpty());
        http->denied=false; QVERIFY(sync.synchronize("token",&error));
        http->denied=true; QVERIFY(!sync.synchronize("token",&error)); QVERIFY(error.contains("Permission"));
    }
};
QTEST_GUILESS_MAIN(TestAttachmentSync)
#include "test_attachment_sync.moc"
