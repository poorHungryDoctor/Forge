#include "forgeKey.h"

struct Api {
    virtual void* create(FORGE_OBJECT("objects.json#/properties") const char* name);
    virtual void set(void* handle, const char* name);
    virtual void* second(const char* name);
    virtual void* both(FORGE_OBJECT("objects.json#/properties") const char* first, const char* second);
};

struct Derived : Api {
    void* create(const char* name) override;
    void set(void* handle, FORGE_PARAMETER_OF(0) const char* name) override;
    void* second(FORGE_OBJECT("objects.json#/properties") const char* name) override;
    void* both(const char* first, FORGE_OBJECT("objects.json#/properties") const char* second) override;
};

struct Operators {
    void* operator()(FORGE_OBJECT("objects.json#/properties") const char* name);
    void operator()(void* handle, FORGE_PARAMETER_OF(0) const char* name, int value);
    static void* named(FORGE_OBJECT("objects.json#/properties") const char* name);
};

void methods(Api* base, Derived& derived, Operators& op)
{
    void* gmres = base->create("solver.gmres");
    derived.set(gmres, "restart");
    derived.set(gmres, "restrat");
    base->set(gmres, "restrat");
    void* viaDerived = derived.create("logLevel");
    void* viaSecond = base->second("solver");
    base->set(viaSecond, "tolerance");
    derived.set(viaSecond, "restart");

    void* called = op("solver.gmres");
    op(called, "restart", 1);
    op(called, "restrat", 1);
    op("logLevel");
    void* fixed = Operators::named("solver.gmres");
    op(fixed, "restrat", 1);
}
