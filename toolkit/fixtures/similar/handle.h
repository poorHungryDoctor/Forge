// What the two Handle fixtures need of <windows.h>, without it, so they compile on any platform: an
// opaque handle type, the invalid value Windows uses, and the calls the fixtures make.
#pragma once

using HANDLE = void*;
inline HANDLE const INVALID_HANDLE_VALUE = reinterpret_cast<HANDLE>(-1);
void CloseHandle(HANDLE handle);
HANDLE openThing(const char* path);
