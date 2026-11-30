// Two of the four line-split loops, each doing different work with every line.
#include "trim.h"

#include <cstddef>
#include <string_view>

// After retro.cpp:699 (parseClaudeJsonlFile): a ternary for the line and the next position; the
// work per line here is counting comment lines.
std::size_t countCommentLines(std::string_view text)
{
    std::size_t count = 0;
    std::size_t pos = 0;
    while (pos < text.size()) {
        auto nl = text.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? text.size() : nl + 1;
        line = trim(line);
        if (line.empty())
            continue;
        if (line.front() == '#')
            ++count;
    }
    return count;
}

// After forge.cpp sayHelp (at d4917b8, line 153): find the newline, take the line before it, remove
// it from the front; the work per line here is the longest line.
std::size_t longestLine(std::string_view text)
{
    std::size_t longest = 0;
    while (!text.empty()) {
        auto newline = text.find('\n');
        auto line = trim(text.substr(0, newline));
        if (line.size() > longest)
            longest = line.size();
        if (newline == text.npos)
            break;
        text.remove_prefix(newline + 1);
    }
    return longest;
}
