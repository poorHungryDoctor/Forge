#include "forgeKey.h"

struct Cfg {
    Cfg(int, FORGE_KEY("sets.json#/ctor") const char* mode);
    template <class T>
    void member(FORGE_KEY("sets.json#/a") const char* key, T value);
    static void fixed(FORGE_KEY("sets.json#/b") const char* key);
};

template <class T>
void place(FORGE_KEY("sets.json#/a") const char* key, T value);
template <class T>
struct Box {
    void put(FORGE_KEY("sets.json#/b") const char* key, T value);
};

void concrete(Cfg& c)
{
    Cfg paren(1, "typo");
    Cfg brace{ 1, "ctorKey" };
    Cfg* heap = new Cfg(1, "typo2");
    c.member("inA", 3);
    c.member("typo", 3);
    place("inA", 1);
    place("typo", 1);
    Box<int> box;
    box.put("inB", 1);
    box.put("typo", 1);
    Cfg::fixed("typo");
    delete heap;
}

template <class T>
void dependent(Cfg& c, T value)
{
    c.member("typoDependent", value);
    place("typoDependent", value);
    Box<T> box;
    box.put("typoDependent", value);
    c.member("typoPlain", 1);
}

template <class T>
void neverInstantiated(Cfg& c)
{
    c.member("typoNever", 1);
}

void instantiate(Cfg& c)
{
    dependent(c, 1);
}
