#include <string>
#include <vector>

#ifndef FORGE_KEYS
#error forge keys defines FORGE_KEYS when it parses
#endif

std::vector<std::string> cleanCpp()
{
    auto names = std::vector<std::string>{ "a", "b" };
    return names;
}
