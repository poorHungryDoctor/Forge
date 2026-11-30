#include "forgeKey.h"

struct Base {
    virtual void both(FORGE_KEY("sets.json#/base") const char* key);
    virtual void derivedOnly(const char* key);
    virtual void unannotated(const char* key);
};

struct Derived : Base {
    void both(const char* key) override;
    void derivedOnly(FORGE_KEY("sets.json#/derived") const char* key) override;
    void unannotated(const char* key) override;
};

struct Third : Derived {
    void derivedOnly(const char* key) override;
};

void overrides(Base* base, Derived& derived, Third& third)
{
    base->both("typo");
    derived.both("baseKey");
    base->derivedOnly("typo");
    derived.derivedOnly("derivedKey");
    third.derivedOnly("typo");
    base->unannotated("typo");
}
