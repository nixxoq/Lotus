#pragma once

#include <QList>
#include <QString>
#include <QStringList>
#include <optional>
#include <vector>

class QRegularExpression;

namespace indexer {

struct ExtractedLink {
    QString target;
    QString alias;
    QString anchor;
    bool is_embed{false};
    bool is_wikilink{true};
};

// UTF-16 span includes the optional embed marker and complete [[...]] syntax.
struct MarkdownWikiLink {
    qsizetype position;
    qsizetype length;
    QString target;
    QString alias;
    QString anchor;
    bool is_embed;
};

struct MarkdownLinkEdit {
    qsizetype position;
    qsizetype length;
    QString replacement;
};

struct MarkdownInlineLink {
    qsizetype position;
    qsizetype length;
    qsizetype label_position;
    qsizetype label_length;
    QString target;
    QString anchor;
    bool is_wikilink;
    bool is_embed;
};

struct ParsedNoteMetadata {
    QString title;
    QStringList aliases;
    std::vector<ExtractedLink> links;
    QStringList tags;
    bool has_frontmatter{false};
    QString frontmatter_raw;
};

enum class LinkCompletionKind { Target, Heading, Block, Alias };

struct LinkCompletion {
    LinkCompletionKind kind;
    qsizetype position;
    qsizetype length;
    QString query;
    QString target;
    bool is_wikilink;
    bool is_embed;
    bool needs_closer;
    bool angle;
};

struct NoteAnchor {
    QString label;
    qsizetype position;
    bool is_block;
    qsizetype content_end{-1};
};

class MarkdownParser {
public:
    // Mask code, frontmatter and comments without changing UTF-16 offsets.
    static QString proseMask(const QString &text, QList<QPair<qsizetype, qsizetype>> &comments);
    static ParsedNoteMetadata parse(const QString &text, const QString &default_title);
    static QList<MarkdownWikiLink> wikiLinks(const QString &text);
    static QList<MarkdownInlineLink> inlineLinks(const QString &text);
    static QList<QPair<qsizetype, qsizetype>> unlinkedMentions(const QString &text,
                                                               const QRegularExpression &terms);
    static QRegularExpression mentionPattern(QStringList names);
    static QString noteMentionLink(const QString &target_path, const QString &label);
    static QString resolveNoteLink(const QString &target, const QString &source_path,
                                   const QStringList &vault_paths, bool wikilink);
    static std::optional<LinkCompletion> linkCompletion(const QString &text, qsizetype caret);
    // Use a vault-relative note path for Target, a label for Heading/Alias, and an ID without '^' for Block.
    static QString completeLink(const LinkCompletion &context, const QString &choice,
                                const QString &source_path, const QStringList &vault_paths);
    static QList<NoteAnchor> noteAnchors(const QString &text);
    static std::optional<qsizetype> resolveNoteAnchor(const QString &text, const QString &fragment,
                                                     bool wikilink, bool *ambiguous = nullptr);
    static QList<MarkdownLinkEdit> renameLinkEdits(const QString &text,
                                                 const QString &source_path,
                                                 const QString &old_path,
                                                 const QString &new_path,
                                                 const QStringList &vault_paths);
};

} // namespace indexer
