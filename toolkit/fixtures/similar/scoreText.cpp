// seek.cpp:169, unchanged: the function the renamed and edited copies are made from.
#include "prelude.h"

std::optional<Score> scoreText(std::string_view text, std::string_view query, std::u32string_view points)
{
    if (text == query) return Score{ 0, 0, 0, text.size() };
    if (text.starts_with(query)) return Score{ 1, 0, 0, text.size() };
    auto found = text.find(query);
    if (found != text.npos) return Score{ 2, 0, found, text.size() };
    std::size_t matched = 0, first = 0, last = 0, position = 0;
    for (std::size_t at = 0; at < text.size(); ++position) {
        char32_t point = nextCodePoint(text, at);
        if (point != points[matched]) continue;
        if (matched == 0) first = position;
        last = position;
        if (++matched == points.size())
            return Score{ 3, last - first + 1 - points.size(), first, text.size() };
    }
    return std::nullopt;
}
