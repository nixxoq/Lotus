#pragma once

#include "core/vault.hpp"
#include "core/markdown_renderer.hpp"
#include <QHash>
#include <QImage>
#include <QSet>
#include <QTextBrowser>
#include <optional>

namespace ui {

class GeoGebraWidget;

class VaultPreviewBrowser : public QTextBrowser {
    Q_OBJECT

public:
    explicit VaultPreviewBrowser(QWidget *parent = nullptr);
    core::MarkdownRenderMap renderMarkdown(const QString &markdown, qsizetype reveal = -1);
    [[nodiscard]] bool usesImageResources(const QSet<QString> &paths) const;
    void invalidateImageCache(const QSet<QString> &paths = {});
    [[nodiscard]] int imageDecodeCount() const { return m_imageDecodeCount; }

    void setGeoGebraEditable(bool editable);
    void setGeoGebraLivePreviewMode(bool livePreview);
    QString resolveAttachmentPath(const QString &target, bool wikilink) const;
    std::optional<core::GeoGebraSpec> focusedGeoGebraSpec() const;
    bool triggerFocusedGeoGebraToLatex();

signals:
    void calloutFoldChanged();
    void geoGebraSaveRequested(const core::GeoGebraSpec &spec, const QByteArray &ggbBytes);
    void geoGebraExportRequested(const core::GeoGebraSpec &spec, const QByteArray &ggbBytes);
    void geoGebraRevealCodeRequested(qsizetype sourceBegin);
    void geoGebraMetadataChanged(const core::GeoGebraSpec &spec);
    void geoGebraConvertToLatexRequested(const core::GeoGebraSpec &spec);
    void imageLayoutWidthChanged();

public:
    void setNote(const QString &root, const QString &relative_path);

protected:
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    QVariant loadResource(int type, const QUrl &name) override;
    [[nodiscard]] int imageLayoutWidth() const;

private:
    void syncGeoGebraWidgets(const core::MarkdownRenderMap &map);
    void positionGeoGebraWidgets();
    [[nodiscard]] QString imageResourcePath(const QUrl &name) const;
    struct CachedImage {
        QImage image;
        qint64 fileSize{-1};
        qint64 modifiedMs{-1};
    };

    core::Vault m_vault;
    QString m_note;
    QHash<QString, bool> m_callouts;
    QList<core::GeoGebraSpec> m_geogebraBlocks;
    QList<QString> m_geogebraKeys;
    QHash<QString, GeoGebraWidget *> m_geogebraWidgets;
    bool m_geogebraEditable{false};
    bool m_geogebraLivePreview{false};
    QHash<QString, CachedImage> m_imageCache;
    QSet<QString> m_imagePaths;
    int m_renderedImageWidth{};
    int m_imageDecodeCount{};
    bool m_hasImages{};
    bool m_imageLayoutPending{};
};

} // namespace ui
