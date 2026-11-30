#include "forgeKey.h"

struct Cfg {
    int operator()(FORGE_KEY("sets.json#/a") const char* a, FORGE_KEY("sets.json#/b") const char* b) const;
    int operator[](FORGE_KEY("sets.json#/a") const char* a) const;
    void method(int n, FORGE_KEY("sets.json#/b") const char* b, ...);
};

int freeFn(FORGE_KEY("sets.json#/a") const char* a, FORGE_KEY("sets.json#/b") const char* b);
int operator+(const Cfg&, FORGE_KEY("sets.json#/plus") const char* r);

void operators(Cfg& c)
{
    c("inA", "inB");
    c("typoA", "inB");
    c("inA", "typoB");
    c["inA"];
    c["inB"];
    freeFn("inA", "typoB");
    c + "plusKey";
    c + "inA";
    c.method(1, "inB", 2);
    c.method(1, "typo", 2);
}
