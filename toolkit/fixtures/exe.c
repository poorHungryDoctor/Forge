// The GNU executables: gcc builds this position-independent by default and as ET_EXEC with -no-pie,
// the two shapes `forge inspect` must tell apart.
#include <stdio.h>

int main(void)
{
    puts("fixture");
    return 0;
}
