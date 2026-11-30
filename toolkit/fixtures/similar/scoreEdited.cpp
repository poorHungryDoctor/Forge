// seek.cpp:169 rewritten to behave the same: checks merged, the loop as a while, the length cached.
#include "prelude.h"

std::optional<Rank> matchPath(std::string_view path, std::string_view pattern, std::u32string_view codes)
{
    const std::size_t length = path.size();
    if (path.starts_with(pattern)) return Rank{ path == pattern ? 0u : 1u, 0, 0, length };
    if (auto hit = path.find(pattern); hit != path.npos) return Rank{ 2, 0, hit, length };
    std::size_t count = 0, begin = 0, end = 0, index = 0, cursor = 0;
    while (cursor < length) {
        char32_t code = decodeNext(path, cursor);
        if (code == codes[count]) {
            if (count == 0) begin = index;
            end = index;
            if (++count == codes.size())
                return Rank{ 3, end - begin + 1 - codes.size(), begin, length };
        }
        ++index;
    }
    return std::nullopt;
}
