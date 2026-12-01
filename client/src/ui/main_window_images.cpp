#include "ui/main_window.hpp"
#include "ui/live_preview.hpp"
#include "ui/image_mime.hpp"

#include <QBuffer>
#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QPointer>
#include <QStatusBar>
#include <QThread>
#include <QUuid>
#include <QUrl>
#include <vector>

namespace ui {
void MainWindow::importImages(WorkspaceView *view, const QMimeData *data, int begin, int end) {
    if (!view || !m_views.contains(view) || view->mode == 2 || !m_vault.isOpen() ||
        view->session->owner->isReadOnly() || m_access_revoked || begin < 0 || end < begin) return;
    const auto session = view->session;
    if (!session->replica || session->id.isEmpty() || end > session->owner->toPlainText().size()) return;
    const QPointer<QWidget> page(view->page);
    const auto generation = m_session_generation;
    const auto root = m_vault.rootPath();
    const auto selected = session->owner->toPlainText().mid(begin, end - begin);
    QSet<QString> reserved;
    for (const auto &status : m_attachment_statuses) reserved.insert(status.path);
    std::vector<uint8_t> start, finish;
    try {
        start = session->replica->createTextAnchor(begin);
        finish = session->replica->createTextAnchor(end);
    } catch (const std::exception &error) {
        onSyncFailed(QString::fromUtf8(error.what()));
        return;
    }
    struct Input { QString file; QImage pixels; };
    QList<Input> inputs;
    QString existing;
    QSize copiedSize;
    if (data->hasFormat(imageReferenceMime)) {
        const auto info = QJsonDocument::fromJson(data->data(imageReferenceMime)).object();
        const auto width = info.value("width").toInt(), height = info.value("height").toInt();
        if (width > 0 && width <= 16384 && height > 0 && height <= 16384) copiedSize = {width, height};
        if (info.value("vault").toString() == root) {
            const auto path = info.value("path").toString();
            QByteArray bytes;
            if (!path.isEmpty() && m_vault.readFile(path, &bytes, nullptr, 16 * 1024 * 1024)) {
                QBuffer buffer(&bytes);
                buffer.open(QIODevice::ReadOnly);
                QImageReader reader(&buffer);
                const auto size = reader.size();
                if (size.isValid() && qint64(size.width()) * size.height() <= 16 * 1024 * 1024 && !reader.read().isNull())
                    existing = m_vault.absolutePath(path);
            }
        }
    }
    if (existing.isEmpty()) {
        if (!data->hasFormat(imageReferenceMime) && data->hasUrls())
            for (const auto &url : data->urls()) if (isLocalImageUrl(url)) inputs.append(Input{url.toLocalFile(), {}});
        if (inputs.isEmpty() && data->hasImage()) {
            const auto pixels = qvariant_cast<QImage>(data->imageData());
            if (!pixels.isNull() && qint64(pixels.width()) * pixels.height() <= 16 * 1024 * 1024)
                inputs.append(Input{{}, pixels});
        }
        if (inputs.isEmpty()) { onSyncFailed(tr("No supported image data in the clipboard or drop.")); return; }
    }
    struct Result { QStringList paths; QStringList errors; };
    const auto result = std::make_shared<Result>();
    auto *thread = QThread::create([root, inputs, existing, result, reserved] {
        if (!existing.isEmpty()) { result->paths.append(existing); return; }
        core::Vault vault;
        if (!vault.open(root)) { result->errors.append(QStringLiteral("The vault is unavailable.")); return; }
        for (const auto &input : inputs) {
            if (QThread::currentThread()->isInterruptionRequested()) break;
            QByteArray encoded;
            QString name;
            if (!input.file.isEmpty()) {
                const QFileInfo source(input.file);
                const QStringList formats{"png", "jpg", "jpeg", "gif", "webp", "bmp"};
                if (!formats.contains(source.suffix().toLower()) || source.size() > 16 * 1024 * 1024) {
                    result->errors.append(QStringLiteral("Unsupported or oversized image: %1").arg(source.fileName()));
                    continue;
                }
                core::Vault external;
                if (!external.open(source.absolutePath()) ||
                    !external.readFile(source.fileName(), &encoded, nullptr, 16 * 1024 * 1024)) {
                    result->errors.append(QStringLiteral("Cannot safely read image: %1").arg(source.fileName()));
                    continue;
                }
                QBuffer content(&encoded);
                content.open(QIODevice::ReadOnly);
                QImageReader reader(&content);
                const auto size = reader.size();
                if (!size.isValid() || qint64(size.width()) * size.height() > 16 * 1024 * 1024 || reader.read().isNull()) {
                    result->errors.append(QStringLiteral("Cannot decode image: %1").arg(source.fileName())); continue;
                }
                name = source.fileName();
            } else {
                QBuffer output(&encoded);
                output.open(QIODevice::WriteOnly);
                if (!input.pixels.save(&output, "PNG") || encoded.size() > 16 * 1024 * 1024) {
                    result->errors.append(QStringLiteral("The clipboard image exceeds the preview limits.")); continue;
                }
                name = QStringLiteral("Image-%1.png").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            }
            core::SaveResult saved;
            QString target;
            for (int attempt = 0; attempt < 100; ++attempt) {
                const QFileInfo info(name);
                const auto unique = attempt ? info.completeBaseName() + QStringLiteral(" (%1).").arg(attempt) + info.suffix() : name;
                const auto relative = QStringLiteral("assets/") + unique;
                if (reserved.contains(relative)) continue;
                if (!vault.resolvePath(relative, &target)) break;
                if (QFileInfo::exists(target)) continue;
                saved = core::AtomicFile::writeAtomicPreserving(target, encoded,
                    root + QStringLiteral("/.lotus/recovery"), {}, false);
                if (saved.success) break;
                if (!QFileInfo::exists(target)) break;
            }
            if (!saved.success) {
                result->errors.append(saved.error_message.isEmpty() ? QStringLiteral("Cannot publish image.") : saved.error_message);
                continue;
            }
            QByteArray published;
            if (!vault.readFile(vault.relativePath(target), &published, nullptr, 16 * 1024 * 1024)) {
                result->errors.append(QStringLiteral("Cannot validate the published image."));
                continue;
            }
            QBuffer verify(&published);
            verify.open(QIODevice::ReadOnly);
            QImageReader reader(&verify);
            const auto size = reader.size();
            if (!size.isValid() || qint64(size.width()) * size.height() > 16 * 1024 * 1024 || reader.read().isNull()) {
                result->errors.append(QStringLiteral("The source changed while importing the image."));
                continue;
            }
            result->paths.append(target);
        }
    });
    connect(thread, &QThread::finished, this, [this, session, page, generation, result, start, finish, selected, copiedSize] {
        if (generation != m_session_generation || !page || !m_sessions.contains(session) ||
            session->owner->isReadOnly() || m_access_revoked) return;
        try {
            const auto first = session->replica->resolveTextAnchor(start);
            const auto last = session->replica->resolveTextAnchor(finish);
            const auto source = session->owner->toPlainText();
            if (!first || !last || *first > *last || source.mid(*first, *last - *first) != selected) {
                onSyncFailed(tr("The insertion selection changed. The imported files remain in assets/.")); return;
            }
            QStringList links;
            for (const auto &file : result->paths) {
                const auto relative = QDir(QFileInfo(session->owner->filePath()).path()).relativeFilePath(file);
                auto label = QFileInfo(file).fileName();
                for (const auto ch : {u'\\', u'[', u']', u'|'}) label.replace(ch, QString(u'\\') + ch);
                if (copiedSize.isValid()) label += QStringLiteral("|%1x%2").arg(copiedSize.width()).arg(copiedSize.height());
                links.append(QStringLiteral("![%1](%2)").arg(label, QString::fromLatin1(QUrl::toPercentEncoding(relative, "/-._~"))));
            }
            if (!links.isEmpty()) {
                const auto left = *first == 0 ? QString{} : source[*first - 1] != u'\n' ? QStringLiteral("\n\n")
                    : *first > 1 && source[*first - 2] != u'\n' ? QStringLiteral("\n") : QString{};
                const auto right = *last == source.size() ? QStringLiteral("\n") : source[*last] != u'\n'
                    ? QStringLiteral("\n\n") : QStringLiteral("\n");
                const auto insertion = left + links.join(QStringLiteral("\n\n")) + right;
                if (applySessionEdit(session, session->owner->document()->revision(),
                    {{{*first, *last - *first, insertion}}, *first + insertion.size()})) {
                    for (auto *target : m_views) if (target->page == page && target == m_active_view) {
                        const auto caret = *first + insertion.size();
                        if (target->mode == 3) target->live->setSourceSelection(caret, caret);
                        else { auto cursor = target->editor->textCursor(); cursor.setPosition(caret); target->editor->setTextCursor(cursor); }
                    }
                    if (m_sync_worker) triggerSync();
                }
            }
            if (!result->errors.isEmpty()) onSyncFailed(result->errors.join(u'\n'));
        } catch (const std::exception &error) { onSyncFailed(QString::fromUtf8(error.what())); }
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}
} // namespace ui
