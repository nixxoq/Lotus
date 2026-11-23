#include "core/fuzzy_matcher.hpp"

namespace core {

static bool isWordBoundary(const QString &str, int index) {
    if (index == 0) return true;
    QChar prev = str[index - 1];
    if (prev == QLatin1Char(' ') || prev == QLatin1Char('/') ||
        prev == QLatin1Char('\\') || prev == QLatin1Char('_') ||
        prev == QLatin1Char('-') || prev == QLatin1Char('.')) {
        return true;
    }
    QChar curr = str[index];
    if (curr.isUpper() && prev.isLower()) {
        return true;
    }
    return false;
}

FuzzyMatchResult FuzzyMatcher::match(const QString &pattern, const QString &text, QList<int> *positions) {
    if (positions) positions->clear();
    const QString pat = pattern.trimmed();
    if (pat.isEmpty()) {
        return {true, 0};
    }
    if (text.isEmpty()) {
        return {false, 0};
    }

    const auto matchRange = [&](int start, int score) {
        if (positions) for (int i = 0; i < pat.size(); ++i) positions->append(start + i);
        return FuzzyMatchResult{true, score};
    };

    // Fast check: exact full match
    if (pat.compare(text, Qt::CaseInsensitive) == 0) {
        return matchRange(0, 2000);
    }

    // Fast check: exact prefix
    if (text.startsWith(pat, Qt::CaseInsensitive)) {
        int score = 1000 - (text.length() - pat.length());
        return matchRange(0, score);
    }

    // Check basename prefix (e.g. folder/sub/MyNote.md matching "mynote")
    int last_slash = text.lastIndexOf(QLatin1Char('/'));
    if (last_slash != -1 && last_slash + 1 < text.length()) {
        const auto base = QStringView(text).mid(last_slash + 1);
        if (base.startsWith(pat, Qt::CaseInsensitive)) {
            int score = 800 - (text.length() - pat.length());
            return matchRange(last_slash + 1, score);
        }
    }

    int p_idx = 0;
    int t_idx = 0;
    int p_len = pat.length();
    int t_len = text.length();

    int total_score = 0;
    int prev_matched_t_idx = -2;

    while (p_idx < p_len && t_idx < t_len) {
        if (pat[p_idx].toCaseFolded() == text[t_idx].toCaseFolded()) {
            int char_score = 10;

            if (isWordBoundary(text, t_idx)) {
                char_score += 40;
            }

            if (t_idx == prev_matched_t_idx + 1) {
                char_score += 30; // Consecutive bonus
            }

            if (pat[p_idx] == text[t_idx]) {
                char_score += 5; // Case match bonus
            }

            total_score += char_score;
            if (positions) positions->append(t_idx);
            prev_matched_t_idx = t_idx;
            ++p_idx;
        }
        ++t_idx;
    }

    if (p_idx == p_len) {
        // Matched all characters of pattern
        total_score -= (t_len - p_len); // Penalty for noise/length
        return {true, total_score};
    }

    if (positions) positions->clear();
    return {false, 0};
}

} // namespace core
