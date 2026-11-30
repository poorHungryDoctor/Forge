// The one helper every line-split fixture calls: forge.h's trim, declared and not defined, so each
// fixture compiles to IR alone and a call to it keeps the same linkage name in every unit.
#pragma once
#include <string_view>

std::string_view trim(std::string_view text);
