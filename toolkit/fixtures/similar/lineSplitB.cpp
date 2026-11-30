// The other two line-split loops.
#include "trim.h"

#include <cstddef>
#include <string_view>

// After spell.cpp:312 (addWordList): a for loop with an end index; the work per line here is
// summing the lengths of the lines that are not comments.
std::size_t sumWordLengths(std::string_view text)
{
    std::size_t total = 0;
    for (std::size_t pos = 0; pos < text.size();) {
        std::size_t newline = text.find('\n', pos);
        std::size_t end = newline == std::string_view::npos ? text.size() : newline;
        std::string_view word = trim(text.substr(pos, end - pos));
        if (!word.empty() && word[0] != '#')
            total += word.size();
        pos = end + 1;
    }
    return total;
}

// After cpu.cpp:119 (samplePeriod): the same shape with a break when no newline is left; the work
// per line here is finding the first line that starts with a marker.
std::size_t firstMarkedLine(std::string_view text)
{
    std::size_t index = 0;
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = trim(text.substr(0, end));
        if (line.starts_with("Zone,"))
            return index;
        ++index;
        if (end == std::string_view::npos)
            break;
        text.remove_prefix(end + 1);
    }
    return index;
}
