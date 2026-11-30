#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
struct Score {
    unsigned tier;
    std::size_t gaps;
    std::size_t start;
    std::size_t length;
};
struct Rank {
    unsigned tier;
    std::size_t gaps;
    std::size_t start;
    std::size_t length;
};
char32_t nextCodePoint(std::string_view text, std::size_t& at);
char32_t decodeNext(std::string_view text, std::size_t& at);
