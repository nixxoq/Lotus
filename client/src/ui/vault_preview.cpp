#include "ui/vault_preview.hpp"
#include "core/byte_preservation.hpp"
#include "index/markdown_parser.hpp"
#include "ui/geogebra_widget.hpp"
#include "ui/workspace_theme.hpp"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHideEvent>
#include <QImageReader>
#include <QResizeEvent>
#include <QScrollBar>
#include <QSet>
#include <QShowEvent>
#include <QTextBlock>
#include <QTextDocument>
#include <QTimer>
#include <QUrl>

namespace ui {

VaultPreviewBrowser::VaultPreviewBrowser(QWidget *parent) : QTextBrowser(parent) {
    connect(this, &QTextBrowser::anchorClicked, this, [this](const QUrl &url) {
        if (url.scheme() != u"lotus-callout") return;
        const auto key = url.path(QUrl::FullyDecoded).mid(1);
        const auto state = m_callouts.constFind(key);
        if (state == m_callouts.cend()) return;
        m_callouts.insert(key, !*state);
        emit calloutFoldChanged();
    });
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, &VaultPreviewBrowser::positionGeoGebraWidgets);
    connect(horizontalScrollBar(), &QScrollBar::valueChanged, this, &VaultPreviewBrowser::positionGeoGebraWidgets);
    connect(document()->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged,
            this, &VaultPreviewBrowser::positionGeoGebraWidgets);
}

void VaultPreviewBrowser::setGeoGebraEditable(bool editable) {
    m_geogebraEditable = editable;
    for (auto *widget : std::as_const(m_geogebraWidgets)) {
        widget->setEditable(editable);
    }
}

void VaultPreviewBrowser::setGeoGebraLivePreviewMode(bool livePreview) {
    m_geogebraLivePreview = livePreview;
    for (auto *widget : std::as_const(m_geogebraWidgets)) {
        widget->setLivePreviewMode(livePreview);
    }
}

QString VaultPreviewBrowser::resolveAttachmentPath(const QString &target, bool wikilink) const {
    if (!m_vault.isOpen() || target.trimmed().isEmpty()) return {};
    const auto cleanTarget = QUrl::fromPercentEncoding(target.toUtf8());
    if (wikilink) {
        const auto attachments = m_vault.scanAttachmentFiles();
        for (const auto &rel : attachments) {
            if (rel.compare(cleanTarget, Qt::CaseInsensitive) == 0) return rel;
        }
        const auto suffix = QLatin1Char('/') + cleanTarget;
        for (const auto &rel : attachments) {
            if (rel.endsWith(suffix, Qt::CaseInsensitive) ||
                QFileInfo(rel).fileName().compare(cleanTarget, Qt::CaseInsensitive) == 0) {
                return rel;
            }
        }
    }
    const QString noteDir = QFileInfo(m_note).path();
    const QString joined = (noteDir.isEmpty() || noteDir == QStringLiteral("."))
        ? cleanTarget
        : QDir(noteDir).filePath(cleanTarget);
    return core::Vault::normalizePath(QDir::cleanPath(joined));
}

std::optional<core::GeoGebraSpec> VaultPreviewBrowser::focusedGeoGebraSpec() const {
    QWidget *focus = QApplication::focusWidget();
    if (!focus) return std::nullopt;
    for (qsizetype i = 0; i < m_geogebraBlocks.size() && i < m_geogebraKeys.size(); ++i) {
        if (auto *widget = m_geogebraWidgets.value(m_geogebraKeys[i], nullptr)) {
            if (widget == focus || widget->isAncestorOf(focus)) {
                return widget->spec();
            }
        }
    }
    return std::nullopt;
}

bool VaultPreviewBrowser::triggerFocusedGeoGebraToLatex() {
    QWidget *focus = QApplication::focusWidget();
    if (!focus) return false;
    for (qsizetype i = 0; i < m_geogebraBlocks.size() && i < m_geogebraKeys.size(); ++i) {
        if (auto *widget = m_geogebraWidgets.value(m_geogebraKeys[i], nullptr)) {
            if (widget == focus || widget->isAncestorOf(focus)) {
                widget->triggerConvertToLatex();
                return true;
            }
        }
    }
    return false;
}

core::MarkdownRenderMap VaultPreviewBrowser::renderMarkdown(const QString &markdown, qsizetype reveal) {
    core::MarkdownRenderOptions options;
    options.path = m_note;
    m_hasImages = false;
    m_imagePaths.clear();
    m_renderedImageWidth = imageLayoutWidth();
    options.imageMaxWidth = m_renderedImageWidth;
    QHash<QUrl, QImage> images;
    options.imageResource = [this, &images](const QUrl &url) {
        m_hasImages = true;
        if (const auto it = images.constFind(url); it != images.cend()) return *it;
        const auto path = imageResourcePath(url);
        if (!path.isEmpty()) m_imagePaths.insert(core::Vault::normalizePath(path));
        auto image = loadResource(QTextDocument::ImageResource, url).value<QImage>();
        images.insert(url, image);
        return image;
    };
    options.collapsed = [this](const QString &key, bool fallback) {
        auto it = m_callouts.find(key);
        if (it == m_callouts.end()) it = m_callouts.insert(key, fallback);
        return *it;
    };
    core::MarkdownRenderMap map;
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
        map = core::MarkdownRenderer::renderDocument(*document(), markdown, reveal, options);
    } else {
        map = core::MarkdownRenderer::renderDocument(*document(), markdown, reveal, options);
    }
    syncGeoGebraWidgets(map);
    return map;
}

void VaultPreviewBrowser::syncGeoGebraWidgets(const core::MarkdownRenderMap &map) {
    m_geogebraBlocks = map.geogebraBlocks;
    m_geogebraKeys.clear();
    if (QGuiApplication::platformName() == QStringLiteral("offscreen")) return;

    QSet<QString> activeKeys;
    int fenceOrdinal = 0;
    QHash<QString, int> attachmentOrdinals;

    for (const auto &spec : std::as_const(m_geogebraBlocks)) {
        QString key;
        if (spec.kind == core::GeoGebraSpec::Kind::FencedBlock) {
            key = QStringLiteral("fence:%1").arg(fenceOrdinal++);
        } else {
            const int ord = attachmentOrdinals[spec.attachmentTarget]++;
            key = QStringLiteral("att:%1:%2").arg(spec.attachmentTarget).arg(ord);
        }
        m_geogebraKeys.append(key);
        activeKeys.insert(key);

        auto *widget = m_geogebraWidgets.value(key, nullptr);
        if (!widget) {
            widget = new GeoGebraWidget(viewport());
            widget->setEditable(m_geogebraEditable);
            widget->setLivePreviewMode(m_geogebraLivePreview);
            connect(widget, &GeoGebraWidget::saveRequested, this, &VaultPreviewBrowser::geoGebraSaveRequested);
            connect(widget, &GeoGebraWidget::exportToAttachmentRequested, this, &VaultPreviewBrowser::geoGebraExportRequested);
            connect(widget, &GeoGebraWidget::revealCodeRequested, this, &VaultPreviewBrowser::geoGebraRevealCodeRequested);
            connect(widget, &GeoGebraWidget::specMetadataChanged, this, &VaultPreviewBrowser::geoGebraMetadataChanged);
            connect(widget, &GeoGebraWidget::convertToLatexRequested, this, &VaultPreviewBrowser::geoGebraConvertToLatexRequested);
            m_geogebraWidgets.insert(key, widget);
        }

        QByteArray attachmentBytes;
        if (spec.kind == core::GeoGebraSpec::Kind::Attachment && m_vault.isOpen()) {
            const auto rel = resolveAttachmentPath(spec.attachmentTarget, spec.attachmentWikilink);
            if (!rel.isEmpty()) {
                m_vault.readFile(rel, &attachmentBytes, nullptr, 16 * 1024 * 1024);
            }
        }
        widget->setEditable(m_geogebraEditable);
        widget->setLivePreviewMode(m_geogebraLivePreview);
        widget->setSpec(spec, attachmentBytes);
    }

    for (auto it = m_geogebraWidgets.begin(); it != m_geogebraWidgets.end();) {
        if (!activeKeys.contains(it.key())) {
            it.value()->hide();
            it.value()->deleteLater();
            it = m_geogebraWidgets.erase(it);
        } else {
            ++it;
        }
    }

    positionGeoGebraWidgets();
    QTimer::singleShot(0, this, &VaultPreviewBrowser::positionGeoGebraWidgets);
}

void VaultPreviewBrowser::positionGeoGebraWidgets() {
    if (m_geogebraWidgets.isEmpty()) return;
    if (!isVisible()) {
        for (auto *widget : std::as_const(m_geogebraWidgets)) widget->hide();
        return;
    }

    const int scrollX = horizontalScrollBar()->value();
    const int scrollY = verticalScrollBar()->value();
    const auto *layout = document()->documentLayout();
    const int maxW = WorkspaceTheme::noteWidth - 2 * WorkspaceTheme::documentMargin;
    const int widgetW = qMax(240, qMin(viewport()->width() - 2 * WorkspaceTheme::documentMargin, maxW));
    const int widgetX = qMax(0, (viewport()->width() - widgetW) / 2) - scrollX;

    for (qsizetype i = 0; i < m_geogebraBlocks.size() && i < m_geogebraKeys.size(); ++i) {
        const auto &spec = m_geogebraBlocks[i];
        auto *widget = m_geogebraWidgets.value(m_geogebraKeys[i], nullptr);
        if (!widget) continue;
        const QTextBlock block = document()->findBlockByNumber(spec.documentBlockNumber);
        if (!block.isValid()) {
            widget->hide();
            continue;
        }
        const QRectF rect = layout->blockBoundingRect(block);
        const int height = widget->isResizing() ? widget->spec().height : spec.height;
        const int widgetH = height + core::GeoGebraSpec::headerBarHeight;
        const int widgetY = qRound(rect.top()) - scrollY;
        widget->setGeometry(widgetX, widgetY, widgetW, widgetH);
        widget->show();
    }
}

bool VaultPreviewBrowser::usesImageResources(const QSet<QString> &paths) const {
    return m_imagePaths.intersects(paths);
}

void VaultPreviewBrowser::invalidateImageCache(const QSet<QString> &paths) {
    if (paths.isEmpty()) {
        m_imageCache.clear();
        return;
    }
    for (const auto &path : paths) m_imageCache.remove(core::Vault::normalizePath(path));
}

void VaultPreviewBrowser::resizeEvent(QResizeEvent *event) {
    QTextBrowser::resizeEvent(event);
    const int margin = qMax(0, (width() - WorkspaceTheme::noteWidth) / 2);
    setViewportMargins(margin, 0, margin, 0);
    positionGeoGebraWidgets();
    if (!m_hasImages || m_imageLayoutPending || imageLayoutWidth() == m_renderedImageWidth) return;
    m_imageLayoutPending = true;
    QTimer::singleShot(0, this, [this] {
        m_imageLayoutPending = false;
        if (m_hasImages && imageLayoutWidth() != m_renderedImageWidth) emit imageLayoutWidthChanged();
    });
}

void VaultPreviewBrowser::showEvent(QShowEvent *event) {
    QTextBrowser::showEvent(event);
    positionGeoGebraWidgets();
}

void VaultPreviewBrowser::hideEvent(QHideEvent *event) {
    QTextBrowser::hideEvent(event);
    for (auto *widget : std::as_const(m_geogebraWidgets)) widget->hide();
}

int VaultPreviewBrowser::imageLayoutWidth() const {
    return qMax(1, viewport()->width() - 2 * WorkspaceTheme::documentMargin);
}

void VaultPreviewBrowser::setNote(const QString &root, const QString &relative_path) {
    if (m_vault.rootPath() != root) m_imageCache.clear();
    if (m_vault.rootPath() != root || m_note != relative_path) m_callouts.clear();
    if (root.isEmpty() || relative_path.isEmpty() || !m_vault.open(root)) m_vault.close();
    m_note = relative_path;
    document()->setBaseUrl(QUrl::fromLocalFile(m_vault.absolutePath(relative_path)));
}

QString VaultPreviewBrowser::imageResourcePath(const QUrl &name) const {
    if (!m_vault.isOpen()) return {};
    if (name.isLocalFile()) return m_vault.relativePath(name.toLocalFile());
    if (name.scheme() == u"lotus-note") {
        auto relative = QUrl::fromPercentEncoding(name.path(QUrl::FullyEncoded).toUtf8());
        if (relative.startsWith('/')) relative.remove(0, 1);
        if (relative.startsWith('/')) relative.remove(0, 1);
        return relative;
    }
    if (name.isRelative()) {
        const auto target = QUrl::fromPercentEncoding(name.path(QUrl::FullyEncoded).toUtf8());
        return QDir::cleanPath(QDir(QFileInfo(m_note).path()).filePath(target));
    }
    return {};
}

QVariant VaultPreviewBrowser::loadResource(int type, const QUrl &name) {
    if (type != QTextDocument::ImageResource) return {};
    const auto relative = imageResourcePath(name);
    if (relative.isEmpty()) return {};
    const auto normalized = core::Vault::normalizePath(relative);
    const QFileInfo info(m_vault.absolutePath(normalized));
    if (const auto cached = m_imageCache.constFind(normalized);
        cached != m_imageCache.cend() && info.exists() && info.isFile() && !info.isSymLink() &&
        info.size() == cached->fileSize &&
        info.lastModified().toMSecsSinceEpoch() == cached->modifiedMs) {
        return QVariant(cached->image);
    }
    QByteArray bytes;
    QString error;
    if (!m_vault.readFile(relative, &bytes, &error, 16 * 1024 * 1024)) {
        m_imageCache.remove(normalized);
        return {};
    }
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::ReadOnly)) return {};
    QImageReader reader(&buffer);
    const auto size = reader.size();
    if (!size.isValid() || quint64(size.width()) * quint64(size.height()) > 16 * 1024 * 1024) return {};
    const auto image = reader.read();
    if (image.isNull()) {
        m_imageCache.remove(normalized);
        return {};
    }
    ++m_imageDecodeCount;
    if (m_imageCache.size() >= 64) m_imageCache.clear();
    m_imageCache.insert(normalized, {image, info.size(), info.lastModified().toMSecsSinceEpoch()});
    return QVariant(image);
}

} // namespace ui
