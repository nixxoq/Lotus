#include "index/markdown_parser.hpp"
#include "core/frontmatter.hpp"

#include <QDir>
#include <QUrl>
#include <QRegularExpression>
#include <QStringConverter>
#include <algorithm>

namespace indexer {

namespace {

struct LinkToken {
    qsizetype start;
    qsizetype full_length;
    qsizetype position;
    qsizetype length;
    qsizetype label_start;
    qsizetype label_end;
    QString target;
    QString alias;
    QString anchor;
    bool wiki;
    bool embed;
    bool angle;
};

bool escaped(const QString &text, qsizetype position) {
    qsizetype slashes = 0;
    while (position > 0 && text[--position] == QLatin1Char('\\')) ++slashes;
    return (slashes % 2) != 0;
}

QString visibleText(const QString &text, bool mask_open_code = false,
                    QList<QPair<qsizetype, qsizetype>> *comments = nullptr) {
    QString visible = text;
    auto hide = [&](qsizetype begin, qsizetype end) {
        for (auto i = begin; i < end; ++i)
            if (visible[i] != QLatin1Char('\n')) visible[i] = QLatin1Char(' ');
    };
    qsizetype body = 0;
    auto first_line = text.section(QLatin1Char('\n'), 0, 0);
    if (first_line.startsWith(QChar(0xfeff))) first_line.remove(0, 1);
    if (first_line.trimmed() == QStringLiteral("---")) {
        qsizetype line = text.indexOf(QLatin1Char('\n')) + 1;
        while (line > 0 && line < text.size()) {
            auto end = text.indexOf(QLatin1Char('\n'), line);
            if (end < 0) end = text.size();
            if (text.mid(line, end - line).trimmed() == QStringLiteral("---")) {
                body = end;
                hide(0, end);
                break;
            }
            line = end < text.size() ? end + 1 : 0;
        }
    }
    QChar fence;
    qsizetype fence_length = 0;
    for (qsizetype line = body; line < text.size();) {
        auto end = text.indexOf(QLatin1Char('\n'), line);
        if (end < 0) end = text.size();
        auto start = line;
        while (start < end && text[start] == QLatin1Char(' ') && start - line < 4) ++start;
        auto run_end = start;
        if (start - line <= 3 && start < end &&
            (text[start] == QLatin1Char('`') || text[start] == QLatin1Char('~'))) {
            while (run_end < end && text[run_end] == text[start]) ++run_end;
        }
        const auto count = run_end - start;
        if (fence_length != 0) {
            hide(line, end);
            if (count >= fence_length && text[start] == fence &&
                text.mid(run_end, end - run_end).trimmed().isEmpty()) fence_length = 0;
        } else if (start - line >= 4 || (start < end && text[start] == QLatin1Char('\t'))) {
            hide(line, end);
        } else if (count >= 3) {
            fence = text[start];
            fence_length = count;
            hide(line, end);
        }
        line = end + 1;
    }
    for (qsizetype i = body; i < visible.size();) {
        if (visible.mid(i, 4) == QStringLiteral("<!--")) {
            auto end = visible.indexOf(QStringLiteral("-->"), i + 4);
            end = end < 0 ? visible.size() : end + 3;
            hide(i, end);
            i = end;
        } else if (visible[i] == QLatin1Char('`') && !escaped(text, i)) {
            auto end_run = i + 1;
            while (end_run < visible.size() && visible[end_run] == QLatin1Char('`')) ++end_run;
            const auto delimiter = visible.mid(i, end_run - i);
            auto close = end_run;
            while ((close = visible.indexOf(delimiter, close)) >= 0) {
                auto run_end = close + delimiter.size();
                while (run_end < visible.size() && visible[run_end] == QLatin1Char('`')) ++run_end;
                if (run_end - close == delimiter.size()) break;
                close = run_end;
            }
            if (close >= 0) {
                hide(i, close + delimiter.size());
                i = close + delimiter.size();
            } else if (mask_open_code) {
                auto line_end = visible.indexOf(QLatin1Char('\n'), end_run);
                if (line_end < 0) line_end = visible.size();
                hide(i, line_end);
                i = line_end;
            } else i = end_run;
        } else if (visible[i] == u'%' && i + 1 < visible.size() && visible[i + 1] == u'%' && !escaped(text, i)) {
            auto end = visible.indexOf(QStringLiteral("%%"), i + 2);
            while (end >= 0 && escaped(text, end)) end = visible.indexOf(QStringLiteral("%%"), end + 1);
            if (end < 0) { i += 2; continue; }
            if (comments) comments->append({i, end + 2});
            hide(i, end + 2);
            i = end + 2;
        } else ++i;
    }
    return visible;
}

QList<LinkToken> scanLinks(const QString &text) {
    const auto visible = visibleText(text);
    QList<LinkToken> links;
    for (qsizetype i = 0; i < visible.size(); ++i) {
        if (visible[i] != QLatin1Char('[') || escaped(text, i)) continue;
        const bool embed = i > 0 && visible[i - 1] == QLatin1Char('!') && !escaped(text, i - 1);
        const bool wiki = i + 1 < visible.size() && visible[i + 1] == QLatin1Char('[');
        qsizetype begin = i + (wiki ? 2 : 1);
        qsizetype end;
        qsizetype token_end;
        QString alias;
        auto label_start = begin;
        auto label_end = begin;
        bool angle = false;
        if (wiki) {
            end = begin;
            while ((end = visible.indexOf(QStringLiteral("]]"), end)) >= 0) {
                if (!escaped(text, end) && !escaped(text, end + 1)) break;
                ++end;
            }
            if (end < 0 || visible.mid(begin, end - begin).contains(QLatin1Char('\n'))) continue;
            token_end = end + 2;
            for (auto pos = begin; pos < end; ++pos) {
                if (visible[pos] == QLatin1Char('|') && !escaped(text, pos)) {
                    label_start = pos + 1;
                    label_end = end;
                    while (label_start < label_end && text[label_start].isSpace()) ++label_start;
                    while (label_end > label_start && text[label_end - 1].isSpace()) --label_end;
                    alias = text.mid(pos + 1, end - pos - 1).trimmed();
                    end = pos;
                    break;
                }
            }
        } else {
            int depth = 1;
            auto close = begin;
            for (; close < visible.size(); ++close) {
                if (escaped(text, close)) continue;
                if (visible[close] == QLatin1Char('[')) ++depth;
                if (visible[close] == QLatin1Char(']') && --depth == 0) break;
            }
            if (close + 1 >= visible.size() || visible[close + 1] != QLatin1Char('(')) continue;
            alias = text.mid(begin, close - begin);
            label_end = close;
            begin = close + 2;
            while (begin < visible.size() && visible[begin].isSpace()) ++begin;
            angle = begin < visible.size() && visible[begin] == QLatin1Char('<');
            if (angle) ++begin;
            end = begin;
            depth = 0;
            for (; end < visible.size(); ++end) {
                if (escaped(text, end)) continue;
                const auto c = visible[end];
                if (angle) {
                    if (c == QLatin1Char('>') || c == QLatin1Char('\n')) break;
                } else {
                    if (c.isSpace() || (c == QLatin1Char(')') && depth == 0)) break;
                    if (c == QLatin1Char('(')) ++depth;
                    if (c == QLatin1Char(')')) --depth;
                }
            }
            if (end == visible.size() || (angle && visible[end] != QLatin1Char('>'))) continue;
            auto suffix = end + (angle ? 1 : 0);
            while (suffix < visible.size() && visible[suffix].isSpace()) ++suffix;
            if (suffix < visible.size() && (visible[suffix] == QLatin1Char('"') ||
                visible[suffix] == QLatin1Char('\'') || visible[suffix] == QLatin1Char('('))) {
                const auto delimiter = visible[suffix] == QLatin1Char('(') ? QLatin1Char(')') : visible[suffix];
                ++suffix;
                while (suffix < visible.size() && (visible[suffix] != delimiter || escaped(text, suffix))) ++suffix;
                if (suffix == visible.size()) continue;
                ++suffix;
                while (suffix < visible.size() && visible[suffix].isSpace()) ++suffix;
            }
            if (suffix >= visible.size() || visible[suffix] != QLatin1Char(')')) continue;
            token_end = suffix + 1;
        }
        while (begin < end && text[begin].isSpace()) ++begin;
        while (end > begin && text[end - 1].isSpace()) --end;
        QString anchor;
        for (auto pos = begin; pos < end; ++pos) {
            if (text[pos] == QLatin1Char('#') && !escaped(text, pos)) {
                anchor = text.mid(pos + 1, end - pos - 1);
                end = pos;
                break;
            }
        }
        while (end > begin && text[end - 1].isSpace()) --end;
        if (wiki && alias.isEmpty()) {
            label_start = begin;
            label_end = end;
        }
        const auto token_start = i - (embed ? 1 : 0);
        links.push_back({token_start, token_end - token_start, begin, end - begin, label_start, label_end,
                          text.mid(begin, end - begin), alias, anchor, wiki, embed, angle});
        i = token_end - 1;
    }
    return links;
}

QString decodedTarget(QString target, bool wiki) {
    static const QRegularExpression escape(QStringLiteral(R"(\\([!"#$%&'()*+,\-./:;<=>?@\[\]\\^_`{|}~]))"));
    target.replace(escape, QStringLiteral("\\1"));
    if (!wiki) target = QUrl::fromPercentEncoding(target.toUtf8());
    return target;
}

QString encodeWikiPart(const QString &part) {
    QString encoded;
    encoded.reserve(part.size());
    for (const auto ch : part) {
        if (QStringLiteral("\\[]#|").contains(ch)) encoded += QLatin1Char('\\');
        encoded += ch;
    }
    return encoded;
}

QString trimNoteExtension(QString path) {
    if (path.endsWith(QStringLiteral(".markdown"), Qt::CaseInsensitive)) path.chop(9);
    else if (path.endsWith(QStringLiteral(".md"), Qt::CaseInsensitive)) path.chop(3);
    return path;
}

QString headingText(QString caption) {
    const auto links = scanLinks(caption);
    for (auto it = links.crbegin(); it != links.crend(); ++it) {
        const auto label = it->alias.isEmpty() ? it->target : it->alias;
        caption.replace(it->start, it->full_length, label);
    }
    // Strip paired inline delimiters while leaving literal punctuation and escaped syntax intact.
    static const QRegularExpression format(QStringLiteral(R"((?<!\\)(`+|\*{1,3}|_{1,3}|~~)(\S(?:.*?\S)?)\1)"));
    for (;;) {
        const auto previous = caption;
        caption.replace(format, QStringLiteral("\\2"));
        if (caption == previous) break;
    }
    return decodedTarget(caption, true).simplified();
}

QString headingSlug(const QString &title) {
    static const QRegularExpression punctuation(QStringLiteral(R"([^\p{L}\p{N}\p{M}_\-\s])"));
    auto slug = title.normalized(QString::NormalizationForm_C).toCaseFolded();
    slug.remove(punctuation);
    slug.replace(QLatin1Char(' '), QLatin1Char('-'));
    return slug;
}

QString noteDirectory(const QString &path) {
    const auto slash = path.lastIndexOf(QLatin1Char('/'));
    return slash < 0 ? QStringLiteral(".") : path.left(slash);
}

bool safeVaultPath(const QString &path) {
    return !path.isEmpty() && !QDir::isAbsolutePath(path) && path != QStringLiteral("..") &&
        !path.startsWith(QStringLiteral("../")) && !path.contains(QLatin1Char('\\')) &&
        !path.contains(QChar::Null) && !path.contains(QLatin1Char(':'));
}

} // namespace

QString MarkdownParser::proseMask(const QString &text, QList<QPair<qsizetype, qsizetype>> &comments) {
    comments.clear();
    return visibleText(text, false, &comments);
}

static bool noteExtension(const QString &path) {
    return path.endsWith(QStringLiteral(".md"), Qt::CaseInsensitive) ||
        path.endsWith(QStringLiteral(".markdown"), Qt::CaseInsensitive);
}

QString MarkdownParser::resolveNoteLink(const QString &target, const QString &source_path,
                                       const QStringList &vault_paths, bool wikilink) {
    QString path = target;
    for (qsizetype i = 0; i < path.size(); ++i) {
        if (path[i] == QLatin1Char('#') && !escaped(path, i)) {
            path.truncate(i);
            break;
        }
    }
    if (!wikilink && path.contains(QLatin1Char('?'))) return {};
    path = decodedTarget(path, wikilink);
    if (path.isEmpty()) return vault_paths.contains(source_path) ? source_path : QString();
    const bool root_wiki = wikilink && path.startsWith(QLatin1Char('/'));
    if (root_wiki) path.remove(0, 1);
    if (QDir::isAbsolutePath(path) || path.contains(QLatin1Char(':')) ||
        path.contains(QLatin1Char('\\')) || path.contains(QChar::Null)) return {};
    auto existing = [&](const QString &candidate) -> QString {
        if (!safeVaultPath(candidate)) return {};
        if ((!wikilink || noteExtension(candidate)) && vault_paths.contains(candidate)) return candidate;
        QString found;
        for (const auto &extension : {QStringLiteral(".md"), QStringLiteral(".markdown")}) {
            if (!vault_paths.contains(candidate + extension)) continue;
            if (!found.isEmpty()) return {};
            found = candidate + extension;
        }
        return found;
    };
    if (root_wiki) return existing(QDir::cleanPath(path));
    if (!wikilink || path.startsWith(QStringLiteral("./")) || path.startsWith(QStringLiteral("../")))
        return existing(QDir::cleanPath(noteDirectory(source_path) + QLatin1Char('/') + path));
    if (path.contains(QLatin1Char('/'))) {
        const auto root = existing(QDir::cleanPath(path));
        if (!root.isEmpty()) return root;
        return existing(QDir::cleanPath(noteDirectory(source_path) + QLatin1Char('/') + path));
    }
    QString match;
    for (const auto &candidate : vault_paths) {
        if (!safeVaultPath(candidate) || !noteExtension(candidate)) continue;
        auto basename = candidate.mid(candidate.lastIndexOf(QLatin1Char('/')) + 1);
        if (basename != path && basename != path + QStringLiteral(".md") &&
            basename != path + QStringLiteral(".markdown")) continue;
        if (!match.isEmpty() && match != candidate) return {};
        match = candidate;
    }
    return match;
}

std::optional<LinkCompletion> MarkdownParser::linkCompletion(const QString &text, qsizetype caret) {
    if (caret < 2 || caret > text.size()) return {};
    const auto line = text.lastIndexOf(QLatin1Char('\n'), caret - 1) + 1;
    if (!QStringView(text).mid(line, caret - line).contains(QLatin1Char('['))) return {};
    const auto visible = visibleText(text, true);
    auto line_end = text.indexOf(QLatin1Char('\n'), caret);
    if (line_end < 0) line_end = text.size();
    if ((caret > line && text[caret - 1] != visible[caret - 1]) ||
        (caret < line_end && text[caret] != visible[caret])) return {};

    std::optional<LinkCompletion> found;
    for (auto opener = line; opener < caret; ++opener) {
        if (visible[opener] != QLatin1Char('[')) continue;
        const bool wiki = opener + 1 < line_end && visible[opener + 1] == QLatin1Char('[');
        if (escaped(text, opener)) {
            if (wiki) ++opener;
            continue;
        }
        const bool embed = opener > line && visible[opener - 1] == QLatin1Char('!') && !escaped(text, opener - 1);
        auto begin = opener + (wiki ? 2 : 1);
        bool angle = false;
        bool closed = false;
        auto end = begin;
        if (wiki) {
            ++opener; // Treat a wikilink opener as one token.
            while (end < line_end) {
                if (visible[end] == QLatin1Char(']') && end + 1 < line_end &&
                    visible[end + 1] == QLatin1Char(']') && !escaped(text, end)) {
                    closed = true;
                    break;
                }
                if (text[end] != visible[end]) break;
                if (end + 1 < line_end && visible[end] == QLatin1Char('[') &&
                    visible[end + 1] == QLatin1Char('[') && !escaped(text, end)) break;
                ++end;
            }
        } else {
            int depth = 1;
            auto label_end = begin;
            for (; label_end < caret; ++label_end) {
                if (escaped(text, label_end)) continue;
                if (visible[label_end] == QLatin1Char('[')) ++depth;
                else if (visible[label_end] == QLatin1Char(']') && --depth == 0) break;
            }
            if (label_end + 1 >= caret || visible[label_end + 1] != QLatin1Char('(')) continue;
            begin = label_end + 2;
            while (begin < caret && visible[begin].isSpace()) ++begin;
            angle = begin < line_end && visible[begin] == QLatin1Char('<');
            if (angle) ++begin;
            depth = 0;
            for (end = begin; end < line_end; ++end) {
                if (text[end] != visible[end]) break;
                if (escaped(text, end)) continue;
                const auto c = visible[end];
                if (angle) {
                    if (c != QLatin1Char('>')) continue;
                    closed = true;
                    break;
                }
                if (c == QLatin1Char(')') && depth == 0) {
                    closed = true;
                    break;
                }
                if (c.isSpace()) {
                    auto suffix = end;
                    while (suffix < line_end && visible[suffix].isSpace()) ++suffix;
                    // A title or end delimiter follows the already complete destination.
                    if (suffix < line_end && QStringLiteral("\")'(").contains(visible[suffix])) closed = true;
                    break;
                }
                if (c == QLatin1Char('(')) ++depth;
                else if (c == QLatin1Char(')')) --depth;
            }
        }
        if (caret < begin || caret > end) continue;
        if (!closed) end = caret; // An incomplete link cannot own trailing prose.

        qsizetype hash = -1, alias = -1;
        for (auto i = begin; i < end; ++i) {
            if (escaped(text, i)) continue;
            if (wiki && visible[i] == QLatin1Char('|')) { alias = i; break; }
            if (hash < 0 && visible[i] == QLatin1Char('#')) hash = i;
        }
        auto target_end = hash >= 0 ? hash : alias >= 0 ? alias : end;
        const auto target = text.mid(begin, target_end - begin).trimmed();
        if (!wiki) {
            const auto path = decodedTarget(target, false);
            if (path.startsWith(QLatin1Char('/')) || path.contains(QLatin1Char(':')) ||
                target.contains(QLatin1Char('?'))) continue;
        }
        auto segment_begin = begin;
        auto segment_end = target_end;
        auto kind = LinkCompletionKind::Target;
        if (alias >= 0 && caret > alias) {
            segment_begin = alias + 1;
            segment_end = end;
            kind = LinkCompletionKind::Alias;
        } else if (hash >= 0 && caret > hash) {
            segment_begin = hash + 1;
            segment_end = alias < 0 ? end : alias;
            kind = LinkCompletionKind::Heading;
            if (segment_begin < segment_end && visible[segment_begin] == QLatin1Char('^')) {
                if (caret <= segment_begin) continue;
                ++segment_begin;
                kind = LinkCompletionKind::Block;
            }
        }
        auto query = decodedTarget(text.mid(segment_begin, caret - segment_begin), wiki);
        found = LinkCompletion{kind, segment_begin, segment_end - segment_begin, std::move(query),
                               target, wiki, embed, !closed && segment_end == end, angle};
    }
    return found;
}

QString MarkdownParser::completeLink(const LinkCompletion &context, const QString &choice,
                                     const QString &source_path, const QStringList &vault_paths) {
    QString replacement;
    if (context.kind == LinkCompletionKind::Target) {
        if (!safeVaultPath(choice) || !noteExtension(choice) || !vault_paths.contains(choice)) return {};
        if (context.is_wikilink) {
            const auto full = trimNoteExtension(choice);
            for (const auto &candidate : {full.section(QLatin1Char('/'), -1), full,
                                          QLatin1Char('/') + full, QLatin1Char('/') + choice}) {
                const auto encoded = encodeWikiPart(candidate);
                if (resolveNoteLink(encoded, source_path, vault_paths, true) != choice) continue;
                replacement = encoded;
                break;
            }
            if (replacement.isEmpty()) return {};
        } else {
            const auto relative = QDir(QLatin1Char('/') + noteDirectory(source_path))
                .relativeFilePath(QLatin1Char('/') + choice);
            replacement = QString::fromLatin1(QUrl::toPercentEncoding(relative, QByteArray("/-._~")));
        }
    } else if (context.is_wikilink) {
        replacement = encodeWikiPart(choice);
    } else {
        replacement = QString::fromLatin1(QUrl::toPercentEncoding(choice));
    }
    if (context.needs_closer) {
        if (context.is_wikilink) replacement += QStringLiteral("]]");
        else if (context.angle) replacement += QStringLiteral(">)");
        else replacement += QLatin1Char(')');
    }
    return replacement;
}

QList<NoteAnchor> MarkdownParser::noteAnchors(const QString &text) {
    const auto visible = visibleText(text);
    static const QRegularExpression atx(QStringLiteral(R"(^ {0,3}#{1,6}[ \t]+(.+?)(?:[ \t]+#+)?[ \t]*\r?$)"));
    static const QRegularExpression setext(QStringLiteral(R"(^ {0,3}(?:=+|-+)[ \t]*\r?$)"));
    static const QRegularExpression list_or_quote(QStringLiteral(R"(^\s*(?:[-*+]|\d+[.)]|>)(?:\s|$))"));
    static const QRegularExpression block(QStringLiteral(R"((?<!\S)\^([\p{L}\p{N}\-]+)[ \t]*\r?$)"));
    QList<NoteAnchor> anchors;
    qsizetype previous_content = -1;
    qsizetype paragraph_start = -1;
    bool prior_setext_heading = false;
    for (qsizetype line = 0; line < visible.size();) {
        auto end = visible.indexOf(QLatin1Char('\n'), line);
        if (end < 0) end = visible.size();
        const auto masked = QStringView(visible).mid(line, end - line);
        const auto original = QStringView(text).mid(line, end - line);
        const auto heading = atx.matchView(original);
        const auto marker = original.indexOf(QLatin1Char('#'));
        const bool atx_heading = heading.hasMatch() && marker >= 0 && masked[marker] == QLatin1Char('#');
        const bool underline = prior_setext_heading && setext.matchView(masked).hasMatch();
        bool setext_heading = false;
        if (atx_heading) {
            auto start = heading.capturedStart(1);
            auto stop = heading.capturedEnd(1);
            while (start < stop && (original[start].isSpace() || QStringLiteral("*_`[!").contains(original[start]))) ++start;
            const auto label = headingText(heading.captured(1));
            if (!label.isEmpty()) anchors.append({label, line + start, false});
        } else if (!underline && !masked.trimmed().isEmpty() && !list_or_quote.matchView(masked).hasMatch() &&
                   !masked.contains(QLatin1Char('|')) && end + 1 < visible.size()) {
            auto next_end = visible.indexOf(QLatin1Char('\n'), end + 1);
            if (next_end < 0) next_end = visible.size();
            if (setext.matchView(QStringView(visible).mid(end + 1, next_end - end - 1)).hasMatch()) {
                setext_heading = true;
                const auto label = headingText(original.toString());
                if (!label.isEmpty()) {
                    auto start = qsizetype(0);
                    while (start < original.size() && (original[start].isSpace() || QStringLiteral("*_`[!").contains(original[start]))) ++start;
                    anchors.append({label, line + start, false});
                }
            }
        }

        const auto id = block.matchView(masked);
        // An ID on a separate line belongs to the preceding block. Use original text
        // for an inline ID's paragraph so masked Markdown cannot erase its source start.
        const auto content = id.hasMatch() ? original.left(id.capturedStart()) : masked;
        auto start = qsizetype(0);
        while (start < content.size() && content[start].isSpace()) ++start;
        if (start < content.size() && !underline) {
            if (paragraph_start < 0 || atx_heading || setext_heading ||
                list_or_quote.matchView(content).hasMatch()) paragraph_start = line + start;
            previous_content = paragraph_start;
        } else if (!id.hasMatch()) {
            paragraph_start = -1;
            if (!underline && !original.trimmed().isEmpty()) previous_content = -1;
        }
        if (id.hasMatch() && previous_content >= 0)
            anchors.append({id.captured(1), previous_content, true, line + id.capturedStart()});
        if (atx_heading || setext_heading || underline) paragraph_start = -1;
        prior_setext_heading = setext_heading;
        line = end + 1;
    }
    return anchors;
}

std::optional<qsizetype> MarkdownParser::resolveNoteAnchor(const QString &text, const QString &fragment,
                                                           bool wikilink, bool *ambiguous) {
    if (ambiguous) *ambiguous = false;
    const bool block = fragment.startsWith(QLatin1Char('^'));
    const auto search = (block ? fragment.mid(1) : fragment.simplified()).normalized(QString::NormalizationForm_C);
    if (search.isEmpty()) return {};
    const auto anchors = noteAnchors(text);
    const auto find = [&](bool slug) -> std::optional<qsizetype> {
        std::optional<qsizetype> position;
        for (const auto &anchor : anchors) {
            if (anchor.is_block != block) continue;
            const auto label = slug ? headingSlug(anchor.label) : anchor.label.normalized(QString::NormalizationForm_C);
            if (search.compare(label, block ? Qt::CaseSensitive : Qt::CaseInsensitive) != 0) continue;
            if (position) {
                if (ambiguous) *ambiguous = true;
                // A duplicate exact heading is never allowed to fall back to a slug.
                return qsizetype(-1);
            }
            position = anchor.position;
        }
        return position;
    };
    auto position = find(false);
    if (!position && !wikilink && !block) position = find(true);
    return position && *position >= 0 ? position : std::nullopt;
}

QList<MarkdownWikiLink> MarkdownParser::wikiLinks(const QString &text) {
    QList<MarkdownWikiLink> links;
    for (const auto &token : scanLinks(text)) {
        if (!token.wiki) continue;
        links.push_back({token.start, token.full_length, decodedTarget(token.target, true),
                         decodedTarget(token.alias, true), decodedTarget(token.anchor, true), token.embed});
    }
    return links;
}

QList<MarkdownInlineLink> MarkdownParser::inlineLinks(const QString &text) {
    QList<MarkdownInlineLink> links;
    for (const auto &token : scanLinks(text)) {
        links.push_back({token.start, token.full_length, token.label_start, token.label_end - token.label_start,
                         decodedTarget(token.target, true), decodedTarget(token.anchor, true), token.wiki, token.embed});
    }
    return links;
}

QList<MarkdownLinkEdit> MarkdownParser::renameLinkEdits(const QString &text, const QString &source_path,
                                                     const QString &old_path, const QString &new_path,
                                                     const QStringList &vault_paths) {
    QList<MarkdownLinkEdit> edits;
    if (!safeVaultPath(new_path)) return edits;
    QStringList renamed_paths = vault_paths;
    renamed_paths.removeAll(old_path);
    renamed_paths.append(new_path);
    for (const auto &link : scanLinks(text)) {
        const auto resolved = resolveNoteLink(link.target, source_path, vault_paths, link.wiki);
        if (resolved.isEmpty() || link.target.isEmpty()) continue;
        const bool incoming = resolved == old_path;
        if (!incoming && (source_path != old_path || link.wiki)) continue;
        const auto destination = incoming ? new_path : resolved;
        QString replacement = link.wiki ? destination :
            QDir(QLatin1Char('/') + noteDirectory(source_path == old_path ? new_path : source_path))
                .relativeFilePath(QLatin1Char('/') + destination);
        const auto original = decodedTarget(link.target, link.wiki);
        if (!noteExtension(original)) replacement = trimNoteExtension(replacement);
        if (link.wiki) replacement = encodeWikiPart(replacement);
        const auto new_source = source_path == old_path ? new_path : source_path;
        if (link.wiki && resolveNoteLink(replacement, new_source, renamed_paths, true) != destination)
            replacement.prepend(QLatin1Char('/'));
        if (!link.wiki && (link.target.contains(QLatin1Char('%')) ||
            replacement.contains(QRegularExpression(QStringLiteral("[#%?<>]"))) ||
            (!link.angle && replacement.contains(QRegularExpression(QStringLiteral("[\\s()\\[\\]]"))))))
            replacement = QString::fromLatin1(QUrl::toPercentEncoding(replacement, QByteArray("/-._~")));
        if (replacement != link.target) edits.push_back({link.position, link.length, replacement});
    }
    return edits;
}

QRegularExpression MarkdownParser::mentionPattern(QStringList names) {
    for (auto &name : names) name = name.trimmed();
    names.removeAll(QString());
    names.removeDuplicates();
    std::sort(names.begin(), names.end(), [](const auto &a, const auto &b) { return a.size() > b.size(); });
    if (names.isEmpty()) return QRegularExpression(QStringLiteral("(?!)"));
    for (auto &name : names) name = QRegularExpression::escape(name);
    return QRegularExpression(QStringLiteral(
        R"((?<![\p{L}\p{M}\p{N}_])(?:%1)(?![\p{L}\p{M}\p{N}_]))").arg(names.join(u'|')),
        QRegularExpression::CaseInsensitiveOption);
}

QList<QPair<qsizetype, qsizetype>> MarkdownParser::unlinkedMentions(const QString &text,
                                                                    const QRegularExpression &terms) {
    auto visible = visibleText(text);
    auto spans = inlineLinks(text);
    for (const auto &span : spans)
        visible.replace(span.position, span.length, QString(span.length, u' '));
    static const QRegularExpression otherLinks(QStringLiteral(
        R"((?:!?\[[^\[\]\n]*\]\[[^\]\n]*\]|<[^<>\s]+(?:@|:)[^<>\s]+>|^ {0,3}\[[^\]\n]+\]:[^\n]*|%%[\s\S]*?(?:%%|\z)))"),
        QRegularExpression::MultilineOption);
    auto other = otherLinks.globalMatch(visible);
    while (other.hasNext()) {
        const auto match = other.next();
        visible.replace(match.capturedStart(), match.capturedLength(), QString(match.capturedLength(), u' '));
    }
    QList<QPair<qsizetype, qsizetype>> matches;
    auto it = terms.globalMatch(visible);
    while (it.hasNext()) {
        const auto match = it.next();
        const auto at = match.capturedStart();
        const auto length = match.capturedLength();
        if (!escaped(text, at) && text.mid(at, length) == match.captured())
            matches.append({at, length});
    }
    return matches;
}

QString MarkdownParser::noteMentionLink(const QString &target_path, const QString &label) {
    return QStringLiteral("[[/%1|%2]]").arg(encodeWikiPart(target_path), encodeWikiPart(label));
}

ParsedNoteMetadata MarkdownParser::parse(const QString &text, const QString &default_title) {
    ParsedNoteMetadata meta;
    meta.title = default_title;

    const auto frontmatter = core::parseFrontmatter(text);
    const auto lines = text.mid(frontmatter.bodyStart).split(u'\n');
    if (frontmatter.bodyStart) {
        meta.has_frontmatter = true;
        meta.frontmatter_raw = text.mid(frontmatter.yamlBegin, frontmatter.yamlEnd - frontmatter.yamlBegin);
    }
    if (frontmatter.error.isEmpty()) {
        const auto title = frontmatter.value(core::Property::Title).values.value(0);
        if (!title.isEmpty()) meta.title = title;
        meta.aliases = frontmatter.value(core::Property::Aliases).values;
        for (auto tag : frontmatter.value(core::Property::Tags).values) {
            tag = tag.trimmed();
            if (tag.startsWith(u'#')) tag.remove(0, 1);
            tag = tag.normalized(QString::NormalizationForm_C).toCaseFolded();
            if (!tag.isEmpty() && !meta.tags.contains(tag)) meta.tags.append(tag);
        }
    }

    // If title was not extracted from frontmatter, search for first H1 header
    if (meta.title == default_title) {
        for (const auto &line : lines) {
            QString l = line.trimmed();
            if (l.startsWith(QStringLiteral("# "))) {
                QString h1 = l.mid(2).trimmed();
                if (!h1.isEmpty()) {
                    meta.title = h1;
                    break;
                }
            }
        }
    }

    const auto links = scanLinks(text);
    for (const auto &token : links) {
        if (!token.target.isEmpty()) {
            meta.links.push_back({decodedTarget(token.target, token.wiki), token.alias,
                                  token.anchor, token.embed, token.wiki});
        }
    }

    static const QRegularExpression tagRegex(QStringLiteral(
        R"((?<![\p{L}\p{M}\p{N}_./#-])#([\p{L}\p{M}\p{N}_-]+(?:/[\p{L}\p{M}\p{N}_-]+)*))"));
    auto visible = visibleText(text);
    for (const auto &link : links)
        visible.replace(link.start, link.full_length, QString(link.full_length, u' '));
    auto tags = tagRegex.globalMatch(visible);
    while (tags.hasNext()) {
        const auto match = tags.next();
        if (escaped(text, match.capturedStart())) continue;
        const auto tag = match.captured(1).normalized(QString::NormalizationForm_C).toCaseFolded();
        if (!meta.tags.contains(tag)) meta.tags.append(tag);
    }

    return meta;
}

} // namespace indexer
