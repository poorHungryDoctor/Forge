// libfixture.so: default, weak and protected definitions and a variable, all versioned by
// fixture.map; a hidden function, which the linker keeps out of the dynamic symbols entirely; and a
// versioned call into libdep.so.
int depFunction(int x);

__attribute__((weak)) int weakExport(void)
{
    return 1;
}

__attribute__((visibility("hidden"))) int hiddenFunction(void)
{
    return 2;
}

__attribute__((visibility("protected"))) int protectedExport(void)
{
    return 3;
}

int dataExport = 42;

int namedExport(int x)
{
    return depFunction(x) + hiddenFunction() + weakExport();
}
