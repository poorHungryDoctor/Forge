// main.dll: exports a function by name, a function by ordinal only and a variable; imports from dep.dll
// by name and by ordinal, from an API set name, and from lazy.dll through a delay-load import.
int depFunction(int x);
int depOrdinal(void);
int apiSetFunction(void);
int lazyFunction(void);

int dataExport = 42;

int namedExport(int x)
{
    return depFunction(x) + depOrdinal() + apiSetFunction() + lazyFunction();
}

int ordinalExport(void)
{
    return 7;
}

// The helper the Windows SDK's `delayimp.lib` would give a delay-load import, which `lld-link` needs to
// link one without that library; the fixture is never loaded, so the helper only has to exist.
void* __delayLoadHelper2(void* descriptor, void** slot)
{
    (void)descriptor;
    (void)slot;
    return 0;
}
