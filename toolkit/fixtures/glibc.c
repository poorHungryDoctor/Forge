// libglibcFixture.so: built by gcc against a real glibc, so its version requirements are real ones
// (memcpy and printf come from different glibc versions).
#include <stdio.h>
#include <string.h>

int glibcFixture(char* destination, const char* source, unsigned long n)
{
    memcpy(destination, source, n);
    return printf("%s\n", destination);
}
