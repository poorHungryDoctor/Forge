// The position-independent executable's entry point; it calls into libdep.so so the executable has a
// needed library and a versioned import of its own. Nothing runs it.
int depFunction(int x);

void entry(void)
{
    depFunction(1);
    for (;;)
    {
    }
}
