#include "forgeKey.h"

void missingFile(FORGE_KEY("absent.json#/a") const char* key);

void calls(void)
{
    missingFile("typo");
}
