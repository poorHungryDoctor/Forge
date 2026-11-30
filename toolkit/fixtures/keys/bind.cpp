#include "forgeKey.h"

#include <functional>
#include <memory>
#include <vector>

struct Cfg {
    Cfg(int, FORGE_KEY("sets.json#/ctor") const char* mode);
    void set(FORGE_KEY("sets.json#/a") const char* key);
};

void indirect(Cfg& c)
{
    auto bound = std::bind(&Cfg::set, &c, "typo");
    void (Cfg::*member)(const char*) = &Cfg::set;
    (c.*member)("typo");
    auto owned = std::make_unique<Cfg>(1, "typo");
    std::vector<Cfg> list;
    list.emplace_back(1, "typo");
    c.set("typo");
}
