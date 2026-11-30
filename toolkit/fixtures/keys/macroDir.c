#include "macros/scope.h"

void setScoped(int unused, MODE_KEY const char* key);

void scoped(void)
{
    setScoped(0, "fast");
    setScoped(0, "decoy");
}
