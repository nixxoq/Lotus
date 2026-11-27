#pragma once

#include "core/geogebra_block.hpp"
#include <QList>
#include <QImage>
#include <QString>
#include <QUrl>
#include <functional>
#include <optional>

class QTextDocument;
class QUrl;

namespace indexer { struct MarkdownInlineLink; }

namespace core {

struct MarkdownTextSpan {
    qsizetype begin, end;
    int documentBegin, documentEnd;
};

struct MarkdownCellSpan {
    qsizetype begin, end;
    int documentBegin, documentEnd;
    int table, row, column;
    int missingCells{};
    qsizetype rawBegin{-1}, rawEnd{-1};
};

struct MarkdownSourceRange {
    qsizetype begin, end;
};

struct MarkdownTableRow {
    MarkdownSourceRange source;
    QList<MarkdownSourceRange> cells;
};

struct MarkdownTableSpan {
    int columns;
    // Source order: header, alignment divider, then body rows.
    QList<MarkdownTableRow> rows;
};

struct MarkdownImageSpan {
    qsizetype begin, end;
    int documentPosition;
    QUrl url;
    QSizeF size;
    qreal maxWidth{};
    bool editable;
    qsizetype sizeOffset, sizeLength;
    bool addSizeSeparator;
};

struct MarkdownRenderMap {
    QList<MarkdownTextSpan> spans;
    QList<MarkdownCellSpan> cells;
    QList<MarkdownTableSpan> tables;
    QList<qsizetype> tableDropOffsets;
    QList<MarkdownSourceRange> embeddedPositions;
    QList<GeoGebraSpec> geogebraBlocks;
    QList<MarkdownImageSpan> images;
    qsizetype revealedBegin{-1};
    qsizetype revealedEnd{-1};

    [[nodiscard]] qsizetype sourcePosition(int documentPosition) const;
    [[nodiscard]] int documentPosition(qsizetype sourcePosition) const;
};

struct MarkdownRenderOptions {
    QString path;
    std::function<QString(const QString &, const QString &, bool)> resolve;
    std::function<std::optional<QString>(const QString &)> load;
    std::function<QUrl(const QString &)> fileUrl;
    std::function<bool(const QString &, bool)> collapsed;
    std::function<QImage(const QUrl &)> imageResource;
    qreal imageMaxWidth{};
};

class MarkdownRenderer {
public:
    static QUrl linkUrl(const indexer::MarkdownInlineLink &link);
    static QString transformWikilinks(const QString &markdown);
    static QString renderToHtml(const QString &markdown, const QString &current_file_path = QString());
    static MarkdownRenderMap renderDocument(QTextDocument &document, const QString &markdown,
                                             qsizetype reveal = -1, const MarkdownRenderOptions &options = {});
};

} // namespace core
