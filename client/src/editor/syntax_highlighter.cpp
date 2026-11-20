#include "editor/syntax_highlighter.hpp"
#include "ui/workspace_theme.hpp"
#include <QColor>
#include <QFont>

namespace editor {

MarkdownHighlighter::MarkdownHighlighter(QTextDocument *parent)
    : QSyntaxHighlighter(parent)
{
    // Headings (H1 to H6)
    HighlightingRule h1_rule;
    h1_rule.pattern = QRegularExpression(QStringLiteral("^#\\s+.*$"));
    h1_rule.format.setFontWeight(QFont::Bold);
    h1_rule.format.setForeground(QColor(ui::WorkspaceTheme::text));
    m_rules.push_back(h1_rule);

    HighlightingRule h2_rule;
    h2_rule.pattern = QRegularExpression(QStringLiteral("^##\\s+.*$"));
    h2_rule.format.setFontWeight(QFont::Bold);
    h2_rule.format.setForeground(QColor(ui::WorkspaceTheme::text));
    m_rules.push_back(h2_rule);

    HighlightingRule h3_rule;
    h3_rule.pattern = QRegularExpression(QStringLiteral("^###+\\s+.*$"));
    h3_rule.format.setFontWeight(QFont::Bold);
    h3_rule.format.setForeground(QColor(ui::WorkspaceTheme::text));
    m_rules.push_back(h3_rule);

    // Bold
    HighlightingRule bold_rule;
    bold_rule.pattern = QRegularExpression(QStringLiteral("\\*\\*([^*]+)\\*\\*|__([^_]+)__"));
    bold_rule.format.setFontWeight(QFont::Bold);
    m_rules.push_back(bold_rule);

    // Italic
    HighlightingRule italic_rule;
    italic_rule.pattern = QRegularExpression(QStringLiteral("(?<!\\*)\\*([^*]+)\\*(?!\\*)|(?<!_)\\_([^_]+)\\_(?!_)"));
    italic_rule.format.setFontItalic(true);
    m_rules.push_back(italic_rule);

    // Inline code
    HighlightingRule code_rule;
    code_rule.pattern = QRegularExpression(QStringLiteral("`[^`]+`"));
    code_rule.format.setFontFamilies(QStringList{QStringLiteral("monospace")});
    code_rule.format.setForeground(QColor(ui::WorkspaceTheme::code));
    code_rule.format.setBackground(QColor(ui::WorkspaceTheme::raised));
    m_rules.push_back(code_rule);

    // Wikilinks: [[Link]] or [[Link|Alias]]
    HighlightingRule wikilink_rule;
    wikilink_rule.pattern = QRegularExpression(QStringLiteral("\\[\\[[^\\]]+\\]\\]"));
    wikilink_rule.format.setForeground(QColor(ui::WorkspaceTheme::accent));
    wikilink_rule.format.setFontUnderline(true);
    m_rules.push_back(wikilink_rule);

    // Standard markdown links: [text](url)
    HighlightingRule mdlink_rule;
    mdlink_rule.pattern = QRegularExpression(QStringLiteral("\\[[^\\]]+\\]\\([^\\)]+\\)"));
    mdlink_rule.format.setForeground(QColor(ui::WorkspaceTheme::accent));
    mdlink_rule.format.setFontUnderline(true);
    m_rules.push_back(mdlink_rule);

    // Tags: #tag
    HighlightingRule tag_rule;
    tag_rule.pattern = QRegularExpression(QStringLiteral("(?<=\\s|^)#[a-zA-Z0-9_-]+"));
    tag_rule.format.setForeground(QColor(ui::WorkspaceTheme::code));
    m_rules.push_back(tag_rule);

    // Blockquotes: > quote
    HighlightingRule quote_rule;
    quote_rule.pattern = QRegularExpression(QStringLiteral("^>\\s+.*$"));
    quote_rule.format.setFontItalic(true);
    quote_rule.format.setForeground(QColor(ui::WorkspaceTheme::quote));
    m_rules.push_back(quote_rule);

    // List bullets
    HighlightingRule list_rule;
    list_rule.pattern = QRegularExpression(QStringLiteral("^\\s*([*+-]|\\d+\\.)\\s+"));
    list_rule.format.setFontWeight(QFont::Bold);
    list_rule.format.setForeground(QColor(ui::WorkspaceTheme::accent));
    m_rules.push_back(list_rule);

    // Frontmatter format
    m_frontmatter_format.setForeground(QColor(ui::WorkspaceTheme::muted));
    m_frontmatter_format.setFontItalic(true);

    // Code block format
    m_code_block_format.setFontFamilies(QStringList{QStringLiteral("monospace")});
    m_code_block_format.setForeground(QColor(ui::WorkspaceTheme::code));
    m_code_block_format.setBackground(QColor(ui::WorkspaceTheme::raised));
}

void MarkdownHighlighter::highlightBlock(const QString &text) {
    // Check multiline states:
    // State 1: Frontmatter (between opening --- and closing ---)
    // State 2: Fenced code block (between ``` and ```)
    int prev_state = previousBlockState();
    int current_state = 0;

    int current_block_index = currentBlock().blockNumber();

    // Check frontmatter starting at block 0
    if (current_block_index == 0 && text.trimmed() == QStringLiteral("---")) {
        current_state = 1;
        setFormat(0, text.length(), m_frontmatter_format);
        setCurrentBlockState(current_state);
        return;
    } else if (prev_state == 1) {
        setFormat(0, text.length(), m_frontmatter_format);
        if (text.trimmed() == QStringLiteral("---")) {
            current_state = 0; // Frontmatter closed
        } else {
            current_state = 1; // Frontmatter continues
        }
        setCurrentBlockState(current_state);
        return;
    }

    // Check fenced code block
    if (prev_state == 2) {
        setFormat(0, text.length(), m_code_block_format);
        if (text.startsWith(QStringLiteral("```"))) {
            current_state = 0; // Code block closed
        } else {
            current_state = 2; // Code block continues
        }
        setCurrentBlockState(current_state);
        return;
    } else if (text.startsWith(QStringLiteral("```"))) {
        current_state = 2;
        setFormat(0, text.length(), m_code_block_format);
        setCurrentBlockState(current_state);
        return;
    }

    // Standard rule matching
    for (const auto &rule : m_rules) {
        auto it = rule.pattern.globalMatch(text);
        while (it.hasNext()) {
            auto match = it.next();
            setFormat(match.capturedStart(), match.capturedLength(), rule.format);
        }
    }

    setCurrentBlockState(current_state);
}

} // namespace editor
