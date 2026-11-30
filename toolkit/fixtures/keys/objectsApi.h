// Functions that create objects by name and set their parameters by name (keys design, "Objects and
// handles"), one per schema source and handle type.
#include "forgeKey.h"

// objects.json: hand-written, an object by "type" or by "properties", one through a local $ref.
void* objectCreate(FORGE_OBJECT("objects.json#/properties") const char* name);
void objectSet(void* object, FORGE_PARAMETER_OF(0) const char* name, double value);

// An integer handle, which the operators of C can write.
int idCreate(FORGE_OBJECT("objects.json#/properties") const char* name);
void idSet(int id, FORGE_PARAMETER_OF(0) const char* name);

// solver.json: hand-written, an object reached through $ref to $defs; the handle is argument 1, and
// argument 0 is another handle, so the wrong argument gives another object.
void* solverCreate(FORGE_OBJECT("solver.json#/properties") const char* name);
void solverSet(void* other, void* handle, FORGE_PARAMETER_OF(1) const char* name);

// lerna.json: from SchemaStore, objects by "type".
void* lernaCreate(FORGE_OBJECT("lerna.json#/properties") const char* name);
void lernaSet(void* handle, FORGE_PARAMETER_OF(0) const char* name);

// No object rule: its result is no handle.
void* plainCreate(const char* name);
