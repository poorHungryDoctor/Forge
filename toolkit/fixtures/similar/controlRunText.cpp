// A control: the same signature and helper as scoreText (seek.cpp:169), another algorithm.
#include "prelude.h"

// Counts how many query code points occur anywhere, and the longest run of hits.
std::optional<Score> runText(std::string_view text, std::string_view query, std::u32string_view points)
{
    if (text.empty() || points.empty()) return std::nullopt;
    std::size_t hits = 0, run = 0, best = 0, bestEnd = 0, position = 0;
    for (std::size_t at = 0; at < text.size(); ++position) {
        char32_t point = nextCodePoint(text, at);
        bool member = false;
        for (char32_t p : points)
            member |= p == point;
        if (member) {
            ++hits;
            if (++run > best) {
                best = run;
                bestEnd = position;
            }
        } else
            run = 0;
    }
    if (hits == 0) return std::nullopt;
    return Score{ 4, hits - best, bestEnd + 1 - best, query.size() };
}
