#include "forgeKey.h"

void freeFunction(FORGE_CLASS_KEY const char* key);
struct Errors {
    Errors(FORGE_CLASS_KEY const char* key);
    static void fixed(FORGE_CLASS_KEY const char* key);
    void misplaced(FORGE_KEY_SET("sets.json#/mode") const char* key);
    void both(FORGE_CLASS_KEY FORGE_KEY("sets.json#/mode") const char* key);
    void set(FORGE_CLASS_KEY const char* key);
};
struct FORGE_KEY("sets.json#/mode") OnClass {};
struct FORGE_KEY_SET("sets.json#/mode") FORGE_KEY_SET("sets.json#/a") Twice : Errors {};
struct FORGE_KEY_SET("sets.json#/nothing") Broken : Errors {};
struct FORGE_KEY_SET("sets.json#/mode") Fine : Errors {};
struct FORGE_KEY_SET("sets.json#/nothing") Declared;
struct Declared : Errors {};

void calls(Twice& twice, Broken& broken, Fine& fine, Declared& declared)
{
    twice.set("fast");
    broken.set("fast");
    fine.set("fast");
    declared.set("fast");
}
