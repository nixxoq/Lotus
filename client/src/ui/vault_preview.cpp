#include "ui/vault_preview.hpp"
#include "core/byte_preservation.hpp"
#include "index/markdown_parser.hpp"
#include "ui/workspace_theme.hpp"

#include <QBuffer>
#include <QDir>
#include <QImageReader>
#include <QTextDocument>
#include <QUrl>
#include <QResizeEvent>

namespace ui {

VaultPreviewBrowser::VaultPreviewBrowser(QWidget *parent) : QTextBrowser(parent) {
    connect(this, &QTextBrowser::anchorClicked, this, [this](const QUrl &url) {
        if (url.scheme() != u"kb-callout") return;
        const auto key = url.path(QUrl::FullyDecoded).mid(1);
        const auto state = m_callouts.constFind(key);
        if (state == m_callouts.cend()) return;
        m_callouts.insert(key, !*state);
        emit calloutFoldChanged();
    });
}

core::MarkdownRenderMap VaultPreviewBrowser::renderMarkdown(const QString &markdown, qsizetype reveal) {
    core::MarkdownRenderOptions options;
    options.path = m_note;
    options.collapsed = [this](const QString &key, bool fallback) {
        auto it = m_callouts.find(key);
        if (it == m_callouts.end()) it = m_callouts.insert(key, fallback);
        return *it;
    };
    if (m_vault.isOpen() && markdown.contains(QStringLiteral("![["))) {
        const auto paths = m_vault.scanMarkdownFiles();
        options.resolve = [&paths](const QString &target, const QString &from, bool wiki) {
            auto key = target;
            if (wiki) {
                key.replace(u'\\', QStringLiteral("\\\\"));
                key.replace(u'#', QStringLiteral("\\#"));
            }
            return indexer::MarkdownParser::resolveNoteLink(key, from, paths, wiki);
        };
        options.load = [this, &markdown](const QString &path) -> std::optional<QString> {
            if (path == m_note) return markdown;
            QByteArray bytes;
            if (!m_vault.readFile(path, &bytes, nullptr, 2 * 1024 * 1024)) return std::nullopt;
            const auto encoding = core::BytePreservation::analyze(bytes);
            if (!encoding.is_valid_utf8) return std::nullopt;
            return core::BytePreservation::decode(bytes, encoding);
        };
        options.fileUrl = [this](const QString &path) {
            return QUrl::fromLocalFile(m_vault.absolutePath(path));
        };
        return core::MarkdownRenderer::renderDocument(*document(), markdown, reveal, options);
    }
    return core::MarkdownRenderer::renderDocument(*document(), markdown, reveal, options);
}

void VaultPreviewBrowser::resizeEvent(QResizeEvent *event) {
    QTextBrowser::resizeEvent(event);
    const int margin = qMax(0, (width() - WorkspaceTheme::noteWidth) / 2);
    setViewportMargins(margin, 0, margin, 0);
}

void VaultPreviewBrowser::setNote(const QString &root, const QString &relative_path) {
    if (m_vault.rootPath() != root || m_note != relative_path) m_callouts.clear();
    if (root.isEmpty() || relative_path.isEmpty() || !m_vault.open(root)) m_vault.close();
    m_note = relative_path;
    document()->setBaseUrl(QUrl::fromLocalFile(m_vault.absolutePath(relative_path)));
}

QVariant VaultPreviewBrowser::loadResource(int type, const QUrl &name) {
    if (type != QTextDocument::ImageResource || !m_vault.isOpen()) return {};
    QString relative;
    if (name.isLocalFile()) relative = m_vault.relativePath(name.toLocalFile());
    else if (name.scheme() == QStringLiteral("kb")) {
        relative = QUrl::fromPercentEncoding(name.path(QUrl::FullyEncoded).toUtf8());
        if (relative.startsWith('/')) relative.remove(0, 1);
        if (relative.startsWith('/')) relative.remove(0, 1);
    } else if (name.isRelative()) {
        const auto target = QUrl::fromPercentEncoding(name.path(QUrl::FullyEncoded).toUtf8());
        relative = QDir::cleanPath(QDir(QFileInfo(m_note).path()).filePath(target));
    } else return {};
    if (relative.isEmpty()) return {};
    QByteArray bytes;
    QString error;
    if (!m_vault.readFile(relative, &bytes, &error, 16 * 1024 * 1024)) return {};
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::ReadOnly)) return {};
    QImageReader reader(&buffer);
    const auto size = reader.size();
    if (!size.isValid() || quint64(size.width()) * quint64(size.height()) > 16 * 1024 * 1024) return {};
    const auto image = reader.read();
    return image.isNull() ? QVariant() : QVariant(image);
}

} // namespace ui
