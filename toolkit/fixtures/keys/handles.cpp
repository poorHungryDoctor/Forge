#include "handlesRows.h"

#include <string>

void objectSetByReference(void*& handle);
void objectSetByConstReference(void* const& handle);
template <class T>
void objectSetByCall(T& handle);
void objectSetDefault(void* handle, FORGE_PARAMETER_OF(0) const char* name = "restrat");

static void cppHandles()
{
    void* reference = objectCreate("solver.gmres");
    objectSetByReference(reference);
    objectSet(reference, "restart", 1);

    void* constReference = objectCreate("solver.gmres");
    objectSetByConstReference(constReference);
    objectSet(constReference, "restrat", 1);

    void* viaTemplate = objectCreate("solver.gmres");
    objectSetByCall(viaTemplate);
    objectSet(viaTemplate, "restart", 1);

    void* bound = objectCreate("solver.gmres");
    void*& alias = bound;
    objectSet(bound, "restart", 1);

    static void* kept = objectCreate("solver.gmres");
    objectSet(kept, "restart", 1);

    auto deduced = objectCreate("solver.gmres");
    objectSet(deduced, "restrat", 1);

    std::string name = "solver.gmres";
    void* fromString = objectCreate(name.c_str());
    objectSet(fromString, "restrat", 1);
}
