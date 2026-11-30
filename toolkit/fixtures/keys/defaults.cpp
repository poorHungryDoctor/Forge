#include "forgeKey.h"

struct Cfg {
    void withDefault(int a, FORGE_KEY("sets.json#/mode") const char* key = "typoDefault");
    void validDefault(FORGE_KEY("sets.json#/mode") const char* key = "fast");
};

void later(FORGE_KEY("sets.json#/mode") const char* key = "typo");
void split(int a, const char* key = "typoSplit");
void split(int a, FORGE_KEY("sets.json#/mode") const char* key);

void defaults(Cfg& c)
{
    c.withDefault(1);
    c.withDefault(1, "explicit");
    c.validDefault();
    later();
    later();
    split(1);
}
