#include "forgeKey.h"

struct Solver {
    void set(FORGE_KEY("solver.json#/properties/solver/properties") const char* key, double value);
    void set(int index, double value);
};

struct Mesh {
    void set(FORGE_KEY("solver.json#/properties/mesh/properties") const char* key, double value);
};

void methods(Solver& solver, Mesh* mesh)
{
    solver.set("tol", 1);
    solver.set("cells", 1);
    mesh->set("cells", 1);
    mesh->set("tol", 1);
    auto& alias = solver;
    alias.set("method", 1);
    alias.set("cells", 1);
    solver.set(2, 1.0);
}
