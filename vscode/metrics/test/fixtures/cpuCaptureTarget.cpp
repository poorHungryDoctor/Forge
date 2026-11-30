#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

__declspec(noinline) unsigned long long cpuHotspotWork(unsigned long long value)
{
    for (unsigned int index = 0; index < 20000; ++index)
        value = value * 6364136223846793005ULL + (value >> 17) + index;
    return value;
}

__declspec(noinline) unsigned long long cpuWorkerHotspot(unsigned long long value)
{
    for (unsigned int index = 0; index < 12000; ++index)
        value = value * 2862933555777941757ULL + (value >> 13) + index;
    return value;
}

int wmain(int argc, wchar_t** argv)
{
    if (argc != 6) return 90;
    FILE* log = nullptr;
    if (_wfopen_s(&log, argv[1], L"wb") || !log) return 91;
    wchar_t cwd[32768]{};
    if (!GetCurrentDirectoryW(32768, cwd)) return 92;
    HANDLE token = nullptr;
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return 93;
    const BOOL queried = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
    CloseHandle(token);
    if (!queried) return 94;
    std::fprintf(log, "%lu\n%ls\n", GetCurrentProcessId(), cwd);
    for (int index = 2; index < argc; ++index) std::fprintf(log, "%ls\n", argv[index]);
    std::fprintf(log, "elevated=%lu\n", elevation.TokenIsElevated);
    std::fclose(log);
    const auto started = GetTickCount64();
    const auto stop = std::wstring(argv[1]) + L".stop";
    std::atomic<bool> stopping{ false };
    std::thread worker([&] {
        volatile unsigned long long workerResult = 1;
        while (!stopping.load(std::memory_order_relaxed))
            workerResult = cpuWorkerHotspot(workerResult);
    });
    volatile unsigned long long result = 1;
    while (GetTickCount64() - started < std::wcstoul(argv[5], nullptr, 10) &&
           GetFileAttributesW(stop.c_str()) == INVALID_FILE_ATTRIBUTES)
        result = cpuHotspotWork(result);
    stopping.store(true, std::memory_order_relaxed);
    worker.join();
    if (_wfopen_s(&log, argv[1], L"ab") || !log) return 95;
    std::fprintf(log, "END\n");
    std::fclose(log);
    return elevation.TokenIsElevated ? 96 : 0;
}
