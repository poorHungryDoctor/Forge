#include "forgeKey.h"

#define OTHER_TOOL __attribute__((annotate("someone.else")))

void early(int unused, const char* key);
void late(int unused, const char* key);
void other(OTHER_TOOL FORGE_KEY("sets.json#/mode") const char* key);
void otherAfter(FORGE_KEY("sets.json#/mode") OTHER_TOOL const char* key);
void redeclared(int unused, FORGE_KEY("sets.json#/mode") const char* key);
void redeclared(int unused, const char* key);

void callsBefore(void)
{
    early(0, "typo");
    late(0, "typo");
    other("typo");
    otherAfter("typo");
    redeclared(0, "typo");
    early(0, "fast");
}

void early(int unused, FORGE_KEY("sets.json#/mode") const char* key)
{
}

void late(int unused, const char* key);
void late(int unused, FORGE_KEY("sets.json#/mode") const char* key);

void callsAfter(void)
{
    early(0, "typo");
    late(0, "typo");
}
