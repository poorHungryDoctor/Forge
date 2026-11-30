#include "relativeHeader.h"

#ifndef CL_DEFINE
#error the cl-style flag /DCL_DEFINE was not read
#endif

int useClStyle()
{
    return relativeValue();
}
