#include "forgeKey.h"

struct Configurable {
    void set(FORGE_CLASS_KEY const char* key, double value);
    template <class T>
    void put(FORGE_CLASS_KEY const char* key, T value);
    void operator()(FORGE_CLASS_KEY const char* key, double value);
    void reset(FORGE_CLASS_KEY const char* key = "method");
    void untagged() { set("method", 1); }
};

struct FORGE_KEY_SET("solver.json#/properties/solver/properties") Solver : Configurable {
    void own();
};
struct FORGE_KEY_SET("solver.json#/properties/mesh/properties") Mesh : Configurable {
    int initialised = (set("method", 1), 0);
};
struct Gmres : Solver {};
class FORGE_KEY_SET("sets.json#/mode") Fast : public Solver
{
};

struct FORGE_KEY_SET("solver.json#/properties/solver/properties") SolverTag {};
struct FORGE_KEY_SET("solver.json#/properties/mesh/properties") MeshTag {};
struct FORGE_KEY_SET("solver.json#/properties/solver/properties") AlsoSolverTag {};
struct Both : Configurable, SolverTag, MeshTag {};
struct Same : Configurable, SolverTag, AlsoSolverTag {};

template <class T>
struct Scalar : Solver {
    void inside() { set("cells", 1); }
};
template <class B>
struct Mixin : Configurable, B {
    void inside() { set("method", 1); }
};

void Solver::own()
{
    set("method", 1);
    set("cells", 1);
    this->set("cells", 1);
    auto inner = [this] { set("cells", 1); };
    inner();
}

void calls(Solver& solver, Mesh* mesh, Gmres gmres, Fast& fast, Both& both, Same& same, Configurable& base, Scalar<double>& scalar,
           Mixin<MeshTag>& mixin)
{
    solver.set("method", 1);
    solver.set("cells", 1);
    mesh->set("cells", 1);
    mesh->set("method", 1);
    gmres.set("cells", 1);
    fast.set("fast", 1);
    fast.set("method", 1);
    both.set("method", 1);
    same.set("cells", 1);
    base.set("method", 1);
    (&solver)->set("cells", 1);
    solver.put("cells", 1);
    solver("cells", 1);
    solver.reset();
    scalar.set("cells", 1);
    mixin.set("method", 1);
}
