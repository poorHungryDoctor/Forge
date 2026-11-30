#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

int wmain(int argc, wchar_t** argv)
{
    if (argc != 7) return 90;
    FILE* log = nullptr;
    if (_wfopen_s(&log, argv[1], L"wb") != 0 || !log) return 91;
    wchar_t cwd[32768]{};
    if (!GetCurrentDirectoryW(32768, cwd)) return 92;
    std::fprintf(log, "%lu\n%ls\n", GetCurrentProcessId(), cwd);
    for (int index = 2; index < argc; ++index) std::fprintf(log, "%ls\n", argv[index]);
    std::fclose(log);
    const auto duration = std::wcstoul(argv[5], nullptr, 10);
    const auto start = GetTickCount64();
    while (GetTickCount64() - start < duration)
    {
        void* allocation = HeapAlloc(GetProcessHeap(), 0, 8192);
        if (!allocation) return 93;
        *static_cast<volatile unsigned char*>(allocation) = 42;
        Sleep(1);
        HeapFree(GetProcessHeap(), 0, allocation);
    }
    return static_cast<int>(std::wcstol(argv[6], nullptr, 10));
}