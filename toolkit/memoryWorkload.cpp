#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

int crucibleTetprobeMain(int argc, char** argv);

namespace {

constexpr int maxRepeats = 20;

struct HeapState {
    ULONG compatibility = 0;
    DWORD error = ERROR_SUCCESS;
    bool queried = false;
};

HeapState processHeapState() {
    HeapState state;
    state.queried = HeapQueryInformation(GetProcessHeap(), HeapCompatibilityInformation,
                                        &state.compatibility, sizeof(state.compatibility), nullptr) != FALSE;
    if (!state.queried) state.error = GetLastError();
    return state;
}

int usage(int exitCode) {
    std::fprintf(stderr,
                 "usage: memoryWorkload repeat-count in.step [tetprobe args...]\n"
                 "       memoryWorkload --help\n"
                 "  repeat-count: decimal integer 1..20; capped to bound experimental workload.\n"
                 "  Calls unmodified tetprobe in one process, with no hidden warmup.\n"
                 "  Example: memoryWorkload 8 C:\\data\\spindle.step 0.5 --quality 20\n"
                 "  Tetprobe output is unchanged; one workloadTiming JSON line goes to stderr.\n"
                 "  QPC work timing includes every call and flushing its stdout/stderr.\n"
                 "  Stops on the first failed call and returns its exit code.\n"
                 "  Process heap compatibility: 0=NT, 1=lookaside, 2=LFH, -1=query failed.\n"
                 "  noDebugHeapRequested means _NO_DEBUG_HEAP is exactly 1, not proof of heap mode.\n");
    return exitCode;
}

}

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--help") == 0) return usage(0);
    if (argc < 3) return usage(2);

    int repeats = 0;
    for (const char* digit = argv[1]; *digit != '\0'; ++digit) {
        if (*digit < '0' || *digit > '9') {
            std::fprintf(stderr, "memoryWorkload: repeat-count must be a decimal integer in 1..20\n");
            return 2;
        }
        repeats = repeats * 10 + (*digit - '0');
        if (repeats > maxRepeats) {
            std::fprintf(stderr, "memoryWorkload: repeat-count exceeds workload cap of 20\n");
            return 2;
        }
    }
    if (repeats == 0) {
        std::fprintf(stderr, "memoryWorkload: repeat-count must be in 1..20\n");
        return 2;
    }

    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) {
        std::fprintf(stderr, "memoryWorkload: QPC frequency query failed\n");
        return 1;
    }
    char noDebugHeapValue[2] = {};
    SetLastError(ERROR_SUCCESS);
    const DWORD envLength = GetEnvironmentVariableA("_NO_DEBUG_HEAP", noDebugHeapValue,
                                                   sizeof(noDebugHeapValue));
    const bool noDebugHeapEnvPresent = envLength != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
    const bool noDebugHeapRequested = envLength == 1 && noDebugHeapValue[0] == '1';
    const bool debuggerPresent = IsDebuggerPresent() != FALSE;
    const HeapState heapBefore = processHeapState();
    std::array<double, maxRepeats> perCallWorkMs = {};
    std::array<LONGLONG, maxRepeats> callStartQpc = {}, callEndQpc = {};
    LARGE_INTEGER workStart;
    if (!QueryPerformanceCounter(&workStart)) {
        std::fprintf(stderr, "memoryWorkload: initial QPC query failed\n");
        return 1;
    }

    int exitCode = 0;
    int completedRepeats = 0;
    for (int repeatIndex = 0; repeatIndex < repeats; ++repeatIndex) {
        LARGE_INTEGER callStart;
        LARGE_INTEGER callEnd;
        if (!QueryPerformanceCounter(&callStart)) {
            std::fprintf(stderr, "memoryWorkload: per-call QPC start query failed\n");
            return 1;
        }
        exitCode = crucibleTetprobeMain(argc - 1, argv + 1);
        const int stdoutFlush = std::fflush(stdout);
        const int stderrFlush = std::fflush(stderr);
        if (!QueryPerformanceCounter(&callEnd)) {
            std::fprintf(stderr, "memoryWorkload: per-call QPC end query failed\n");
            return 1;
        }
        perCallWorkMs[repeatIndex] = 1000.0 * static_cast<double>(callEnd.QuadPart - callStart.QuadPart)
                                    / static_cast<double>(frequency.QuadPart);
        callStartQpc[repeatIndex] = callStart.QuadPart;
        callEndQpc[repeatIndex] = callEnd.QuadPart;
        ++completedRepeats;
        if (exitCode == 0 && (stdoutFlush != 0 || stderrFlush != 0)) {
            std::fprintf(stderr, "memoryWorkload: tetprobe output flush failed\n");
            exitCode = 1;
        }
        if (exitCode != 0) break;
    }

    LARGE_INTEGER workEnd;
    if (!QueryPerformanceCounter(&workEnd)) {
        std::fprintf(stderr, "memoryWorkload: final QPC query failed\n");
        return 1;
    }
    const double totalWorkMs = 1000.0 * static_cast<double>(workEnd.QuadPart - workStart.QuadPart)
                               / static_cast<double>(frequency.QuadPart);
    const HeapState heapAfter = processHeapState();
    std::array<double, maxRepeats> sortedWorkMs = perCallWorkMs;
    std::sort(sortedWorkMs.begin(), sortedWorkMs.begin() + completedRepeats);
    const int middle = completedRepeats / 2;
    const double medianWorkMs = completedRepeats % 2 != 0 ? sortedWorkMs[middle]
                               : (sortedWorkMs[middle - 1] + sortedWorkMs[middle]) / 2.0;

    std::array<char, 2048> callTimings = {};
    size_t timingLength = 0;
    for (int repeatIndex = 0; repeatIndex < completedRepeats; ++repeatIndex) {
        const int written = std::snprintf(callTimings.data() + timingLength,
                                          callTimings.size() - timingLength, "%s%.6f",
                                          repeatIndex == 0 ? "" : ",", perCallWorkMs[repeatIndex]);
        if (written < 0 || static_cast<size_t>(written) >= callTimings.size() - timingLength) {
            std::fprintf(stderr, "memoryWorkload: timing report exceeds bounded buffer\n");
            return 1;
        }
        timingLength += static_cast<size_t>(written);
    }
    std::array<char, 4096> callBoundaries = {};
    size_t boundaryLength = 0;
    for (int repeatIndex = 0; repeatIndex < completedRepeats; ++repeatIndex) {
        const int written = std::snprintf(callBoundaries.data() + boundaryLength,
            callBoundaries.size() - boundaryLength,
            "%s{\"startQpc\":%lld,\"endQpc\":%lld}", repeatIndex == 0 ? "" : ",",
            callStartQpc[repeatIndex], callEndQpc[repeatIndex]);
        if (written < 0 || static_cast<size_t>(written) >= callBoundaries.size() - boundaryLength) {
            std::fprintf(stderr, "memoryWorkload: QPC boundaries exceed bounded buffer\n");
            return 1;
        }
        boundaryLength += static_cast<size_t>(written);
    }
    const int reportWritten = std::fprintf(stderr,
        "{\"workloadTiming\":{\"repeats\":%d,\"completedRepeats\":%d,\"exitCode\":%d,"
        "\"totalWorkMs\":%.6f,\"minWorkMs\":%.6f,\"medianWorkMs\":%.6f,\"maxWorkMs\":%.6f,"
        "\"perCallWorkMs\":[%s],\"qpcFrequency\":%lld,\"callBoundaries\":[%s],\"noDebugHeapEnvPresent\":%s,\"noDebugHeapRequested\":%s,"
        "\"debuggerPresent\":%s,"
        "\"heapBefore\":{\"compatibility\":%ld,\"querySucceeded\":%s,\"win32Error\":%lu},"
        "\"heapAfter\":{\"compatibility\":%ld,\"querySucceeded\":%s,\"win32Error\":%lu}}}\n",
        repeats, completedRepeats, exitCode, totalWorkMs, sortedWorkMs[0], medianWorkMs,
        sortedWorkMs[completedRepeats - 1], callTimings.data(), frequency.QuadPart, callBoundaries.data(),
        noDebugHeapEnvPresent ? "true" : "false", noDebugHeapRequested ? "true" : "false",
        debuggerPresent ? "true" : "false",
        heapBefore.queried ? static_cast<long>(heapBefore.compatibility) : -1L,
        heapBefore.queried ? "true" : "false", static_cast<unsigned long>(heapBefore.error),
        heapAfter.queried ? static_cast<long>(heapAfter.compatibility) : -1L,
        heapAfter.queried ? "true" : "false", static_cast<unsigned long>(heapAfter.error));
    const int reportFlushed = std::fflush(stderr);
    if (reportWritten < 0 || reportFlushed != 0) return exitCode != 0 ? exitCode : 1;
    return exitCode;
}