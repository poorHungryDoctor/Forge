#include "modes.h"

const char* const viaPointer = "fast";
const char viaArray[] = "slow";
static const char staticArray[] = "fast";
extern const char* const definedElsewhere;
const char* const conditionalConst = 1 ? "fast" : "typo";
const char* nonConstPointer = "fast";
const char* const array[] = { "fast", "typo" };
struct Holder {
    const char* key;
};
const struct Holder holder = { "typo" };
#define PASTED_NAME(prefix) prefix##Pointer
#define STRINGIFIED(x) #x
#define PASTED(x) "fa" #x

void fold(int condition, const char* parameter)
{
    const char* const fromExtern = definedElsewhere;
    const char* const fromConst = viaPointer;
    setMode(0, viaPointer);
    setMode(0, viaArray);
    setMode(0, staticArray);
    setMode(0, definedElsewhere);
    setMode(0, fromExtern);
    setMode(0, fromConst);
    setMode(0, conditionalConst);
    setMode(0, condition ? "fast" : "typo");
    setMode(0, condition ? "typo1" : "typo2");
    setMode(0, nonConstPointer);
    setMode(0, PASTED_NAME(via));
    setMode(0, STRINGIFIED(typo));
    setMode(0, PASTED(st));
    setMode(0, "fast" + 1);
    setMode(0, &"fast"[1]);
    setMode(0, (const char*)"typo");
    setMode(0, (const char*)L"fast");
    setMode(0, u8"typo");
    setMode(0, "fa\0st");
    setMode(0, array[1]);
    setMode(0, holder.key);
    setMode(0, parameter);
    {
        static const char* const staticLocal = "fast";
        const char* const local = "typo";
        const char* const fromParameter = parameter;
        setMode(0, staticLocal);
        setMode(0, local);
        setMode(0, fromParameter);
    }
}
