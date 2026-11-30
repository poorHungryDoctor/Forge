// dep.dll: depFunction, exported by name, and depOrdinal, exported by ordinal only.
int depFunction(int x)
{
    return x + 1;
}

int depOrdinal(void)
{
    return 5;
}
