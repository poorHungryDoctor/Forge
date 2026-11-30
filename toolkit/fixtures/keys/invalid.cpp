#include "forgeKey.h"

#include <string>
#include <vector>

struct Base {
    virtual void clash(FORGE_KEY("sets.json#/a") const char* key);
};

struct Derived : Base {
    void clash(FORGE_KEY("sets.json#/b") const char* key) override;
};

using Name = const char*;
void accepted(FORGE_KEY("sets.json#/a") char* const first, FORGE_KEY("sets.json#/a") const std::string& second,
              FORGE_KEY("sets.json#/a") std::string&& third, FORGE_KEY("sets.json#/a") Name fourth);
void wideString(FORGE_KEY("sets.json#/a") const std::wstring& text);
void list(FORGE_KEY("sets.json#/a") const std::vector<std::string>& names);

void calls(Base& base)
{
    base.clash("typo");
}
