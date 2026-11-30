#include "modes.h"

void (*stored)(int, const char*) = setMode;

void ruleLost(void)
{
    void (*local)(int, const char*) = &setMode;
    local(0, "typo");
    setMode(0, "typo");
    (setMode)(0, "typo");
}
