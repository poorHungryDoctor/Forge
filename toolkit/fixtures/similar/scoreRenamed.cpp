// seek.cpp:169 with every identifier renamed (Rank for Score, decodeNext for nextCodePoint).
#include "prelude.h"

std::optional<Rank> rankName(std::string_view name, std::string_view needle, std::u32string_view codes)
{
    if (name == needle) return Rank{ 0, 0, 0, name.size() };
    if (name.starts_with(needle)) return Rank{ 1, 0, 0, name.size() };
    auto hit = name.find(needle);
    if (hit != name.npos) return Rank{ 2, 0, hit, name.size() };
    std::size_t count = 0, begin = 0, end = 0, index = 0;
    for (std::size_t cursor = 0; cursor < name.size(); ++index) {
        char32_t code = decodeNext(name, cursor);
        if (code != codes[count]) continue;
        if (count == 0) begin = index;
        end = index;
        if (++count == codes.size())
            return Rank{ 3, end - begin + 1 - codes.size(), begin, name.size() };
    }
    return std::nullopt;
}
