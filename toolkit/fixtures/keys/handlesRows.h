// Objects and handles, compiled as C and as C++ (keys design, "Tests, written first").
#include "objectsApi.h"

typedef struct Holder {
    void* member;
} Holder;

static void* globalHandle;

static void objectRule(void)
{
    objectCreate("solver");
    objectCreate("solver.gmres");
    objectCreate("solver.linear");
    objectCreate("solver.free");
    objectCreate("solver.wide");
    objectCreate("solver.far");
    objectCreate("solver.tolerance");
    objectCreate("solver.nothing");
    objectCreate("logLevel");
    objectCreate("solver.flag");
    objectCreate("solver.mixed");
}

static void parametersOfTheHandlesObject(int flag)
{
    void* gmres = objectCreate("solver.gmres");
    objectSet(gmres, "restart", 30);
    objectSet(gmres, "tolerance", 1);
    objectSet(gmres, "logLevel", 1);
    objectSet(gmres, "solver", 1);
    objectSet(gmres, "basis", 1);
    objectSet(gmres, "restrat", 1);
    objectSet(gmres, "basis.size", 1);
    objectSet(objectCreate("solver"), "tolerance", 1);
    objectSet(objectCreate("solver"), "restart", 1);
    objectSet(objectCreate("solver.linear"), "restart", 1);
    objectSet(objectCreate("solver.free"), "anything", 1);
    objectSet(objectCreate("solver.wide"), "size", 1);
    void* mesh = objectCreate("mesh");
    objectSet(flag ? gmres : mesh, "restart", 1);
    objectSet(flag ? gmres : mesh, "cells", 1);
    objectSet(gmres, flag ? "restart" : "restrat", 1);
}

static void handlesThatAreNotTraced(int flag, void* parameter, const char* runtime, Holder* holder)
{
    objectSet(parameter, "restart", 1);
    objectSet(globalHandle, "restart", 1);
    objectSet(holder->member, "restart", 1);
    objectSet(plainCreate("solver.gmres"), "restart", 1);
    objectSet(0, "restart", 1);

    void* later = objectCreate("solver.gmres");
    objectSet(later, "restart", 1);
    later = objectCreate("mesh");

    void* taken = objectCreate("solver.gmres");
    void** pointer = &taken;
    objectSet(taken, "restart", 1);

    void* dynamic = objectCreate(runtime);
    objectSet(dynamic, "restart", 1);

    void* invalid = objectCreate("solver.nothing");
    objectSet(invalid, "restart", 1);

    void* ambiguous = objectCreate("solver.mixed");
    objectSet(ambiguous, "level", 1);

    void* uninitialised;
    objectSet(uninitialised, "restart", 1);

    void* gmres = objectCreate("solver.gmres");
    objectSet(gmres, runtime, 1);
    objectSet(flag ? gmres : parameter, "restart", 1);

    void* const fixed = objectCreate("solver.gmres");
    void* const* fixedPointer = &fixed;
    objectSet(fixed, "restrat", 1);
}

static void aHandleThatIsWrittenIsNotTraced(void)
{
    int assigned = idCreate("solver.gmres");
    idSet(assigned, "restart");
    assigned = 0;

    int added = idCreate("solver.gmres");
    added += 1;
    idSet(added, "restart");

    int incremented = idCreate("solver.gmres");
    incremented++;
    idSet(incremented, "restart");

    int decremented = idCreate("solver.gmres");
    --decremented;
    idSet(decremented, "restart");

    int copied = idCreate("solver.gmres");
    int alias = copied;
    idSet(alias, "restrat");
    idSet(copied, "restrat");
}

static void anotherSchemaAndAnotherArgument(void)
{
    void* linear = solverCreate("solver.linear");
    void* tolerance = solverCreate("solver.tol");
    solverCreate("solver.method");
    solverSet(linear, tolerance, "absolute");
    solverSet(linear, tolerance, "relative");
    solverSet(linear, tolerance, "maxIterations");
    solverSet(tolerance, linear, "maxIterations");
    solverSet(tolerance, linear, "absolute");

    lernaCreate("command.publish");
    lernaCreate("version");
    void* publish = lernaCreate("command.publish");
    lernaSet(publish, "message");
    lernaSet(publish, "mesage");
    lernaSet(publish, "ignoreChanges");
}
