// A control: a loop with a purpose of its own that shares only generic loop shape with the rest.
#include <cstddef>
#include <cstdint>
#include <span>

// A rolling checksum over bytes (FNV-1a, with a final fold), after no particular file.
std::uint32_t checksumBytes(std::span<const unsigned char> bytes)
{
    std::uint64_t state = 14695981039346656037ull;
    for (unsigned char byte : bytes) {
        state ^= byte;
        state *= 1099511628211ull;
        state ^= state >> 29;
    }
    return static_cast<std::uint32_t>(state ^ (state >> 32));
}
