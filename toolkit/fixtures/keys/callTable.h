#include "forgeKey.h"

typedef struct Config Config;
void configSet(Config* config, FORGE_KEY("solver.json#/properties") const char* key, double value);
