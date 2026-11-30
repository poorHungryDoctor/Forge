#include "forgeKey.h"

void indexPast(void* handle, FORGE_PARAMETER_OF(2) const char* name);
void indexItself(void* handle, FORGE_PARAMETER_OF(1) const char* name);
void indexText(void* handle, FORGE_PARAMETER_OF(x) const char* name);
void indexNegative(void* handle, FORGE_PARAMETER_OF(-1) const char* name);
void indexEmpty(void* handle, FORGE_PARAMETER_OF() const char* name);
void indexNotAString(void* handle, FORGE_PARAMETER_OF(0) int name);
void objectVoid(FORGE_OBJECT("objects.json#/properties") const char* name);
void* objectTwice(FORGE_OBJECT("objects.json#/properties") const char* first, FORGE_OBJECT("objects.json#/properties") const char* second);
void* objectEnum(FORGE_OBJECT("sets.json#/mode") const char* name);
void* objectNoHash(FORGE_OBJECT("objects.json") const char* name);
void* objectNotAString(FORGE_OBJECT("objects.json#/properties") int name);
void* objectAndKeys(FORGE_OBJECT("objects.json#/properties") FORGE_KEY("objects.json#/properties") const char* name);

void* objectRedeclared(const char* name);
void* objectRedeclared(FORGE_OBJECT("objects.json#/properties") const char* name);
void* objectRedeclared(FORGE_OBJECT("objects.json#/properties") const char* name);
void* objectConflict(FORGE_OBJECT("objects.json#/properties") const char* name);
void* objectConflict(FORGE_OBJECT("solver.json#/properties") const char* name);
void setRedeclared(void* handle, const char* name);
void setRedeclared(void* handle, FORGE_PARAMETER_OF(0) const char* name);
void setConflict(void* first, void* second, FORGE_PARAMETER_OF(0) const char* name);
void setConflict(void* first, void* second, FORGE_PARAMETER_OF(1) const char* name);

void calls(void)
{
    void* redeclared = objectRedeclared("solver.gmres");
    objectRedeclared("logLevel");
    setRedeclared(redeclared, "restrat");
    objectConflict("logLevel");
    setConflict(redeclared, redeclared, "restrat");
}
