// The call table's rows, compiled as C and as C++ (keys design, "Tests, written first").
#include "callTable.h"

#define KEY "solver.tol"
#define BAD_KEY "solvr.tol"
#define SET_BAD(config) configSet(config, "solvr.method", 1)

static const char* const named = "solver.method";
static const char* const badNamed = "solver.metod";
static const char* const chained = named;

static void callTable(Config* config, const char* runtime)
{
    const char* notConst = "solver.tol";
    notConst = "oops";
    configSet(config, "solver.tol", 1);
    configSet(config, "solvr.tol", 1);
    configSet(config, "solver", 1);
    configSet(config, KEY, 1);
    configSet(config, BAD_KEY, 1);
    SET_BAD(config);
    configSet(config, named, 1);
    configSet(config, badNamed, 1);
    configSet(config, chained, 1);
    configSet(config, notConst, 1);
    configSet(config, runtime, 1);
}
