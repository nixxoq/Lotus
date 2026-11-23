#pragma once

#include <QString>
#include <QList>
#include <algorithm>

namespace core {

struct FuzzyMatchResult {
    bool matched{false};
    int score{0};
};

class FuzzyMatcher {
public:
    // Computes fuzzy match and score between pattern and text.
    // Higher score indicates a better match.
    static FuzzyMatchResult match(const QString &pattern, const QString &text,
                                  QList<int> *positions = nullptr);

    // Filters and sorts items by fuzzy score in descending order.
    template <typename T, typename Getter>
    static QList<T> rank(const QString &pattern, const QList<T> &items, Getter text_getter) {
        if (pattern.trimmed().isEmpty()) {
            return items;
        }

        struct ScoredItem {
            T item;
            int score;
        };

        QList<ScoredItem> scored;
        scored.reserve(items.size());

        for (const auto &item : items) {
            QString str = text_getter(item);
            FuzzyMatchResult res = match(pattern, str);
            if (res.matched) {
                scored.append(ScoredItem{item, res.score});
            }
        }

        std::stable_sort(scored.begin(), scored.end(), [](const ScoredItem &a, const ScoredItem &b) {
            return a.score > b.score;
        });

        QList<T> result;
        result.reserve(scored.size());
        for (const auto &s : scored) {
            result.append(s.item);
        }
        return result;
    }
};

} // namespace core
