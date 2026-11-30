#include "forgeKey.h"

#include <string>
#include <string_view>

void modeString(FORGE_KEY("sets.json#/mode") const std::string& mode);
void modeView(FORGE_KEY("sets.json#/mode") std::string_view mode);
