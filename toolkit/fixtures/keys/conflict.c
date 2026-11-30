#include "forgeKey.h"

#include <wchar.h>

void twice(int unused, FORGE_KEY("sets.json#/a") const char* key);
void twice(int unused, FORGE_KEY("sets.json#/b") const char* key);
void sameParameter(FORGE_KEY("sets.json#/a") FORGE_KEY("sets.json#/b") const char* key);
void agreeing(FORGE_KEY("sets.json#/a") const char* key);
void agreeing(FORGE_KEY("sets.json#/a") const char* key);
void notAString(FORGE_KEY("sets.json#/a") int number);
void wide(FORGE_KEY("sets.json#/a") const wchar_t* text);
void pointers(FORGE_KEY("sets.json#/a") const char** list);
void noPointer(FORGE_KEY("sets.json") const char* key);
void notAnArray(FORGE_KEY("sets.json#/a/0") const char* key);

void calls(void)
{
    twice(0, "inA");
    twice(0, "inB");
    sameParameter("typo");
    agreeing("typo");
}
