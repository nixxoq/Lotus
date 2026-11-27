#include <QTextDocumentFragment>
#include <QSet>
#include "core/markdown_renderer.hpp"
#include "core/geogebra_block.hpp"
#include "core/math_render.hpp"
#include "core/table_edit.hpp"

#include "index/markdown_parser.hpp"
#include "ui/workspace_theme.hpp"
#include <QColor>
#include <QCryptographicHash>
#include <QHash>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextTable>
#include <QUrl>
#include <QUrlQuery>
#include <algorithm>
#include <utility>
#include <QTextDocument>

namespace core {

QString MarkdownRenderer::transformWikilinks(const QString &markdown) {
    QString result = markdown;
    const auto links = indexer::MarkdownParser::wikiLinks(markdown);

    // Replace from end to start to preserve indices
    for (auto it = links.crbegin(); it != links.crend(); ++it) {
        const auto &link = *it;
        const auto display = (link.alias.isEmpty() ? link.target : link.alias).toHtmlEscaped();
        QString url = QStringLiteral("kb:///") + QUrl::toPercentEncoding(link.target);
        if (!link.anchor.isEmpty()) url += QLatin1Char('#') + QUrl::toPercentEncoding(link.anchor);
        url = url.toHtmlEscaped();
        QString replacement;
        if (link.is_embed) {
            const auto lower = link.target.toLower();
            if (lower.endsWith(QStringLiteral(".png")) || lower.endsWith(QStringLiteral(".jpg")) ||
                lower.endsWith(QStringLiteral(".jpeg")) || lower.endsWith(QStringLiteral(".svg")) ||
                lower.endsWith(QStringLiteral(".gif")) || lower.endsWith(QStringLiteral(".webp"))) {
                replacement = QStringLiteral("<img src=\"%1\" alt=\"%2\" style=\"max-width: 100%;\" />")
                    .arg(url, display);
            } else {
                replacement = QStringLiteral("<a href=\"%1\" class=\"kb-embed\">[Embed: %2]</a>").arg(url, display);
            }
        } else {
            replacement = QStringLiteral("<a href=\"%1\" class=\"kb-wikilink\">%2</a>").arg(url, display);
        }
        result.replace(link.position, link.length, replacement);
    }
    return result;
}

QUrl MarkdownRenderer::linkUrl(const indexer::MarkdownInlineLink &link) {
    if (link.is_wikilink) {
        auto url = QByteArray("kb:///") + QUrl::toPercentEncoding(link.target);
        if (!link.anchor.isEmpty()) url += '#' + QUrl::toPercentEncoding(link.anchor);
        return QUrl::fromEncoded(url);
    }
    auto target = link.target;
    // The parser already separated the fragment. A remaining '#' was escaped in the path.
    target.replace(QLatin1Char('#'), QStringLiteral("%23"));
    auto url = QUrl::fromEncoded(target.toUtf8());
    if (!link.anchor.isEmpty())
        url.setFragment(QUrl::fromPercentEncoding(link.anchor.toUtf8()), QUrl::DecodedMode);
    return url;
}

namespace {

struct SourceRange {
    qsizetype begin;
    qsizetype end;
    int missingCells{};
    qsizetype rawBegin{-1}, rawEnd{-1};
};

bool contains(SourceRange range, qsizetype position) {
    return range.begin <= position && position <= range.end;
}

SourceRange trimmed(const QString &source, SourceRange range) {
    while (range.begin < range.end && source[range.begin].isSpace()) ++range.begin;
    while (range.begin < range.end && source[range.end - 1].isSpace()) --range.end;
    return range;
}

bool escaped(const QString &source, qsizetype position) {
    qsizetype end = position;
    while (position > 0 && source[position - 1] == u'\\') --position;
    return (end - position) % 2 != 0;
}

bool escapable(QChar ch) {
    const auto code = ch.unicode();
    return (code >= 0x21 && code <= 0x2f) || (code >= 0x3a && code <= 0x40) ||
        (code >= 0x5b && code <= 0x60) || (code >= 0x7b && code <= 0x7e);
}

bool imageLink(const indexer::MarkdownInlineLink &link) {
    if (!link.is_embed || isGeoGebraExtension(link.target)) return false;
    if (isGeoGebraExtension(link.target)) return false;
    if (!link.is_wikilink) return true;
    const auto extension = link.target.section(u'.', -1).toLower();
    return extension == u"png" || extension == u"jpg" || extension == u"jpeg" ||
        extension == u"gif" || extension == u"svg" || extension == u"webp";
}

struct ImageLabel {
    QString alt;
    QSize size;
    SourceRange dimensions;
    bool addSizeSeparator;
};

ImageLabel parseImageLabel(const QString &source, const indexer::MarkdownInlineLink &link) {
    SourceRange label{link.label_position, link.label_position + link.label_length};
    bool wikiAlias = false;
    if (link.is_wikilink) {
        const auto end = link.position + link.length - 2;
        label = {end, end};
        for (auto i = link.position + 3; i < end; ++i) {
            if (source[i] != u'|' || escaped(source, i)) continue;
            label = trimmed(source, {i + 1, end});
            wikiAlias = true;
            break;
        }
    }

    auto separator = label.end;
    for (auto i = label.end; i > label.begin; --i) {
        if (source[i - 1] != u'|' || escaped(source, i - 1)) continue;
        separator = i - 1;
        break;
    }
    const bool hasSeparator = separator < label.end;
    const auto candidate = trimmed(source, {hasSeparator ? separator + 1 : label.begin, label.end});
    auto altEnd = label.end;
    auto dimensions = SourceRange{label.end, label.end};
    QSize size;
    bool addSizeSeparator = !wikiAlias || label.begin != label.end;
    if (hasSeparator || wikiAlias) {
        static const QRegularExpression pattern(QStringLiteral(R"(\A([0-9]+)(?:[xX]([0-9]+))?\z)"));
        const auto match = pattern.matchView(QStringView(source).mid(candidate.begin, candidate.end - candidate.begin));
        if (match.hasMatch()) {
            const auto width = match.capturedView(1).toInt();
            const auto height = match.capturedView(2).toInt();
            if (width > 0 && (match.capturedView(2).isEmpty() || height > 0)) {
                size = QSize(width, height);
                dimensions = candidate;
                altEnd = hasSeparator ? separator : label.begin;
                addSizeSeparator = false;
            }
        }
    }

    QString alt;
    for (auto i = label.begin; i < altEnd; ++i) {
        if (source[i] == u'\\' && i + 1 < altEnd && escapable(source[i + 1])) ++i;
        alt += source[i];
    }
    if (link.is_wikilink && alt.isEmpty()) alt = link.target;
    return {alt, size, dimensions, addSizeSeparator};
}

std::optional<SourceRange> embedSection(const QString &text, const QString &anchor) {
    if (anchor.isEmpty()) return SourceRange{0, text.size()};
    const auto position = indexer::MarkdownParser::resolveNoteAnchor(text, anchor, true);
    if (!position) return {};
    auto begin = *position > 0 ? text.lastIndexOf(u'\n', *position - 1) + 1 : 0;
    const auto anchors = indexer::MarkdownParser::noteAnchors(text);
    if (anchor.startsWith(u'^')) {
        const auto id = anchor.mid(1).normalized(QString::NormalizationForm_C);
        for (const auto &block : anchors) {
            if (block.is_block && block.position == *position &&
                block.label.normalized(QString::NormalizationForm_C) == id && block.content_end >= begin)
                return trimmed(text, {begin, block.content_end});
        }
        return {};
    }
    const auto level = [&](qsizetype start) {
        auto head = start;
        while (head < text.size() && text[head] == u' ') ++head;
        auto end = head;
        while (end < text.size() && text[end] == u'#') ++end;
        if (end > head) return end - head;
        const auto next = text.indexOf(u'\n', start);
        return qsizetype(next >= 0 && next + 1 < text.size() && text[next + 1] == u'-' ? 2 : 1);
    };
    const auto targetLevel = level(begin);
    auto end = text.size();
    for (const auto &next : anchors) {
        if (next.is_block || next.position <= *position) continue;
        const auto line = text.lastIndexOf(u'\n', next.position - 1) + 1;
        if (level(line) <= targetLevel) { end = line; break; }
    }
    return SourceRange{begin, end};
}

class Projection {
public:
    Projection(QTextDocument &document, const QString &source, qsizetype reveal,
               MarkdownRenderOptions options, QSet<QString> ancestors = {},
               qsizetype *remaining = nullptr, qsizetype sourceOffset = 0, const QString *originalNote = nullptr)
        : document(document), source(source), reveal(reveal), options(std::move(options)),
          ancestors(std::move(ancestors)), remaining(remaining ? remaining : &initialBudget),
          sourceOffset(sourceOffset) {
        if (this->ancestors.isEmpty()) this->ancestors.insert(this->options.path + u'#');
        for (auto link : indexer::MarkdownParser::inlineLinks(source)) links.insert(link.position, std::move(link));
        qsizetype begin = 0;
        for (qsizetype i = 0; i < source.size(); ++i) {
            if (source[i] == u'\n') {
                lines.append({begin, i});
                begin = i + 1;
            }
        }
        lines.append({begin, source.size()});
        if (source.contains(u"%%") || source.contains(u"[^")) {
            const auto prose = indexer::MarkdownParser::proseMask(source, comments);
            if (source.contains(u"[^")) {
                scanFootnotes(prose);
                if (originalNote) scanFootnoteTargets(*originalNote);
            }
        }
    }

    MarkdownRenderMap render() {
        document.clear();
        QFont font;
        font.setPixelSize(16);
        document.setDefaultFont(font);
        document.setDocumentMargin(ui::WorkspaceTheme::documentMargin);
        QTextOption textOption = document.defaultTextOption();
        textOption.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        document.setDefaultTextOption(textOption);

        QTextCursor cursor(&document);
        renderBlocks(cursor, lines);
        std::sort(map.tableDropOffsets.begin(), map.tableDropOffsets.end());
        map.tableDropOffsets.erase(std::unique(map.tableDropOffsets.begin(), map.tableDropOffsets.end()), map.tableDropOffsets.end());
        if (map.spans.isEmpty()) map.spans.append({0, source.size(), 0, 0});
        return std::move(map);
    }

private:
    QTextDocument &document;
    const QString &source;
    qsizetype reveal;
    MarkdownRenderOptions options;
    QSet<QString> ancestors;
    qsizetype initialBudget = 2 * 1024 * 1024;
    qsizetype *remaining;
    qsizetype sourceOffset;
    QHash<qsizetype, indexer::MarkdownInlineLink> links;
    QList<SourceRange> lines;
    QList<QPair<qsizetype, qsizetype>> comments;
    struct Footnote {
        QString label;
        qsizetype firstLine;
        qsizetype lastLine;
        qsizetype textStart;
        QList<qsizetype> references;
    };
    QHash<QString, Footnote> footnotes;
    QHash<qsizetype, QString> footnotesAtLine;
    QHash<QString, qsizetype> footnoteTargets;
    MarkdownRenderMap map;
    bool needsBlock = false;
    int tableCount = 0;

    int footnoteInset = 0;

    void renderBlocks(QTextCursor &cursor, const QList<SourceRange> &blockLines) {
        const bool root = footnoteInset == 0;
        const auto frontmatter = root ? frontmatterEnd() : 0;
        QChar fence;
        qsizetype fenceLength = 0;
        for (qsizetype i = 0; i < blockLines.size(); ++i) {
            const auto line = blockLines[i];
            const auto text = trimmed(source, line);
            if (frontmatter > 0 && i <= frontmatter) {
                if (i == 0 || (i == frontmatter && contains(line, reveal))) {
                    auto &block = nextBlock(cursor, 3, 3);
                    auto format = codeFormat();
                    format.setFontWeight(QFont::Bold);
                    if (reveals(line)) append(block, line, format);
                    else append(block, QStringLiteral("Frontmatter:"), line, format);
                } else if (i < frontmatter) {
                    auto &block = nextBlock(cursor, 3, 3);
                    append(block, line, codeFormat());
                }
                continue;
            }
            const auto comment = commentAt(text.begin);
            if (comment && text.end <= comment->end) {
                if (contains(*comment, reveal)) append(nextBlock(cursor, 2, 0), line, {});
                else append(cursor, {}, line, {});
                continue;
            }
            if (root && fenceLength == 0 && (i == (frontmatter > 0 ? frontmatter + 1 : 0) ||
                (i > 0 && trimmed(source, blockLines[i - 1]).begin == blockLines[i - 1].end)))
                map.tableDropOffsets.append(line.begin);

            qsizetype fenceEnd = text.begin;
            if (text.begin - line.begin < 4 && text.begin < text.end &&
                (source[text.begin] == u'`' || source[text.begin] == u'~')) {
                while (fenceEnd < text.end && source[fenceEnd] == source[text.begin]) ++fenceEnd;
            }
            const auto runLength = fenceEnd - text.begin;
            if (fenceLength > 0) {
                const bool closing = runLength >= fenceLength && source[text.begin] == fence && fenceEnd == text.end;
                if (!closing || reveals(line)) {
                    auto &block = nextBlock(cursor, 2, 2);
                    append(block, line, codeFormat());
                }
                if (closing) fenceLength = 0;
                continue;
            }
            if (runLength >= 3) {
                const auto info = QStringView(source).mid(fenceEnd, text.end - fenceEnd).trimmed();
                if (root && ancestors.size() == 1 &&
                    info.startsWith(QStringLiteral("geogebra"), Qt::CaseInsensitive) &&
                    (info.size() == 8 || info[8].isSpace() || info[8] == u'=')) {
                    qsizetype closingLine = blockLines.size();
                    for (auto next = i + 1; next < blockLines.size(); ++next) {
                        const auto nextText = trimmed(source, blockLines[next]);
                        if (nextText.begin - blockLines[next].begin < 4 && nextText.begin < nextText.end &&
                            source[nextText.begin] == source[text.begin]) {
                            qsizetype nextEnd = nextText.begin;
                            while (nextEnd < nextText.end && source[nextEnd] == source[text.begin]) ++nextEnd;
                            if (nextEnd - nextText.begin >= runLength && nextEnd == nextText.end) {
                                closingLine = next;
                                break;
                            }
                        }
                    }
                    if (closingLine < blockLines.size()) {
                        const SourceRange raw{line.begin, blockLines[closingLine].end};
                        if (reveals(raw)) {
                            for (auto k = i; k <= closingLine; ++k)
                                append(nextBlock(cursor, 2, 2), blockLines[k], codeFormat());
                        } else {
                            const auto bodyStart = (i + 1 <= closingLine - 1) ? blockLines[i + 1].begin : blockLines[closingLine].begin;
                            const auto bodyEnd = (i + 1 <= closingLine - 1) ? blockLines[closingLine - 1].end : bodyStart;
                            auto spec = parseGeoGebraFence(
                                info, QStringView(source).mid(bodyStart, bodyEnd - bodyStart),
                                sourceOffset + raw.begin, sourceOffset + raw.end,
                                source[text.begin], runLength);
                            insertGeoGebraSpacer(cursor, raw, std::move(spec), true);
                        }
                        i = closingLine;
                        continue;
                    }
                }
                fence = source[text.begin];
                fenceLength = runLength;
                if (reveals(line)) {
                    auto &block = nextBlock(cursor, 2, 2);
                    append(block, line, codeFormat());
                }
                continue;
            }
            if (text.begin - line.begin >= 4 || (line.begin < line.end && source[line.begin] == u'\t')) {
                auto &block = nextBlock(cursor, 2, 2);
                append(block, line, codeFormat());
                continue;
            }
            if (renderMathBlock(cursor, blockLines, i, text) || (root && renderFootnote(cursor, i))) continue;

            auto header = root ? splitRow(line) : QList<SourceRange>{};
            if (!header.isEmpty() && i + 1 < blockLines.size()) {
                const auto alignment = divider(blockLines[i + 1]);
                if (alignment.size() == header.size()) {
                    QList<QList<SourceRange>> rows;
                    MarkdownTableSpan table{int(alignment.size()), {}};
                    const auto recordRow = [&](SourceRange lineRange, const QList<SourceRange> &cells) {
                        MarkdownTableRow row{{lineRange.begin, lineRange.end}, {}};
                        for (const auto &cell : cells) row.cells.append({cell.rawBegin, cell.rawEnd});
                        table.rows.append(std::move(row));
                    };
                    recordRow(line, header);
                    recordRow(blockLines[i + 1], splitRow(blockLines[i + 1]));
                    rows.append(std::move(header));
                    auto next = i + 2;
                    for (; next < blockLines.size(); ++next) {
                        const auto row = splitRow(blockLines[next]);
                        if (row.isEmpty()) break;
                        const auto rowText = trimmed(source, blockLines[next]);
                        if (headingPrefix(rowText) > 0 || source[rowText.begin] == u'>' ||
                            itemStart(blockLines[next]).offset > blockLines[next].begin) break;
                        recordRow(blockLines[next], row);
                        auto cells = row.mid(0, alignment.size());
                        const auto explicitCells = cells.size();
                        while (cells.size() < alignment.size())
                            cells.append({rowText.end, rowText.end, int(cells.size() - explicitCells + 1)});
                        rows.append(std::move(cells));
                    }
                    insertTable(cursor, rows, alignment);
                    map.tables.append(std::move(table));
                    map.tableDropOffsets.append(line.begin);
                    if (next < blockLines.size()) map.tableDropOffsets.append(blockLines[next].begin);
                    i = next - 1;
                    continue;
                }
            }

            auto level = headingPrefix(text);
            int setext = 0;
            if (level == 0 && text.begin < text.end && i + 1 < blockLines.size()) {
                const auto lineBelow = trimmed(source, blockLines[i + 1]);
                if (uniform(lineBelow, u'=', 1)) setext = 1;
                else if (uniform(lineBelow, u'-', 1)) setext = 2;
                if (setext > 0) level = setext;
            }
            if (level > 0) {
                auto &block = nextBlock(cursor, 8, 4);
                auto blockFormat = block.blockFormat();
                blockFormat.setHeadingLevel(level);
                block.setBlockFormat(blockFormat);
                QTextCharFormat format;
                format.setFontWeight(QFont::Bold);
                format.setProperty(QTextFormat::FontPixelSize, level == 1 ? 28 : level == 2 ? 23 : 19);
                auto label = setext > 0 ? text : trimmed(source, {text.begin + level, text.end});
                auto closing = label.end;
                while (closing > label.begin && source[closing - 1] == u'#') --closing;
                if (setext == 0 && closing < label.end && closing > label.begin && source[closing - 1].isSpace())
                    label = trimmed(source, {label.begin, closing});
                const bool active = contains(line, reveal);
                if (active && line.begin < label.begin) append(block, {line.begin, label.begin}, format);
                inlineText(block, label, format);
                if (active && label.end < line.end) append(block, {label.end, line.end}, format);
                if (setext > 0) {
                    ++i;
                    if (reveals(blockLines[i])) {
                        auto &underline = nextBlock(cursor, 0, 3);
                        append(underline, blockLines[i], {});
                    }
                }
                continue;
            }

            if (uniform(text, u'-', 3) || uniform(text, u'*', 3) || uniform(text, u'_', 3)) {
                auto &block = nextBlock(cursor, 4, 4);
                if (reveals(line)) append(block, line, {});
                else {
                    auto format = block.blockFormat();
                    format.setProperty(QTextFormat::BlockTrailingHorizontalRulerWidth,
                                       QTextLength(QTextLength::PercentageLength, 100));
                    block.setBlockFormat(format);
                    append(block, {}, line, {});
                }
                continue;
            }

            const auto item = itemStart(line);
            if (item.offset > line.begin) {
                auto &block = nextBlock(cursor, 3, 3);
                if (!contains(line, reveal)) {
                    auto format = block.blockFormat();
                    format.setLeftMargin(footnoteInset + 16 + item.indent * 4);
                    block.setBlockFormat(format);
                    append(block, item.label, {line.begin, item.offset}, {});
                } else append(block, {line.begin, item.offset}, {});
                inlineText(block, {item.offset, line.end}, {});
                continue;
            }

            if (text.begin < text.end && source[text.begin] == u'>') {
                if (renderCallout(cursor, blockLines, i, text)) continue;
                auto &block = nextBlock(cursor, 5, 5);
                auto format = block.blockFormat();
                format.setLeftMargin(footnoteInset + 16);
                block.setBlockFormat(format);
                QTextCharFormat chars;
                chars.setForeground(QColor(ui::WorkspaceTheme::quote));
                const auto body = trimmed(source, {text.begin + 1, text.end});
                if (contains(line, reveal)) append(block, {line.begin, body.begin}, chars);
                inlineText(block, body, chars);
                if (contains(line, reveal) && body.end < line.end) append(block, {body.end, line.end}, chars);
                continue;
            }

            auto &block = nextBlock(cursor, text.begin == text.end ? 0 : 2, 0);
            const auto image = links.constFind(text.begin);
            if (image != links.cend() && imageLink(*image) && text.begin + image->length == text.end) {
                auto format = block.blockFormat();
                format.setAlignment(Qt::AlignHCenter);
                block.setBlockFormat(format);
                if (line.begin < text.begin) append(block, {}, {line.begin, text.begin}, {});
                inlineText(block, text, {});
                if (text.end < line.end) append(block, {}, {text.end, line.end}, {});
                continue;
            }
            inlineText(block, line, {});
        }
        if (root && fenceLength == 0) map.tableDropOffsets.append(source.size());
    }

    std::optional<SourceRange> commentAt(qsizetype position) const {
        const auto found = std::upper_bound(comments.cbegin(), comments.cend(), position,
            [](qsizetype offset, const auto &range) { return offset < range.first; });
        if (found == comments.cbegin() || position >= std::prev(found)->second) return std::nullopt;
        return SourceRange{std::prev(found)->first, std::prev(found)->second};
    }

    static const QRegularExpression &footnoteDefinitionPattern() {
        static const QRegularExpression definition(QStringLiteral(R"(^ {0,3}\[\^([^\s\[\]]{1,64})\]:[ \t]*)"));
        return definition;
    }

    void scanFootnoteTargets(const QString &originalNote) {
        footnoteTargets.clear();
        QList<QPair<qsizetype, qsizetype>> hidden;
        const auto prose = indexer::MarkdownParser::proseMask(originalNote, hidden);
        for (qsizetype line = 0; line < prose.size();) {
            auto end = prose.indexOf(u'\n', line);
            if (end < 0) end = prose.size();
            const auto match = footnoteDefinitionPattern().matchView(QStringView(prose).mid(line, end - line));
            if (match.hasMatch() && !footnoteTargets.contains(match.captured(1)))
                footnoteTargets.insert(match.captured(1), line);
            line = end + 1;
        }
    }

    void scanFootnotes(const QString &prose) {
        static const QRegularExpression reference(QStringLiteral(R"(\[\^([^\s\[\]]{1,64})\])"));
        QList<SourceRange> definitions;
        for (qsizetype i = 0; i < lines.size(); ++i) {
            const auto line = lines[i];
            const auto match = footnoteDefinitionPattern().matchView(QStringView(prose).mid(line.begin, line.end - line.begin));
            if (!match.hasMatch()) continue;
            const auto label = match.captured(1);
            auto textStart = line.begin + match.capturedEnd(1) + 2;
            while (textStart < line.end && (source[textStart] == u' ' || source[textStart] == u'\t')) ++textStart;
            auto end = i;
            for (auto next = i + 1; next < lines.size(); ++next) {
                const auto continuation = lines[next];
                const auto text = QStringView(source).mid(continuation.begin, continuation.end - continuation.begin);
                if (text.trimmed().isEmpty()) continue;
                if (!text.startsWith(u"    ") && !text.startsWith(u'\t')) break;
                end = next;
            }
            if (!footnotes.contains(label)) {
                footnotes.insert(label, {label, i, end, textStart, {}});
                footnotesAtLine.insert(i, label);
                footnoteTargets.insert(label, sourceOffset + line.begin);
            }
            definitions.append({line.begin, lines[end].end});
            i = end;
        }
        auto definitionRange = definitions.cbegin();
        auto matches = reference.globalMatch(prose);
        while (matches.hasNext()) {
            const auto match = matches.next();
            const auto offset = match.capturedStart();
            while (definitionRange != definitions.cend() && definitionRange->end <= offset) ++definitionRange;
            if (escaped(source, offset) ||
                (definitionRange != definitions.cend() && offset >= definitionRange->begin)) continue;
            const auto footnote = footnotes.find(match.captured(1));
            if (footnote != footnotes.end()) footnote->references.append(offset);
        }
    }

    QTextCharFormat footnoteLink(QTextCharFormat format, qsizetype target) const {
        format.setForeground(QColor(ui::WorkspaceTheme::accent));
        QUrl url(QStringLiteral("kb-footnote:/%1").arg(target));
        if (ancestors.size() > 1) {
            QUrlQuery query;
            query.addQueryItem(QStringLiteral("note"), options.path);
            url.setQuery(query);
        }
        format.setAnchor(true);
        format.setAnchorHref(url.toString(QUrl::FullyEncoded));
        return format;
    }

    bool renderFootnote(QTextCursor &cursor, qsizetype &lineNumber) {
        const auto label = footnotesAtLine.constFind(lineNumber);
        if (label == footnotesAtLine.cend()) return false;
        const auto &footnote = footnotes[*label];
        const QScopedValueRollback inset(footnoteInset, 20);
        auto &first = nextBlock(cursor, 4, 1);
        const SourceRange prefix{lines[lineNumber].begin, footnote.textStart};
        QTextCharFormat marker;
        marker.setForeground(QColor(ui::WorkspaceTheme::accent));
        marker.setFontWeight(QFont::DemiBold);
        if (reveals(prefix)) append(first, prefix, marker);
        else append(first, footnote.label + QStringLiteral(". "), prefix, marker);

        QList<SourceRange> body{{footnote.textStart, lines[lineNumber].end}};
        for (auto i = lineNumber + 1; i <= footnote.lastLine; ++i) {
            const auto line = lines[i];
            const auto indent = line.begin < line.end && source[line.begin] == u'\t' ? 1 : 4;
            body.append(SourceRange{qMin(line.end, line.begin + indent), line.end});
        }

        // The top-level scanner treats indentation as code. Scan the bounded
        // body without container indentation, then translate its tokens back.
        QString prose = QStringLiteral("\n");
        QList<qsizetype> starts;
        for (const auto &line : std::as_const(body)) {
            starts.append(prose.size());
            prose += QStringView(source).mid(line.begin, line.end - line.begin);
            prose += u'\n';
        }
        const auto original = [&](qsizetype offset) {
            const auto index = std::upper_bound(starts.cbegin(), starts.cend(), offset) - starts.cbegin() - 1;
            return index < 0 ? body.first().begin : qMin(body[index].end, body[index].begin + offset - starts[index]);
        };
        QHash<qsizetype, indexer::MarkdownInlineLink> bodyLinks;
        for (auto link : indexer::MarkdownParser::inlineLinks(prose)) {
            link.length = original(link.position + link.length) - original(link.position);
            link.position = original(link.position);
            if (link.label_length > 0) {
                link.label_length = original(link.label_position + link.label_length) - original(link.label_position);
                link.label_position = original(link.label_position);
            }
            bodyLinks.insert(link.position, std::move(link));
        }
        QList<QPair<qsizetype, qsizetype>> bodyComments;
        if (prose.contains(u"%%")) {
            indexer::MarkdownParser::proseMask(prose, bodyComments);
            for (auto &[start, end] : bodyComments) { start = original(start); end = original(end); }
        }
        const QScopedValueRollback useBodyLinks(links, std::move(bodyLinks));
        const QScopedValueRollback useBodyComments(comments, std::move(bodyComments));

        const auto start = QStringView(source).mid(body.first().begin, body.first().end - body.first().begin).trimmed();
        if (!start.isEmpty() && !start.startsWith(u"$$") && !start.startsWith(u"```") && !start.startsWith(u"~~~"))
            needsBlock = false;
        else if (start.isEmpty() && body.size() > 1)
            body.removeFirst();
        renderBlocks(cursor, body);

        const auto end = lines[footnote.lastLine].end;
        for (qsizetype reference = 0; reference < footnote.references.size(); ++reference) {
            auto back = QStringLiteral(" ↩");
            if (footnote.references.size() > 1) back += QString::number(reference + 1);
            append(cursor, back, {end, end}, footnoteLink({}, sourceOffset + footnote.references[reference]));
        }
        lineNumber = footnote.lastLine;
        return true;
    }

    void insertMath(QTextCursor &cursor, SourceRange raw, QStringView latex, QTextCharFormat chars, bool display) {
        latex = latex.trimmed();
        const auto foreground = chars.foreground().style() == Qt::NoBrush
            ? QColor(ui::WorkspaceTheme::text) : chars.foreground().color();
        const auto pixels = display ? 20 : qMax(16, chars.intProperty(QTextFormat::FontPixelSize));
        const auto image = renderMath(latex, foreground, pixels);
        if (!image) {
            chars.setForeground(QColor(ui::WorkspaceTheme::muted));
            chars.setToolTip(QObject::tr("The formula is incomplete or uses unsupported syntax."));
            if (display) {
                const auto text = source.mid(raw.begin, raw.end - raw.begin);
                auto shown = text;
                shown.replace(u'\n', QChar::LineSeparator);
                append(cursor, shown, raw, chars);
            } else append(cursor, raw, chars);
            return;
        }
        const auto name = QStringLiteral("kb-math:/%1-%2-%3")
            .arg(QString::fromLatin1(QCryptographicHash::hash(latex.toString().toUtf8(), QCryptographicHash::Sha256).toHex()))
            .arg(foreground.rgba()).arg(pixels);
        document.addResource(QTextDocument::ImageResource, QUrl(name), *image);
        QTextImageFormat format;
        format.merge(chars);
        format.setName(name);
        format.setWidth(image->deviceIndependentSize().width());
        format.setHeight(image->deviceIndependentSize().height());
        format.setProperty(QTextFormat::ImageAltText, QObject::tr("Formula %1").arg(latex));
        const auto position = cursor.position();
        cursor.insertImage(format);
        map.spans.append({raw.begin, raw.end, position, cursor.position()});
    }

    void insertGeoGebraSpacer(QTextCursor &cursor, SourceRange raw, GeoGebraSpec spec, bool newBlock) {
        if (newBlock || cursor.positionInBlock() > 0) {
            nextBlock(cursor, 8, 8);
        } else {
            auto blockFormat = cursor.blockFormat();
            blockFormat.setTopMargin(8);
            blockFormat.setBottomMargin(8);
            if (footnoteInset) blockFormat.setLeftMargin(footnoteInset);
            cursor.setBlockFormat(blockFormat);
            needsBlock = true;
        }
        auto blockFormat = cursor.blockFormat();
        blockFormat.setAlignment(Qt::AlignHCenter);
        cursor.setBlockFormat(blockFormat);

        const int spacerWidth = ui::WorkspaceTheme::noteWidth - 2 * ui::WorkspaceTheme::documentMargin;
        const int spacerHeight = spec.height + GeoGebraSpec::headerBarHeight;
        const auto name = QStringLiteral("kb-geogebra-spacer:/%1x%2").arg(spacerWidth).arg(spacerHeight);
        if (!document.resource(QTextDocument::ImageResource, QUrl(name)).isValid()) {
            QImage spacer(1, 1, QImage::Format_ARGB32_Premultiplied);
            spacer.fill(Qt::transparent);
            document.addResource(QTextDocument::ImageResource, QUrl(name), spacer);
        }
        QTextImageFormat format;
        format.setName(name);
        format.setWidth(spacerWidth);
        format.setHeight(spacerHeight);
        format.setProperty(QTextFormat::ImageAltText,
                           QStringLiteral("GeoGebra (%1)").arg(geoGebraAppDisplayName(spec.app)));
        const int pos = cursor.position();
        spec.documentBlockNumber = cursor.block().blockNumber();
        spec.documentPosition = pos;
        cursor.insertImage(format);
        const int endPos = cursor.position();
        map.spans.append({raw.begin, raw.end, pos, endPos});
        map.embeddedPositions.append({pos, endPos});
        map.geogebraBlocks.append(std::move(spec));
        needsBlock = true;
    }

    bool renderMathBlock(QTextCursor &cursor, const QList<SourceRange> &blockLines,
                         qsizetype &lineNumber, SourceRange text) {
        const auto sourceLine = QStringView(source).mid(text.begin, text.end - text.begin);
        if (!sourceLine.startsWith(u"$$") || sourceLine.startsWith(u"$$$")) return false;
        auto last = lineNumber;
        if (sourceLine == u"$$") {
            for (++last; last < blockLines.size(); ++last) {
                const auto closing = trimmed(source, blockLines[last]);
                if (QStringView(source).mid(closing.begin, closing.end - closing.begin) == u"$$") break;
            }
            if (last == blockLines.size()) return false;
        } else if (sourceLine.size() < 4 || !sourceLine.endsWith(u"$$") || escaped(source, text.end - 2)) {
            return false;
        }
        const SourceRange raw{text.begin, trimmed(source, blockLines[last]).end};
        if (reveals(raw)) {
            for (auto i = lineNumber; i <= last; ++i) append(nextBlock(cursor, 2, 2), blockLines[i], codeFormat());
        } else {
            auto &block = nextBlock(cursor, 8, 8);
            auto format = block.blockFormat();
            format.setAlignment(Qt::AlignHCenter);
            block.setBlockFormat(format);
            QString latex;
            if (lineNumber == last) {
                latex = sourceLine.mid(2, sourceLine.size() - 4).toString();
            } else {
                for (auto i = lineNumber + 1; i < last; ++i) {
                    const auto line = blockLines[i];
                    latex += QStringView(source).mid(line.begin, line.end - line.begin);
                    latex += u'\n';
                }
            }
            insertMath(block, raw, latex, {}, true);
        }
        lineNumber = last;
        return true;
    }

    std::optional<SourceRange> stripQuote(SourceRange line, int levels) const {
        auto body = trimmed(source, line);
        for (int i = 0; i < levels; ++i) {
            if (body.begin == body.end || source[body.begin] != u'>') return std::nullopt;
            body = trimmed(source, {body.begin + 1, body.end});
        }
        return body;
    }

    bool renderCallout(QTextCursor &cursor, const QList<SourceRange> &blockLines, qsizetype &lineNumber,
                       SourceRange text, int nesting = 0,
                       qsizetype limit = -1) {
        if (nesting >= 8 || text.begin == text.end || source[text.begin] != u'>') return false;
        static const QRegularExpression pattern(QStringLiteral(R"(^>[ \t]*\[!([a-zA-Z0-9_-]+)\]([+-]?)[ \t]*(.*)$)"));
        const auto match = pattern.matchView(QStringView(source).mid(text.begin, text.end - text.begin));
        if (!match.hasMatch()) return false;
        auto last = lineNumber;
        if (limit < 0) limit = blockLines.size() - 1;
        while (last < limit && stripQuote(blockLines[last + 1], nesting + 1)) ++last;
        const auto type = match.captured(1).toLower();
        const auto marker = match.captured(2);
        const auto key = QString::number(text.begin) + u':' + match.captured(0);
        bool collapsed = marker == u"-";
        if (!marker.isEmpty() && options.collapsed) collapsed = options.collapsed(key, collapsed);
        if (ancestors.size() > 1 || (last > lineNumber && reveal >= blockLines[lineNumber + 1].begin && reveal <= blockLines[last].end)) collapsed = false;
        const auto tint = type == u"warning" || type == u"caution" || type == u"danger" ? QColor("#ce865d")
            : type == u"tip" || type == u"success" ? QColor("#76b699") : QColor(ui::WorkspaceTheme::accent);
        auto &header = nextBlock(cursor, 6, 3);
        auto headingFormat = header.blockFormat();
        headingFormat.setLeftMargin(footnoteInset + 20 * nesting);
        header.setBlockFormat(headingFormat);
        QTextCharFormat chars;
        chars.setFontWeight(QFont::Bold);
        chars.setForeground(tint);
        if (!marker.isEmpty() && options.collapsed) {
            auto control = chars;
            control.setAnchor(true);
            control.setAnchorHref(QStringLiteral("kb-callout:/%1").arg(QString::fromLatin1(QUrl::toPercentEncoding(key))));
            append(header, collapsed ? QStringLiteral("▸ ") : QStringLiteral("▾ "), {text.begin, text.begin}, control);
        }
        if (match.capturedLength(3) > 0) {
            const SourceRange title{text.begin + match.capturedStart(3), text.begin + match.capturedEnd(3)};
            const SourceRange prefix{blockLines[lineNumber].begin, title.begin};
            if (reveals(prefix)) append(header, prefix, chars);
            inlineText(header, title, chars);
        } else if (reveals(blockLines[lineNumber])) {
            append(header, blockLines[lineNumber], chars);
        } else {
            auto title = type;
            title[0] = title[0].toUpper();
            append(header, title, text, chars);
        }
        if (!collapsed) for (auto i = lineNumber + 1; i <= last; ++i) {
            const auto content = *stripQuote(blockLines[i], nesting + 1);
            if (renderCallout(cursor, blockLines, i, content, nesting + 1, last)) continue;
            auto &body = nextBlock(cursor, 2, 2);
            auto block = body.blockFormat();
            block.setLeftMargin(footnoteInset + 20 * (nesting + 1));
            body.setBlockFormat(block);
            if (reveal >= blockLines[i].begin && reveal < content.begin) append(body, {blockLines[i].begin, content.begin}, {});
            const auto item = itemStart(content);
            if (item.offset > content.begin) {
                if (contains({content.begin, item.offset}, reveal)) append(body, {content.begin, item.offset}, {});
                else append(body, item.label, {content.begin, item.offset}, {});
            }
            inlineText(body, {item.offset, content.end}, {});
        }
        lineNumber = last;
        return true;
    }

    QUrl projectionLink(const indexer::MarkdownInlineLink &link) const {
        auto url = MarkdownRenderer::linkUrl(link);
        if (ancestors.size() <= 1) return url;
        if (link.is_wikilink && options.resolve) {
            const auto target = link.target.isEmpty() ? options.path : options.resolve(link.target, options.path, true);
            if (!target.isEmpty()) {
                auto qualified = QUrl::fromEncoded(QByteArray("kb:///") + QUrl::toPercentEncoding(target));
                qualified.setFragment(url.fragment(QUrl::FullyDecoded));
                return qualified;
            }
        }
        if (url.isRelative() && options.fileUrl) return options.fileUrl(options.path).resolved(url);
        return url;
    }

    void insertEmbed(QTextCursor &cursor, const indexer::MarkdownInlineLink &link, const QTextCharFormat &format) {
        const SourceRange range{link.position, link.position + link.length};
        const auto path = link.target.isEmpty() ? options.path : options.resolve(link.target, options.path, true);
        const auto key = path + u'#' + link.anchor;
        auto anchor = format;
        anchor.setAnchor(true);
        anchor.setAnchorHref(projectionLink(link).toString(QUrl::FullyEncoded));
        anchor.setForeground(QColor(ui::WorkspaceTheme::accent));
        const auto begin = cursor.position();
        if (!path.isEmpty() && (ancestors.contains(key) || ancestors.size() >= 8)) {
            append(cursor, QStringLiteral("[Recursive embed: %1]").arg(link.target), range, anchor);
        } else {
            const auto content = path.isEmpty() ? std::nullopt : options.load(path);
            const auto excerptRange = content ? embedSection(*content, link.anchor) : std::nullopt;
            if (!excerptRange || (!link.anchor.isEmpty() && excerptRange->begin == excerptRange->end)) {
                append(cursor, QStringLiteral("[Missing embed: %1]").arg(link.target + (link.anchor.isEmpty() ? QString{} : u'#' + link.anchor)), range, anchor);
            } else if (excerptRange->end - excerptRange->begin > *remaining) {
                append(cursor, QStringLiteral("[Embed size limit: %1]").arg(link.target), range, anchor);
            } else {
                const auto excerpt = content->mid(excerptRange->begin, excerptRange->end - excerptRange->begin);
                *remaining -= qMax(qsizetype(128), excerpt.size());
                const auto span = map.spans.size();
                append(cursor, path + (link.anchor.isEmpty() ? QString{} : u'#' + link.anchor), range, anchor);
                QTextDocument embedded;
                auto child = options;
                child.path = path;
                child.collapsed = {};
                auto chain = ancestors;
                chain.insert(key);
                Projection(embedded, excerpt, -1, std::move(child), std::move(chain), remaining,
                           excerptRange->begin, link.anchor.isEmpty() ? nullptr : &*content).render();
                if (!excerpt.isEmpty()) {
                    for (auto block = embedded.begin(); block.isValid(); block = block.next()) {
                        for (auto it = block.begin(); !it.atEnd(); ++it) {
                            const auto chars = it.fragment().charFormat();
                            if (!chars.isImageFormat()) continue;
                            const QUrl resource(chars.toImageFormat().name());
                            if (resource.scheme() == u"kb-math" || resource.scheme() == u"kb-image") {
                                document.addResource(QTextDocument::ImageResource, resource,
                                                     embedded.resource(QTextDocument::ImageResource, resource));
                            }
                        }
                    }
                    cursor.insertBlock();
                    cursor.insertFragment(QTextDocumentFragment(&embedded));
                    map.spans[span].documentEnd = cursor.position();
                }
            }
        }
        map.embeddedPositions.append({begin, cursor.position()});
    }

    bool reveals(SourceRange range) {
        if (!contains(range, reveal)) return false;
        map.revealedBegin = range.begin;
        map.revealedEnd = range.end;
        return true;
    }

    bool revealsDelimiters(SourceRange prefix, SourceRange suffix) {
        return (prefix.begin < prefix.end && reveals(prefix)) ||
            (suffix.begin < suffix.end && reveals(suffix));
    }

    bool uniform(SourceRange range, QChar delimiter, qsizetype minimum) const {
        if (range.end - range.begin < minimum) return false;
        for (auto i = range.begin; i < range.end; ++i) if (source[i] != delimiter) return false;
        return true;
    }

    qsizetype frontmatterEnd() const {
        if (source.mid(lines.first().begin, lines.first().end - lines.first().begin).trimmed() != u"---") return 0;
        for (qsizetype i = 1; i < lines.size(); ++i) {
            if (source.mid(lines[i].begin, lines[i].end - lines[i].begin).trimmed() == u"---") return i;
        }
        return 0;
    }

    QTextCursor &nextBlock(QTextCursor &cursor, qreal top, qreal bottom) {
        QTextBlockFormat format;
        format.setTopMargin(top);
        format.setBottomMargin(bottom);
        if (footnoteInset) format.setLeftMargin(footnoteInset);
        if (needsBlock) cursor.insertBlock(format, QTextCharFormat());
        else cursor.setBlockFormat(format);
        needsBlock = true;
        return cursor;
    }

    QTextCharFormat codeFormat() const {
        QTextCharFormat format;
        format.setFontFamilies({QStringLiteral("monospace")});
        format.setForeground(QColor(ui::WorkspaceTheme::code));
        format.setBackground(QColor(ui::WorkspaceTheme::raised));
        return format;
    }

    void append(QTextCursor &cursor, const QString &text, SourceRange range, const QTextCharFormat &format) {
        const auto begin = cursor.position();
        if (!text.isEmpty()) cursor.insertText(text, format);
        map.spans.append({range.begin, range.end, begin, cursor.position()});
    }

    void append(QTextCursor &cursor, SourceRange range, const QTextCharFormat &format) {
        append(cursor, source.mid(range.begin, range.end - range.begin), range, format);
    }

    void insertImage(QTextCursor &cursor, const indexer::MarkdownInlineLink &link, const QUrl &url) {
        const auto label = parseImageLabel(source, link);
        const auto resource = options.imageResource ? options.imageResource(url) : QImage{};
        auto paintUrl = url;
        if (options.imageResource) {
            // Keep Qt's local-file fallback out of the painting path, including inside embeds.
            paintUrl = QUrl(QStringLiteral("kb-image-unavailable:/"));
            if (!resource.isNull()) {
                const auto key = QCryptographicHash::hash(url.toEncoded(), QCryptographicHash::Sha256).toHex();
                paintUrl = QUrl::fromEncoded(QByteArrayLiteral("kb-image:/") + key);
                document.addResource(QTextDocument::ImageResource, paintUrl, resource);
                document.addResource(QTextDocument::ImageResource, url, resource);
            }
        }
        auto size = resource.deviceIndependentSize();
        if (label.size.width() > 0) {
            size.setHeight(label.size.height() > 0 ? label.size.height()
                : size.isEmpty() ? 0 : label.size.width() * size.height() / size.width());
            size.setWidth(label.size.width());
        }
        const qreal limit = options.imageMaxWidth > 0
            ? qMax(qreal(1), options.imageMaxWidth - cursor.blockFormat().leftMargin()) : 0;
        if (!size.isEmpty()) {
            if (limit > 0 && size.width() > limit)
                size *= limit / size.width();
            constexpr qreal maxHeight = 32767;
            if (size.height() > maxHeight) size *= maxHeight / size.height();
        } else if (limit > 0 && size.width() > limit) {
            size.setWidth(limit);
        }

        QTextImageFormat image;
        image.setName(paintUrl.toString(QUrl::FullyEncoded));
        image.setProperty(QTextFormat::ImageAltText, label.alt);
        if (size.width() > 0) image.setWidth(size.width());
        if (size.height() > 0) image.setHeight(size.height());
        const auto pos = cursor.position();
        cursor.insertImage(image);
        map.spans.append({link.position, link.position + link.length, pos, cursor.position()});
        map.images.append({link.position, link.position + link.length, pos, url, size, limit, !resource.isNull(),
                           label.dimensions.begin, label.dimensions.end - label.dimensions.begin,
                           label.addSizeSeparator});
    }

    void inlineText(QTextCursor &cursor, SourceRange range, const QTextCharFormat &format,
                    bool cell = false, int depth = 0) {
        if (depth >= 8 || range.begin == range.end) {
            append(cursor, range, format);
            return;
        }
        auto plainBegin = range.begin;
        const auto flush = [&](qsizetype end) {
            if (plainBegin < end) append(cursor, {plainBegin, end}, format);
        };
        for (auto i = range.begin; i < range.end;) {
            if (!comments.isEmpty()) if (const auto comment = commentAt(i)) {
                const auto end = qMin(range.end, comment->end);
                flush(i);
                if (contains(*comment, reveal)) append(cursor, {i, end}, format);
                else append(cursor, {}, {i, end}, format);
                i = end;
                plainBegin = i;
                continue;
            }
            const auto link = links.constFind(i);
            if (link != links.cend() && i + link->length <= range.end) {
                flush(i);
                const auto next = i + link->length;
                const auto labelBegin = link->label_position;
                const auto labelEnd = labelBegin + link->label_length;
                const auto url = projectionLink(*link);
                if (imageLink(*link)) {
                    insertImage(cursor, *link, url);
                } else if (link->is_embed || link->label_length == 0
                        ? reveals({i, next}) : revealsDelimiters({i, labelBegin}, {labelEnd, next})) {
                    append(cursor, {i, next}, format);
                } else if (link->is_embed && isGeoGebraExtension(link->target)) {
                    if (ancestors.size() > 1) {
                        append(cursor, QStringLiteral("[GeoGebra: %1]").arg(link->target), {i, next}, format);
                    } else {
                        GeoGebraSpec spec;
                        spec.kind = GeoGebraSpec::Kind::Attachment;
                        spec.attachmentTarget = link->target;
                        spec.attachmentLabel = link->label_length > 0
                            ? source.mid(link->label_position, link->label_length)
                            : link->target;
                        spec.attachmentWikilink = link->is_wikilink;
                        spec.sourceBegin = sourceOffset + i;
                        spec.sourceEnd = sourceOffset + next;
                        const auto hint = spec.attachmentLabel.trimmed();
                        bool ok = false;
                        if (const int parsedHeight = hint.toInt(&ok); ok) {
                            spec.height = std::clamp(parsedHeight, GeoGebraSpec::minHeight, GeoGebraSpec::maxHeight);
                        } else if (hint.compare(u"geometry", Qt::CaseInsensitive) == 0 ||
                                   hint.compare(u"3d", Qt::CaseInsensitive) == 0 ||
                                   hint.compare(u"classic", Qt::CaseInsensitive) == 0 ||
                                   hint.compare(u"cas", Qt::CaseInsensitive) == 0) {
                            spec.app = parseGeoGebraAppName(hint);
                        }
                        insertGeoGebraSpacer(cursor, {i, next}, std::move(spec), false);
                        if (next < range.end) nextBlock(cursor, 2, 0);
                    }
                } else if (link->is_wikilink && link->is_embed && options.resolve && options.load) {
                    insertEmbed(cursor, *link, format);
                } else {
                    auto anchor = format;
                    anchor.setAnchor(true);
                    anchor.setAnchorHref(url.toString(QUrl::FullyEncoded));
                    anchor.setFontUnderline(true);
                    anchor.setForeground(QColor(ui::WorkspaceTheme::accent));
                    if (link->label_length > 0) {
                        inlineText(cursor, {labelBegin, labelEnd}, anchor, cell, depth + 1);
                    } else if (link->is_wikilink && !link->anchor.isEmpty()) {
                        append(cursor, link->anchor, {i, i + link->length}, anchor);
                    } else {
                        append(cursor, {i, i + link->length}, anchor);
                    }
                }
                i += link->length;
                plainBegin = i;
                continue;
            }
            const auto ch = source[i];
            if (ch == u'\\' && i + 1 < range.end && escapable(source[i + 1])) {
                flush(i);
                append(cursor, source.mid(i + 1, 1), {i, i + 2}, format);
                i += 2;
                plainBegin = i;
                continue;
            }
            if (ch == u'[' && i + 1 < range.end && source[i + 1] == u'^') {
                static const QRegularExpression reference(QStringLiteral(R"(\[\^([^\s\[\]]{1,64})\])"));
                const auto match = reference.match(source, i, QRegularExpression::NormalMatch,
                                                   QRegularExpression::AnchorAtOffsetMatchOption);
                if (match.hasMatch() && match.capturedEnd() <= range.end) {
                    const auto next = match.capturedEnd();
                    const auto label = match.captured(1);
                    const auto definition = footnoteTargets.constFind(label);
                    flush(i);
                    if (reveals({i, next})) append(cursor, {i, next}, format);
                    else {
                        auto marker = format;
                        marker.setVerticalAlignment(QTextCharFormat::AlignSuperScript);
                        if (definition != footnoteTargets.cend()) marker = footnoteLink(marker, *definition);
                        else {
                            marker.setForeground(QColor(ui::WorkspaceTheme::muted));
                            marker.setToolTip(QObject::tr("Footnote definition not found."));
                        }
                        append(cursor, definition == footnoteTargets.cend() ? label + u'?' : label, {i, next}, marker);
                    }
                    i = next;
                    plainBegin = i;
                    continue;
                }
            }
            if (footnoteInset && ch == u'$' && (i == range.begin || source[i - 1] != u'$') &&
                QStringView(source).mid(i, range.end - i).startsWith(u"$$") &&
                i + 2 < range.end && source[i + 2] != u'$') {
                auto close = source.indexOf(QStringLiteral("$$"), i + 2);
                while (close >= 0 && close + 2 <= range.end &&
                       (escaped(source, close) || (close + 2 < range.end && source[close + 2] == u'$')))
                    close = source.indexOf(QStringLiteral("$$"), close + 2);
                if (close > i + 2 && close + 2 <= range.end) {
                    flush(i);
                    const SourceRange raw{i, close + 2};
                    if (reveals(raw)) append(cursor, raw, codeFormat());
                    else insertMath(cursor, raw, QStringView(source).mid(i + 2, close - i - 2), format, false);
                    i = plainBegin = raw.end;
                    continue;
                }
            }
            if (ch == u'$' && i + 1 < range.end && source[i + 1] != u'$' && !source[i + 1].isSpace() &&
                (i == range.begin || source[i - 1] != u'$')) {
                auto close = source.indexOf(u'$', i + 1);
                while (close >= 0 && close < range.end && escaped(source, close)) close = source.indexOf(u'$', close + 1);
                if (close > i + 1 && close < range.end && !source[close - 1].isSpace() &&
                    (close + 1 == range.end || (source[close + 1] != u'$' && !source[close + 1].isDigit()))) {
                    flush(i);
                    const SourceRange raw{i, close + 1};
                    if (reveals(raw)) append(cursor, raw, codeFormat());
                    else insertMath(cursor, raw, QStringView(source).mid(i + 1, close - i - 1), format, false);
                    i = raw.end;
                    plainBegin = i;
                    continue;
                }
            }
            if (ch == u'=' || ch == u'<') {
                static const QRegularExpression marked(QStringLiteral(
                    R"rx(^<mark data-color="(red|orange|yellow|green|blue|purple)">)rx"));
                const auto remaining = QStringView(source).mid(i, range.end - i);
                const auto match = ch == u'<' ? marked.matchView(remaining) : QRegularExpressionMatch{};
                const bool plain = remaining.startsWith(u"==");
                if (plain || match.hasMatch()) {
                    const auto open = i + (plain ? 2 : match.capturedLength());
                    const auto closing = plain ? QStringLiteral("==") : QStringLiteral("</mark>");
                    auto close = source.indexOf(closing, open);
                    while (close >= 0 && close < range.end && escaped(source, close))
                        close = source.indexOf(closing, close + 1);
                    if (close > open && close + closing.size() <= range.end) {
                        static const QHash<QString, QColor> colors{
                            {"red", "#723b40"}, {"orange", "#724d32"}, {"yellow", "#655a2c"},
                            {"green", "#335b42"}, {"blue", "#345276"}, {"purple", "#594577"}};
                        auto chars = format;
                        chars.setBackground(colors.value(match.captured(1), QColor("#655a2c")));
                        flush(i);
                        const auto next = close + closing.size();
                        const bool active = reveals({i + 1, open - 1}) || reveals({close + 1, next - 1});
                        if (active) append(cursor, {i, open}, format);
                        inlineText(cursor, {open, close}, chars, cell, depth + 1);
                        if (active) append(cursor, {close, next}, format);
                        i = next;
                        plainBegin = i;
                        continue;
                    }
                }
            }
            if (ch == u'<') {
                const auto length = markdownBreakLength(QStringView(source).mid(i, range.end - i));
                if (length > 0) {
                    flush(i);
                    append(cursor, QString(QChar::LineSeparator), {i, i + length}, format);
                    i += length;
                    plainBegin = i;
                    continue;
                }
            }
            if (ch == u'`' || ch == u'*' || ch == u'_' || ch == u'~') {
                auto open = i + 1;
                while (open < range.end && source[open] == ch) ++open;
                const auto count = open - i;
                const bool code = ch == u'`';
                const bool strike = ch == u'~';
                const bool intraword = ch == u'_' && i > range.begin && source[i - 1].isLetterOrNumber();
                if (open < range.end && (code || (!source[open].isSpace() && !intraword &&
                    (strike ? count == 2 : count <= 3)))) {
                    auto close = open;
                    while ((close = source.indexOf(ch, close)) >= 0 && close + count <= range.end) {
                        auto runEnd = close + 1;
                        while (runEnd < range.end && source[runEnd] == ch) ++runEnd;
                        if (runEnd - close == count && !escaped(source, close) &&
                            (code || (close > open && !source[close - 1].isSpace()))) break;
                        close = runEnd;
                    }
                    if (close > open && close + count <= range.end) {
                        flush(i);
                        auto chars = format;
                        if (code) chars.merge(codeFormat());
                        else if (strike) chars.setFontStrikeOut(true);
                        else {
                            if (count >= 2) chars.setFontWeight(QFont::Bold);
                            if (count != 2) chars.setFontItalic(true);
                        }
                        const auto next = close + count;
                        const bool active = revealsDelimiters({i, open}, {close, next});
                        if (active) append(cursor, {i, open}, format);
                        if (code) {
                            auto piece = open;
                            if (cell) for (auto k = open; k + 1 < close; ++k) {
                                if (source[k] == u'\\' && source[k + 1] == u'|' && !escaped(source, k)) {
                                    if (piece < k) append(cursor, {piece, k}, chars);
                                    append(cursor, QStringLiteral("|"), {k, k + 2}, chars);
                                    piece = ++k + 1;
                                }
                            }
                            if (piece < close) append(cursor, {piece, close}, chars);
                        } else inlineText(cursor, {open, close}, chars, cell, depth + 1);
                        if (active) append(cursor, {close, next}, format);
                        i = next;
                        plainBegin = i;
                        continue;
                    }
                }
                i = open;
                continue;
            }
            ++i;
        }
        flush(range.end);
    }

    QList<SourceRange> splitRow(SourceRange line) const {
        line = trimmed(source, line);
        if (line.begin == line.end) return {};
        QList<SourceRange> cells;
        auto begin = line.begin;
        bool hasSeparator = false;
        const auto appendCell = [&](qsizetype end) {
            auto cell = trimmed(source, {begin, end});
            cell.rawBegin = begin;
            cell.rawEnd = end;
            cells.append(cell);
        };
        for (auto i = line.begin; i < line.end; ++i) {
            if (!comments.isEmpty()) if (const auto comment = commentAt(i)) {
                i = comment->end - 1;
                continue;
            }
            const auto link = links.constFind(i);
            if (link != links.cend() && (link->is_wikilink || imageLink(*link)) && i + link->length <= line.end) {
                i += link->length - 1;
                continue;
            }
            if (source[i] != u'|' || escaped(source, i)) continue;
            hasSeparator = true;
            if (i != line.begin) appendCell(i);
            begin = i + 1;
        }
        if (hasSeparator && begin < line.end) appendCell(line.end);
        return cells;
    }

    QList<Qt::Alignment> divider(SourceRange line) const {
        QList<Qt::Alignment> alignment;
        for (auto cell : splitRow(line)) {
            const bool left = cell.begin < cell.end && source[cell.begin] == u':';
            const bool right = cell.begin < cell.end && source[cell.end - 1] == u':';
            if (left) ++cell.begin;
            if (right) --cell.end;
            if (cell.begin >= cell.end) return {};
            for (auto i = cell.begin; i < cell.end; ++i) if (source[i] != u'-') return {};
            alignment.append(left && right ? Qt::AlignHCenter : right ? Qt::AlignRight : Qt::AlignLeft);
        }
        return alignment;
    }

    int headingPrefix(SourceRange line) const {
        auto pos = line.begin;
        while (pos < line.end && source[pos] == u'#') ++pos;
        const auto length = pos - line.begin;
        return length > 0 && length <= 6 && (pos == line.end || source[pos].isSpace()) ? int(length) : 0;
    }

    struct Item {
        qsizetype offset;
        int indent;
        QString label;
    };
    Item itemStart(SourceRange line) const {
        static const QRegularExpression pattern(QStringLiteral(R"(^( *)([-*+]|\d{1,9}[.)])[ \t]+(?:\[([ xX])\][ \t]+)?)"));
        const auto matched = pattern.matchView(QStringView(source).mid(line.begin, line.end - line.begin));
        if (!matched.hasMatch()) return {line.begin, 0, {}};
        const auto marker = matched.capturedView(2);
        const auto check = matched.capturedView(3);
        const auto label = !check.isEmpty()
            ? (check == u" " ? QStringLiteral("☐ ") : QStringLiteral("☑ "))
            : marker.front().isDigit() ? marker.toString() + u' ' : QStringLiteral("• ");
        return {line.begin + matched.capturedLength(), int(matched.capturedLength(1)), label};
    }

    void insertTable(QTextCursor &cursor, const QList<QList<SourceRange>> &rows,
                     const QList<Qt::Alignment> &alignment) {
        // insertTable creates both an outer block and an empty block after the
        // frame. Use that final block for the following heading or paragraph.
        if (cursor.position() < document.characterCount() - 1) cursor.movePosition(QTextCursor::End);
        QTextTableFormat tableFormat;
        tableFormat.setTopMargin(4);
        tableFormat.setBottomMargin(4);
        tableFormat.setCellPadding(4);
        tableFormat.setCellSpacing(0);
        tableFormat.setBorder(1);
        tableFormat.setBorderBrush(QColor(ui::WorkspaceTheme::border));
        tableFormat.setBorderCollapse(true);
        tableFormat.setHeaderRowCount(1);
        auto *table = cursor.insertTable(int(rows.size()), int(alignment.size()), tableFormat);
        for (int row = 0; row < rows.size(); ++row) {
            for (int column = 0; column < alignment.size(); ++column) {
                auto range = rows[row][column];
                // Keep the caret after newly typed spaces without projecting the row's
                // alignment padding in a passive cell.
                if (reveal >= 0 && reveal >= range.rawBegin && reveal <= range.rawEnd) {
                    range.begin = std::min(range.begin, reveal);
                    range.end = std::max(range.end, reveal);
                }
                const auto cell = table->cellAt(row, column);
                auto textCursor = cell.firstCursorPosition();
                auto block = textCursor.blockFormat();
                block.setAlignment(alignment[column]);
                textCursor.setBlockFormat(block);
                QTextCharFormat chars;
                if (row == 0) chars.setFontWeight(QFont::Bold);
                const auto start = textCursor.position();
                inlineText(textCursor, range, chars, true);
                map.cells.append({range.begin, range.end, start, textCursor.position(), tableCount, row, column,
                                  range.missingCells, range.rawBegin, range.rawEnd});
            }
        }
        ++tableCount;
        cursor.movePosition(QTextCursor::End);
        needsBlock = false;
    }
};

} // namespace

qsizetype MarkdownRenderMap::sourcePosition(int position) const {
    if (spans.isEmpty()) return 0;
    auto it = std::upper_bound(spans.cbegin(), spans.cend(), position,
        [](int pos, const MarkdownTextSpan &span) { return pos < span.documentBegin; });
    if (it == spans.cbegin()) return it->begin;
    --it;
    if (position >= it->documentEnd) return it->end;
    const auto sourceLength = it->end - it->begin;
    const int documentLength = it->documentEnd - it->documentBegin;
    return it->begin + (position - it->documentBegin) * sourceLength / documentLength;
}

int MarkdownRenderMap::documentPosition(qsizetype position) const {
    if (spans.isEmpty()) return 0;
    auto it = std::upper_bound(spans.cbegin(), spans.cend(), position,
        [](qsizetype pos, const MarkdownTextSpan &span) { return pos < span.begin; });
    if (it == spans.cbegin()) return it->documentBegin;
    --it;
    if (it->begin == position && it->end == position) {
        while (it != spans.cbegin() && std::prev(it)->begin == position && std::prev(it)->end == position) --it;
        return it->documentBegin;
    }
    if (position >= it->end) return it->documentEnd;
    const auto sourceLength = it->end - it->begin;
    const int documentLength = it->documentEnd - it->documentBegin;
    return it->documentBegin + int((position - it->begin) * documentLength / sourceLength);
}

MarkdownRenderMap MarkdownRenderer::renderDocument(QTextDocument &document, const QString &markdown,
                                                   qsizetype reveal, const MarkdownRenderOptions &options) {
    return Projection(document, markdown, reveal, options).render();
}

QString MarkdownRenderer::renderToHtml(const QString &markdown, const QString &/*current_file_path*/) {
    QTextDocument document;
    renderDocument(document, markdown);
    return document.toHtml();
}

} // namespace core
