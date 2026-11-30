// A DLL named like an API set, built only for the import library that gives main.dll an import from
// that name; the DLL itself is not kept.
int apiSetFunction(void)
{
    return 5;
}
