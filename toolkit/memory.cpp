#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <dbghelp.h>
#include <psapi.h>
#include <process.h>
#include <tdh.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>
#include <future>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
struct HeapEvent
{
    std::uint64_t timestamp = 0;
    DWORD pid = 0;
    DWORD tid = 0;
    unsigned int opcode = 0;
    std::uint64_t heap = 0;
    std::uint64_t address = 0;
    std::uint64_t oldAddress = 0;
    std::uint64_t size = 0;
    std::uint64_t oldSize = 0;
    std::vector<std::uint64_t> stack;
    std::vector<std::uint64_t> groupStack;
};

using StackKey = std::tuple<std::uint64_t, DWORD, DWORD>;
using StackMap = std::map<StackKey, std::vector<std::uint64_t>>;

std::pair<StackKey, std::vector<std::uint64_t>> decodeStack(const void* data, std::size_t length,
                                                         unsigned int width, unsigned int version);

HeapEvent decodeHeap(const void* data, std::size_t length, unsigned int width,
                     unsigned int version, unsigned int opcode);
unsigned int pointerWidth(USHORT flags);
void correlateStacks(std::vector<HeapEvent>& events, const StackMap& stacks);
const HeapEvent* findOperation(const std::vector<HeapEvent>& events, unsigned int opcode, std::uint64_t address,
                              std::uint64_t size, DWORD tid, std::uint64_t lower, std::uint64_t upper,
                              std::uint64_t heap = 0);

struct LifetimeTracker
{
    struct Allocation
    {
        std::uint64_t size;
        DWORD tid;
    };
    std::map<std::pair<std::uint64_t, std::uint64_t>, Allocation> live;
    std::map<std::uint64_t, bool> createdHeaps;
    std::uint64_t bytes = 0;
    std::uint64_t peak = 0;
    unsigned int allocations = 0;
    unsigned int reallocations = 0;
    unsigned int frees = 0;
    unsigned int crossThreadFrees = 0;
    void apply(const HeapEvent& event);
};

bool completeCapture(std::size_t events, bool operations, bool stacks, bool gates,
                     ULONG eventsLost, ULONG buffersLost, bool malformed)
{
    return events != 0 && operations && stacks && gates && eventsLost == 0 &&
           buffersLost == 0 && !malformed;
}

HeapEvent testEvent(unsigned int opcode, std::uint64_t address, std::uint64_t size,
                    std::uint64_t oldAddress = 0, std::uint64_t oldSize = 0, DWORD tid = 11,
                    std::uint64_t heap = 1)
{
    HeapEvent event;
    event.opcode = opcode;
    event.heap = heap;
    event.address = address;
    event.size = size;
    event.oldAddress = oldAddress;
    event.oldSize = oldSize;
    event.tid = tid;
    return event;
}

std::wstring commandArgument(const std::wstring& argument)
{
    return quoteWindowsArg(argument);
}

bool heapMetadata(unsigned int opcode)
{
    return opcode == 32 || opcode == 37 || opcode == 42 || opcode == 43 || opcode == 44 ||
           (opcode >= 47 && opcode <= 50) || opcode == 53 || opcode == 56;
}

DWORD durationArgument(const wchar_t* text, DWORD minimum, DWORD maximum)
{
    if (!text || !*text) throw std::runtime_error("duration must be a decimal integer in the supported range");
    DWORD value = 0;
    for (const wchar_t* digit = text; *digit; ++digit)
    {
        if (*digit < L'0' || *digit > L'9' || value > maximum / 10 ||
            (value == maximum / 10 && static_cast<DWORD>(*digit - L'0') > maximum % 10))
            throw std::runtime_error("duration must be a decimal integer in the supported range");
        value = value * 10 + static_cast<DWORD>(*digit - L'0');
    }
    if (value < minimum) throw std::runtime_error("duration is below the supported range");
    return value;
}

struct ExperimentOptions
{
    DWORD interval = 50, timeout = 60000, duration = 0;
    int executableIndex = 0;
    bool window = false, cancelStdin = false;
};

ExperimentOptions experimentOptions(int argc, const wchar_t* const* argv)
{
    if (argc < 5 || !*argv[2] || std::wcscmp(argv[2], L"--") == 0)
        throw std::runtime_error("monitor/window requires output [options] -- absolute-local-exe [arguments...]");
    ExperimentOptions options;
    options.window = std::wcscmp(argv[1], L"--window") == 0;
    bool intervalSeen = false, timeoutSeen = false, durationSeen = false;
    int index = 3;
    for (; index < argc && std::wcscmp(argv[index], L"--") != 0; ++index)
    {
        const std::wstring name = argv[index];
        if (name == L"--cancel-stdin")
        {
            if (options.cancelStdin) throw std::runtime_error("repeated --cancel-stdin switch");
            options.cancelStdin = true;
            continue;
        }
        bool* seen = nullptr;
        DWORD* value = nullptr;
        DWORD minimum = 0, maximum = 0;
        if (name == L"--interval-ms") { seen = &intervalSeen; value = &options.interval; minimum = 10; maximum = 10000; }
        else if (name == L"--timeout-ms" && !options.window) { seen = &timeoutSeen; value = &options.timeout; minimum = 100; maximum = 3600000; }
        else if (name == L"--duration-ms" && options.window) { seen = &durationSeen; value = &options.duration; minimum = 10; maximum = 1000; }
        if (!seen || *seen) throw std::runtime_error("unknown or repeated monitor/window switch");
        *seen = true;
        if (++index >= argc) throw std::runtime_error("monitor/window switch requires a decimal millisecond value");
        *value = durationArgument(argv[index], minimum, maximum);
    }
    if (index + 1 >= argc || (options.window && !durationSeen))
        throw std::runtime_error("monitor/window requires -- and a target; window requires --duration-ms 10..1000");
    options.executableIndex = index + 1;
    return options;
}

bool experimentArgumentsSelfTest()
{
    const wchar_t* monitor[]{L"probe", L"--monitor", L"out", L"--interval-ms", L"10000", L"--timeout-ms", L"3600000", L"--", L"exe", L"--duration-ms"};
    const auto parsed = experimentOptions(static_cast<int>(std::size(monitor)), monitor);
    if (parsed.interval != 10000 || parsed.timeout != 3600000 || parsed.window || parsed.executableIndex != 8) return false;
    const wchar_t* window[]{L"probe", L"--window", L"out", L"--duration-ms", L"10", L"--interval-ms", L"10", L"--", L"exe"};
    const auto detail = experimentOptions(static_cast<int>(std::size(window)), window);
    if (!detail.window || detail.duration != 10 || detail.interval != 10 || detail.timeout != 60000) return false;
    auto rejected = [](const auto& arguments) {
        try { experimentOptions(static_cast<int>(std::size(arguments)), arguments); }
        catch (const std::exception&) { return true; }
        return false;
    };
    const wchar_t* repeat[]{L"p", L"--monitor", L"out", L"--interval-ms", L"10", L"--interval-ms", L"10", L"--", L"exe"};
    const wchar_t* missing[]{L"p", L"--window", L"out", L"--", L"exe"};
    const wchar_t* unknown[]{L"p", L"--window", L"out", L"--after-ms", L"10", L"--", L"exe"};
    const wchar_t* timeout[]{L"p", L"--window", L"out", L"--timeout-ms", L"100", L"--", L"exe"};
    const wchar_t* negative[]{L"p", L"--monitor", L"out", L"--interval-ms", L"-10", L"--", L"exe"};
    const wchar_t* overflow[]{L"p", L"--monitor", L"out", L"--timeout-ms", L"429496729600", L"--", L"exe"};
    const wchar_t* separator[]{L"p", L"--monitor", L"out", L"--interval-ms", L"50", L"exe"};
    const wchar_t* noTarget[]{L"p", L"--monitor", L"out", L"--interval-ms", L"50", L"--"};
    const wchar_t* noValue[]{L"p", L"--window", L"out", L"--duration-ms", L"--", L"exe"};
    const wchar_t* tooLong[]{L"p", L"--window", L"out", L"--duration-ms", L"1001", L"--", L"exe"};
    return rejected(repeat) && rejected(missing) && rejected(unknown) && rejected(timeout) &&
        rejected(negative) && rejected(overflow) && rejected(separator) && rejected(noTarget) && rejected(noValue) && rejected(tooLong) &&
        durationArgument(L"1000", 10, 1000) == 1000 && durationArgument(L"100", 100, 3600000) == 100;
}

bool cancellationArgumentsSelfTest()
{
    const wchar_t* monitor[]{L"p", L"--monitor", L"out", L"--cancel-stdin", L"--", L"exe"};
    const wchar_t* window[]{L"p", L"--window", L"out", L"--cancel-stdin", L"--duration-ms", L"10", L"--", L"exe"};
    if (experimentOptions(static_cast<int>(std::size(monitor)), monitor).executableIndex != 5 ||
        experimentOptions(static_cast<int>(std::size(window)), window).executableIndex != 7) return false;
    const wchar_t* repeat[]{L"p", L"--monitor", L"out", L"--cancel-stdin", L"--cancel-stdin", L"--", L"exe"};
    try { experimentOptions(static_cast<int>(std::size(repeat)), repeat); }
    catch (const std::exception&) { return true; }
    return false;
}

enum class WindowEnd { None, Duration, ProcessExited };

WindowEnd windowEnd(bool exited, std::uint64_t now, std::uint64_t deadline)
{
    return exited ? WindowEnd::ProcessExited : now >= deadline ? WindowEnd::Duration : WindowEnd::None;
}

struct Replay
{
    struct Thread
    {
        std::uint64_t count = 0, traffic = 0;
    };
    struct Group
    {
        std::uint64_t count = 0, traffic = 0, live = 0, peak = 0;
        std::uint64_t firstRequestQpc = 0, lastRequestQpc = 0;
        std::map<DWORD, Thread> threads;
    };
    struct Allocation
    {
        std::uint64_t size;
        DWORD tid;
        std::vector<std::uint64_t> stack;
    };
    std::map<std::pair<std::uint64_t, std::uint64_t>, Allocation> live;
    std::map<std::uint64_t, bool> createdHeaps;
    std::map<std::vector<std::uint64_t>, Group> groups;
    std::uint64_t bytes = 0, peak = 0, traffic = 0;
    std::uint64_t allocations = 0, reallocations = 0, frees = 0, crossThreadFrees = 0;
    std::uint64_t unmatchedFree = 0, unmatchedRealloc = 0, duplicate = 0, wrongOldSize = 0;
    std::uint64_t missingStack = 0, unsupported = 0;
    std::uint64_t heapCreates = 0, heapDestroys = 0;
    std::uint64_t initialCreateAfterAllocation = 0;
    std::uint64_t destroyReleasedBytes = 0, destroyReleasedAllocations = 0;
    std::uint64_t movedReallocs = 0;
    std::string error;

    bool complete() const
    {
        return unmatchedFree == 0 && unmatchedRealloc == 0 && duplicate == 0 && wrongOldSize == 0 &&
               missingStack == 0 && unsupported == 0 && error.empty();
    }

    void apply(const HeapEvent& event)
    {
        if (heapMetadata(event.opcode) || event.opcode == 35)
        {
            if (event.heap == 0)
            {
                error = "invalid lifecycle heap handle";
                return;
            }
            if (event.opcode == 32)
            {
                ++heapCreates;
                auto allocation = live.lower_bound({event.heap, 0});
                if (createdHeaps[event.heap])
                    error = "heap create repeats without observed destruction";
                else if (allocation != live.end() && allocation->first.first == event.heap)
                    ++initialCreateAfterAllocation;
                createdHeaps[event.heap] = true;
            }
            else if (event.opcode == 35)
            {
                ++heapDestroys;
                createdHeaps.erase(event.heap);
                auto allocation = live.lower_bound({event.heap, 0});
                while (allocation != live.end() && allocation->first.first == event.heap)
                {
                    bytes -= allocation->second.size;
                    groups.at(allocation->second.stack).live -= allocation->second.size;
                    destroyReleasedBytes += allocation->second.size;
                    ++destroyReleasedAllocations;
                    allocation = live.erase(allocation);
                }
            }
            return;
        }
        if (event.opcode == 33) ++allocations;
        else if (event.opcode == 34) ++reallocations;
        else if (event.opcode == 36) ++frees;
        else { ++unsupported; return; }
        if ((event.opcode == 33 || event.opcode == 34) && event.stack.empty())
            ++missingStack;
        const auto& stack = event.groupStack.empty() ? event.stack : event.groupStack;
        if (event.opcode != 36)
        {
            if (event.size > UINT64_MAX - traffic)
            {
                error = "requested allocation traffic overflow";
                return;
            }
            auto& group = groups[stack];
            ++group.count;
            group.traffic += event.size;
            auto& thread = group.threads[event.tid];
            ++thread.count;
            thread.traffic += event.size;
            traffic += event.size;
        }
        const auto key = std::make_pair(event.heap, event.address);
        const auto oldKey = std::make_pair(event.heap, event.opcode == 34 ? event.oldAddress : event.address);
        auto old = live.find(oldKey);
        if (event.opcode != 33 && old == live.end())
        {
            if (event.opcode == 36) ++unmatchedFree;
            else ++unmatchedRealloc;
            return;
        }
        if (event.opcode == 34 && old->second.size != event.oldSize)
        {
            ++wrongOldSize;
            error = "realloc old size disagrees with observed allocation";
            return;
        }
        if (event.opcode != 36 && (event.address == 0 || event.heap == 0 ||
            (live.count(key) != 0 && !(event.opcode == 34 && key == oldKey))))
        {
            ++duplicate;
            error = "duplicate or invalid live heap/address";
            return;
        }
        const auto removed = event.opcode == 33 ? 0 : old->second.size;
        if (event.opcode != 36 && event.size > UINT64_MAX - (bytes - removed))
        {
            error = "requested byte accounting overflow";
            return;
        }
        if (event.opcode != 33)
        {
            bytes -= old->second.size;
            groups.at(old->second.stack).live -= old->second.size;
            if (event.opcode == 36 && old->second.tid != event.tid) ++crossThreadFrees;
            live.erase(old);
        }
        if (event.opcode != 36)
        {
            auto& group = groups[stack];
            if (!event.stack.empty() && event.timestamp != 0 && event.timestamp <= INT64_MAX)
            {
                group.firstRequestQpc = group.firstRequestQpc == 0 ? event.timestamp : std::min(group.firstRequestQpc, event.timestamp);
                group.lastRequestQpc = std::max(group.lastRequestQpc, event.timestamp);
            }
            group.live += event.size;
            group.peak = std::max(group.peak, group.live);
            live.emplace(key, Allocation{event.size, event.tid, stack});
            bytes += event.size;
            peak = std::max(peak, bytes);
        }
    }

    // Applies events, in timestamp order. The NT heap logs a HeapReAlloc that moves a block as
    // three events on the calling thread: an Alloc of the new block, a Free of the old one, then
    // the ReAlloc naming both (all 6 moves of a probe of the process heap's back-end,
    // low-fragmentation and large-block paths, a private heap and the CRT's realloc, x64 and x86,
    // and apphelp.dll's on a first launch; Windows 11 26300, 2026-12-10). Replayed as logged, the
    // Free leaves the ReAlloc's old block unmatched, an accounting gap. The Alloc and Free are the
    // reallocation's own, so they are skipped and the ReAlloc is replayed alone, as an in-place one
    // is; movedReallocs counts these.
    void applyAll(const std::vector<HeapEvent>& events)
    {
        std::vector<bool> own(events.size());
        // Each thread's last two alloc, realloc or free events, the earlier first; SIZE_MAX for
        // none.
        std::map<DWORD, std::pair<std::size_t, std::size_t>> recent;
        for (std::size_t index = 0; index < events.size(); ++index) {
            const auto& event = events[index];
            if (event.opcode != 33 && event.opcode != 34 && event.opcode != 36) continue;
            auto& [earlier, last] = recent.try_emplace(event.tid, SIZE_MAX, SIZE_MAX).first->second;
            if (event.opcode == 34 && event.address != event.oldAddress && earlier != SIZE_MAX &&
                events[earlier].opcode == 33 && events[earlier].address == event.address &&
                events[last].opcode == 36 && events[last].address == event.oldAddress) {
                own[earlier] = own[last] = true;
                ++movedReallocs;
            }
            earlier = last;
            last = index;
        }
        for (std::size_t index = 0; index < events.size(); ++index)
            if (!own[index]) apply(events[index]);
    }
};

bool completeLaunch(std::size_t events, std::size_t resolvedAllocationStacks, bool matchingPdb,
                    bool exited, DWORD exitCode, ULONG eventsLost, ULONG buffersLost, bool transportError)
{
    return events != 0 && resolvedAllocationStacks != 0 && matchingPdb && exited && exitCode == 0 &&
           eventsLost == 0 && buffersLost == 0 && !transportError;
}

DWORD exceptionDisposition(DWORD code, bool firstChance, bool loaderLocation, bool& consumedLoader)
{
    if (code == EXCEPTION_BREAKPOINT && firstChance && loaderLocation && !consumedLoader)
    {
        consumedLoader = true;
        return DBG_CONTINUE;
    }
    return DBG_EXCEPTION_NOT_HANDLED;
}

bool matchesLocalPdb(const IMAGEHLP_MODULEW64& module, const GUID& signature, DWORD age, bool directPdb = false)
{
    return module.SymType == SymPdb && (directPdb || !module.PdbUnmatched) && !module.DbgUnmatched &&
           module.PdbAge == age && IsEqualGUID(module.PdbSig70, signature);
}

enum class CleanupTest { Suspended, Deadline, Interrupted };
bool debugCleanupSelfTest(CleanupTest mode);
bool debugTraceControlSelfTest(unsigned int mode, bool stopping = false);
bool moduleMappingSelfTest();
bool environmentSelfTest(unsigned int mode);
bool ablationAuditSelfTest(unsigned int mode);
bool ablationArgumentsSelfTest();
bool monitorSelfTest(unsigned int mode);
bool monitorChildSelfTest();
bool stdinCancellationSelfTest(unsigned int mode);
bool windowJsonSelfTest();
bool requestTimingSelfTest();
bool missingRequestTimingSelfTest();
bool sourceLocationSelfTest();
bool callbackTimestampSelfTest();
bool frameOrderSelfTest();
std::vector<ULONG> buildHeapExtensions(DWORD pid, bool stacks);

std::uint64_t qpcTraceFrequency(const TRACE_LOGFILE_HEADER& header)
{
    if (header.ReservedFlags != 1 || header.PerfFreq.QuadPart <= 0)
        throw std::runtime_error("detailed trace requires QPC clock and positive frequency");
    return static_cast<std::uint64_t>(header.PerfFreq.QuadPart);
}

int selfTest()
{
    unsigned int passed = 0;
    unsigned int failed = 0;
    auto test = [&](const char* name, auto body)
    {
        try
        {
            if (!body())
                throw std::runtime_error("assertion failed");
            ++passed;
        }
        catch (const std::exception& error)
        {
            ++failed;
            std::fprintf(stderr, "FAIL %s: %s\n", name, error.what());
        }
    };
    auto rejects = [](auto body)
    {
        try { body(); } catch (const std::exception&) { return true; }
        return false;
    };
    test("bounded duration rejects signs overflow and out-of-range values", [&] {
        return durationArgument(L"50", 10, 1000) == 50 && durationArgument(L"1000", 10, 1000) == 1000 &&
               rejects([&] { durationArgument(L"", 10, 1000); }) &&
               rejects([&] { durationArgument(L"-1", 10, 1000); }) &&
               rejects([&] { durationArgument(L"1.5", 10, 1000); }) &&
               rejects([&] { durationArgument(L"9", 10, 1000); }) &&
               rejects([&] { durationArgument(L"1001", 10, 1000); }) &&
               rejects([&] { durationArgument(L"429496729600", 10, 1000); });
    });
    test("Windows target argument escaping", [&] {
        return commandArgument(L"") == L"\"\"" &&
               commandArgument(L"a b") == L"\"a b\"" &&
               commandArgument(L"a\"b") == L"\"a\\\"b\"" &&
               commandArgument(L"C:\\end\\") == L"\"C:\\end\\\\\"" &&
               commandArgument(L"\\\"") == L"\"\\\\\\\"\"";
    });
    std::array<std::uint32_t, 4> alloc32{7, 4093, 0x1234, 9};
    std::array<unsigned char, 44> payload64{};
    std::array<std::uint64_t, 5> fields64{7, 0x2000, 0x1000, 16381, 8191};
    std::memcpy(payload64.data(), fields64.data(), 40);
    test("x86 allocation", [&] {
        auto event = decodeHeap(alloc32.data(), sizeof(alloc32), 4, 0, 33);
        return event.heap == 7 && event.address == 0x1234 && event.size == 4093;
    });
    test("x64 reallocation", [&] {
        auto event = decodeHeap(payload64.data(), payload64.size(), 8, 0, 34);
        return event.oldAddress == 0x1000 && event.address == 0x2000 &&
               event.size == 16381 && event.oldSize == 8191;
    });
    test("x64 allocation and x86 realloc/free", [&] {
        std::array<unsigned char, 28> alloc64{};
        std::array<std::uint64_t, 3> allocFields{5, 4001, 0x4567};
        std::memcpy(alloc64.data(), allocFields.data(), 24);
        std::array<std::uint32_t, 6> realloc32{5, 0x5678, 0x4567, 8001, 4001, 0};
        std::array<std::uint32_t, 3> free32{5, 0x5678, 0};
        return decodeHeap(alloc64.data(), 28, 8, 0, 33).size == 4001 &&
               decodeHeap(realloc32.data(), 24, 4, 0, 34).oldSize == 4001 &&
               decodeHeap(free32.data(), 12, 4, 0, 36).address == 0x5678;
    });
    test("truncation rejected", [&] {
        return rejects([&] { decodeHeap(payload64.data(), 43, 8, 0, 34); });
    });
    test("unknown version rejected", [&] {
        return rejects([&] { decodeHeap(alloc32.data(), 16, 4, 1, 33); });
    });
    test("characterized v2 bounded payload", [&] {
        return decodeHeap(payload64.data(), 44, 8, 2, 34).oldSize == 8191 &&
               decodeHeap(alloc32.data(), 16, 4, 2, 33).address == 0x1234 &&
               rejects([&] { decodeHeap(payload64.data(), 43, 8, 2, 34); });
    });
    test("v0 excess payload rejected", [&] {
        return rejects([&] { decodeHeap(payload64.data(), 29, 8, 0, 33); });
    });
    test("LFH metadata exact layouts and no requested-byte mutation", [&] {
        for (const auto width : {4u, 8u})
        {
            std::array<unsigned char, 36> payload{};
            const std::uint64_t handle = 1;
            std::memcpy(payload.data(), &handle, width);
            for (const auto opcode : {47u, 48u, 49u, 50u, 53u, 56u})
            {
                const auto length = opcode == 53 ? 4 * width + 4 : opcode == 56 ? 2 * width : 4 * width;
                auto event = decodeHeap(payload.data(), length, width, 2, opcode);
                Replay replay;
                replay.apply(event);
                if (!replay.complete() || replay.bytes != 0 || replay.traffic != 0 ||
                    !rejects([&] { decodeHeap(payload.data(), length - 1, width, 2, opcode); }) ||
                    !rejects([&] { decodeHeap(payload.data(), length, width, 3, opcode); })) return false;
            }
        }
        return true;
    });
    test("x86 and x64 metadata exact versioned layouts", [&] {
        std::array<unsigned char, 64> payload{};
        const std::uint64_t heap = 0x1234567887654321;
        std::memcpy(payload.data(), &heap, sizeof(heap));
        for (unsigned int width : {4u, 8u})
        {
            const auto expectedHeap = width == 4 ? heap & UINT32_MAX : heap;
            for (unsigned int version : {0u, 2u, 3u})
            {
                for (unsigned int opcode : {32u, 37u, 42u, 35u, 43u, 44u})
                {
                    const bool handleOnly = opcode == 35 || opcode == 43 || opcode == 44;
                    if (handleOnly && version == 3) continue;
                    const auto length = handleOnly ? width : opcode == 32 ?
                        (version == 3 ? 4 * width + 4 : width + 4) :
                        (version == 3 ? 7 * width + 4 : 6 * width + 4);
                    auto event = decodeHeap(payload.data(), length, width, version, opcode);
                    if (event.opcode != opcode || event.heap != expectedHeap || event.size != 0 || event.address != 0 ||
                        !rejects([&] { decodeHeap(payload.data(), length - 1, width, version, opcode); }) ||
                        !rejects([&] { decodeHeap(payload.data(), length + 1, width, version, opcode); }))
                        return false;
                }
            }
        }
        return true;
    });
    test("saved x64 v3 packed create and expand payloads", [&] {
        std::array<unsigned char, 36> create{};
        const std::uint64_t heap = 0x1234567887654321;
        const std::uint32_t flags = 2;
        const std::array<std::uint64_t, 3> spaces{0x10000, 0x2000, 0x100};
        std::memcpy(create.data(), &heap, 8);
        std::memcpy(create.data() + 8, &flags, 4);
        std::memcpy(create.data() + 12, spaces.data(), 24);
        std::array<unsigned char, 60> expand{};
        const std::array<std::uint64_t, 6> fields{heap, 0x1000, 0x20000, 0x3000, 0x4000, 0x10000};
        const std::uint32_t uncommittedRanges = 3;
        const std::uint64_t allocated = 0x1234;
        std::memcpy(expand.data(), fields.data(), 48);
        std::memcpy(expand.data() + 48, &uncommittedRanges, 4);
        std::memcpy(expand.data() + 52, &allocated, 8);
        return decodeHeap(create.data(), create.size(), 8, 3, 32).heap == heap &&
               decodeHeap(expand.data(), expand.size(), 8, 3, 37).heap == heap &&
               decodeHeap(expand.data(), expand.size(), 8, 3, 42).size == 0;
    });
    test("metadata rejects unknown versions widths null and zero heap", [&] {
        std::array<unsigned char, 64> payload{};
        payload[0] = 7;
        for (unsigned int opcode : {32u, 35u, 37u, 42u, 43u, 44u})
        {
            const auto length = opcode == 32 ? 12u : opcode == 37 || opcode == 42 ? 52u : 8u;
            for (unsigned int version : {1u, 4u, 255u})
                if (!rejects([&] { decodeHeap(payload.data(), length, 8, version, opcode); })) return false;
            if (!rejects([&] { decodeHeap(payload.data(), length, 3, 2, opcode); }) ||
                !rejects([&] { decodeHeap(nullptr, length, 8, 2, opcode); })) return false;
            payload[0] = 0;
            if (!rejects([&] { decodeHeap(payload.data(), length, 8, 2, opcode); })) return false;
            payload[0] = 7;
            if ((opcode == 35 || opcode == 43 || opcode == 44) &&
                !rejects([&] { decodeHeap(payload.data(), 8, 8, 3, opcode); })) return false;
        }
        return rejects([&] { decodeHeap(payload.data(), 8, 8, 2, 99); });
    });
    test("ambiguous pointer flags rejected", [&] {
        return pointerWidth(EVENT_HEADER_FLAG_32_BIT_HEADER) == 4 &&
               pointerWidth(EVENT_HEADER_FLAG_64_BIT_HEADER) == 8 &&
               rejects([&] { pointerWidth(0); }) &&
               rejects([&] { pointerWidth(EVENT_HEADER_FLAG_32_BIT_HEADER | EVENT_HEADER_FLAG_64_BIT_HEADER); });
    });
    test("allocation and free", [&] {
        LifetimeTracker tracker;
        tracker.apply(testEvent(33, 100, 10));
        tracker.apply(testEvent(36, 100, 0));
        return tracker.bytes == 0 && tracker.peak == 10 && tracker.frees == 1;
    });
    test("in-place reallocation", [&] {
        LifetimeTracker tracker;
        tracker.apply(testEvent(33, 100, 10));
        tracker.apply(testEvent(34, 100, 20, 100, 10));
        return tracker.bytes == 20 && tracker.peak == 20 && tracker.reallocations == 1;
    });
    test("moved reallocation", [&] {
        LifetimeTracker tracker;
        tracker.apply(testEvent(33, 100, 10));
        tracker.apply(testEvent(34, 200, 20, 100, 10));
        return tracker.live.count({1, 100}) == 0 && tracker.live.count({1, 200}) == 1;
    });
    test("address reuse and heap identity", [&] {
        LifetimeTracker tracker;
        tracker.apply(testEvent(33, 100, 10));
        tracker.apply(testEvent(33, 100, 20, 0, 0, 11, 2));
        tracker.apply(testEvent(36, 100, 0));
        tracker.apply(testEvent(33, 100, 30));
        return tracker.bytes == 50 && tracker.allocations == 3 && tracker.live.at({2, 100}).size == 20;
    });
    test("cross-thread free", [&] {
        LifetimeTracker tracker;
        tracker.apply(testEvent(33, 100, 10));
        tracker.apply(testEvent(36, 100, 0, 0, 0, 99));
        return tracker.crossThreadFrees == 1;
    });
    test("duplicate allocation mutant rejected", [&] {
        LifetimeTracker tracker;
        tracker.apply(testEvent(33, 100, 10));
        return rejects([&] { tracker.apply(testEvent(33, 100, 10)); });
    });
    test("wrong old size mutant rejected", [&] {
        LifetimeTracker tracker;
        tracker.apply(testEvent(33, 100, 10));
        return rejects([&] { tracker.apply(testEvent(34, 200, 20, 100, 9)); });
    });
    test("timestamp/pid/tid stack correlation", [&] {
        std::vector<HeapEvent> events{testEvent(33, 100, 10), testEvent(33, 200, 20)};
        events[0].timestamp = 200;
        events[1].timestamp = 100;
        events[0].pid = events[1].pid = 77;
        StackMap stacks{{{100, 77, 11}, {0xbb}}, {{200, 77, 11}, {0xaa}}, {{100, 88, 11}, {0xcc}}, {{100, 77, 12}, {0xdd}}};
        correlateStacks(events, stacks);
        return events[0].stack == std::vector<std::uint64_t>{0xaa} &&
               events[1].stack == std::vector<std::uint64_t>{0xbb};
    });
    test("zero input and wrong operation evidence fail", [&] {
        std::vector<HeapEvent> events{testEvent(33, 100, 10), testEvent(36, 100, 0, 0, 0, 99)};
        events[0].timestamp = 42;
        events[1].timestamp = 100;
        return findOperation(events, 33, 100, 10, 11, 0, 50, 1) != nullptr &&
               findOperation(events, 33, 100, 9, 11, 0, 50, 1) == nullptr &&
               findOperation(events, 33, 100, 10, 12, 0, 50, 1) == nullptr &&
               findOperation(events, 33, 100, 10, 11, 42, 50, 1) == nullptr &&
               findOperation(events, 33, 100, 10, 11, 0, 50, 2) == nullptr &&
               findOperation(events, 36, 100, 0, 11, 50, 100, 1) == nullptr &&
               findOperation(events, 36, 100, 0, 99, 50, 100, 1) != nullptr &&
               !completeCapture(0, true, true, true, 0, 0, false) &&
               !completeCapture(1, false, true, true, 0, 0, false) &&
               !completeCapture(1, true, false, true, 0, 0, false) &&
               !completeCapture(1, true, true, false, 0, 0, false);
    });
    test("loss and malformed mutants fail", [&] {
        return completeCapture(1, true, true, true, 0, 0, false) &&
               !completeCapture(1, true, true, true, 1, 0, false) &&
               !completeCapture(1, true, true, true, 0, 1, false) &&
               !completeCapture(1, true, true, true, 0, 0, true);
    });
    test("StackWalk layouts and rejection", [&] {
        std::array<std::uint64_t, 4> stack64{12345, (std::uint64_t{11} << 32) | 77, 0xaa, 0xbb};
        auto decoded = decodeStack(stack64.data(), 32, 8, 2);
        std::array<std::uint32_t, 6> stack32{12345, 0, 77, 11, 0xaa, 0xbb};
        auto decoded32 = decodeStack(stack32.data(), 24, 4, 0);
        return decoded.first == StackKey{12345, 77, 11} && decoded.second == std::vector<std::uint64_t>{0xaa, 0xbb} &&
               decoded32 == decoded && rejects([&] { decodeStack(stack64.data(), 31, 8, 2); }) &&
               rejects([&] { decodeStack(stack64.data(), 16, 8, 2); }) &&
               rejects([&] { decodeStack(stack64.data(), 32, 8, 3); });
    });
    test("external replay realloc transfers group live and peak", [&] {
        Replay replay;
        auto event = testEvent(33, 100, 10);
        event.stack = {0xaa};
        replay.apply(event);
        event = testEvent(34, 200, 20, 100, 10, 22);
        event.stack = {0xbb};
        replay.apply(event);
        replay.apply(testEvent(36, 200, 0, 0, 0, 99));
        return replay.complete() && replay.bytes == 0 && replay.peak == 20 && replay.traffic == 30 &&
               replay.groups.at({0xaa}).live == 0 && replay.groups.at({0xaa}).peak == 10 &&
               replay.groups.at({0xbb}).peak == 20 && replay.groups.at({0xbb}).threads.at(22).traffic == 20 &&
               replay.crossThreadFrees == 1;
    });
    test("external replay heap identity reuse and simultaneous group peak", [&] {
        Replay replay;
        auto event = testEvent(33, 100, 10);
        event.stack = {0xaa};
        replay.apply(event);
        event.heap = 2;
        replay.apply(event);
        replay.apply(testEvent(36, 100, 0));
        replay.apply(event = testEvent(36, 100, 0, 0, 0, 11, 2));
        event = testEvent(33, 100, 30);
        event.stack = {0xaa};
        replay.apply(event);
        return replay.complete() && replay.bytes == 30 && replay.peak == 30 && replay.traffic == 50 &&
               replay.groups.at({0xaa}).peak == 30 && replay.groups.at({0xaa}).count == 3;
    });
    test("external gaps never manufacture live allocations", [&] {
        Replay replay;
        replay.apply(testEvent(36, 100, 0));
        replay.apply(testEvent(34, 200, 20, 100, 10));
        replay.apply(testEvent(33, 300, 30));
        replay.apply(testEvent(99, 0, 0));
        return !replay.complete() && replay.unmatchedFree == 1 && replay.unmatchedRealloc == 1 &&
               replay.missingStack == 2 && replay.unsupported == 1 && replay.bytes == 30 && replay.traffic == 50;
    });
    test("a moved reallocation's own alloc and free fold into it", [&] {
        // How the NT heap logs a HeapReAlloc that moves a block: an Alloc of the new block and a
        // Free of the old one on the calling thread, then the ReAlloc naming both. They replay as
        // the ReAlloc alone does, with another thread's events between them.
        auto stacked = [](HeapEvent event, std::uint64_t pc) { event.stack = {pc}; return event; };
        const auto alloc = stacked(testEvent(33, 100, 10), 0xaa);
        const auto moved = stacked(testEvent(34, 200, 20, 100, 10), 0xbb);
        const auto own = stacked(testEvent(33, 200, 20), 0xcc);
        const auto other = stacked(testEvent(33, 300, 30, 0, 0, 22), 0xdd);
        Replay logged, alone;
        logged.applyAll({ alloc, own, other, testEvent(36, 100, 0), moved });
        alone.applyAll({ alloc, other, moved });
        if (!logged.complete() || logged.movedReallocs != 1 || !alone.complete() || alone.movedReallocs != 0 ||
            logged.bytes != alone.bytes || logged.peak != alone.peak || logged.traffic != alone.traffic ||
            logged.allocations != alone.allocations || logged.frees != alone.frees || logged.reallocations != 1 ||
            logged.groups.size() != alone.groups.size() || logged.groups.at({ 0xbb }).live != 20)
            return false;
        // Not the reallocation's own, so replayed, and the accounting shows the inconsistency: the
        // Free is another thread's; the Alloc is of another block; the Free is of another block;
        // the ReAlloc does not move its block.
        for (const auto& events : std::vector<std::vector<HeapEvent>>{
                 { alloc, own, testEvent(36, 100, 0, 0, 0, 22), moved },
                 { alloc, stacked(testEvent(33, 300, 20), 0xcc), testEvent(36, 100, 0), moved },
                 { alloc, stacked(testEvent(33, 400, 40), 0xdd), own, testEvent(36, 400, 0), moved },
                 { alloc, stacked(testEvent(33, 100, 20), 0xcc), testEvent(36, 100, 0),
                   stacked(testEvent(34, 100, 20, 100, 10), 0xbb) } }) {
            Replay replay;
            replay.applyAll(events);
            if (replay.complete() || replay.movedReallocs != 0) return false;
        }
        return true;
    });
    test("heap metadata never changes requested accounting or needs stacks", [&] {
        Replay replay;
        LifetimeTracker tracker;
        auto event = testEvent(33, 100, 10);
        event.stack = {0xaa};
        replay.apply(testEvent(32, 0, 0));
        tracker.apply(testEvent(32, 0, 0));
        replay.apply(event);
        tracker.apply(event);
        for (unsigned int opcode : {37u, 42u, 43u, 44u})
        {
            replay.apply(testEvent(opcode, 0, UINT64_MAX));
            tracker.apply(testEvent(opcode, 0, UINT64_MAX));
        }
        return replay.complete() && replay.heapCreates == 1 && replay.heapDestroys == 0 &&
               replay.bytes == 10 && replay.peak == 10 && replay.traffic == 10 && replay.allocations == 1 &&
               replay.reallocations == 0 && replay.frees == 0 && replay.groups.size() == 1 &&
               replay.groups.at({0xaa}).live == 10 && replay.groups.at({0xaa}).count == 1 &&
               tracker.bytes == 10 && tracker.peak == 10 && tracker.allocations == 1 && tracker.frees == 0;
    });
    test("heap destroy releases only its outstanding blocks and groups", [&] {
        Replay replay;
        LifetimeTracker tracker;
        replay.apply(testEvent(32, 0, 0));
        tracker.apply(testEvent(32, 0, 0));
        auto event = testEvent(33, 100, 10);
        event.stack = {0xaa};
        replay.apply(event);
        tracker.apply(event);
        event = testEvent(33, 200, 20);
        event.stack = {0xbb};
        replay.apply(event);
        tracker.apply(event);
        event = testEvent(33, 100, 40, 0, 0, 22, 2);
        event.stack = {0xaa};
        replay.apply(event);
        tracker.apply(event);
        replay.apply(testEvent(35, 0, 0, 0, 0, 99));
        tracker.apply(testEvent(35, 0, 0, 0, 0, 99));
        if (!replay.complete() || replay.bytes != 40 || tracker.bytes != 40 || replay.live.size() != 1 ||
            tracker.live.size() != 1 || replay.groups.at({0xaa}).live != 40 || replay.groups.at({0xbb}).live != 0 ||
            replay.destroyReleasedBytes != 30 || replay.destroyReleasedAllocations != 2 || replay.heapDestroys != 1 ||
            replay.peak != 70 || replay.traffic != 70 || replay.allocations != 3 || replay.frees != 0 ||
            replay.crossThreadFrees != 0 || tracker.frees != 0 || tracker.crossThreadFrees != 0)
            return false;
        replay.apply(testEvent(35, 0, 0, 0, 0, 11, 3));
        tracker.apply(testEvent(35, 0, 0, 0, 0, 11, 3));
        replay.apply(testEvent(32, 0, 0));
        tracker.apply(testEvent(32, 0, 0));
        event = testEvent(33, 100, 5);
        event.stack = {0xbb};
        replay.apply(event);
        tracker.apply(event);
        return replay.complete() && replay.heapDestroys == 2 && replay.heapCreates == 2 &&
               replay.destroyReleasedBytes == 30 && replay.destroyReleasedAllocations == 2 &&
               replay.bytes == 45 && tracker.bytes == 45 && replay.groups.at({0xbb}).live == 5;
    });
    test("heap create reuse mutant rejects without discarding live accounting", [&] {
        Replay replay;
        LifetimeTracker tracker;
        auto event = testEvent(33, 100, 10);
        event.stack = {0xaa};
        replay.apply(event);
        tracker.apply(event);
        replay.apply(testEvent(32, 0, 0));
        tracker.apply(testEvent(32, 0, 0));
        if (!replay.complete() || replay.initialCreateAfterAllocation != 1 || replay.bytes != 10) return false;
        replay.apply(testEvent(32, 0, 0));
        return !replay.complete() && !replay.error.empty() && replay.heapCreates == 2 && replay.bytes == 10 &&
               replay.live.size() == 1 && replay.groups.at({0xaa}).live == 10 && replay.traffic == 10 &&
               rejects([&] { tracker.apply(testEvent(32, 0, 0)); }) && tracker.bytes == 10 && tracker.live.size() == 1;
    });
    test("external inconsistencies preserve prior accounting", [&] {
        Replay replay;
        auto event = testEvent(33, 100, 10);
        event.stack = {0xaa};
        replay.apply(event);
        replay.apply(event);
        event = testEvent(34, 200, 20, 100, 9);
        event.stack = {0xbb};
        replay.apply(event);
        return !replay.complete() && !replay.error.empty() && replay.duplicate == 1 &&
             replay.wrongOldSize == 1 && replay.bytes == 10 && replay.traffic == 40;
    });
    test("launch quality needs input local symbols successful exit and zero loss", [&] {
        return completeLaunch(1, 1, true, true, 0, 0, 0, false) &&
               !completeLaunch(0, 1, true, true, 0, 0, 0, false) &&
               !completeLaunch(1, 0, true, true, 0, 0, 0, false) &&
               !completeLaunch(1, 1, false, true, 0, 0, 0, false) &&
               !completeLaunch(1, 1, true, false, 0, 0, 0, false) &&
               !completeLaunch(1, 1, true, true, 7, 0, 0, false) &&
               !completeLaunch(1, 1, true, true, 0, 1, 0, false) &&
               !completeLaunch(1, 1, true, true, 0, 0, 1, false) &&
               !completeLaunch(1, 1, true, true, 0, 0, 0, true);
    });
    test("debugger forwards exceptions and all subsequent breakpoints", [&] {
        bool consumed = false;
        return exceptionDisposition(EXCEPTION_ACCESS_VIOLATION, true, true, consumed) == DBG_EXCEPTION_NOT_HANDLED &&
               exceptionDisposition(EXCEPTION_BREAKPOINT, true, false, consumed) == DBG_EXCEPTION_NOT_HANDLED &&
               exceptionDisposition(EXCEPTION_BREAKPOINT, true, true, consumed) == DBG_CONTINUE && consumed &&
               exceptionDisposition(EXCEPTION_BREAKPOINT, true, true, consumed) == DBG_EXCEPTION_NOT_HANDLED &&
               exceptionDisposition(EXCEPTION_ACCESS_VIOLATION, false, false, consumed) == DBG_EXCEPTION_NOT_HANDLED;
    });
    test("local PDB identity rejects exports mismatch flags GUID and age", [&] {
        IMAGEHLP_MODULEW64 module{};
        GUID signature{123, 0, 0, {}};
        module.SymType = SymPdb;
        module.PdbSig70 = signature;
        module.PdbAge = 1;
        if (!matchesLocalPdb(module, signature, 1)) return false;
        module.SymType = SymExport;
        if (matchesLocalPdb(module, signature, 1)) return false;
        module.SymType = SymPdb;
        module.PdbUnmatched = TRUE;
        if (matchesLocalPdb(module, signature, 1)) return false;
        if (!matchesLocalPdb(module, signature, 1, true) || matchesLocalPdb(module, signature, 2, true) ||
            matchesLocalPdb(module, GUID{}, 1, true)) return false;
        module.PdbUnmatched = FALSE;
        module.DbgUnmatched = TRUE;
        if (matchesLocalPdb(module, signature, 1)) return false;
        module.DbgUnmatched = FALSE;
        return !matchesLocalPdb(module, signature, 2) && !matchesLocalPdb(module, GUID{}, 1);
    });
    test("debug module unload and address reuse", [] { return moduleMappingSelfTest(); });
    test("owned suspended debug child cleanup drains exit", [] { return debugCleanupSelfTest(CleanupTest::Suspended); });
    test("owned deadline debug child cleanup drains exit", [] { return debugCleanupSelfTest(CleanupTest::Deadline); });
    test("owned interrupted debug child cleanup drains exit", [] { return debugCleanupSelfTest(CleanupTest::Interrupted); });
    test("trace activation services debug events with primary thread still suspended and modules recorded", [] { return debugTraceControlSelfTest(0); });
    test("trace activation worker failure propagates after join", [] { return debugTraceControlSelfTest(1); });
    test("trace activation pump failure drains owned exit before join", [] { return debugTraceControlSelfTest(2); });
    test("trace activation stdin EOF drains owned exit before join", [] { return debugTraceControlSelfTest(3); });
    test("trace activation deadline drains owned exit before join", [] { return debugTraceControlSelfTest(4); });
    test("trace activation interruption drains owned exit before join", [] { return debugTraceControlSelfTest(5); });
    test("trace STOP services pending debug events before reporting joined completion", [] { return debugTraceControlSelfTest(0, true); });
    test("trace STOP worker failure propagates without reporting completion", [] { return debugTraceControlSelfTest(1, true); });
    test("trace STOP pump failure drains owned exit before join", [] { return debugTraceControlSelfTest(2, true); });
    test("trace STOP stdin EOF drains owned exit before join", [] { return debugTraceControlSelfTest(3, true); });
    test("trace STOP deadline drains owned exit before join", [] { return debugTraceControlSelfTest(4, true); });
    test("trace STOP interruption drains owned exit before join", [] { return debugTraceControlSelfTest(5, true); });
    test("trace STOP waits for completion after target already exited without debug pumping", [] { return debugTraceControlSelfTest(6, true); });
    test("trace STOP pumps target exit before joined completion and reports no child continuation", [] { return debugTraceControlSelfTest(7, true); });
    test("exact PID heap extensions with and without stacks", [] {
        return buildHeapExtensions(123, true) == std::vector<ULONG>{0x00020006, 0x00020002, 123, 0x00030003, 0x1021, 0x1022} &&
               buildHeapExtensions(123, false) == std::vector<ULONG>{0x00010003, 0x00020002, 123};
    });
    test("child environment deduplicates case insensitive names and preserves drive entries", [] { return environmentSelfTest(0); });
    test("child environment sorts names and has exact double NUL termination", [] { return environmentSelfTest(1); });
    test("child environment construction never mutates inherited environment", [] { return environmentSelfTest(2); });
    test("streaming audit validates input without retaining heap or stack records", [] { return ablationAuditSelfTest(0); });
    test("audit quality rejects missing evidence loss unknown opcodes and failed exit", [] { return ablationAuditSelfTest(1); });
    test("streaming audit rejects malformed payloads and callback overflow", [] { return ablationAuditSelfTest(2); });
    test("ablation arguments reject repeated unknown incompatible or missing switches", [] { return ablationArgumentsSelfTest(); });
    test("process memory query brackets real nonzero counters", [] { return monitorSelfTest(0); });
    test("sample aggregation gaps missed intervals and bound", [] { return monitorSelfTest(1); });
    test("sample quality rejects empty failed and incomplete runs", [] { return monitorSelfTest(2); });
    test("monitor/window CLI rejects repeated unknown negative overflow and missing options", [] { return experimentArgumentsSelfTest(); });
    test("monitor/window accepts cancel-stdin once before the separator", [] { return cancellationArgumentsSelfTest(); });
    test("stdin byte interrupts owned monitor and persists failure", [] { return stdinCancellationSelfTest(0); });
    test("stdin EOF interrupts owned monitor and persists failure", [] { return stdinCancellationSelfTest(1); });
    test("stdin idle pipe allows normal owned monitor exit", [] { return stdinCancellationSelfTest(2); });
    test("stdin EOF without opt-in preserves legacy monitor", [] { return stdinCancellationSelfTest(3); });
    test("stdin NUL is rejected before target launch with failure report", [] { return stdinCancellationSelfTest(4); });
    test("stdin disk file is rejected before target launch with failure report", [] { return stdinCancellationSelfTest(5); });
    test("window exit precedes duration and boundary is inclusive", [] {
        return windowEnd(false, 9, 10) == WindowEnd::None && windowEnd(false, 10, 10) == WindowEnd::Duration &&
            windowEnd(true, 9, 10) == WindowEnd::ProcessExited && windowEnd(true, 10, 10) == WindowEnd::ProcessExited;
    });
    test("owned non-debug help child samples and signals normal exit without PDB", [] { return monitorChildSelfTest(); });
    test("window JSON scopes live fields to window end without changing launch", [] { return windowJsonSelfTest(); });
    test("request timing groups alloc and realloc by observed QPC bounds, not callback order", [] { return requestTimingSelfTest(); });
    test("request timing excludes missing zero malformed and inconsistent request evidence", [] { return missingRequestTimingSelfTest(); });
    test("source location is optional and requires a positive line and nonempty recorded filename", [] { return sourceLocationSelfTest(); });
    test("detailed heap callback rejects zero and negative raw timestamps before retaining records", [] { return callbackTimestampSelfTest(); });
    test("frame JSON preserves recorded leaf-to-root order and leaves unverified locations null", [] { return frameOrderSelfTest(); });
    test("raw trace clock rejects non-QPC and missing or negative frequency", [&] {
        TRACE_LOGFILE_HEADER header{};
        header.ReservedFlags = 1;
        header.PerfFreq.QuadPart = 10000000;
        if (qpcTraceFrequency(header) != 10000000) return false;
        header.ReservedFlags = 2;
        if (!rejects([&] { qpcTraceFrequency(header); })) return false;
        header.ReservedFlags = 1;
        header.PerfFreq.QuadPart = 0;
        if (!rejects([&] { qpcTraceFrequency(header); })) return false;
        header.PerfFreq.QuadPart = -1;
        return rejects([&] { qpcTraceFrequency(header); });
    });
    std::fprintf(stderr, "self-test: %u passed, %u failed; no capture started\n", passed, failed);
    return failed == 0 ? 0 : 1;
}

std::uint64_t readValue(const void* data, std::size_t length, std::size_t offset, unsigned int width)
{
    if ((width != 4 && width != 8) || offset > length || width > length - offset || data == nullptr)
        throw std::runtime_error("truncated or invalid payload");
    std::uint64_t value = 0;
    std::memcpy(&value, static_cast<const unsigned char*>(data) + offset, width);
    return value;
}

unsigned int pointerWidth(USHORT flags)
{
    const bool is32 = (flags & EVENT_HEADER_FLAG_32_BIT_HEADER) != 0;
    const bool is64 = (flags & EVENT_HEADER_FLAG_64_BIT_HEADER) != 0;
    if (is32 == is64)
        throw std::runtime_error("ambiguous event pointer width");
    return is32 ? 4 : 8;
}

HeapEvent decodeHeap(const void* data, std::size_t length, unsigned int width,
                     unsigned int version, unsigned int opcode)
{
    if ((opcode >= 47 && opcode <= 50) || opcode == 53 || opcode == 56)
    {
        if ((width != 4 && width != 8) || version != 2)
            throw std::runtime_error("unsupported LFH metadata width/version");
        const std::size_t fields = opcode == 56 ? 2 : 4;
        if (length != fields * width + (opcode == 53 ? 4 : 0))
            throw std::runtime_error("invalid LFH metadata payload size");
        HeapEvent event;
        event.opcode = opcode;
        event.heap = readValue(data, length, 0, width);
        if (event.heap == 0) throw std::runtime_error("invalid LFH metadata heap handle");
        for (std::size_t offset = width; offset < fields * width; offset += width)
            readValue(data, length, offset, width);
        if (opcode == 53) readValue(data, length, fields * width, 4);
        return event;
    }
    if (opcode == 32 || opcode == 35 || opcode == 37 || opcode == 42 || opcode == 43 || opcode == 44)
    {
        const bool handleOnly = opcode == 35 || opcode == 43 || opcode == 44;
        if ((width != 4 && width != 8) || (version != 0 && version != 2 && !(version == 3 && !handleOnly)))
            throw std::runtime_error("unsupported heap metadata width/version");
        const std::size_t expected = handleOnly ? width : opcode == 32 ?
            (version == 3 ? 4 * width + 4 : width + 4) :
            (version == 3 ? 7 * width + 4 : 6 * width + 4);
        if (length != expected)
            throw std::runtime_error("invalid heap metadata payload size");
        HeapEvent event;
        event.opcode = opcode;
        event.heap = readValue(data, length, 0, width);
        if (event.heap == 0)
            throw std::runtime_error("invalid heap metadata handle");
        if (opcode == 32)
        {
            readValue(data, length, width, 4);
            if (version == 3)
                for (std::size_t offset = width + 4; offset < length; offset += width)
                    readValue(data, length, offset, width);
        }
        else if (opcode == 37 || opcode == 42)
        {
            for (std::size_t offset = width; offset < 6 * width; offset += width)
                readValue(data, length, offset, width);
            readValue(data, length, 6 * width, 4);
            if (version == 3)
                readValue(data, length, 6 * width + 4, width);
        }
        return event;
    }
    if (version != 0 && version != 2)
        throw std::runtime_error("unsupported heap event version " + std::to_string(version));
    unsigned int fields = opcode == 33 ? 3 : opcode == 34 ? 5 : opcode == 36 ? 2 : 0;
    if (fields == 0 || (width != 4 && width != 8) || length < fields * width + 4 ||
        (version == 0 && length != fields * width + 4))
        throw std::runtime_error("invalid heap payload size/opcode");
    HeapEvent event;
    event.opcode = opcode;
    event.heap = readValue(data, length, 0, width);
    if (opcode == 33)
    {
        event.size = readValue(data, length, width, width);
        event.address = readValue(data, length, 2 * width, width);
    }
    else
    {
        event.address = readValue(data, length, width, width);
        if (opcode == 34)
        {
            event.oldAddress = readValue(data, length, 2 * width, width);
            event.size = readValue(data, length, 3 * width, width);
            event.oldSize = readValue(data, length, 4 * width, width);
        }
    }
    return event;
}

void correlateStacks(std::vector<HeapEvent>& events, const StackMap& stacks)
{
    for (auto& event : events)
    {
        auto found = stacks.find({event.timestamp, event.pid, event.tid});
        if (found != stacks.end())
            event.stack.insert(event.stack.end(), found->second.begin(), found->second.end());
    }
}

std::pair<StackKey, std::vector<std::uint64_t>> decodeStack(const void* data, std::size_t length,
                                                         unsigned int width, unsigned int version)
{
    if ((version != 0 && version != 2) || (width != 4 && width != 8) || length <= 16 ||
        (length - 16) % width != 0 || length > 16 + 256 * width)
        throw std::runtime_error("unsupported or malformed StackWalk payload");
    StackKey key{readValue(data, length, 0, 8), static_cast<DWORD>(readValue(data, length, 8, 4)),
                 static_cast<DWORD>(readValue(data, length, 12, 4))};
    std::vector<std::uint64_t> stack;
    for (std::size_t offset = 16; offset < length; offset += width)
        stack.push_back(readValue(data, length, offset, width));
    return {key, stack};
}

void LifetimeTracker::apply(const HeapEvent& event)
{
    if (heapMetadata(event.opcode) || event.opcode == 35)
    {
        if (event.heap == 0)
            throw std::runtime_error("invalid lifecycle heap handle");
        auto allocation = live.lower_bound({event.heap, 0});
        if (event.opcode == 32)
        {
            if (createdHeaps[event.heap])
                throw std::runtime_error("heap create repeats without observed destruction");
            createdHeaps[event.heap] = true;
        }
        if (event.opcode == 35)
        {
            createdHeaps.erase(event.heap);
            while (allocation != live.end() && allocation->first.first == event.heap)
            {
                bytes -= allocation->second.size;
                allocation = live.erase(allocation);
            }
            }
        return;
    }
    const auto key = std::make_pair(event.heap, event.address);
    if (event.opcode == 34 || event.opcode == 36)
    {
        auto oldKey = std::make_pair(event.heap, event.opcode == 34 ? event.oldAddress : event.address);
        auto found = live.find(oldKey);
        if (found == live.end() || (event.opcode == 34 && found->second.size != event.oldSize))
            throw std::runtime_error("unmatched free/realloc or wrong old size");
        bytes -= found->second.size;
        if (event.opcode == 36 && found->second.tid != event.tid)
            ++crossThreadFrees;
        live.erase(found);
    }
    if (event.opcode == 33 || event.opcode == 34)
    {
        if (!live.emplace(key, Allocation{event.size, event.tid}).second)
            throw std::runtime_error("duplicate live heap/address");
        bytes += event.size;
        peak = std::max(peak, bytes);
        if (event.opcode == 33)
            ++allocations;
        else
            ++reallocations;
    }
    else if (event.opcode == 36)
        ++frees;
    else
        throw std::runtime_error("unsupported lifetime operation");
}

const HeapEvent* findOperation(const std::vector<HeapEvent>& events, unsigned int opcode, std::uint64_t address,
                              std::uint64_t size, DWORD tid, std::uint64_t lower, std::uint64_t upper,
                              std::uint64_t heap)
{
    const HeapEvent* result = nullptr;
    for (const auto& event : events)
    {
        if (event.opcode != opcode || event.address != address || event.tid != tid || event.timestamp <= lower ||
            event.timestamp > upper || (heap != 0 && event.heap != heap) || (opcode != 36 && event.size != size))
            continue;
        if (result != nullptr)
            throw std::runtime_error("ambiguous fixture operation");
        result = &event;
    }
    return result;
}

constexpr GUID heapProvider = {0x222962ab, 0x6180, 0x4b88, {0xa8, 0x25, 0x34, 0x6b, 0x75, 0xf2, 0xa2, 0x4a}};
constexpr GUID stackProvider = {0xdef2fe46, 0x7bd6, 0x4b80, {0xbd, 0x94, 0xf5, 0x7f, 0xe2, 0x0d, 0x0c, 0xe3}};
constexpr wchar_t sessionName[] = L"Forge Memory Probe";
constexpr DWORD protocolMagic = 0x4d505242;
constexpr DWORD gateTimeout = 15000;
volatile LONG interrupted = 0;

BOOL WINAPI consoleHandler(DWORD control)
{
    if (control != CTRL_C_EVENT && control != CTRL_BREAK_EVENT)
        return FALSE;
    InterlockedExchange(&interrupted, 1);
    return TRUE;
}

std::runtime_error winError(const char* operation, DWORD status = GetLastError())
{
    return std::runtime_error(std::string(operation) + ": Windows error " + std::to_string(status));
}

struct MemoryInvocation
{
    bool handler = false;
    MemoryInvocation() { InterlockedExchange(&interrupted, 0); }
    MemoryInvocation(const MemoryInvocation&) = delete;
    MemoryInvocation& operator=(const MemoryInvocation&) = delete;
    ~MemoryInvocation()
    {
        if (handler) SetConsoleCtrlHandler(consoleHandler, FALSE);
        InterlockedExchange(&interrupted, 0);
    }
    void enableHandler()
    {
        if (!SetConsoleCtrlHandler(consoleHandler, TRUE)) throw winError("SetConsoleCtrlHandler");
        handler = true;
    }
};

bool pipeCancelled(HANDLE pipe)
{
    DWORD available = 0;
    if (PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) return available != 0;
    const DWORD status = GetLastError();
    if (status == ERROR_BROKEN_PIPE || status == ERROR_PIPE_NOT_CONNECTED || status == ERROR_NO_DATA) return true;
    throw winError("PeekNamedPipe(cancel stdin)", status);
}

HANDLE cancellationInput(bool enabled)
{
    if (!enabled) return nullptr;
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    if (!input || input == INVALID_HANDLE_VALUE || GetFileType(input) != FILE_TYPE_PIPE)
        throw std::runtime_error("--cancel-stdin requires redirected pipe stdin");
    try { pipeCancelled(input); }
    catch (const std::exception&)
    {
        throw std::runtime_error("--cancel-stdin requires redirected pipe stdin readable by PeekNamedPipe");
    }
    return input;
}

void pollCancellation(HANDLE input)
{
    if (input && pipeCancelled(input)) InterlockedExchange(&interrupted, 1);
}

struct EnvironmentNameLess
{
    bool operator()(const std::wstring& left, const std::wstring& right) const
    {
        const int order = CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE);
        if (order == 0) throw winError("CompareStringOrdinal(environment)");
        return order == CSTR_LESS_THAN;
    }
};

using Environment = std::map<std::wstring, std::wstring, EnvironmentNameLess>;

Environment parseEnvironment(const wchar_t* block)
{
    if (!block) throw std::runtime_error("missing inherited environment block");
    Environment entries;
    for (const wchar_t* cursor = block; *cursor;)
    {
        const std::wstring entry(cursor);
        const auto separator = entry.find(L'=', entry.front() == L'=' ? 1 : 0);
        if (separator == std::wstring::npos || separator == 0)
            throw std::runtime_error("invalid inherited environment name/value");
        entries[entry.substr(0, separator)] = entry.substr(separator + 1);
        cursor += entry.size() + 1;
    }
    return entries;
}

std::vector<wchar_t> noDebugHeapEnvironment(const wchar_t* inherited)
{
    auto entries = parseEnvironment(inherited);
    entries.erase(L"_NO_DEBUG_HEAP");
    entries.emplace(L"_NO_DEBUG_HEAP", L"1");
    std::vector<wchar_t> block;
    for (const auto& [name, value] : entries)
    {
        block.insert(block.end(), name.begin(), name.end());
        block.push_back(L'=');
        block.insert(block.end(), value.begin(), value.end());
        block.push_back(0);
    }
    block.push_back(0);
    return block;
}

struct InheritedEnvironment
{
    wchar_t* block = GetEnvironmentStringsW();
    InheritedEnvironment() { if (!block) throw winError("GetEnvironmentStringsW"); }
    InheritedEnvironment(const InheritedEnvironment&) = delete;
    InheritedEnvironment& operator=(const InheritedEnvironment&) = delete;
    ~InheritedEnvironment() { FreeEnvironmentStringsW(block); }
};

bool environmentSelfTest(unsigned int mode)
{
    const wchar_t source[] = L"z=last\0_no_debug_heap=0\0=C:=C:\\work\0SystemDrive=C:\0_NO_DEBUG_HEAP=old\0a=first\0";
    const auto block = noDebugHeapEnvironment(source);
    const auto entries = parseEnvironment(block.data());
    if (mode == 0)
        return entries.size() == 5 && entries.at(L"_no_debug_heap") == L"1" &&
               entries.at(L"=C:") == L"C:\\work" && entries.at(L"systemdrive") == L"C:";
    if (mode == 1)
    {
        const wchar_t expected[] = L"=C:=C:\\work\0a=first\0SystemDrive=C:\0z=last\0_NO_DEBUG_HEAP=1\0";
        return block == std::vector<wchar_t>(std::begin(expected), std::end(expected)) &&
               block.size() >= 2 && block.back() == 0 && block[block.size() - 2] == 0;
    }
    InheritedEnvironment before;
    const auto original = parseEnvironment(before.block);
    const auto child = noDebugHeapEnvironment(before.block);
    InheritedEnvironment after;
    auto expected = original;
    expected.erase(L"_NO_DEBUG_HEAP");
    expected.emplace(L"_NO_DEBUG_HEAP", L"1");
    return parseEnvironment(before.block) == original && parseEnvironment(after.block) == original &&
           parseEnvironment(child.data()) == expected;
}

std::uint64_t timestampNow()
{
    LARGE_INTEGER value{};
    if (!QueryPerformanceCounter(&value))
        throw winError("QueryPerformanceCounter");
    return static_cast<std::uint64_t>(value.QuadPart);
}

// Writes value as an integer when present, else null. json: the writer, with a value due.
void writeIntegerOrNull(JsonWriter& json, bool present, std::uint64_t value)
{
    if (present)
        json.integer(value);
    else
        json.null();
}

// Writes value with six decimals (std::to_string(double)'s form) when present, else null. json: the
// writer, with a value due.
void writeMillisecondsOrNull(JsonWriter& json, bool present, double value)
{
    if (present)
        json.number(value, 6);
    else
        json.null();
}

struct ProcessMonitor
{
    struct Sample
    {
        std::uint64_t begin = 0, end = 0;
        PROCESS_MEMORY_COUNTERS_EX memory{};
        std::string phase;
    };
    static constexpr std::size_t sampleLimit = 100000;
    std::vector<Sample> samples;
    std::uint64_t frequency = 0, origin = 0, resumed = 0, next = 0;
    std::uint64_t queryTicks = 0, gapMax = 0, previousRunning = 0, missedIntervals = 0;
    std::uint64_t peakPrivate = 0, peakWorkingSet = 0, peakWindowsWorkingSet = 0, peakWindowsPagefile = 0;
    DWORD interval = 50;
    bool unexpectedQueryError = false, runFailed = false;

    explicit ProcessMonitor(DWORD intervalMs = 50) : interval(intervalMs)
    {
        LARGE_INTEGER value{};
        if (!QueryPerformanceFrequency(&value) || value.QuadPart <= 0) throw winError("QueryPerformanceFrequency");
        frequency = static_cast<std::uint64_t>(value.QuadPart);
        origin = timestampNow();
    }

    double milliseconds(std::uint64_t ticks) const { return 1000.0 * static_cast<double>(ticks) / static_cast<double>(frequency); }
    std::uint64_t ticks(DWORD ms) const { return frequency * ms / 1000; }

    void add(Sample sample)
    {
        if (samples.size() >= sampleLimit) throw std::runtime_error("monitor sample bound exceeded (100000)");
        queryTicks += sample.end - sample.begin;
        peakPrivate = std::max(peakPrivate, static_cast<std::uint64_t>(sample.memory.PrivateUsage));
        peakWorkingSet = std::max(peakWorkingSet, static_cast<std::uint64_t>(sample.memory.WorkingSetSize));
        peakWindowsWorkingSet = std::max(peakWindowsWorkingSet, static_cast<std::uint64_t>(sample.memory.PeakWorkingSetSize));
        peakWindowsPagefile = std::max(peakWindowsPagefile, static_cast<std::uint64_t>(sample.memory.PeakPagefileUsage));
        if (sample.phase != "preResume")
        {
            gapMax = std::max(gapMax, sample.begin - (previousRunning ? previousRunning : resumed));
            previousRunning = sample.begin;
        }
        samples.push_back(std::move(sample));
    }

    bool query(HANDLE process, const char* phase)
    {
        if (samples.size() >= sampleLimit) throw std::runtime_error("monitor sample bound exceeded (100000)");
        Sample sample;
        sample.phase = phase;
        sample.memory.cb = sizeof(sample.memory);
        sample.begin = timestampNow();
        const BOOL success = K32GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&sample.memory), sizeof(sample.memory));
        const DWORD error = success ? ERROR_SUCCESS : GetLastError();
        sample.end = timestampNow();
        if (!success)
        {
            if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) return false;
            unexpectedQueryError = true;
            throw winError("K32GetProcessMemoryInfo", error);
        }
        add(std::move(sample));
        return true;
    }

    void resume(std::uint64_t qpc) { resumed = qpc; next = qpc; }

    bool periodic(HANDLE process, const char* phase)
    {
        const auto now = timestampNow();
        if (now < next) return true;
        if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) return false;
        schedule(now);
        return query(process, phase);
    }

    void schedule(std::uint64_t now)
    {
        const auto step = ticks(interval);
        missedIntervals += (now - next) / step;
        next += ((now - next) / step + 1) * step;
    }

    void finish(std::uint64_t exitedQpc)
    {
        if (resumed && exitedQpc >= (previousRunning ? previousRunning : resumed))
            gapMax = std::max(gapMax, exitedQpc - (previousRunning ? previousRunning : resumed));
    }

    DWORD waitMs(std::uint64_t deadline) const
    {
        const auto now = timestampNow();
        const auto boundary = std::min(next, deadline);
        if (boundary <= now) return 0;
        return static_cast<DWORD>(std::min(20.0, std::max(1.0, milliseconds(boundary - now))));
    }

    bool complete(bool exited, DWORD exitCode, bool failed) const
    {
        return !samples.empty() && exited && exitCode == 0 && !failed && !unexpectedQueryError && !runFailed;
    }

    // Writes the monitor's samples and totals as an object. json: the writer, with a value due.
    void writeJson(JsonWriter& json, bool complete) const
    {
        json.beginObject().key("monitoringComplete").boolean(complete);
        json.key("qpcFrequency").integer(frequency).key("originQpc").integer(origin);
        json.key("resumeQpc").integer(resumed).key("intervalMs").integer(interval);
        json.key("sampleLimit").integer(sampleLimit).key("sampleCount").integer(samples.size());
        json.key("sampleStartQpc");
        if (samples.empty()) json.null();
        else json.integer(samples.front().begin);
        json.key("lastSampleEndQpc");
        if (samples.empty()) json.null();
        else json.integer(samples.back().end);
        json.key("sampleSpanMs");
        if (samples.empty()) json.null();
        else json.number(milliseconds(samples.back().end - samples.front().begin), 6);
        json.key("queryTotalMs").number(milliseconds(queryTicks), 6);
        json.key("runningGapMaxMs").number(milliseconds(gapMax), 6);
        json.key("missedIntervals").integer(missedIntervals);
        json.key("sampledPeakPrivateCommitBytes").integer(peakPrivate);
        json.key("sampledPeakWorkingSetBytes").integer(peakWorkingSet);
        json.key("windowsPeakWorkingSetBytes").integer(peakWindowsWorkingSet);
        json.key("windowsPeakPagefileUsageBytes").integer(peakWindowsPagefile);
        json.key("sampledPeaksAreLowerBounds").boolean(true).key("finalCountersAvailable").boolean(false);
        json.key("counterScope").string("PrivateUsage is process private commit; sampled peaks are lower bounds and may miss between-query spikes. Windows PeakPagefileUsage is the Windows process peak commit/pagefile field, not an exact private-commit peak. Last sample is not a final exit counter. preResume is suspended, not an initialized baseline. No allocation accounting.");
        json.key("timeline").beginArray();
        for (const auto& sample : samples)
        {
            json.beginObject().key("phase").string(sample.phase);
            json.key("queryStartQpc").integer(sample.begin).key("queryEndQpc").integer(sample.end);
            json.key("elapsedMs").number(milliseconds(sample.begin - origin), 6);
            json.key("queryMs").number(milliseconds(sample.end - sample.begin), 6);
            json.key("privateCommitBytes").integer(sample.memory.PrivateUsage);
            json.key("workingSetBytes").integer(sample.memory.WorkingSetSize);
            json.key("pagefileUsageBytes").integer(sample.memory.PagefileUsage);
            json.key("windowsPeakWorkingSetBytes").integer(sample.memory.PeakWorkingSetSize);
            json.key("windowsPeakPagefileUsageBytes").integer(sample.memory.PeakPagefileUsage);
            json.endObject();
        }
        json.endArray().endObject();
    }
};

bool monitorSelfTest(unsigned int mode)
{
    ProcessMonitor monitor;
    if (mode == 0)
        return monitor.query(GetCurrentProcess(), "preResume") && monitor.samples.size() == 1 &&
            monitor.peakPrivate != 0 && monitor.peakWorkingSet != 0 && monitor.samples[0].end >= monitor.samples[0].begin;
    if (mode == 2)
    {
        if (monitor.complete(true, 0, false)) return false;
        monitor.query(GetCurrentProcess(), "preResume");
        if (!monitor.complete(true, 0, false) || monitor.complete(false, 0, false) ||
            monitor.complete(true, 1, false) || monitor.complete(true, 0, true)) return false;
        monitor.unexpectedQueryError = true;
        if (monitor.complete(true, 0, false)) return false;
        monitor.unexpectedQueryError = false;
        monitor.runFailed = true;
        JsonWriter json;
        monitor.writeJson(json, false);
        return !monitor.complete(true, 0, false) && json.text().find("\"sampledPeaksAreLowerBounds\":true") != std::string::npos;
    }
    monitor.frequency = 1000;
    monitor.resume(100);
    ProcessMonitor::Sample sample;
    sample.begin = 110; sample.end = 112; sample.phase = "running";
    sample.memory.PrivateUsage = 42; sample.memory.WorkingSetSize = 21;
    monitor.add(sample);
    sample.begin = 210; sample.end = 213; sample.memory.PrivateUsage = 7;
    monitor.add(sample);
    if (monitor.peakPrivate != 42 || monitor.peakWorkingSet != 21 || monitor.queryTicks != 5 || monitor.gapMax != 100) return false;
    monitor.schedule(260);
    monitor.finish(350);
    if (monitor.missedIntervals != 3 || monitor.next != 300 || monitor.gapMax != 140) return false;
    monitor.samples.resize(ProcessMonitor::sampleLimit);
    try { monitor.add(sample); } catch (const std::exception&) { return true; }
    return false;
}

void waitHandle(HANDLE handle, DWORD timeout = gateTimeout)
{
    const ULONGLONG deadline = GetTickCount64() + timeout;
    for (;;)
    {
        if (InterlockedCompareExchange(&interrupted, 0, 0) != 0)
            throw std::runtime_error("interrupted");
        DWORD result = WaitForSingleObject(handle, 10);
        if (result == WAIT_OBJECT_0)
            return;
        if (result == WAIT_FAILED)
            throw winError("WaitForSingleObject");
        if (GetTickCount64() >= deadline)
            throw std::runtime_error("bounded wait expired");
    }
}

void readPipe(HANDLE pipe, HANDLE peer, void* destination, DWORD length, DWORD timeout = gateTimeout)
{
    const ULONGLONG deadline = GetTickCount64() + timeout;
    DWORD total = 0;
    while (total < length)
    {
        if (InterlockedCompareExchange(&interrupted, 0, 0) != 0)
            throw std::runtime_error("interrupted");
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
            throw winError("PeekNamedPipe");
        if (available != 0)
        {
            DWORD received = 0;
            DWORD amount = std::min(available, length - total);
            if (!ReadFile(pipe, static_cast<unsigned char*>(destination) + total, amount, &received, nullptr) || received == 0)
                throw winError("ReadFile");
            total += received;
        }
        else
        {
            DWORD result = WaitForSingleObject(peer == nullptr ? GetCurrentProcess() : peer, 10);
            if (result == WAIT_OBJECT_0)
                throw std::runtime_error("child exited before protocol message completed");
            if (result == WAIT_FAILED)
                throw winError("pipe peer wait");
        }
        if (GetTickCount64() >= deadline)
            throw std::runtime_error("pipe protocol deadline expired");
    }
}

void writePipe(HANDLE pipe, const void* source, DWORD length)
{
    DWORD written = 0;
    if (!WriteFile(pipe, source, length, &written, nullptr) || written != length)
        throw winError("WriteFile");
}

struct FixtureRecord
{
    DWORD allocTid = 0;
    DWORD freeTid = 0;
    std::uint64_t newAddress = 0;
    std::uint64_t mallocAddress = 0;
    std::uint64_t grownAddress = 0;
    std::uint64_t newSize = 0;
    std::uint64_t mallocSize = 0;
    std::uint64_t grownSize = 0;
};

struct GateMessage
{
    DWORD magic = protocolMagic;
    DWORD stage = 0;
    DWORD error = 0;
    DWORD pid = 0;
    std::uint64_t timestamp = 0;
    std::array<FixtureRecord, 4> records{};
};
static_assert(sizeof(GateMessage) * 5 < 4096);

__declspec(noinline) void touchBuffer(void* buffer, std::size_t size)
{
    auto* bytes = static_cast<volatile unsigned char*>(buffer);
    for (std::size_t index = 0; index < size; ++index)
        bytes[index] = static_cast<unsigned char>(index & 255);
}

__declspec(noinline) unsigned char* newBuffer(std::size_t size)
{
    auto* buffer = new unsigned char[size];
    touchBuffer(buffer, size);
    return buffer;
}

__declspec(noinline) void* mallocBuffer(std::size_t size)
{
    void* buffer = std::malloc(size);
    if (buffer == nullptr)
        throw std::bad_alloc();
    touchBuffer(buffer, size);
    return buffer;
}

__declspec(noinline) void* growBuffer(void* previous, std::size_t size)
{
    void* buffer = std::realloc(previous, size);
    if (buffer == nullptr)
        throw std::bad_alloc();
    touchBuffer(buffer, size);
    return buffer;
}

struct Worker
{
    FixtureRecord record;
    Handle start;
    Handle grow;
    Handle done;
    Handle thread;
    unsigned char* newPointer = nullptr;
    void* mallocPointer = nullptr;
    DWORD error = 0;
};

unsigned int __stdcall workerMain(void* context)
{
    auto& worker = *static_cast<Worker*>(context);
    try
    {
        worker.record.allocTid = GetCurrentThreadId();
        SetEvent(worker.done.value);
        waitHandle(worker.start.value);
        worker.newPointer = newBuffer(static_cast<std::size_t>(worker.record.newSize));
        worker.mallocPointer = mallocBuffer(static_cast<std::size_t>(worker.record.mallocSize));
        worker.record.newAddress = reinterpret_cast<std::uintptr_t>(worker.newPointer);
        worker.record.mallocAddress = reinterpret_cast<std::uintptr_t>(worker.mallocPointer);
        SetEvent(worker.done.value);
        waitHandle(worker.grow.value);
        worker.mallocPointer = growBuffer(worker.mallocPointer, static_cast<std::size_t>(worker.record.grownSize));
        worker.record.grownAddress = reinterpret_cast<std::uintptr_t>(worker.mallocPointer);
        SetEvent(worker.done.value);
        return 0;
    }
    catch (...)
    {
        worker.error = ERROR_FUNCTION_FAILED;
        SetEvent(worker.done.value);
        return 1;
    }
}

unsigned int __stdcall freeMain(void* context)
{
    auto& workers = *static_cast<std::array<Worker, 4>*>(context);
    for (auto& worker : workers)
    {
        worker.record.freeTid = GetCurrentThreadId();
        delete[] worker.newPointer;
        std::free(worker.mallocPointer);
        worker.newPointer = nullptr;
        worker.mallocPointer = nullptr;
    }
    return 0;
}

int fixture()
{
    GateMessage message;
    std::array<Worker, 4> workers;
    message.pid = GetCurrentProcessId();
    try
    {
        for (std::size_t index = 0; index < workers.size(); ++index)
        {
            auto& worker = workers[index];
            worker.record.newSize = 4093 + index * 113;
            worker.record.mallocSize = 8191 + index * 127;
            worker.record.grownSize = 16381 + index * 131;
            worker.start.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
            worker.grow.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
            worker.done.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
            if (!worker.start.value || !worker.grow.value || !worker.done.value)
                throw winError("CreateEventW");
            worker.thread.reset(reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, workerMain, &worker, 0, nullptr)));
            if (!worker.thread.value)
                throw std::runtime_error("worker creation failed");
        }
        for (DWORD stage = 0; stage < 4; ++stage)
        {
            if (stage < 3)
            {
                for (auto& worker : workers)
                {
                    waitHandle(worker.done.value);
                    if (worker.error != 0)
                        throw std::runtime_error("worker allocation failed");
                    message.records[static_cast<std::size_t>(&worker - workers.data())] = worker.record;
                }
            }
            message.stage = stage;
            message.timestamp = timestampNow();
            writePipe(GetStdHandle(STD_OUTPUT_HANDLE), &message, sizeof(message));
            DWORD command = 0;
            readPipe(GetStdHandle(STD_INPUT_HANDLE), nullptr, &command, sizeof(command), stage == 3 ? 60000 : gateTimeout);
            if (command != stage + 1)
                throw std::runtime_error("invalid parent command");
            if (stage == 0 || stage == 1)
            {
                for (auto& worker : workers)
                    if (!SetEvent(stage == 0 ? worker.start.value : worker.grow.value))
                        throw winError("SetEvent");
            }
            else if (stage == 2)
            {
                for (auto& worker : workers)
                    waitHandle(worker.thread.value);
                Handle freeThread(reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, freeMain, &workers, 0, nullptr)));
                if (!freeThread.value)
                    throw std::runtime_error("free thread creation failed");
                waitHandle(freeThread.value);
                for (std::size_t index = 0; index < workers.size(); ++index)
                    message.records[index] = workers[index].record;
            }
        }
        return 0;
    }
    catch (...)
    {
        message.error = ERROR_FUNCTION_FAILED;
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), &message, sizeof(message), &written, nullptr);
        ExitProcess(1);
    }
}

struct TraceProperties
{
    EVENT_TRACE_PROPERTIES properties{};
    wchar_t loggerName[128]{};
    wchar_t fileName[1024]{};
    ULONG extensions[6]{};
};

std::string hexValue(std::uint64_t value)
{
    char text[32]{};
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

std::string utf8(const std::wstring& text)
{
    auto result = utf16ToUtf8Strict(text);
    if (!result)
        throw winError("WideCharToMultiByte");
    return std::move(*result);
}

struct TraceData
{
    DWORD targetPid = 0;
    bool external = false;
    bool auditOnly = false;
    bool stacksRequested = true;
    std::uint64_t callbacks = 0, auditedHeapRecords = 0, auditedStackRecords = 0;
    std::uint64_t qpcFrequency = 0;
    std::map<unsigned int, std::uint64_t> heapOperations;
    std::vector<HeapEvent> events;
    StackMap stacks;
    std::map<std::string, unsigned int> raw;
    std::map<unsigned int, std::uint64_t> unsupported;
    std::map<unsigned int, std::uint64_t> metadata;
    std::string error;
    ULONG eventsLost = 0;
    ULONG buffersLost = 0;
    ULONGLONG deadline = 0;
};

constexpr std::uint64_t auditCallbackLimit = 8000000;
constexpr DWORD auditTimeout = 60000;

bool completeAudit(const TraceData& trace, bool exited, DWORD exitCode, bool consumed, bool stopped, bool error)
{
    const auto allocations = trace.heapOperations.find(33);
    return exited && exitCode == 0 && consumed && stopped && !error && trace.error.empty() &&
           trace.eventsLost == 0 && trace.buffersLost == 0 && trace.unsupported.empty() &&
           allocations != trace.heapOperations.end() && allocations->second != 0 &&
           (trace.stacksRequested ? trace.auditedStackRecords != 0 : trace.auditedStackRecords == 0) &&
           trace.callbacks <= auditCallbackLimit && trace.raw.size() <= 512 &&
           trace.events.empty() && trace.stacks.empty();
}

// The fields tdh.dll (Trace Data Helper) lists for record's event (name, input type, length,
// flags), for the message about an event that is unclassified or fails to decode. Each call loads
// tdh.dll, which asks the Windows Management Instrumentation service for the event's class:
// 0.12-0.35 s per heap event type on the development laptop (2026-12-10), so an event that decodes
// is never looked up.
std::string eventSchema(EVENT_RECORD* record)
{
    HMODULE module = LoadLibraryExW(L"tdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        return "TDH unavailable";
    using SchemaFunction = ULONG (WINAPI*)(PEVENT_RECORD, ULONG, PTDH_CONTEXT, PTRACE_EVENT_INFO, PULONG);
    auto function = reinterpret_cast<SchemaFunction>(GetProcAddress(module, "TdhGetEventInformation"));
    std::string result;
    if (function)
    {
        ULONG bytes = 0;
        ULONG status = function(record, 0, nullptr, nullptr, &bytes);
        if (status == ERROR_INSUFFICIENT_BUFFER && bytes <= 65536)
        {
            std::vector<unsigned char> storage(bytes);
            auto* information = reinterpret_cast<TRACE_EVENT_INFO*>(storage.data());
            status = function(record, 0, nullptr, information, &bytes);
            if (status == ERROR_SUCCESS && information->TopLevelPropertyCount <= 32 &&
                offsetof(TRACE_EVENT_INFO, EventPropertyInfoArray) + information->TopLevelPropertyCount * sizeof(EVENT_PROPERTY_INFO) <= bytes)
            {
                for (ULONG index = 0; index < information->TopLevelPropertyCount; ++index)
                {
                    const auto& property = information->EventPropertyInfoArray[index];
                    if (property.NameOffset >= bytes || property.NameOffset % sizeof(wchar_t) != 0)
                        continue;
                    const auto* name = reinterpret_cast<const wchar_t*>(storage.data() + property.NameOffset);
                    std::size_t capacity = (bytes - property.NameOffset) / sizeof(wchar_t);
                    std::size_t length = 0;
                    while (length < capacity && name[length] != 0)
                        ++length;
                    if (length == capacity)
                        continue;
                    result += utf8(std::wstring(name, length)) + ":type=" + std::to_string(property.nonStructType.InType) +
                        ":length=" + std::to_string(property.length) + ":flags=" + std::to_string(property.Flags) + ';';
                }
            }
        }
        if (result.empty())
            result = "TDH status=" + std::to_string(status);
    }
    else
        result = "TDH entrypoint unavailable";
    FreeLibrary(module);
    return result;
}

std::string payloadDiagnostic(EVENT_RECORD* record)
{
    std::string result = " payload=";
    for (std::size_t offset = 0; offset + 4 <= record->UserDataLength && offset < 64; offset += 4)
        result += hexValue(readValue(record->UserData, record->UserDataLength, offset, 4)) + ',';
    return result + " schema=" + eventSchema(record);
}

void insertStack(TraceData& trace, const StackKey& key, std::vector<std::uint64_t> stack)
{
    const std::size_t limit = trace.external ? 500000 : 100000;
    if (stack.empty() || stack.size() > 256 || trace.stacks.size() >= limit)
        throw std::runtime_error("empty or oversized stack evidence");
    auto& existing = trace.stacks[key];
    existing.insert(existing.end(), stack.begin(), stack.end());
    if (existing.size() > 512)
        throw std::runtime_error("oversized correlated stack evidence");
}

void WINAPI consumeEvent(EVENT_RECORD* record)
{
    auto& trace = *static_cast<TraceData*>(record->UserContext);
    const auto& header = record->EventHeader;
    const auto& descriptor = header.EventDescriptor;
    try
    {
        if (trace.auditOnly)
        {
            if (!trace.error.empty()) return;
            if (++trace.callbacks > auditCallbackLimit)
                throw std::runtime_error("audit callback bound exceeded (8000000)");
        }
        const std::string diagnostic = formatGuidLower(header.ProviderId) + "/opcode=" + std::to_string(descriptor.Opcode) +
            "/version=" + std::to_string(descriptor.Version) + "/length=" + std::to_string(record->UserDataLength) +
            "/flags=" + hexValue(header.Flags);
        if (trace.raw.size() >= 512 && trace.raw.count(diagnostic) == 0)
            throw std::runtime_error("too many raw event variants");
        ++trace.raw[diagnostic];
        if (!trace.error.empty())
            return;
        if (IsEqualGUID(header.ProviderId, stackProvider))
        {
            if (descriptor.Opcode != 32)
            {
                if (header.ProcessId == trace.targetPid)
                    throw std::runtime_error("unsupported cached StackWalk event: " + diagnostic);
                return;
            }
            if (record->UserDataLength < 16)
                throw std::runtime_error("truncated StackWalk header: " + diagnostic);
            const DWORD pid = static_cast<DWORD>(readValue(record->UserData, record->UserDataLength, 8, 4));
            if (pid != trace.targetPid)
                return;
            try
            {
                auto decoded = decodeStack(record->UserData, record->UserDataLength, pointerWidth(header.Flags), descriptor.Version);
                if (trace.auditOnly) ++trace.auditedStackRecords;
                else insertStack(trace, decoded.first, std::move(decoded.second));
            }
            catch (const std::exception& error)
            {
                throw std::runtime_error(diagnostic + ": " + error.what() + payloadDiagnostic(record));
            }
            return;
        }
        if (!IsEqualGUID(header.ProviderId, heapProvider) || header.ProcessId != trace.targetPid)
            return;
        const bool allocationOperation = descriptor.Opcode == 33 || descriptor.Opcode == 34 || descriptor.Opcode == 36;
        if (!allocationOperation && !trace.external)
            return;
        if (!allocationOperation && !heapMetadata(descriptor.Opcode) && descriptor.Opcode != 35)
        {
            if (trace.external)
            {
                if (trace.unsupported[descriptor.Opcode] == 0)
                    std::fprintf(stderr, "unclassified heap %s%s\n", diagnostic.c_str(), payloadDiagnostic(record).c_str());
                ++trace.unsupported[descriptor.Opcode];
            }
            return;
        }
        HeapEvent event;
        try
        {
            event = decodeHeap(record->UserData, record->UserDataLength, pointerWidth(header.Flags),
                               descriptor.Version, descriptor.Opcode);
        }
        catch (const std::exception& error)
        {
            throw std::runtime_error(diagnostic + ": " + error.what() + payloadDiagnostic(record));
        }
        if (!allocationOperation && (trace.auditOnly || descriptor.Opcode != 35))
            ++trace.metadata[descriptor.Opcode];
        if (!trace.auditOnly && header.TimeStamp.QuadPart <= 0)
            throw std::runtime_error("invalid raw heap QPC timestamp: " + diagnostic);
        event.timestamp = static_cast<std::uint64_t>(header.TimeStamp.QuadPart);
        event.pid = header.ProcessId;
        event.tid = header.ThreadId;
        for (USHORT index = 0; index < record->ExtendedDataCount; ++index)
        {
            const auto& extension = record->ExtendedData[index];
            if (extension.ExtType == EVENT_HEADER_EXT_TYPE_STACK_KEY32 || extension.ExtType == EVENT_HEADER_EXT_TYPE_STACK_KEY64)
                throw std::runtime_error("unsupported cached extended stack: " + diagnostic);
            if (extension.ExtType != EVENT_HEADER_EXT_TYPE_STACK_TRACE32 && extension.ExtType != EVENT_HEADER_EXT_TYPE_STACK_TRACE64)
                continue;
            const unsigned int width = extension.ExtType == EVENT_HEADER_EXT_TYPE_STACK_TRACE32 ? 4 : 8;
            if (extension.DataSize < 8 || (extension.DataSize - 8) % width != 0 || extension.DataSize > 8 + 256 * width)
                throw std::runtime_error("invalid extended stack layout: " + diagnostic);
            if (trace.auditOnly && extension.DataSize == 8)
                throw std::runtime_error("empty extended stack: " + diagnostic);
            const void* data = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(extension.DataPtr));
            readValue(data, extension.DataSize, 0, 8);
            for (std::size_t offset = 8; offset < extension.DataSize; offset += width)
            {
                const auto address = readValue(data, extension.DataSize, offset, width);
                if (!trace.auditOnly) event.stack.push_back(address);
            }
            if (trace.auditOnly) ++trace.auditedStackRecords;
        }
        if (trace.auditOnly)
        {
            ++trace.auditedHeapRecords;
            ++trace.heapOperations[descriptor.Opcode];
            return;
        }
        if (trace.events.size() >= (trace.external ? 500000u : 100000u))
            throw std::runtime_error("heap event bound exceeded");
        trace.events.push_back(std::move(event));
    }
    catch (const std::exception& error)
    {
        trace.error = error.what();
    }
    catch (...)
    {
        trace.error = "unknown ETL callback failure";
    }
}

ULONG WINAPI consumeBuffer(EVENT_TRACE_LOGFILEW* logfile)
{
    const auto& trace = *static_cast<TraceData*>(logfile->Context);
    return InterlockedCompareExchange(&interrupted, 0, 0) == 0 && GetTickCount64() < trace.deadline &&
           (!trace.auditOnly || trace.error.empty()) ? TRUE : FALSE;
}

bool ablationAuditSelfTest(unsigned int mode)
{
    TraceData trace;
    trace.auditOnly = trace.external = true;
    trace.targetPid = 123;
    if (mode == 1)
    {
        trace.heapOperations[33] = 1;
        trace.auditedStackRecords = 1;
        auto quality = [&] { return completeAudit(trace, true, 0, true, true, false); };
        if (!quality() || completeAudit(trace, false, 0, true, true, false) ||
            completeAudit(trace, true, 1, true, true, false) || completeAudit(trace, true, 0, false, true, false) ||
            completeAudit(trace, true, 0, true, false, false) || completeAudit(trace, true, 0, true, true, true)) return false;
        trace.eventsLost = 1;
        if (quality()) return false;
        trace.eventsLost = 0;
        trace.buffersLost = 1;
        if (quality()) return false;
        trace.buffersLost = 0;
        trace.unsupported[53] = 1;
        if (quality()) return false;
        trace.unsupported.clear();
        trace.heapOperations[33] = 0;
        if (quality()) return false;
        trace.heapOperations[33] = 1;
        trace.auditedStackRecords = 0;
        if (quality()) return false;
        trace.stacksRequested = false;
        if (!quality()) return false;
        trace.auditedStackRecords = 1;
        if (quality()) return false;
        trace.auditedStackRecords = 0;
        trace.error = "decode failure";
        return !quality();
    }
    EVENT_RECORD record{};
    record.UserContext = &trace;
    record.EventHeader.ProviderId = heapProvider;
    record.EventHeader.ProcessId = trace.targetPid;
    record.EventHeader.Flags = EVENT_HEADER_FLAG_64_BIT_HEADER;
    std::array<std::uint64_t, 8> payload{7, 40, 100};
    record.UserData = payload.data();
    record.UserDataLength = 28;
    record.EventHeader.EventDescriptor.Opcode = 33;
    if (mode == 2)
    {
        record.UserDataLength = 27;
        consumeEvent(&record);
        if (trace.error.empty() || trace.auditedHeapRecords != 0) return false;
        trace.error.clear();
        record.UserDataLength = 28;
        record.EventHeader.Flags = 0;
        consumeEvent(&record);
        if (trace.error.empty()) return false;
        trace.error.clear();
        record.EventHeader.Flags = EVENT_HEADER_FLAG_64_BIT_HEADER;
        record.EventHeader.ProviderId = stackProvider;
        record.EventHeader.EventDescriptor.Opcode = 32;
        record.EventHeader.EventDescriptor.Version = 3;
        payload[1] = trace.targetPid;
        record.UserDataLength = 32;
        consumeEvent(&record);
        if (trace.error.empty() || trace.auditedStackRecords != 0) return false;
        trace.error.clear();
        trace.callbacks = auditCallbackLimit;
        consumeEvent(&record);
        return trace.error == "audit callback bound exceeded (8000000)" && trace.events.empty() && trace.stacks.empty();
    }
    for (unsigned int index = 0; index < 500001; ++index) consumeEvent(&record);
    if (!trace.error.empty() || trace.heapOperations[33] != 500001) return false;
    record.EventHeader.EventDescriptor.Opcode = 34;
    record.UserDataLength = 44;
    consumeEvent(&record);
    record.EventHeader.EventDescriptor.Opcode = 36;
    record.UserDataLength = 20;
    consumeEvent(&record);
    for (unsigned int opcode : {32u, 35u, 37u, 42u, 43u, 44u})
    {
        record.EventHeader.EventDescriptor.Opcode = static_cast<UCHAR>(opcode);
        const bool handleOnly = opcode == 35 || opcode == 43 || opcode == 44;
        record.EventHeader.EventDescriptor.Version = handleOnly ? 2 : 3;
        record.UserDataLength = handleOnly ? 8 : opcode == 32 ? 36 : 60;
        consumeEvent(&record);
    }
    record.EventHeader.ProviderId = stackProvider;
    record.EventHeader.EventDescriptor.Opcode = 32;
    record.EventHeader.EventDescriptor.Version = 2;
    record.UserDataLength = 32;
    payload[1] = trace.targetPid;
    consumeEvent(&record);
        return completeAudit(trace, true, 0, true, true, false) && trace.auditedHeapRecords == 500009 &&
            trace.auditedStackRecords == 1 && trace.heapOperations[34] == 1 && trace.heapOperations[36] == 1 && trace.metadata.size() == 6 &&
           trace.events.empty() && trace.stacks.empty();
}

bool callbackTimestampSelfTest()
{
    TraceData trace;
    trace.external = true;
    trace.targetPid = 123;
    EVENT_RECORD record{};
    record.UserContext = &trace;
    record.EventHeader.ProviderId = heapProvider;
    record.EventHeader.ProcessId = trace.targetPid;
    record.EventHeader.Flags = EVENT_HEADER_FLAG_64_BIT_HEADER;
    record.EventHeader.EventDescriptor.Opcode = 33;
    std::array<std::uint64_t, 4> payload{7, 40, 100, 0};
    record.UserData = payload.data();
    record.UserDataLength = 28;
    for (const auto timestamp : {0ll, -1ll})
    {
        record.EventHeader.TimeStamp.QuadPart = timestamp;
        trace.error.clear();
        consumeEvent(&record);
        if (!trace.error.starts_with("invalid raw heap QPC timestamp:") || !trace.events.empty()) return false;
    }
    record.EventHeader.TimeStamp.QuadPart = 42;
    trace.error.clear();
    consumeEvent(&record);
    return trace.error.empty() && trace.events.size() == 1 && trace.events.front().timestamp == 42;
}

void consumeTrace(const std::wstring& path, TraceData& trace)
{
    trace.deadline = GetTickCount64() + (trace.auditOnly ? auditTimeout : gateTimeout);
    EVENT_TRACE_LOGFILEW logfile{};
    logfile.LogFileName = const_cast<wchar_t*>(path.c_str());
    logfile.ProcessTraceMode = PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    logfile.EventRecordCallback = consumeEvent;
    logfile.BufferCallback = consumeBuffer;
    logfile.Context = &trace;
    TRACEHANDLE consumer = OpenTraceW(&logfile);
    if (consumer == INVALID_PROCESSTRACE_HANDLE)
        throw winError("OpenTraceW");
    if (!trace.auditOnly)
    {
        try { trace.qpcFrequency = qpcTraceFrequency(logfile.LogfileHeader); }
        catch (...) { CloseTrace(consumer); throw; }
    }
    ULONG status = ProcessTrace(&consumer, 1, nullptr, nullptr);
    ULONG closeStatus = CloseTrace(consumer);
    trace.eventsLost = std::max(trace.eventsLost, logfile.LogfileHeader.EventsLost);
    trace.buffersLost = std::max(trace.buffersLost, logfile.LogfileHeader.BuffersLost);
    if (trace.auditOnly && !trace.error.empty()) throw std::runtime_error(trace.error);
    if (trace.auditOnly && (GetTickCount64() >= trace.deadline || InterlockedCompareExchange(&interrupted, 0, 0) != 0))
        throw std::runtime_error("offline audit deadline expired or interrupted");
    if (status != ERROR_SUCCESS)
        throw winError("ProcessTrace", status);
    if (closeStatus != ERROR_SUCCESS)
        throw winError("CloseTrace", closeStatus);
    if (!trace.error.empty())
        throw std::runtime_error(trace.error);
    if (trace.auditOnly) return;
    correlateStacks(trace.events, trace.stacks);
    std::stable_sort(trace.events.begin(), trace.events.end(), [](const auto& left, const auto& right) {
        return left.timestamp < right.timestamp;
    });
}

struct Snapshot
{
    GateMessage message;
    std::uint64_t privateCommit = 0;
    std::uint64_t workingSet = 0;
    std::uint64_t actualLive = 0;
    std::uint64_t expectedLive = 0;
};

// The stack of one heap event, and whether one of its frames names the allocation site the fixture
// expects. frames: each pc with its symbol, leaf first.
struct StackEvidence {
    unsigned int opcode;
    std::uint64_t address;
    std::string expectedSite;
    bool matched;
    std::vector<std::pair<std::uint64_t, std::string>> frames;
};

struct Capture
{
    Handle child;
    Handle childThread;
    Handle input;
    Handle output;
    TRACEHANDLE session = 0;
    TraceProperties trace;
    TraceData data;
    std::array<Snapshot, 4> snapshots{};
    unsigned int gates = 0;
    bool childDone = false;
    bool symbolsStarted = false;
    bool operationsMatch = false;
    bool stacksMatch = false;
    bool gatesMatch = false;
    bool peakMatch = false;
    bool success = false;
    bool tracing = true;
    bool stacksRequested = true;
    bool noDebugHeapOverride = false;
    std::uint64_t executableBase = 0;
    std::uint64_t executableSize = 0;
    std::uint64_t actualPeak = 0;
    std::uint64_t expectedPeak = 0;
    unsigned int allocations = 0;
    unsigned int reallocations = 0;
    unsigned int frees = 0;
    unsigned int crossThreadFrees = 0;
    std::vector<StackEvidence> evidence;
    std::string error;
    std::wstring path;
    DWORD pid = 0;
    ~Capture()
    {
        if (session != 0)
        {
            ULONG status = ControlTraceW(session, nullptr, &trace.properties, EVENT_TRACE_CONTROL_STOP);
            std::fprintf(stderr, "cleanup ControlTraceW(stop): %lu\n", status);
        }
        if (symbolsStarted)
            SymCleanup(child.value);
        if (child.value && !childDone && WaitForSingleObject(child.value, 0) == WAIT_TIMEOUT)
        {
            TerminateProcess(child.value, 1);
            WaitForSingleObject(child.value, gateTimeout);
        }
    }
    void stop()
    {
        if (session == 0)
            return;
        ULONG status = ControlTraceW(session, nullptr, &trace.properties, EVENT_TRACE_CONTROL_STOP);
        std::fprintf(stderr, "ControlTraceW(stop): %lu; eventsLost=%lu; logBuffersLost=%lu\n",
                     status, trace.properties.EventsLost, trace.properties.LogBuffersLost);
        data.eventsLost = trace.properties.EventsLost;
        data.buffersLost = trace.properties.LogBuffersLost;
        if (status != ERROR_SUCCESS)
            throw winError("ControlTraceW(stop)", status);
        session = 0;
    }
};

struct Attributes
{
    std::vector<unsigned char> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    Attributes() = default;
    Attributes(const Attributes&) = delete;
    Attributes& operator=(const Attributes&) = delete;
    ~Attributes() { if (list) DeleteProcThreadAttributeList(list); }
};

void startChild(Capture& capture, const std::wstring& executable, std::wstring command,
                HANDLE childInput, HANDLE childOutput, DWORD flags, wchar_t* environment = nullptr)
{
    Attributes attributes;
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    attributes.storage.resize(bytes);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.storage.data());
    if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes))
        throw winError("InitializeProcThreadAttributeList");
    attributes.list = list;
    HANDLE inherited[]{childInput, childOutput};
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr))
        throw winError("UpdateProcThreadAttribute(handle list)");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = childInput;
    startup.StartupInfo.hStdOutput = childOutput;
    startup.StartupInfo.hStdError = childOutput;
    startup.lpAttributeList = list;
    PROCESS_INFORMATION information{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | flags | (environment ? CREATE_UNICODE_ENVIRONMENT : 0),
                        environment, nullptr,
                        &startup.StartupInfo, &information))
        throw winError("CreateProcessW");
    capture.child.reset(information.hProcess);
    capture.childThread.reset(information.hThread);
    capture.pid = information.dwProcessId;
    capture.data.targetPid = capture.pid;
}

void createChild(Capture& capture, const std::wstring& executable)
{
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE childInput = nullptr;
    HANDLE parentInput = nullptr;
    if (!CreatePipe(&childInput, &parentInput, &security, 4096))
        throw winError("CreatePipe(stdin)");
    Handle inputEnd(childInput);
    capture.input.reset(parentInput);
    HANDLE parentOutput = nullptr;
    HANDLE childOutput = nullptr;
    if (!CreatePipe(&parentOutput, &childOutput, &security, 4096))
        throw winError("CreatePipe(stdout)");
    Handle outputEnd(childOutput);
    capture.output.reset(parentOutput);
    if (!SetHandleInformation(parentInput, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(parentOutput, HANDLE_FLAG_INHERIT, 0))
        throw winError("SetHandleInformation");
    startChild(capture, executable, commandArgument(executable) + L" memory --fixture", childInput, childOutput, 0);
}

std::vector<ULONG> buildHeapExtensions(DWORD pid, bool stacks)
{
    if (stacks) return {0x00020006, 0x00020002, pid, 0x00030003, 0x1021, 0x1022};
    return {0x00010003, 0x00020002, pid};
}

void startTrace(Capture& capture)
{
    auto& trace = capture.trace;
    auto& properties = trace.properties;
    properties.Wnode.BufferSize = sizeof(trace);
    properties.Wnode.Guid = heapProvider;
    properties.Wnode.ClientContext = 1;
    properties.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    properties.BufferSize = 64;
    properties.MinimumBuffers = capture.data.auditOnly ? 128 : capture.data.external ? 32 : 4;
    properties.MaximumBuffers = capture.data.auditOnly ? 512 : capture.data.external ? 128 : 4;
    properties.LogFileMode = EVENT_TRACE_FILE_MODE_SEQUENTIAL | EVENT_TRACE_INDEPENDENT_SESSION_MODE;
    properties.LoggerNameOffset = offsetof(TraceProperties, loggerName);
    properties.LogFileNameOffset = offsetof(TraceProperties, fileName);
    if (capture.path.size() >= std::size(trace.fileName))
        throw std::runtime_error("ETL path exceeds trace property capacity");
    wcscpy_s(trace.fileName, capture.path.c_str());
    const auto extensions = buildHeapExtensions(capture.pid, capture.stacksRequested);
    std::copy(extensions.begin(), extensions.end(), trace.extensions);
    properties.EnableFlags = 0x80ff0000u | static_cast<ULONG>(offsetof(TraceProperties, extensions));
    TRACEHANDLE ownedSession = 0;
    ULONG status = StartTraceW(&ownedSession, sessionName, &properties);
    std::fprintf(stderr, "StartTraceW: %lu; childPid=%lu\n", status, capture.pid);
    // StartTraceW's documentation: "Only users with administrative privileges, users in the
    // Performance Log Users group, and services running as LocalSystem, LocalService,
    // NetworkService can control event tracing sessions." A token with Performance Log Users and
    // Administrators deny-only got error 5 here; the same user's own token started the trace.
    if (status == ERROR_ACCESS_DENIED)
        throw std::runtime_error("StartTraceW: Windows error 5 (access denied): a heap trace needs Performance Log Users "
                                 "membership or an elevated Administrators token");
    if (status != ERROR_SUCCESS)
        throw winError(status == ERROR_ALREADY_EXISTS ? "session collision (not stopped)" : "StartTraceW", status);
    capture.session = ownedSession;
}

void receiveGate(Capture& capture, DWORD stage)
{
    auto& snapshot = capture.snapshots[stage];
    readPipe(capture.output.value, capture.child.value, &snapshot.message, sizeof(snapshot.message));
    if (snapshot.message.magic != protocolMagic || snapshot.message.pid != capture.pid || snapshot.message.error != 0 ||
        snapshot.message.stage != stage || (stage > 0 && snapshot.message.timestamp <= capture.snapshots[stage - 1].message.timestamp))
        throw std::runtime_error("invalid gate or child error " + std::to_string(snapshot.message.error));
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (!K32GetProcessMemoryInfo(capture.child.value, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
        throw winError("K32GetProcessMemoryInfo");
    snapshot.privateCommit = counters.PrivateUsage;
    snapshot.workingSet = counters.WorkingSetSize;
    for (std::size_t worker = 0; worker < snapshot.message.records.size(); ++worker)
    {
        const auto& record = snapshot.message.records[worker];
        if (record.newSize != 4093 + worker * 113 || record.mallocSize != 8191 + worker * 127 ||
            record.grownSize != 16381 + worker * 131)
            throw std::runtime_error("invalid fixture sizes at gate");
        if (stage == 1 || stage == 2)
            snapshot.expectedLive += record.newSize + (stage == 1 ? record.mallocSize : record.grownSize);
    }
    capture.expectedPeak = capture.snapshots[2].expectedLive;
    ++capture.gates;
    std::fprintf(stderr, "gate %lu: privateCommit=%llu; workingSet=%llu\n", stage,
                 static_cast<unsigned long long>(snapshot.privateCommit), static_cast<unsigned long long>(snapshot.workingSet));
}

void sendCommand(Capture& capture, DWORD command)
{
    writePipe(capture.input.value, &command, sizeof(command));
}

std::string symbolFor(Capture& capture, std::uint64_t address, bool verifiedDirectPdb = false)
{
    if (address < capture.executableBase || address - capture.executableBase >= capture.executableSize)
        return {};
    alignas(SYMBOL_INFO) std::array<unsigned char, sizeof(SYMBOL_INFO) + MAX_SYM_NAME> storage{};
    auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage.data());
    symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
    symbol->MaxNameLen = MAX_SYM_NAME;
    DWORD64 displacement = 0;
    if (!SymFromAddr(capture.child.value, address, &displacement, symbol))
        return {};
    IMAGEHLP_MODULEW64 module{};
    module.SizeOfStruct = sizeof(module);
    if (!SymGetModuleInfoW64(capture.child.value, address, &module) || module.SymType != SymPdb ||
        (!verifiedDirectPdb && module.PdbUnmatched) || module.DbgUnmatched)
        throw std::runtime_error("missing or mismatched executable PDB");
    return std::string(symbol->Name, symbol->NameLen);
}

// Writes sourceFile and sourceLine as members of the open object: the recorded location, or null
// for both when there is none (an empty file name or line 0). json: the writer, inside an object.
// file: UTF-8.
void writeSourceLocation(JsonWriter& json, const std::string& file, DWORD line)
{
    if (file.empty() || line == 0)
        json.key("sourceFile").null().key("sourceLine").null();
    else
        json.key("sourceFile").string(file).key("sourceLine").integer(line);
}

bool sourceLocationSelfTest()
{
    auto written = [](const std::string& file, DWORD line) {
        JsonWriter json;
        json.beginObject();
        writeSourceLocation(json, file, line);
        return json.endObject().text();
    };
    const std::string file = "C:\\recorded\\a\"file.cpp";
    const auto missing = written("", 0);
    return missing == "{\"sourceFile\":null,\"sourceLine\":null}" && written(file, 0) == missing && written("", 42) == missing &&
           written(file, 42) == "{\"sourceFile\":\"C:\\\\recorded\\\\a\\\"file.cpp\",\"sourceLine\":42}";
}

bool stackEvidence(Capture& capture, const HeapEvent& event, const char* expectedSite)
{
    StackEvidence evidence{ event.opcode, event.address, expectedSite, false, {} };
    for (auto address : event.stack)
    {
        std::string symbol = symbolFor(capture, address);
        if (symbol.find(expectedSite) != std::string::npos)
            evidence.matched = true;
        evidence.frames.emplace_back(address, std::move(symbol));
    }
    const bool found = evidence.matched;
    capture.evidence.push_back(std::move(evidence));
    return found;
}

void analyze(Capture& capture, const std::wstring& executable)
{
    const auto& records = capture.snapshots[3].message.records;
    std::wstring directory = executable.substr(0, executable.find_last_of(L"\\/"));
    std::wstring pdb = executable.substr(0, executable.find_last_of(L'.')) + L".pdb";
    if (GetFileAttributesW(pdb.c_str()) == INVALID_FILE_ATTRIBUTES)
        throw std::runtime_error("missing local PDB beside executable");
    std::array<HMODULE, 1024> modules{};
    DWORD needed = 0;
    if (!K32EnumProcessModules(capture.child.value, modules.data(), sizeof(modules), &needed) ||
        needed == 0 || needed > sizeof(modules))
        throw winError("K32EnumProcessModules");
    MODULEINFO module{};
    if (!K32GetModuleInformation(capture.child.value, modules[0], &module, sizeof(module)))
        throw winError("K32GetModuleInformation");
    capture.executableBase = reinterpret_cast<std::uintptr_t>(module.lpBaseOfDll);
    capture.executableSize = module.SizeOfImage;
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                  SYMOPT_IGNORE_NT_SYMPATH | SYMOPT_EXACT_SYMBOLS | SYMOPT_DISABLE_SYMSRV_AUTODETECT);
    if (!SymInitializeW(capture.child.value, directory.c_str(), TRUE))
        throw winError("SymInitializeW(local directory only)");
    capture.symbolsStarted = true;
    bool allStacks = true;
    std::vector<HeapEvent> fixtureEvents;
    std::array<DWORD, 4> workerTids{};
    for (std::size_t worker = 0; worker < records.size(); ++worker)
    {
        const auto& expected = records[worker];
        if (expected.newSize != 4093 + worker * 113 || expected.mallocSize != 8191 + worker * 127 ||
            expected.grownSize != 16381 + worker * 131 || expected.newAddress == 0 || expected.mallocAddress == 0 ||
            expected.grownAddress == 0 || expected.allocTid == 0 || expected.freeTid == 0 || expected.allocTid == expected.freeTid)
            throw std::runtime_error("invalid fixture ground truth");
        if (std::find(workerTids.begin(), workerTids.end(), expected.allocTid) != workerTids.end() ||
            expected.freeTid != records[0].freeTid)
            throw std::runtime_error("fixture must have four distinct workers and one separate freeing thread");
        workerTids[worker] = expected.allocTid;
        const auto& allocatedRecord = capture.snapshots[1].message.records[worker];
        const auto& grownRecord = capture.snapshots[2].message.records[worker];
        if (allocatedRecord.newAddress != expected.newAddress || allocatedRecord.mallocAddress != expected.mallocAddress ||
            grownRecord.grownAddress != expected.grownAddress || allocatedRecord.allocTid != expected.allocTid ||
            grownRecord.allocTid != expected.allocTid)
            throw std::runtime_error("fixture ground truth changed between gates");
        const auto ready = capture.snapshots[0].message.timestamp;
        const auto allocated = capture.snapshots[1].message.timestamp;
        const auto grown = capture.snapshots[2].message.timestamp;
        const auto freed = capture.snapshots[3].message.timestamp;
        const HeapEvent* newEvent = findOperation(capture.data.events, 33, expected.newAddress, expected.newSize, expected.allocTid, ready, allocated);
        const HeapEvent* mallocEvent = findOperation(capture.data.events, 33, expected.mallocAddress, expected.mallocSize, expected.allocTid, ready, allocated);
        if (!newEvent || !mallocEvent)
            throw std::runtime_error("missing fixture allocation address/size/thread match; worker=" + std::to_string(worker));
        fixtureEvents.push_back(*newEvent);
        fixtureEvents.push_back(*mallocEvent);
        allStacks = stackEvidence(capture, *newEvent, "newBuffer") && allStacks;
        allStacks = stackEvidence(capture, *mallocEvent, "mallocBuffer") && allStacks;
        const HeapEvent* growEvent = findOperation(capture.data.events, 34, expected.grownAddress, expected.grownSize, expected.allocTid,
                                                 allocated, grown, mallocEvent->heap);
        if (growEvent)
        {
            if (growEvent->oldAddress != expected.mallocAddress || growEvent->oldSize != expected.mallocSize)
                throw std::runtime_error("fixture realloc old address/size mismatch");
            fixtureEvents.push_back(*growEvent);
            allStacks = stackEvidence(capture, *growEvent, "growBuffer") && allStacks;
        }
        else
        {
            const HeapEvent* replacement = findOperation(capture.data.events, 33, expected.grownAddress, expected.grownSize, expected.allocTid,
                                                         allocated, grown, mallocEvent->heap);
            const HeapEvent* release = findOperation(capture.data.events, 36, expected.mallocAddress, 0, expected.allocTid,
                                                     allocated, grown, mallocEvent->heap);
            if (!replacement || !release)
                throw std::runtime_error("missing fixture realloc or alloc/free replacement; worker=" + std::to_string(worker));
            fixtureEvents.push_back(*replacement);
            fixtureEvents.push_back(*release);
            allStacks = stackEvidence(capture, *replacement, "growBuffer") && allStacks;
        }
        const HeapEvent* newFree = findOperation(capture.data.events, 36, expected.newAddress, 0, expected.freeTid, grown, freed, newEvent->heap);
        const HeapEvent* mallocFree = findOperation(capture.data.events, 36, expected.grownAddress, 0, expected.freeTid, grown, freed, mallocEvent->heap);
        if (!newFree || !mallocFree)
            throw std::runtime_error("missing cross-thread fixture free; worker=" + std::to_string(worker));
        fixtureEvents.push_back(*newFree);
        fixtureEvents.push_back(*mallocFree);
    }
    std::stable_sort(fixtureEvents.begin(), fixtureEvents.end(), [](const auto& left, const auto& right) {
        return left.timestamp < right.timestamp;
    });
    LifetimeTracker tracker;
    std::size_t cursor = 0;
    for (auto& snapshot : capture.snapshots)
    {
        while (cursor < fixtureEvents.size() && fixtureEvents[cursor].timestamp <= snapshot.message.timestamp)
            tracker.apply(fixtureEvents[cursor++]);
        snapshot.actualLive = tracker.bytes;
    }
    capture.actualPeak = tracker.peak;
    capture.expectedPeak = capture.snapshots[2].expectedLive;
    capture.allocations = tracker.allocations;
    capture.reallocations = tracker.reallocations;
    capture.frees = tracker.frees;
    capture.crossThreadFrees = tracker.crossThreadFrees;
    capture.operationsMatch = tracker.live.empty() && tracker.crossThreadFrees == 8;
    capture.stacksMatch = allStacks;
    capture.gatesMatch = std::all_of(capture.snapshots.begin(), capture.snapshots.end(), [](const auto& snapshot) {
        return snapshot.actualLive == snapshot.expectedLive;
    });
    capture.peakMatch = tracker.reallocations == 4 ? tracker.peak == capture.expectedPeak : tracker.peak >= capture.expectedPeak;
    if (!allStacks)
        throw std::runtime_error("missing allocation-site stack symbol (local PDB must match executable)");
    if (!capture.gatesMatch || !capture.operationsMatch || !capture.peakMatch)
        throw std::runtime_error("fixture lifetime replay does not match ground truth");
}

std::string captureJson(const Capture& capture)
{
    JsonWriter json;
    json.beginObject().key("captureComplete").boolean(capture.success);
    json.key("error").string(capture.error).key("etl").string(utf8(capture.path));
    json.key("childPid").integer(capture.pid).key("heapEvents").integer(capture.data.events.size());
    json.key("eventsLost").integer(capture.data.eventsLost).key("logBuffersLost").integer(capture.data.buffersLost);
    json.key("checks").beginObject();
    json.key("operations").boolean(capture.operationsMatch).key("allocationStacks").boolean(capture.stacksMatch);
    json.key("gateLiveBytes").boolean(capture.gatesMatch).key("peakGateBound").boolean(capture.peakMatch);
    json.key("noEventLoss").boolean(capture.data.eventsLost == 0 && capture.data.buffersLost == 0).endObject();
    json.key("fixtureCapturedCounts").beginObject().key("alloc").integer(capture.allocations);
    json.key("realloc").integer(capture.reallocations).key("free").integer(capture.frees);
    json.key("crossThreadFree").integer(capture.crossThreadFrees).endObject();
    json.key("actualPeakLiveBytes").integer(capture.actualPeak);
    json.key("expectedPeakGateLiveBytes").integer(capture.expectedPeak);
    json.key("executableBase").string(hexValue(capture.executableBase));
    json.key("controllerOrigin").string("Microsoft PerfView ETWKernelControl.cs a4f670e3e728bea7576d19e9ef3be1771fbe394d StartWindowsHeapSession/SaveExtensions");
    json.key("timeline").beginArray();
    constexpr const char* stages[]{"ready", "allocated", "reallocated", "freed"};
    for (unsigned int index = 0; index < capture.gates; ++index)
    {
        const auto& snapshot = capture.snapshots[index];
        json.beginObject().key("gate").string(stages[index]).key("qpc").integer(snapshot.message.timestamp);
        json.key("privateCommitBytes").integer(snapshot.privateCommit).key("workingSetBytes").integer(snapshot.workingSet);
        json.key("actualFixtureLiveBytes").integer(snapshot.actualLive);
        json.key("expectedFixtureLiveBytes").integer(snapshot.expectedLive).endObject();
    }
    json.endArray().key("stackEvidence").beginArray();
    for (const auto& evidence : capture.evidence) {
        json.beginObject().key("opcode").integer(evidence.opcode).key("address").string(hexValue(evidence.address));
        json.key("expectedSite").string(evidence.expectedSite).key("matched").boolean(evidence.matched);
        json.key("frames").beginArray();
        for (const auto& [address, symbol] : evidence.frames)
            json.beginObject().key("pc").string(hexValue(address)).key("symbol").string(symbol).endObject();
        json.endArray().endObject();
    }
    json.endArray().key("rawEventVariants").beginArray();
    for (const auto& [variant, count] : capture.data.raw)
        json.beginObject().key("variant").string(variant).key("count").integer(count).endObject();
    json.endArray().key("groundTruth").beginArray();
    if (capture.gates == 4)
    {
        for (const auto& record : capture.snapshots[3].message.records)
        {
            json.beginObject().key("allocTid").integer(record.allocTid).key("freeTid").integer(record.freeTid);
            json.key("newAddress").string(hexValue(record.newAddress)).key("newSize").integer(record.newSize);
            json.key("mallocAddress").string(hexValue(record.mallocAddress)).key("mallocSize").integer(record.mallocSize);
            json.key("grownAddress").string(hexValue(record.grownAddress)).key("grownSize").integer(record.grownSize);
            json.endObject();
        }
    }
    json.endArray().endObject();
    return json.text();
}

int runCapture(const std::wstring& executable, const std::wstring& path)
{
    Capture capture;
    capture.path = path;
    try
    {
        Handle reservation(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (reservation.value == INVALID_HANDLE_VALUE)
            throw winError("ETL output collision or unusable path (not overwritten)");
        reservation.reset();
        createChild(capture, executable);
        startTrace(capture);
        if (ResumeThread(capture.childThread.value) == static_cast<DWORD>(-1))
            throw winError("ResumeThread");
        capture.childThread.reset();
        for (DWORD stage = 0; stage < 4; ++stage)
        {
            receiveGate(capture, stage);
            if (stage < 3)
                sendCommand(capture, stage + 1);
        }
        capture.stop();
        std::fputs("consuming completed ETL while child remains alive\n", stderr);
        consumeTrace(path, capture.data);
        analyze(capture, executable);
        if (!completeCapture(capture.data.events.size(), capture.operationsMatch, capture.stacksMatch, capture.gatesMatch,
                             capture.data.eventsLost, capture.data.buffersLost, !capture.data.error.empty()))
            throw std::runtime_error("capture incomplete or event loss detected");
        sendCommand(capture, 4);
        waitHandle(capture.child.value);
        DWORD exitCode = 0;
        if (!GetExitCodeProcess(capture.child.value, &exitCode) || exitCode != 0)
            throw std::runtime_error("child did not exit successfully");
        capture.childDone = true;
        capture.success = true;
    }
    catch (const std::exception& error)
    {
        capture.error = error.what();
        std::fprintf(stderr, "capture failed: %s\n", error.what());
        try { capture.stop(); }
        catch (const std::exception& stopError) { capture.error += "; " + std::string(stopError.what()); }
    }
    std::puts(captureJson(capture).c_str());
    return capture.success ? 0 : 1;
}

std::wstring localPath(std::wstring path)
{
    if (path.starts_with(L"\\\\?\\")) path.erase(0, 4);
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/') ||
        !((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')))
        throw std::runtime_error("launch requires an absolute local drive path (no UNC/network paths)");
    const std::wstring root = path.substr(0, 2) + L"\\";
    const UINT type = GetDriveTypeW(root.c_str());
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_RAMDISK)
        throw std::runtime_error("launch requires a local disk; network/unknown drive refused");
    std::array<wchar_t, 32768> absolute{};
    const auto length = GetFullPathNameW(path.c_str(), static_cast<DWORD>(absolute.size()), absolute.data(), nullptr);
    if (length == 0 || length >= absolute.size()) throw winError("GetFullPathNameW(local path)");
    path.assign(absolute.data(), length);
    for (std::size_t end = 3; end <= path.size(); ++end)
    {
        if (end != path.size() && path[end] != L'\\' && path[end] != L'/') continue;
        const auto attributes = GetFileAttributesW(path.substr(0, end).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) throw winError("GetFileAttributesW(local path component)");
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            throw std::runtime_error("launch refuses reparse path components before opening executable or symbols");
    }
    return path;
}

std::wstring filePath(HANDLE file)
{
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()),
                                                 FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (length == 0 || length >= path.size()) throw winError("GetFinalPathNameByHandleW(debug hFile)");
    return std::wstring(path.data(), length);
}

void createLoggedChild(Capture& capture, const std::wstring& executable, const std::wstring& command,
                       const std::wstring& log, bool debugger, bool noDebugHeap)
{
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (input.value == INVALID_HANDLE_VALUE) throw winError("CreateFileW(NUL stdin)");
    Handle output(CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (output.value == INVALID_HANDLE_VALUE) throw winError("target log collision or unusable path (not overwritten)");
    std::vector<wchar_t> environment;
    if (noDebugHeap)
    {
        InheritedEnvironment inherited;
        environment = noDebugHeapEnvironment(inherited.block);
    }
    startChild(capture, executable, command, input.value, output.value, debugger ? DEBUG_ONLY_THIS_PROCESS : 0,
               noDebugHeap ? environment.data() : nullptr);
}

struct NoDebugTarget
{
    Capture& capture;
    std::wstring executable, command, targetLog;
    std::uint64_t resumedQpc = 0, endedQpc = 0;
    DWORD exitCode = STILL_ACTIVE;
    bool exited = false;
    explicit NoDebugTarget(Capture& owner) : capture(owner) {}
    NoDebugTarget(const NoDebugTarget&) = delete;
    NoDebugTarget& operator=(const NoDebugTarget&) = delete;
    ~NoDebugTarget() { cleanup(); }

    void create(const std::wstring& path, const std::wstring& arguments)
    {
        executable = localPath(path);
        command = arguments;
        targetLog = capture.path + L".target.log";
        createLoggedChild(capture, executable, command, targetLog, false, false);
    }

    bool observeExit(DWORD waitMs = 0)
    {
        const DWORD result = WaitForSingleObject(capture.child.value, waitMs);
        if (result == WAIT_TIMEOUT) return false;
        if (result != WAIT_OBJECT_0) throw winError("WaitForSingleObject(monitor)");
        if (!GetExitCodeProcess(capture.child.value, &exitCode)) throw winError("GetExitCodeProcess(monitor)");
        endedQpc = timestampNow();
        exited = true;
        capture.childDone = true;
        return true;
    }

    void run(ProcessMonitor& monitor, DWORD timeout, HANDLE cancelInput = nullptr)
    {
        monitor.query(capture.child.value, "preResume");
        resumedQpc = timestampNow();
        monitor.resume(resumedQpc);
        if (ResumeThread(capture.childThread.value) == static_cast<DWORD>(-1)) throw winError("ResumeThread(monitor)");
        const auto deadline = resumedQpc + monitor.ticks(timeout);
        for (;;)
        {
            pollCancellation(cancelInput);
            if (InterlockedCompareExchange(&interrupted, 0, 0) != 0) throw std::runtime_error("monitor interrupted");
            if (observeExit()) break;
            if (timestampNow() >= deadline) throw std::runtime_error("monitor timeout deadline expired");
            monitor.periodic(capture.child.value, "running");
            if (observeExit(monitor.waitMs(deadline))) break;
        }
        monitor.finish(endedQpc);
        if (endedQpc >= deadline) throw std::runtime_error("monitor timeout deadline expired at exit observation");
    }

    void cleanup() noexcept
    {
        if (!capture.child.value || capture.childDone) return;
        try
        {
            if (observeExit()) return;
            if (!TerminateProcess(capture.child.value, ERROR_CANCELLED) && !observeExit())
                throw winError("TerminateProcess(owned monitor)");
            if (!exited && !observeExit(gateTimeout)) throw std::runtime_error("owned monitor cleanup did not signal within 15 seconds");
        }
        catch (const std::exception& error)
        {
            if (!capture.error.empty()) capture.error += "; ";
            capture.error += error.what();
        }
    }
};

std::string monitorReportJson(const Capture& capture, const NoDebugTarget& target, const ProcessMonitor& monitor,
                              const ExperimentOptions& options)
{
    const bool complete = monitor.complete(target.exited, target.exitCode, !capture.error.empty());
    JsonWriter json;
    json.beginObject().key("schemaVersion").integer(1).key("mode").string("monitor");
    json.key("monitoringComplete").boolean(complete).key("error").string(capture.error);
    json.key("heapTracing").boolean(false).key("debugger").boolean(false);
    json.key("attributionAvailable").boolean(false).key("noDebugHeapOverride").boolean(false);
    json.key("output").string(utf8(capture.path)).key("targetPath").string(utf8(target.executable));
    json.key("targetCommand").string(utf8(target.command)).key("targetLog").string(utf8(target.targetLog));
    json.key("childPid").integer(capture.pid).key("childExitCode");
    writeIntegerOrNull(json, target.exited, target.exitCode);
    json.key("timeoutMs").integer(options.timeout).key("childExitQpc");
    writeIntegerOrNull(json, target.exited, target.endedQpc);
    json.key("resumeToExitMs");
    writeMillisecondsOrNull(json, target.exited && target.resumedQpc, monitor.milliseconds(target.endedQpc - target.resumedQpc));
    json.key("monitor");
    monitor.writeJson(json, complete);
    json.endObject();
    return json.text() + "\n";
}

bool monitorChildSelfTest()
{
    std::array<wchar_t, 32768> executable{};
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (length == 0 || length >= executable.size()) throw winError("GetModuleFileNameW(monitor test)");
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    Handle output(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (input.value == INVALID_HANDLE_VALUE || output.value == INVALID_HANDLE_VALUE) throw winError("NUL(monitor test)");
    Capture capture;
    capture.tracing = false;
    NoDebugTarget target(capture);
    startChild(capture, executable.data(), commandArgument(executable.data()) + L" memory --help", input.value, output.value, 0);
    ProcessMonitor monitor;
    target.run(monitor, 60000);
    const auto json = monitorReportJson(capture, target, monitor, ExperimentOptions{});
    return monitor.complete(target.exited, target.exitCode, !capture.error.empty()) && capture.childDone &&
        capture.session == 0 && !capture.symbolsStarted && WaitForSingleObject(capture.child.value, 0) == WAIT_OBJECT_0 &&
        json.starts_with("{\"schemaVersion\":1,\"mode\":\"monitor\"") && json.find("captureTiming") == std::string::npos &&
        json.find("\"attributionAvailable\":false") != std::string::npos;
}

void stdWriteFile(HANDLE file, const std::string& text)
{
    std::size_t offset = 0;
    while (offset < text.size())
    {
        const DWORD bytes = static_cast<DWORD>(std::min<std::size_t>(text.size() - offset, 65536));
        DWORD written = 0;
        if (!WriteFile(file, text.data() + offset, bytes, &written, nullptr) || written == 0)
            throw winError("WriteFile(JSON UTF-8)");
        offset += written;
    }
}

int runMonitor(const std::wstring& executable, const std::wstring& command, const std::wstring& path,
               const ExperimentOptions& options)
{
    Capture capture;
    capture.path = path;
    capture.tracing = false;
    NoDebugTarget target(capture);
    target.executable = executable; target.command = command; target.targetLog = path + L".target.log";
    ProcessMonitor monitor(options.interval);
    Handle report;
    try
    {
        report.reset(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (report.value == INVALID_HANDLE_VALUE) throw winError("monitor output collision or unusable path (not overwritten)");
        const HANDLE cancelInput = cancellationInput(options.cancelStdin);
        target.create(executable, command);
        target.run(monitor, options.timeout, cancelInput);
        if (target.exitCode != 0) throw std::runtime_error("target exited with code " + std::to_string(target.exitCode));
    }
    catch (const std::exception& error) { capture.error = error.what(); }
    target.cleanup();
    if (target.exited) monitor.finish(target.endedQpc);
    auto json = [&] {
        return monitorReportJson(capture, target, monitor, options);
    };
    std::string result = json();
    if (report.value != nullptr && report.value != INVALID_HANDLE_VALUE)
    {
        try { stdWriteFile(report.value, result); if (!FlushFileBuffers(report.value)) throw winError("FlushFileBuffers(monitor report)"); }
        catch (const std::exception& error)
        {
            if (!capture.error.empty()) capture.error += "; ";
            capture.error += error.what();
            result = json();
            LARGE_INTEGER zero{};
            try
            {
                if (!SetFilePointerEx(report.value, zero, nullptr, FILE_BEGIN) || !SetEndOfFile(report.value)) throw winError("reset owned monitor report");
                stdWriteFile(report.value, result);
            }
            catch (const std::exception& writeError) { std::fprintf(stderr, "failed JSON persistence: %s\n", writeError.what()); }
        }
    }
    stdWriteFile(GetStdHandle(STD_OUTPUT_HANDLE), result);
    return monitor.complete(target.exited, target.exitCode, !capture.error.empty()) ? 0 : 1;
}

bool stdinCancellationSelfTest(unsigned int mode)
{
    std::array<wchar_t, MAX_PATH> temporary{}, output{};
    std::array<wchar_t, 32768> executable{};
    if (!GetTempPathW(static_cast<DWORD>(temporary.size()), temporary.data()) ||
        !GetTempFileNameW(temporary.data(), L"mpc", 0, output.data()) ||
        !GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size())))
        throw winError("stdin cancellation test paths");
    if (!DeleteFileW(output.data())) throw winError("stdin cancellation test reservation");
    struct Restore
    {
        HANDLE input = GetStdHandle(STD_INPUT_HANDLE), output = GetStdHandle(STD_OUTPUT_HANDLE);
        LONG previous = InterlockedExchange(&interrupted, 0);
        std::wstring path;
        ~Restore()
        {
            SetStdHandle(STD_INPUT_HANDLE, input);
            SetStdHandle(STD_OUTPUT_HANDLE, output);
            InterlockedExchange(&interrupted, previous);
            DeleteFileW(path.c_str());
            DeleteFileW((path + L".target.log").c_str());
        }
    } restore;
    restore.path = output.data();
    Handle input, writer;
    if (mode < 4)
    {
        if (!CreatePipe(&input.value, &writer.value, nullptr, 0)) throw winError("CreatePipe(cancel test)");
        if (mode == 0)
        {
            const char byte = '\0';
            DWORD written = 0;
            if (!WriteFile(writer.value, &byte, 1, &written, nullptr) || written != 1) throw winError("WriteFile(cancel test)");
        }
        if (mode == 1 || mode == 3) writer.reset();
    }
    else
    {
        input.reset(CreateFileW(mode == 4 ? L"NUL" : executable.data(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (input.value == INVALID_HANDLE_VALUE) throw winError("CreateFileW(cancel test input)");
    }
    Handle silent(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (silent.value == INVALID_HANDLE_VALUE || !SetStdHandle(STD_INPUT_HANDLE, input.value) ||
        !SetStdHandle(STD_OUTPUT_HANDLE, silent.value)) throw winError("SetStdHandle(cancel test)");
    const wchar_t* arguments[]{L"p", L"--monitor", output.data(), L"--cancel-stdin", L"--", executable.data(), L"memory", L"--help"};
    const wchar_t* legacy[]{L"p", L"--monitor", output.data(), L"--", executable.data(), L"memory", L"--help"};
    const auto options = mode == 3 ? experimentOptions(static_cast<int>(std::size(legacy)), legacy) :
                                   experimentOptions(static_cast<int>(std::size(arguments)), arguments);
    std::wstring target = executable.data(), command = commandArgument(target) + L" memory --help";
    if (mode < 2)
    {
        std::array<wchar_t, MAX_PATH> system{};
        const UINT length = GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
        if (!length || length >= system.size()) throw winError("GetSystemDirectoryW(cancel test)");
        target = std::wstring(system.data(), length) + L"\\ping.exe";
        command = commandArgument(target) + L" -n 2 -w 1000 127.0.0.1";
    }
    const int status = runMonitor(target, command, output.data(), options);
    Handle report(CreateFileW(output.data(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    std::array<char, 65536> buffer{};
    DWORD bytes = 0;
    if (report.value == INVALID_HANDLE_VALUE || !ReadFile(report.value, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes, nullptr))
        throw winError("ReadFile(cancel test report)");
    report.reset();
    const std::string json(buffer.data(), bytes);
    const bool normal = mode == 2 || mode == 3;
    if (status != (normal ? 0 : 1) || json.find(normal ? "\"monitoringComplete\":true" : "\"monitoringComplete\":false") == std::string::npos)
        return false;
    if (mode >= 4)
        return json.find("--cancel-stdin requires redirected pipe stdin") != std::string::npos &&
            json.find("\"childPid\":0") != std::string::npos && GetFileAttributesW((restore.path + L".target.log").c_str()) == INVALID_FILE_ATTRIBUTES;
    if (!normal && (json.find("monitor interrupted") == std::string::npos ||
                    json.find("\"childExitCode\":1223") == std::string::npos ||
                    InterlockedCompareExchange(&interrupted, 0, 0) == 0)) return false;
    const std::string key = "\"childPid\":";
    const auto position = json.find(key);
    if (position == std::string::npos) return false;
    const DWORD pid = static_cast<DWORD>(std::stoul(json.substr(position + key.size())));
    if (pid == 0) return false;
    Handle child(OpenProcess(SYNCHRONIZE, FALSE, pid));
    return child.value ? WaitForSingleObject(child.value, 0) == WAIT_OBJECT_0 : GetLastError() == ERROR_INVALID_PARAMETER;
}

struct Image
{
    DWORD size = 0;
    GUID pdbSignature{};
    DWORD pdbAge = 0;
    bool codeView = false;
    DWORD entryPoint = 0; // AddressOfEntryPoint, relative to the image base
    WORD machine = 0;     // the file header's Machine: IMAGE_FILE_MACHINE_AMD64, _I386, ...
    bool clrHeader = false; // a .NET assembly's: its COM descriptor directory is not empty
};

Image readImage(HANDLE file, bool requireCodeView)
{
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length) || length.QuadPart <= 0) throw winError("GetFileSizeEx(PE)");
    auto read = [&](std::uint64_t offset, void* destination, DWORD bytes)
    {
        if (offset > static_cast<std::uint64_t>(length.QuadPart) ||
            bytes > static_cast<std::uint64_t>(length.QuadPart) - offset)
            throw std::runtime_error("truncated PE image");
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        DWORD received = 0;
        if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN) ||
            !ReadFile(file, destination, bytes, &received, nullptr) || received != bytes)
            throw winError("ReadFile(PE headers)");
    };
    IMAGE_DOS_HEADER dos{};
    read(0, &dos, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0)
        throw std::runtime_error("invalid PE DOS header");
    const auto ntOffset = static_cast<std::uint64_t>(dos.e_lfanew);
    DWORD signature = 0;
    read(ntOffset, &signature, sizeof(signature));
    if (signature != IMAGE_NT_SIGNATURE) throw std::runtime_error("invalid PE NT signature");
    IMAGE_FILE_HEADER header{};
    read(ntOffset + sizeof(signature), &header, sizeof(header));
    const auto optionalOffset = ntOffset + sizeof(signature) + sizeof(header);
    WORD magic = 0;
    read(optionalOffset, &magic, sizeof(magic));
    Image image;
    image.machine = header.Machine;
    IMAGE_DATA_DIRECTORY debug{};
    if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC && header.SizeOfOptionalHeader >= sizeof(IMAGE_OPTIONAL_HEADER64))
    {
        IMAGE_OPTIONAL_HEADER64 optional{};
        read(optionalOffset, &optional, sizeof(optional));
        image.size = optional.SizeOfImage;
        image.entryPoint = optional.AddressOfEntryPoint;
        if (optional.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_DEBUG)
            debug = optional.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
        if (optional.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR)
            image.clrHeader = optional.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].Size != 0;
    }
    else if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC && header.SizeOfOptionalHeader >= sizeof(IMAGE_OPTIONAL_HEADER32))
    {
        IMAGE_OPTIONAL_HEADER32 optional{};
        read(optionalOffset, &optional, sizeof(optional));
        image.size = optional.SizeOfImage;
        image.entryPoint = optional.AddressOfEntryPoint;
        if (optional.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_DEBUG)
            debug = optional.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
        if (optional.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR)
            image.clrHeader = optional.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR].Size != 0;
    }
    else throw std::runtime_error("unsupported PE optional header");
    if (image.size == 0) throw std::runtime_error("empty PE image size");
    if (!requireCodeView) return image;
    if (header.NumberOfSections == 0 || header.NumberOfSections > 96 || debug.Size == 0 ||
        debug.Size > 64 * sizeof(IMAGE_DEBUG_DIRECTORY) || debug.Size % sizeof(IMAGE_DEBUG_DIRECTORY) != 0)
        throw std::runtime_error("missing or unsupported executable PE debug directory");
    std::uint64_t debugOffset = 0;
    for (WORD index = 0; index < header.NumberOfSections; ++index)
    {
        IMAGE_SECTION_HEADER section{};
        read(optionalOffset + header.SizeOfOptionalHeader + index * sizeof(section), &section, sizeof(section));
        if (debug.VirtualAddress >= section.VirtualAddress &&
            debug.VirtualAddress - section.VirtualAddress < section.SizeOfRawData &&
            debug.Size <= section.SizeOfRawData - (debug.VirtualAddress - section.VirtualAddress))
            debugOffset = static_cast<std::uint64_t>(section.PointerToRawData) + debug.VirtualAddress - section.VirtualAddress;
    }
    if (debugOffset == 0) throw std::runtime_error("PE debug directory not backed by file section");
    for (DWORD offset = 0; offset < debug.Size; offset += sizeof(IMAGE_DEBUG_DIRECTORY))
    {
        IMAGE_DEBUG_DIRECTORY entry{};
        read(debugOffset + offset, &entry, sizeof(entry));
        if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW) continue;
        struct CodeView { DWORD signature; GUID guid; DWORD age; };
        static_assert(sizeof(CodeView) == 24);
        if (entry.SizeOfData < sizeof(CodeView)) throw std::runtime_error("truncated PE CodeView record");
        CodeView record{};
        read(entry.PointerToRawData, &record, sizeof(record));
        if (record.signature != 0x53445352) throw std::runtime_error("executable needs an RSDS local PDB");
        image.pdbSignature = record.guid;
        image.pdbAge = record.age;
        image.codeView = true;
        break;
    }
    if (!image.codeView) throw std::runtime_error("missing executable CodeView PDB identity");
    return image;
}

struct DebugModule
{
    std::wstring path;
    std::uint64_t base = 0, size = 0, loaded = 0, unloaded = 0;
    bool executable = false;
};

struct DebugTarget
{
    Capture& capture;
    std::vector<DebugModule> modules;
    Image executableImage;
    std::wstring executable, command, targetLog;
    ULONGLONG started = 0, ended = 0;
    std::uint64_t createStartedQpc = 0, createdQpc = 0, resumedQpc = 0, endedQpc = 0;
    DWORD mainTid = 0, exitCode = STILL_ACTIVE;
    bool owned = false, exited = false, consumedLoader = false;
    bool windowDiagnostics = false;
    // Window only (breakAtEntry): a one-time int3 on the executable's entry point times the window
    // from when the target's own code starts, after the loader, DLL initialization and TLS
    // callbacks. entryAddress: where it is while armed, else UINTPTR_MAX, which no exception
    // address can be. entryByte: the instruction byte it replaced. entryQpc: when the main thread
    // reached it, 0 before.
    bool breakAtEntry = false;
    std::uintptr_t entryAddress = UINTPTR_MAX;
    BYTE entryByte = 0;
    std::uint64_t entryQpc = 0;
    explicit DebugTarget(Capture& owner) : capture(owner) {}
    DebugTarget(const DebugTarget&) = delete;
    DebugTarget& operator=(const DebugTarget&) = delete;
    ~DebugTarget() { cleanup(); }

    void create(const std::wstring& path, const std::wstring& arguments, bool noDebugHeap = false)
    {
        executable = localPath(path);
        command = arguments;
        targetLog = capture.path + L".target.log";
        started = GetTickCount64();
        if (capture.data.auditOnly) createStartedQpc = timestampNow();
        createLoggedChild(capture, executable, command, targetLog, true, noDebugHeap);
        owned = true;
        if (capture.data.auditOnly) createdQpc = timestampNow();
        mainTid = GetThreadId(capture.childThread.value);
    }

    const DebugModule* moduleAt(std::uint64_t address, std::uint64_t timestamp) const
    {
        for (auto module = modules.rbegin(); module != modules.rend(); ++module)
            if (address >= module->base && address - module->base < module->size &&
                timestamp >= module->loaded && (module->unloaded == 0 || timestamp < module->unloaded))
                return &*module;
        return nullptr;
    }

    void addModule(HANDLE file, const void* base, bool isExecutable)
    {
        if (modules.size() >= 4096) throw std::runtime_error("debug module mapping bound exceeded");
        DebugModule module;
        module.base = reinterpret_cast<std::uintptr_t>(base);
        module.loaded = isExecutable ? 0 : timestampNow();
        module.executable = isExecutable;
        if (file && file != INVALID_HANDLE_VALUE)
        {
            module.path = filePath(file);
            auto image = readImage(file, isExecutable && !capture.data.auditOnly);
            module.size = image.size;
            if (isExecutable) executableImage = image;
        }
        else if (isExecutable) throw std::runtime_error("missing executable CREATE_PROCESS debug hFile");
        for (auto& previous : modules)
            if (previous.base == module.base && previous.unloaded == 0) previous.unloaded = module.loaded;
        if (isExecutable)
        {
            executable = localPath(module.path);
            capture.executableBase = module.base;
            capture.executableSize = module.size;
        }
        modules.push_back(std::move(module));
    }

    // Writes value over the target's code byte at address and returns the byte it replaced.
    BYTE writeCodeByte(std::uintptr_t address, BYTE value)
    {
        auto* code = reinterpret_cast<void*>(address);
        BYTE previous = 0;
        if (!ReadProcessMemory(capture.child.value, code, &previous, 1, nullptr)) throw winError("ReadProcessMemory(entry point)");
        if (!WriteProcessMemory(capture.child.value, code, &value, 1, nullptr)) throw winError("WriteProcessMemory(entry point)");
        if (!FlushInstructionCache(capture.child.value, code, 1)) throw winError("FlushInstructionCache(entry point)");
        return previous;
    }

    // Arms the window's breakpoint on the executable's entry point. base: the image base
    // CREATE_PROCESS reported.
    void setEntryBreakpoint(const void* base)
    {
        if (executableImage.machine != IMAGE_FILE_MACHINE_AMD64 && executableImage.machine != IMAGE_FILE_MACHINE_I386)
            throw std::runtime_error("window supports x64 and x86 targets; this one's PE machine is " +
                                     hexValue(executableImage.machine));
        // The .NET Framework's x64 RegAsm.exe (AddressOfEntryPoint 0) and its x86 one (an entry
        // stub) both failed the breakpoint's WriteProcessMemory with Windows error 998.
        if (executableImage.clrHeader)
            throw std::runtime_error("window needs a native executable; this one is a .NET assembly (it has a CLR "
                                     "header)");
        entryAddress = reinterpret_cast<std::uintptr_t>(base) + executableImage.entryPoint;
        entryByte = writeCodeByte(entryAddress, 0xCC);
    }

    // Puts the entry point's instruction byte back, and the main thread, which the int3 left one
    // byte past it, back on it (only the initial thread calls the entry point), then disarms. An
    // x86 target's thread is stopped in 32-bit code, so its native `Rip` is its `Eip`: setting
    // `Rip` moved SysWOW64's hostname.exe back too, and it failed when left one byte on.
    void leaveEntryBreakpoint()
    {
        writeCodeByte(entryAddress, entryByte);
        CONTEXT context{};
        context.ContextFlags = CONTEXT_CONTROL;
        if (!GetThreadContext(capture.childThread.value, &context)) throw winError("GetThreadContext(entry point)");
        context.Rip = entryAddress;
        if (!SetThreadContext(capture.childThread.value, &context)) throw winError("SetThreadContext(entry point)");
        entryAddress = UINTPTR_MAX;
    }

    bool pump(bool record, DWORD timeout = 50)
    {
        DEBUG_EVENT event{};
        if (!WaitForDebugEventEx(&event, timeout))
        {
            if (GetLastError() == ERROR_SEM_TIMEOUT) return false;
            throw winError("WaitForDebugEventEx");
        }
        if (windowDiagnostics)
        {
            std::fprintf(stderr, "window: debug event received; code=%lu; tid=%lu; qpc=%llu\n",
                         event.dwDebugEventCode, event.dwThreadId, static_cast<unsigned long long>(timestampNow()));
            std::fflush(stderr);
        }
        DWORD disposition = event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT ? DBG_EXCEPTION_NOT_HANDLED : DBG_CONTINUE;
        try
        {
            if (event.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT)
            {
                const auto& information = event.u.CreateProcessInfo;
                Handle file(information.hFile);
                if (record) addModule(file.value, information.lpBaseOfImage, true);
                if (record && breakAtEntry) setEntryBreakpoint(information.lpBaseOfImage);
            }
            else if (event.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT)
            {
                Handle file(event.u.LoadDll.hFile);
                if (record) addModule(file.value, event.u.LoadDll.lpBaseOfDll, false);
            }
            else if (event.dwDebugEventCode == UNLOAD_DLL_DEBUG_EVENT && record)
            {
                const auto base = reinterpret_cast<std::uintptr_t>(event.u.UnloadDll.lpBaseOfDll);
                for (auto& module : modules)
                    if (module.base == base && module.unloaded == 0) module.unloaded = timestampNow();
            }
            else if (event.dwDebugEventCode == EXCEPTION_DEBUG_EVENT)
            {
                const auto& exception = event.u.Exception;
                const auto pc = reinterpret_cast<std::uintptr_t>(exception.ExceptionRecord.ExceptionAddress);
                if (pc == entryAddress && event.dwThreadId == mainTid) {
                    entryQpc = timestampNow();
                    leaveEntryBreakpoint();
                    disposition = DBG_CONTINUE;
                } else {
                    const auto* module = moduleAt(pc, timestampNow());
                    bool loader = false;
                    if (module && event.dwThreadId == mainTid) {
                        const auto leaf = module->path.substr(module->path.find_last_of(L"\\/") + 1);
                        loader = _wcsicmp(leaf.c_str(), L"ntdll.dll") == 0;
                    }
                    disposition = exceptionDisposition(exception.ExceptionRecord.ExceptionCode,
                                                       exception.dwFirstChance != 0, loader, consumedLoader);
                }
            }
            else if (event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT)
            {
                exitCode = event.u.ExitProcess.dwExitCode;
                ended = GetTickCount64();
                endedQpc = timestampNow();
                exited = true;
            }
        }
        catch (...)
        {
            if (!ContinueDebugEvent(event.dwProcessId, event.dwThreadId, disposition))
                std::fprintf(stderr, "ContinueDebugEvent after failure: %lu\n", GetLastError());
            throw;
        }
        if (!ContinueDebugEvent(event.dwProcessId, event.dwThreadId, disposition))
            throw winError("ContinueDebugEvent");
        if (windowDiagnostics)
        {
            std::fprintf(stderr, "window: debug event continued; code=%lu; tid=%lu; qpc=%llu\n",
                         event.dwDebugEventCode, event.dwThreadId, static_cast<unsigned long long>(timestampNow()));
            std::fflush(stderr);
        }
        if (event.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT)
        {
            const auto wait = WaitForSingleObject(capture.child.value, gateTimeout);
            if (wait != WAIT_OBJECT_0)
                throw std::runtime_error("continued debug exit did not signal owned process: wait=" + std::to_string(wait));
            capture.childDone = true;
        }
        return true;
    }

    template<typename Operation, typename Service>
    void controlTrace(Operation operation, Service service, HANDLE cancelInput, bool activating = false)
    {
        std::promise<void> completion;
        auto ready = completion.get_future();
        std::thread worker([&] {
            try { operation(); completion.set_value(); }
            catch (...) { completion.set_exception(std::current_exception()); }
        });
        std::exception_ptr failure;
        try
        {
            while (ready.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
            {
                if (!exited)
                {
                    pollCancellation(cancelInput);
                    if (InterlockedCompareExchange(&interrupted, 0, 0) != 0)
                        throw std::runtime_error(activating ? "trace activation interrupted" : "trace STOP interrupted");
                    if (GetTickCount64() - started >= 60000)
                        throw std::runtime_error(activating ? "trace activation deadline expired (60 seconds)" :
                                                            "trace STOP deadline expired (60 seconds)");
                    service(50);
                }
                else ready.wait_for(std::chrono::milliseconds(50));
                if (activating && exited) throw std::runtime_error("owned debug target exited during trace activation");
            }
        }
        catch (...)
        {
            failure = std::current_exception();
            cleanup();
        }
        worker.join();
        if (failure) std::rethrow_exception(failure);
        ready.get();
    }

    void startTracing(HANDLE cancelInput = nullptr)
    {
        controlTrace([&] { startTrace(capture); }, [&](DWORD timeout) { pump(true, timeout); }, cancelInput, true);
    }

    void run()
    {
        if (capture.data.auditOnly) resumedQpc = timestampNow();
        if (ResumeThread(capture.childThread.value) == static_cast<DWORD>(-1)) throw winError("ResumeThread(launch)");
        while (!exited)
        {
            if (InterlockedCompareExchange(&interrupted, 0, 0) != 0) throw std::runtime_error("launch interrupted");
            if (GetTickCount64() - started >= 60000) throw std::runtime_error("launch instrumentation deadline expired (60 seconds)");
            pump(true);
        }
    }

    void cleanup() noexcept
    {
        if (!owned || exited) return;
        try
        {
            if (!TerminateProcess(capture.child.value, ERROR_CANCELLED) &&
                WaitForSingleObject(capture.child.value, 0) != WAIT_OBJECT_0)
                throw winError("TerminateProcess(owned launch)");
            const auto deadline = GetTickCount64() + gateTimeout;
            while (!exited && GetTickCount64() < deadline) pump(false);
            if (!exited) throw std::runtime_error("owned debug target cleanup did not drain exit within 15 seconds");
        }
        catch (const std::exception& error)
        {
            std::fprintf(stderr, "launch cleanup failed: %s\n", error.what());
            if (!capture.error.empty()) capture.error += "; ";
            capture.error += error.what();
        }
    }
};

struct WindowState
{
    DWORD duration = 0;
    std::uint64_t traceStartRequested = 0, traceReady = 0, stopRequested = 0, stopReturned = 0, lastObserved = 0;
    WindowEnd reason = WindowEnd::None;
    bool stopped = false, childContinued = false;

    template<typename Operation, typename Service>
    void stop(Capture& capture, DebugTarget& target, Operation operation, Service service, HANDLE cancelInput)
    {
        stopRequested = timestampNow();
        std::fprintf(stderr, "window: stop requested; childPid=%lu; qpc=%llu; endReason=%s\n", capture.pid,
                     static_cast<unsigned long long>(stopRequested),
                     reason == WindowEnd::Duration ? "duration" : reason == WindowEnd::ProcessExited ? "processExited" : "failed");
        std::fflush(stderr);
        target.controlTrace(operation, service, cancelInput);
        stopReturned = timestampNow();
        std::fprintf(stderr, "window: stop returned; childPid=%lu; qpc=%llu\n", capture.pid,
                     static_cast<unsigned long long>(stopReturned));
        std::fflush(stderr);
        stopped = true;
        childContinued = reason == WindowEnd::Duration && !target.exited &&
            WaitForSingleObject(capture.child.value, 0) == WAIT_TIMEOUT;
    }

    void stop(Capture& capture, DebugTarget& target, HANDLE cancelInput = nullptr)
    {
        stop(capture, target, [&] { capture.stop(); }, [&](DWORD timeout) { target.pump(true, timeout); }, cancelInput);
    }

    // Writes the window's timings as an object. json: the writer, with a value due.
    void writeJson(JsonWriter& json, const ProcessMonitor& monitor, const DebugTarget& target) const
    {
        auto span = [&](std::uint64_t begin, std::uint64_t end) {
            writeMillisecondsOrNull(json, begin && end >= begin, monitor.milliseconds(end - begin));
        };
        json.beginObject().key("requestedDurationMs").integer(duration);
        json.key("endReason").string(reason == WindowEnd::Duration ? "duration" : reason == WindowEnd::ProcessExited ? "processExited"
                                                                                                                     : "failed");
        json.key("childContinuedAfterWindow").boolean(childContinued);
        json.key("traceStartRequestedQpc").integer(traceStartRequested);
        json.key("traceReadyQpc").integer(traceReady).key("resumeQpc").integer(target.resumedQpc);
        json.key("entryQpc");
        writeIntegerOrNull(json, target.entryQpc != 0, target.entryQpc);
        json.key("stopRequestedQpc").integer(stopRequested).key("stopReturnedQpc").integer(stopReturned);
        json.key("childExitQpc");
        writeIntegerOrNull(json, target.exited, target.endedQpc);
        json.key("lastObservedQpc");
        writeIntegerOrNull(json, lastObserved != 0, lastObserved);
        json.key("actualTraceActiveMs");
        span(traceReady, stopReturned);
        json.key("resumeToEntryMs");
        span(target.resumedQpc, target.entryQpc);
        json.key("resumeToStopRequestedMs");
        span(target.resumedQpc, stopRequested);
        json.key("stopLatencyMs");
        span(stopRequested, stopReturned);
        json.key("deadlineJitterMs");
        if (reason == WindowEnd::Duration)
            span(target.entryQpc + monitor.ticks(duration), stopRequested);
        else
            json.null();
        json.key("afterStopToExitMs");
        span(stopReturned, target.endedQpc);
        json.key("timingScope").string("QPC observation boundaries; actualTraceActiveMs is successful trace-start return to stop return, not exact event coverage. Requested duration starts at the target's entry point (entryQpc, a one-time breakpoint); the loader work before it is not counted. resumeToEntryMs is resume to entry point, which holds the loader work unless starting the heap trace ran it before resume (it did on Windows Server 2025). STOP flushing is awaited while servicing debug events; it can extend the prefix and delay samples. lastObservedQpc is the last retained heap-event timestamp, not a forced stop bound.");
        json.key("postWindowOverhead").string("Debugger remains attached through exit; heap-hook overhead after STOP is unmeasured, not claimed restored.");
        json.endObject();
    }
};

// One frame of an allocation stack as the report shows it. module: the path of the module holding
// pc, empty when none does (mapped is false then). moduleOffset: pc relative to that module's base.
// sourceFile and sourceLine: the recorded source location; empty and 0 when there is none.
struct FrameInfo {
    std::uint64_t pc = 0;
    std::string module;
    bool mapped = false;
    bool executable = false;
    std::uint64_t moduleOffset = 0;
    std::string symbol;
    std::string sourceFile;
    DWORD sourceLine = 0;
};

struct LaunchAnalysis
{
    Replay replay;
    bool matchingPdb = false;
    std::size_t resolvedAllocationStacks = 0, namedExeFrames = 0, unresolvedExeFrames = 0, unmappedFrames = 0;
    std::map<std::vector<std::uint64_t>, std::vector<FrameInfo>> frames;
    std::wstring pdb;
};

bool moduleMappingSelfTest()
{
    Capture capture;
    DebugTarget target(capture);
    target.modules.push_back({L"old.dll", 0x1000, 0x100, 10, 20, false});
    target.modules.push_back({L"new.dll", 0x1000, 0x100, 30, 0, false});
    const auto* old = target.moduleAt(0x1010, 15);
    const auto* current = target.moduleAt(0x1010, 30);
    return old && old->path == L"old.dll" && current && current->path == L"new.dll" &&
           target.moduleAt(0x1010, 25) == nullptr && target.moduleAt(0x1100, 30) == nullptr;
}

bool debugTraceControlSelfTest(unsigned int mode, bool stopping)
{
    std::array<wchar_t, 32768> executable{};
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (length == 0 || length >= executable.size()) throw winError("GetModuleFileNameW(trace start test)");
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    Handle output(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (input.value == INVALID_HANDLE_VALUE || output.value == INVALID_HANDLE_VALUE) throw winError("NUL(trace start test)");
    Capture capture;
    DebugTarget target(capture);
    startChild(capture, executable.data(), commandArgument(executable.data()) + L" memory --help",
               input.value, output.value, DEBUG_ONLY_THIS_PROCESS);
    target.owned = true;
    target.mainTid = GetThreadId(capture.childThread.value);
    target.started = GetTickCount64();
    Handle serviced(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!serviced.value) throw winError("CreateEventW(trace start test)");
    HANDLE pipeRead = nullptr, pipeWrite = nullptr;
    if (!CreatePipe(&pipeRead, &pipeWrite, nullptr, 0)) throw winError("CreatePipe(trace start test)");
    Handle cancelInput(pipeRead), cancelWriter(pipeWrite);
    struct RestoreInterruption
    {
        LONG previous;
        ~RestoreInterruption() { InterlockedExchange(&interrupted, previous); }
    } restore{InterlockedExchange(&interrupted, 0)};
    bool workerFinished = false, servicedWhileSuspended = false;
    std::uint64_t operationReturnedQpc = 0;
    WindowState window;
    window.reason = WindowEnd::Duration;
    DWORD suspendedCount = MAXDWORD, resumedCount = MAXDWORD;
    std::string failure;
    auto activate = [&] {
        if (mode == 6)
        {
            if (WaitForSingleObject(serviced.value, 100) != WAIT_TIMEOUT)
                throw std::runtime_error("injected STOP completion delay failed");
            workerFinished = true;
            operationReturnedQpc = timestampNow();
            return;
        }
        if (mode != 7 && !DebugBreakProcess(capture.child.value)) throw winError("DebugBreakProcess(trace control test)");
        const auto wait = WaitForSingleObject(mode < 2 ? serviced.value : capture.child.value, 1000);
        if (wait != WAIT_OBJECT_0) throw std::runtime_error("injected activation wait timed out");
        workerFinished = true;
        if (mode == 1) throw std::runtime_error("injected activation failure");
        operationReturnedQpc = timestampNow();
    };
    auto service = [&](DWORD timeout) {
        if (window.stopped || window.stopReturned != 0 || target.exited)
            throw std::runtime_error("debug service after STOP completion or target exit");
        if (!target.pump(true, timeout)) return;
        if (mode == 7) return;
        const auto suspended = SuspendThread(capture.childThread.value);
        if (suspended == static_cast<DWORD>(-1)) throw winError("SuspendThread(trace start test)");
        const auto resumed = ResumeThread(capture.childThread.value);
        suspendedCount = suspended;
        resumedCount = resumed;
        servicedWhileSuspended = suspended == 1 && resumed == 2;
        if (mode == 2) throw std::runtime_error("injected debug pump failure");
        if (!SetEvent(serviced.value)) throw winError("SetEvent(trace start test)");
        if (mode == 3) cancelWriter.reset();
        else if (mode == 4) target.started = GetTickCount64() - 60000;
        else if (mode == 5) InterlockedExchange(&interrupted, 1);
    };
    if (mode == 6) target.run();
    if (mode == 7 && ResumeThread(capture.childThread.value) == static_cast<DWORD>(-1))
        throw winError("ResumeThread(trace STOP test)");
    try
    {
        if (stopping) window.stop(capture, target, activate, service, mode == 3 ? cancelInput.value : nullptr);
        else target.controlTrace(activate, service, mode == 3 ? cancelInput.value : nullptr, true);
    }
    catch (const std::exception& error) { failure = error.what(); }
    const bool stillSuspended = !target.exited && target.resumedQpc == 0 &&
        WaitForSingleObject(capture.child.value, 0) == WAIT_TIMEOUT;
    const bool mapped = !target.modules.empty() && target.modules.front().executable &&
        target.executableImage.codeView && capture.executableBase != 0 && capture.executableSize != 0;
    const bool cleanedBeforeReturn = target.exited && capture.childDone &&
        WaitForSingleObject(capture.child.value, 0) == WAIT_OBJECT_0;
    target.cleanup();
    if (mode >= 6)
        return failure.empty() && workerFinished && mapped && cleanedBeforeReturn && capture.error.empty() &&
            window.stopped && !window.childContinued && operationReturnedQpc != 0 &&
            window.stopReturned >= operationReturnedQpc && window.stopReturned >= target.endedQpc;
    if (!servicedWhileSuspended || !mapped || !workerFinished || !capture.error.empty())
        throw std::runtime_error("activation evidence: suspend=" + std::to_string(suspendedCount) +
            "; resume=" + std::to_string(resumedCount) + "; mapped=" + std::to_string(mapped) +
            "; workerFinished=" + std::to_string(workerFinished) + "; failure=" + failure + "; cleanup=" + capture.error);
    if (!workerFinished || !capture.error.empty() || target.exitCode != ERROR_CANCELLED) return false;
    if (stopping && (mode == 0 ? !window.stopped || !window.childContinued || operationReturnedQpc == 0 ||
        window.stopReturned < operationReturnedQpc : window.stopped || window.stopReturned != 0)) return false;
    if (mode == 0) return failure.empty() && servicedWhileSuspended && stillSuspended && mapped;
    if (mode == 1) return failure == "injected activation failure" && servicedWhileSuspended && stillSuspended && mapped;
    const auto expected = mode == 2 ? "injected debug pump failure" : mode == 4 ? "deadline" : "interrupted";
    return cleanedBeforeReturn && failure.find(expected) != std::string::npos;
}

bool debugCleanupSelfTest(CleanupTest mode)
{
    std::array<wchar_t, 32768> executable{};
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (length == 0 || length >= executable.size()) throw winError("GetModuleFileNameW(cleanup test)");
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    Handle output(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (input.value == INVALID_HANDLE_VALUE || output.value == INVALID_HANDLE_VALUE) throw winError("NUL(cleanup test)");
    Capture capture;
    DebugTarget target(capture);
    startChild(capture, executable.data(), commandArgument(executable.data()) + L" memory --help",
               input.value, output.value, DEBUG_ONLY_THIS_PROCESS);
    target.owned = true;
    target.mainTid = GetThreadId(capture.childThread.value);
    target.started = GetTickCount64() - (mode == CleanupTest::Deadline ? 60000 : 0);
    struct RestoreInterruption
    {
        LONG previous;
        ~RestoreInterruption() { InterlockedExchange(&interrupted, previous); }
    };
    bool rejected = mode == CleanupTest::Suspended;
    {
        RestoreInterruption restore{InterlockedExchange(&interrupted, mode == CleanupTest::Interrupted ? 1 : 0)};
        if (mode != CleanupTest::Suspended)
        {
            try { target.run(); }
            catch (const std::exception& error)
            {
                const std::string message = error.what();
                rejected = mode == CleanupTest::Deadline ? message.find("deadline") != std::string::npos :
                                                           message.find("interrupted") != std::string::npos;
            }
        }
    }
    target.cleanup();
    const auto wait = WaitForSingleObject(capture.child.value, 0);
    if (!rejected || !target.exited || target.exitCode != ERROR_CANCELLED || !capture.childDone ||
        !capture.error.empty() || wait != WAIT_OBJECT_0)
        throw std::runtime_error("cleanup evidence: rejected=" + std::to_string(rejected) +
            "; exited=" + std::to_string(target.exited) + "; exitCode=" + std::to_string(target.exitCode) +
            "; childDone=" + std::to_string(capture.childDone) + "; wait=" + std::to_string(wait) +
            "; error=" + capture.error);
    return rejected && target.exited && target.exitCode == ERROR_CANCELLED && capture.childDone &&
           capture.error.empty() && wait == WAIT_OBJECT_0;
}

void analyzeLaunch(Capture& capture, const DebugTarget& target, LaunchAnalysis& analysis)
{
    const auto& executable = target.executable;
    const auto directory = executable.substr(0, executable.find_last_of(L"\\/"));
    if (directory.find(L';') != std::wstring::npos)
        throw std::runtime_error("local symbol directory cannot contain a symbol-search path separator");
    analysis.pdb = localPath(executable.substr(0, executable.find_last_of(L'.')) + L".pdb");
    Handle pdbFile(CreateFileW(analysis.pdb.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (pdbFile.value == INVALID_HANDLE_VALUE) throw winError("required local executable PDB unavailable");
    analysis.pdb = localPath(filePath(pdbFile.value));
    if (!target.executableImage.codeView || capture.executableBase == 0)
        throw std::runtime_error("missing observed executable base or PE PDB identity");
    Handle imageFile(CreateFileW(executable.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (imageFile.value == INVALID_HANDLE_VALUE) throw winError("reopen captured local executable for offline symbols");
    localPath(filePath(imageFile.value));
    const auto image = readImage(imageFile.value, true);
    if (image.size != target.executableImage.size || image.pdbAge != target.executableImage.pdbAge ||
        !IsEqualGUID(image.pdbSignature, target.executableImage.pdbSignature))
        throw std::runtime_error("executable image changed since debug CREATE_PROCESS mapping");
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                  SYMOPT_IGNORE_NT_SYMPATH | SYMOPT_EXACT_SYMBOLS | SYMOPT_DISABLE_SYMSRV_AUTODETECT |
                  SYMOPT_IGNORE_CVREC | SYMOPT_NO_IMAGE_SEARCH | SYMOPT_LOAD_LINES);
    if (!SymInitializeW(capture.child.value, directory.c_str(), FALSE)) throw winError("SymInitializeW(offline local only)");
    capture.symbolsStarted = true;
    if (SymLoadModuleExW(capture.child.value, nullptr, analysis.pdb.c_str(), nullptr,
                        capture.executableBase, static_cast<DWORD>(capture.executableSize), nullptr, 0) == 0)
        throw winError("SymLoadModuleExW(explicit local PDB at observed base)");
    IMAGEHLP_MODULEW64 module{};
    module.SizeOfStruct = sizeof(module);
    if (!SymGetModuleInfoW64(capture.child.value, capture.executableBase, &module) ||
        !matchesLocalPdb(module, target.executableImage.pdbSignature, target.executableImage.pdbAge, true))
        throw std::runtime_error("local PDB missing or mismatched against executable RSDS GUID/age: symType=" +
            std::to_string(module.SymType) + "; pdbUnmatched=" + std::to_string(module.PdbUnmatched) +
            "; dbgUnmatched=" + std::to_string(module.DbgUnmatched) + "; loaded=" + formatGuidLower(module.PdbSig70) +
            "/" + std::to_string(module.PdbAge) + "; expected=" + formatGuidLower(target.executableImage.pdbSignature) +
            "/" + std::to_string(target.executableImage.pdbAge));
    const auto loadedPdb = localPath(module.LoadedPdbName);
    if (_wcsicmp(loadedPdb.c_str(), analysis.pdb.c_str()) != 0)
        throw std::runtime_error("loaded PDB path differs from explicit adjacent PDB");
    analysis.pdb = loadedPdb;
    analysis.matchingPdb = true;
}

void replayLaunch(Capture& capture, const DebugTarget& target, LaunchAnalysis& analysis)
{
    std::map<std::pair<std::size_t, std::uint64_t>, std::pair<FrameInfo, bool>> cache;
    for (auto& event : capture.data.events)
    {
        if (event.opcode == 33 || event.opcode == 34)
        {
            std::vector<FrameInfo> frames;
            bool resolved = false;
            for (const auto pc : event.stack)
            {
                const auto* mapping = target.moduleAt(pc, event.timestamp);
                const auto identity = mapping ? static_cast<std::size_t>(mapping - target.modules.data()) + 1 : 0;
                const auto offset = mapping ? pc - mapping->base : pc;
                event.groupStack.push_back(identity);
                event.groupStack.push_back(offset);
                const auto key = std::make_pair(identity, offset);
                auto found = cache.find(key);
                if (found == cache.end())
                {
                    const bool localExecutable = mapping && mapping->executable && analysis.matchingPdb;
                    const auto symbol = localExecutable ? symbolFor(capture, pc, true) : "";
                    IMAGEHLP_LINEW64 line{};
                    line.SizeOfStruct = sizeof(line);
                    DWORD displacement = 0;
                    const bool located = localExecutable && SymGetLineFromAddrW64(capture.child.value, pc, &displacement, &line);
                    FrameInfo frame;
                    frame.pc = pc;
                    frame.module = mapping ? utf8(mapping->path) : "";
                    frame.mapped = mapping != nullptr;
                    frame.executable = mapping && mapping->executable;
                    frame.moduleOffset = offset;
                    frame.symbol = symbol;
                    if (located && line.FileName) {
                        frame.sourceFile = utf8(line.FileName);
                        frame.sourceLine = line.LineNumber;
                    }
                    found = cache.emplace(key, std::make_pair(std::move(frame), !symbol.empty())).first;
                }
                if (!mapping) ++analysis.unmappedFrames;
                else if (mapping->executable)
                {
                    if (found->second.second) ++analysis.namedExeFrames;
                    else ++analysis.unresolvedExeFrames;
                }
                resolved = resolved || found->second.second;
                frames.push_back(found->second.first);
            }
            if (event.opcode == 33 && resolved) ++analysis.resolvedAllocationStacks;
            analysis.frames.emplace(event.groupStack.empty() ? event.stack : event.groupStack, std::move(frames));
        }
    }
    analysis.replay.applyAll(capture.data.events);
    for (const auto& [opcode, count] : capture.data.unsupported)
    {
        static_cast<void>(opcode);
        analysis.replay.unsupported += count;
    }
}

// Writes frame as an object. json: the writer, with a value due.
void writeFrame(JsonWriter& json, const FrameInfo& frame)
{
    json.beginObject().key("pc").string(hexValue(frame.pc)).key("module").string(frame.module);
    json.key("moduleOffset");
    if (frame.mapped)
        json.string(hexValue(frame.moduleOffset));
    else
        json.null();
    json.key("exeRelativePc");
    if (frame.mapped && frame.executable)
        json.string(hexValue(frame.moduleOffset));
    else
        json.null();
    json.key("symbol").string(frame.symbol);
    writeSourceLocation(json, frame.sourceFile, frame.sourceLine);
    json.endObject();
}

// Writes counts as an array of {"opcode","count"}. json: the writer, with a value due.
void writeOpcodeCounts(JsonWriter& json, const std::map<unsigned int, std::uint64_t>& counts)
{
    json.beginArray();
    for (const auto& [opcode, count] : counts)
        json.beginObject().key("opcode").integer(opcode).key("count").integer(count).endObject();
    json.endArray();
}

std::string launchJson(const Capture& capture, const DebugTarget& target, const LaunchAnalysis& analysis,
                       ULONGLONG totalCaptureMs, const WindowState* window = nullptr, const ProcessMonitor* monitor = nullptr)
{
    const auto& replay = analysis.replay;
    std::uint64_t firstObserved = 0, lastObserved = 0;
    for (const auto& event : capture.data.events)
    {
        if (event.timestamp == 0 || event.timestamp > INT64_MAX) continue;
        firstObserved = firstObserved == 0 ? event.timestamp : std::min(firstObserved, event.timestamp);
        lastObserved = std::max(lastObserved, event.timestamp);
    }
    const bool accountingComplete = capture.success && replay.complete();
    std::string error = capture.error;
    if (!replay.error.empty()) { if (!error.empty()) error += "; "; error += replay.error; }
    if (error.empty() && !accountingComplete) error = "observed accounting has gaps; aggregates are partial";
    const std::string liveField = window ? "windowEndObservedLiveBytes" : "endObservedLiveBytes";
    JsonWriter json;
    json.beginObject().key("schemaVersion").integer(1).key("mode").string(window ? "window" : "launch");
    json.key("captureComplete").boolean(capture.success);
    json.key("captureTiming").beginObject().key("qpcFrequency");
    writeIntegerOrNull(json, capture.data.qpcFrequency != 0, capture.data.qpcFrequency);
    json.key("firstObservedQpc");
    writeIntegerOrNull(json, firstObserved != 0, firstObserved);
    json.key("lastObservedQpc");
    writeIntegerOrNull(json, lastObserved != 0, lastObserved);
    json.key("frameOrder").string("leafToRoot");
    json.key("timeScope").string("allocation request timestamps, not CPU/function execution time").endObject();
    json.key("noDebugHeapOverride").boolean(capture.noDebugHeapOverride);
    json.key("accountingComplete").boolean(accountingComplete).key("aggregatesPartial").boolean(!accountingComplete);
    json.key("error").string(error);
    json.key("targetPath").string(utf8(target.executable)).key("targetCommand").string(utf8(target.command));
    json.key("childPid").integer(capture.pid).key("childExitCode");
    writeIntegerOrNull(json, target.exited, target.exitCode);
    json.key("targetElapsedMs").integer(target.started == 0 ? 0 : (target.ended == 0 ? GetTickCount64() : target.ended) - target.started);
    json.key("totalCaptureMs").integer(totalCaptureMs).key("etl").string(utf8(capture.path));
    json.key("targetLog").string(utf8(target.targetLog)).key("heapEvents").integer(capture.data.events.size());
    json.key("eventsLost").integer(capture.data.eventsLost).key("logBuffersLost").integer(capture.data.buffersLost);
    json.key("counts").beginObject().key("alloc").integer(replay.allocations).key("realloc").integer(replay.reallocations);
    json.key("free").integer(replay.frees).key("crossThreadFree").integer(replay.crossThreadFrees);
    json.key("movedRealloc").integer(replay.movedReallocs).endObject();
    json.key("peakObservedLiveBytes").integer(replay.peak).key(liveField).integer(replay.bytes);
    json.key("cumulativeAllocatedBytes").integer(replay.traffic);
    json.key("byteScope").string(window ? "startup window prefix only: observed requested heap bytes through trace STOP/flush; window-end live, peak and alloc/realloc traffic are not whole-process totals or process commit/working set; inconsistent/unmatched operations are skipped" : "observed requested heap bytes, not process commit/working set or full process total; traffic includes alloc/realloc requests, live replay skips inconsistent or unmatched operations");
    json.key("limitations").beginArray();
    json.string("pre-startup heaps and custom VirtualAlloc are not covered");
    json.string(window ? "observed allocations live at window end are not leaks; later frees are outside the captured prefix, and window end is not process exit" : "remaining observed allocations at process exit are not leaks: OS teardown need not emit individual frees");
    json.string("no fragmentation or leak claim");
    json.string("debug module load/unload QPC boundaries are debugger observation times; boundary frames may be unresolved");
    json.string("first/last request span covers valid observed alloc/realloc requests with stacks only, not function duration; null means no valid timestamp; incomplete accounting leaves partial groups");
    json.string("source locations are optional recorded PDB text, not verified source contents or inline call chains");
    json.endArray();
    json.key("traceBudget").beginObject().key("bufferKiB").integer(64);
    json.key("requestedMinimumBuffers").integer(32).key("requestedMaximumBuffers").integer(128);
    json.key("minimumBuffers").integer(capture.trace.properties.MinimumBuffers);
    json.key("maximumBuffers").integer(capture.trace.properties.MaximumBuffers);
    json.key("heapEventLimit").integer(500000).key("stackEventLimit").integer(500000);
    json.key("targetDeadlineMs").integer(60000).endObject();
    json.key("gaps").beginObject().key("unmatchedFree").integer(replay.unmatchedFree);
    json.key("unmatchedRealloc").integer(replay.unmatchedRealloc).key("duplicateOrInvalidAddress").integer(replay.duplicate);
    json.key("wrongOldSize").integer(replay.wrongOldSize).key("missingAllocationStack").integer(replay.missingStack);
    json.key("unsupportedLifetimeOperations").integer(replay.unsupported).key("unsupportedOpcodes");
    writeOpcodeCounts(json, capture.data.unsupported);
    json.endObject();
    json.key("heapLifecycle").beginObject().key("create").integer(replay.heapCreates);
    json.key("destroy").integer(replay.heapDestroys);
    json.key("initialCreateAfterAllocation").integer(replay.initialCreateAfterAllocation);
    json.key("destroyReleasedBytes").integer(replay.destroyReleasedBytes);
    json.key("destroyReleasedAllocations").integer(replay.destroyReleasedAllocations).key("metadata");
    writeOpcodeCounts(json, capture.data.metadata);
    json.endObject();
    json.key("localSymbols").beginObject().key("pdb").string(utf8(analysis.pdb)).key("matchingPdb").boolean(analysis.matchingPdb);
    json.key("resolvedObservedAllocationStacks").integer(analysis.resolvedAllocationStacks);
    json.key("namedExeFrames").integer(analysis.namedExeFrames);
    json.key("unresolvedExeFrames").integer(analysis.unresolvedExeFrames);
    json.key("unmappedFrames").integer(analysis.unmappedFrames).endObject();
    json.key("modules").beginArray();
    for (const auto& module : target.modules)
    {
        json.beginObject().key("path").string(utf8(module.path)).key("base").string(hexValue(module.base));
        json.key("size").integer(module.size).key("executable").boolean(module.executable);
        json.key("loadedQpc").integer(module.loaded).key("unloadedQpc").integer(module.unloaded).endObject();
    }
    json.endArray().key("allocationStackGroups").beginArray();
    for (const auto& [stack, group] : replay.groups)
    {
        json.beginObject().key("allocationCount").integer(group.count).key("trafficBytes").integer(group.traffic);
        json.key(liveField).integer(group.live).key("peakObservedLiveBytes").integer(group.peak);
        json.key("firstRequestQpc");
        writeIntegerOrNull(json, group.firstRequestQpc != 0, group.firstRequestQpc);
        json.key("lastRequestQpc");
        writeIntegerOrNull(json, group.lastRequestQpc != 0, group.lastRequestQpc);
        json.key("threads").beginArray();
        for (const auto& [tid, thread] : group.threads)
            json.beginObject().key("tid").integer(tid).key("allocationCount").integer(thread.count).key("trafficBytes").integer(thread.traffic).endObject();
        json.endArray().key("frames").beginArray();
        const auto frames = analysis.frames.find(stack);
        if (frames != analysis.frames.end())
            for (const auto& frame : frames->second)
                writeFrame(json, frame);
        json.endArray().endObject();
    }
    json.endArray();
    if (window && monitor)
    {
        const bool complete = monitor->complete(target.exited, target.exitCode, false);
        json.key("heapTracing").boolean(true).key("debugger").boolean(true);
        json.key("attributionAvailable").boolean(capture.success).key("monitoringComplete").boolean(complete);
        json.key("window");
        window->writeJson(json, *monitor, target);
        json.key("monitor");
        monitor->writeJson(json, complete);
    }
    json.endObject();
    return json.text();
}

bool windowJsonSelfTest()
{
    Capture capture;
    DebugTarget target(capture);
    LaunchAnalysis analysis;
    analysis.replay.groups[{}].live = 17;
    analysis.replay.bytes = 17;
    capture.data.qpcFrequency = 1000;
    for (const auto timestamp : {30ull, 10ull, 0ull, UINT64_MAX})
    {
        HeapEvent event;
        event.timestamp = timestamp;
        capture.data.events.push_back(event);
    }
    ProcessMonitor monitor;
    WindowState window;
    const auto detail = launchJson(capture, target, analysis, 0, &window, &monitor);
    const auto launch = launchJson(capture, target, analysis, 0);
    const std::string field = "\"windowEndObservedLiveBytes\":17";
    const auto first = detail.find(field);
    return first != std::string::npos && detail.find(field, first + field.size()) != std::string::npos &&
        detail.starts_with("{\"schemaVersion\":1,\"mode\":\"window\"") &&
        launch.starts_with("{\"schemaVersion\":1,\"mode\":\"launch\"") &&
        detail.find("\"captureTiming\":{\"qpcFrequency\":1000,\"firstObservedQpc\":10,\"lastObservedQpc\":30,\"frameOrder\":\"leafToRoot\",\"timeScope\":\"allocation request timestamps, not CPU/function execution time\"}") != std::string::npos &&
        launch.find("\"frameOrder\":\"leafToRoot\"") != std::string::npos &&
        detail.find("\"firstRequestQpc\":null,\"lastRequestQpc\":null") != std::string::npos &&
        detail.find("\"endObservedLiveBytes\"") == std::string::npos &&
        detail.find("remaining observed allocations at process exit") == std::string::npos &&
        detail.find("startup window prefix only") != std::string::npos &&
        launch.find("windowEndObservedLiveBytes") == std::string::npos &&
        launch.find("\"mode\":\"launch\"") != std::string::npos && launch.find("\"endObservedLiveBytes\":17") != std::string::npos;
}

bool requestTimingSelfTest()
{
    Capture capture;
    DebugTarget target(capture);
    LaunchAnalysis analysis;
    auto event = testEvent(33, 100, 10);
    event.stack = {0xaa};
    event.timestamp = 300;
    analysis.replay.apply(event);
    event.address = 200;
    event.size = 20;
    event.timestamp = 100;
    analysis.replay.apply(event);
    event = testEvent(34, 300, 30, 200, 20);
    event.stack = {0xaa};
    event.timestamp = 200;
    analysis.replay.apply(event);
    event = testEvent(36, 100, 0);
    event.timestamp = 900;
    analysis.replay.apply(event);
    event = testEvent(37, 0, 0);
    event.timestamp = 50;
    analysis.replay.apply(event);
    const auto json = launchJson(capture, target, analysis, 0);
    return analysis.replay.complete() && analysis.replay.groups.at({0xaa}).count == 3 &&
        analysis.replay.traffic == 60 && analysis.replay.bytes == 30 &&
        json.find("\"firstRequestQpc\":100,\"lastRequestQpc\":300") != std::string::npos;
}

bool frameOrderSelfTest()
{
    Capture capture;
    DebugTarget target(capture);
    LaunchAnalysis analysis;
    auto event = testEvent(33, 100, 10);
    event.stack = {0xaa, 0xbb};
    event.timestamp = 42;
    capture.data.events.push_back(event);
    target.modules.push_back({L"system.dll", 0xbb, 1, 0, 0, false});
    replayLaunch(capture, target, analysis);
    const auto json = launchJson(capture, target, analysis, 0);
    const auto leaf = json.find("\"pc\":\"0xaa\",\"module\":\"\",\"moduleOffset\":null,\"exeRelativePc\":null,\"symbol\":\"\",\"sourceFile\":null,\"sourceLine\":null");
    const auto root = json.find("\"pc\":\"0xbb\",\"module\":\"system.dll\",\"moduleOffset\":\"0x0\",\"exeRelativePc\":null,\"symbol\":\"\",\"sourceFile\":null,\"sourceLine\":null");
    return analysis.replay.complete() && analysis.unmappedFrames == 1 && !capture.symbolsStarted &&
        leaf != std::string::npos && root != std::string::npos && leaf < root &&
        json.find("\"qpcFrequency\":null") != std::string::npos;
}

bool missingRequestTimingSelfTest()
{
    Replay replay;
    auto event = testEvent(33, 100, 10);
    event.stack = {0xaa};
    replay.apply(event);
    event.address = 200;
    event.timestamp = UINT64_MAX;
    replay.apply(event);
    if (replay.groups.at({0xaa}).firstRequestQpc != 0 || replay.groups.at({0xaa}).lastRequestQpc != 0) return false;
    event.address = 300;
    event.stack.clear();
    event.timestamp = 20;
    replay.apply(event);
    if (replay.groups.at({}).firstRequestQpc != 0 || replay.groups.at({}).lastRequestQpc != 0 || replay.complete()) return false;
    event = testEvent(34, 400, 20, 999, 10);
    event.stack = {0xaa};
    event.timestamp = 30;
    replay.apply(event);
    event = testEvent(34, 400, 20, 100, 9);
    event.stack = {0xaa};
    event.timestamp = 40;
    replay.apply(event);
    event = testEvent(33, 100, 10);
    event.stack = {0xaa};
    event.timestamp = 50;
    replay.apply(event);
    if (replay.groups.at({0xaa}).firstRequestQpc != 0 || replay.groups.at({0xaa}).lastRequestQpc != 0 ||
        replay.unmatchedRealloc != 1 || replay.wrongOldSize != 1 || replay.duplicate != 1 ||
        replay.groups.at({0xaa}).count != 5 || replay.traffic != 80) return false;
    event.address = 500;
    event.timestamp = 60;
    replay.apply(event);
    return replay.groups.at({0xaa}).firstRequestQpc == 60 && replay.groups.at({0xaa}).lastRequestQpc == 60 &&
        replay.groups.at({0xaa}).count == 6 && replay.traffic == 90 && !replay.complete();
}

int runLaunch(const std::wstring& executable, const std::wstring& command, const std::wstring& path, bool noDebugHeap = false)
{
    const auto started = GetTickCount64();
    Capture capture;
    capture.path = path;
    capture.data.external = true;
    capture.noDebugHeapOverride = noDebugHeap;
    DebugTarget target(capture);
    target.executable = executable;
    target.command = command;
    target.targetLog = path + L".target.log";
    LaunchAnalysis analysis;
    auto failure = [&](const std::exception& error)
    {
        if (!capture.error.empty()) capture.error += "; ";
        capture.error += error.what();
        std::fprintf(stderr, "launch failed: %s\n", error.what());
    };
    try
    {
        Handle reservation(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (reservation.value == INVALID_HANDLE_VALUE) throw winError("ETL output collision or unusable path (not overwritten)");
        reservation.reset();
        target.create(executable, command, noDebugHeap);
        target.startTracing();
        target.run();
    }
    catch (const std::exception& error) { failure(error); }
    target.cleanup();
    const bool traceStarted = capture.session != 0;
    bool stopped = false, consumed = false;
    try { capture.stop(); stopped = traceStarted; }
    catch (const std::exception& error) { failure(error); }
    if (stopped)
    {
        try { consumeTrace(path, capture.data); consumed = true; }
        catch (const std::exception& error) { failure(error); }
    }
    if (consumed)
    {
        try { analyzeLaunch(capture, target, analysis); }
        catch (const std::exception& error) { failure(error); }
        try { replayLaunch(capture, target, analysis); }
        catch (const std::exception& error) { failure(error); }
    }
    capture.success = completeLaunch(capture.data.events.size(), analysis.resolvedAllocationStacks, analysis.matchingPdb,
        target.exited, target.exitCode, capture.data.eventsLost, capture.data.buffersLost,
        !capture.error.empty() || !capture.data.error.empty() || !consumed || !stopped);
    if (!capture.success && capture.error.empty())
    {
        if (target.exited && target.exitCode != 0) capture.error = "target exited with code " + std::to_string(target.exitCode);
        else if (capture.data.eventsLost != 0 || capture.data.buffersLost != 0) capture.error = "ETW event or buffer loss detected";
        else if (capture.data.events.empty()) capture.error = "no observed heap events";
        else if (analysis.resolvedAllocationStacks == 0) capture.error = "no observed allocation stack resolved through matching local executable PDB";
        else capture.error = "launch capture transport or target exit incomplete";
    }
    std::puts(launchJson(capture, target, analysis, GetTickCount64() - started).c_str());
    return capture.success && analysis.replay.complete() ? 0 : 1;
}

int runWindow(const std::wstring& executable, const std::wstring& command, const std::wstring& path,
              const ExperimentOptions& options)
{
    const auto started = GetTickCount64();
    Capture capture;
    capture.path = path;
    capture.data.external = true;
    capture.noDebugHeapOverride = true;
    DebugTarget target(capture);
    target.windowDiagnostics = true;
    target.breakAtEntry = true;
    target.executable = executable; target.command = command; target.targetLog = path + L".target.log";
    ProcessMonitor monitor(options.interval);
    WindowState window;
    window.duration = options.duration;
    HANDLE cancelInput = nullptr;
    LaunchAnalysis analysis;
    auto progress = [&](const char* stage)
    {
        std::fprintf(stderr, "window: %s; elapsedMs=%llu; childPid=%lu\n", stage,
                     static_cast<unsigned long long>(GetTickCount64() - started), capture.pid);
        std::fflush(stderr);
    };
    auto failure = [&](const std::exception& error)
    {
        if (!capture.error.empty()) capture.error += "; ";
        capture.error += error.what();
        std::fprintf(stderr, "window failed: %s\n", error.what());
    };
    try
    {
        Handle reservation(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (reservation.value == INVALID_HANDLE_VALUE) throw winError("ETL output collision or unusable path (not overwritten)");
        reservation.reset();
        cancelInput = cancellationInput(options.cancelStdin);
        progress("create requested");
        target.create(executable, command, true);
        progress("created");
        window.traceStartRequested = timestampNow();
        progress("trace start requested");
        target.startTracing(cancelInput);
        window.traceReady = timestampNow();
        progress("trace ready");
        progress("pre-resume query requested");
        monitor.query(capture.child.value, "preResume");
        target.resumedQpc = timestampNow();
        monitor.resume(target.resumedQpc);
        if (ResumeThread(capture.childThread.value) == static_cast<DWORD>(-1)) throw winError("ResumeThread(window)");
        progress("resumed");
        const auto deadline = target.resumedQpc + monitor.ticks(60000);
        // The window's end: its duration after the target reached its entry point, none before.
        auto windowDeadline = [&] { return target.entryQpc ? target.entryQpc + monitor.ticks(options.duration) : UINT64_MAX; };
        while (!target.exited)
        {
            pollCancellation(cancelInput);
            if (InterlockedCompareExchange(&interrupted, 0, 0) != 0) throw std::runtime_error("window interrupted");
            if (timestampNow() >= deadline) throw std::runtime_error("window target deadline expired (60 seconds)");
            target.pump(true, 0);
            if (target.exited) break;
            if (!window.stopped && windowEnd(false, timestampNow(), windowDeadline()) == WindowEnd::Duration) {
                window.reason = WindowEnd::Duration;
                window.stop(capture, target, cancelInput);
            }
            if (target.exited) break;
            if (timestampNow() >= deadline) throw std::runtime_error("window target deadline expired (60 seconds)");
            monitor.periodic(capture.child.value, window.stopped ? "afterWindow" : "detail");
            target.pump(true, monitor.waitMs(window.stopped ? deadline : std::min(deadline, windowDeadline())));
        }
        progress("target exited");
        monitor.finish(target.endedQpc);
        if (target.endedQpc >= deadline) throw std::runtime_error("window target deadline expired at exit observation (60 seconds)");
        if (!window.stopped)
        {
            window.reason = WindowEnd::ProcessExited;
            window.stop(capture, target, cancelInput);
        }
    }
    catch (const std::exception& error) { monitor.runFailed = true; failure(error); }
    progress("cleanup requested");
    target.cleanup();
    progress("cleanup returned");
    if (target.exited) monitor.finish(target.endedQpc);
    if (capture.session != 0)
    {
        try { window.stop(capture, target, cancelInput); }
        catch (const std::exception& error) { failure(error); }
    }
    bool consumed = false;
    if (window.stopped)
    {
        try { progress("consume requested"); consumeTrace(path, capture.data); consumed = true; progress("consume returned"); }
        catch (const std::exception& error) { failure(error); }
        for (const auto& event : capture.data.events) window.lastObserved = std::max(window.lastObserved, event.timestamp);
    }
    if (consumed)
    {
        try { progress("analyze requested"); analyzeLaunch(capture, target, analysis); progress("analyze returned"); }
        catch (const std::exception& error) { failure(error); }
        try { progress("replay requested"); replayLaunch(capture, target, analysis); progress("replay returned"); }
        catch (const std::exception& error) { failure(error); }
    }
    capture.success = completeLaunch(capture.data.events.size(), analysis.resolvedAllocationStacks, analysis.matchingPdb,
        target.exited, target.exitCode, capture.data.eventsLost, capture.data.buffersLost,
        !capture.error.empty() || !capture.data.error.empty() || !capture.data.unsupported.empty() || !consumed || !window.stopped ||
        !monitor.complete(target.exited, target.exitCode, false));
    if (!capture.success && capture.error.empty())
    {
        if (target.exited && target.exitCode != 0) capture.error = "target exited with code " + std::to_string(target.exitCode);
        else if (capture.data.eventsLost || capture.data.buffersLost) capture.error = "ETW event or buffer loss detected";
        else if (!capture.data.unsupported.empty()) capture.error = "unsupported heap data in window prefix";
        else if (!monitor.complete(target.exited, target.exitCode, false)) capture.error = "window process monitoring incomplete";
        else if (analysis.resolvedAllocationStacks == 0) capture.error = "no window allocation stack resolved through matching local executable PDB";
        else capture.error = "window capture transport or target exit incomplete";
    }
    progress("report requested");
    stdWriteFile(GetStdHandle(STD_OUTPUT_HANDLE), launchJson(capture, target, analysis, GetTickCount64() - started, &window, &monitor) + '\n');
    progress("report returned");
    return capture.success && analysis.replay.complete() ? 0 : 1;
}

struct AblationOptions
{
    bool debugOnly = false, noStacks = false, noDebugHeap = false;
    int executableIndex = 0;
};

AblationOptions ablationOptions(int argc, const wchar_t* const* argv)
{
    if (argc < 5 || !*argv[2] || std::wcscmp(argv[2], L"--") == 0)
        throw std::runtime_error("ablation requires output.etl [options] -- absolute-exe [arguments...]");
    AblationOptions options;
    int index = 3;
    for (; index < argc && std::wcscmp(argv[index], L"--") != 0; ++index)
    {
        bool* flag = nullptr;
        if (std::wcscmp(argv[index], L"--debug-only") == 0) flag = &options.debugOnly;
        else if (std::wcscmp(argv[index], L"--no-stacks") == 0) flag = &options.noStacks;
        else if (std::wcscmp(argv[index], L"--no-debug-heap") == 0) flag = &options.noDebugHeap;
        if (!flag || *flag) throw std::runtime_error("unknown or repeated ablation switch");
        *flag = true;
    }
    if (index + 1 >= argc || (options.debugOnly && options.noStacks))
        throw std::runtime_error("ablation requires -- and a target; --debug-only cannot combine with --no-stacks");
    options.executableIndex = index + 1;
    return options;
}

bool ablationArgumentsSelfTest()
{
    const wchar_t* valid[]{L"probe", L"--ablation", L"output.etl", L"--no-stacks", L"--no-debug-heap", L"--", L"C:\\target.exe", L"--debug-only"};
    const auto options = ablationOptions(static_cast<int>(std::size(valid)), valid);
    if (!options.noStacks || !options.noDebugHeap || options.debugOnly || options.executableIndex != 6) return false;
    auto rejected = [](const auto& arguments) {
        try { ablationOptions(static_cast<int>(std::size(arguments)), arguments); }
        catch (const std::exception&) { return true; }
        return false;
    };
    const wchar_t* repeated[]{L"probe", L"--ablation", L"out", L"--no-debug-heap", L"--no-debug-heap", L"--", L"exe"};
    const wchar_t* unknown[]{L"probe", L"--ablation", L"out", L"--unknown", L"--", L"exe"};
    const wchar_t* incompatible[]{L"probe", L"--ablation", L"out", L"--debug-only", L"--no-stacks", L"--", L"exe"};
    const wchar_t* noSeparator[]{L"probe", L"--ablation", L"out", L"--debug-only", L"exe"};
    const wchar_t* noTarget[]{L"probe", L"--ablation", L"out", L"--debug-only", L"--"};
    return rejected(repeated) && rejected(unknown) && rejected(incompatible) && rejected(noSeparator) && rejected(noTarget);
}

std::string ablationJson(const Capture& capture, const DebugTarget& target, bool stopped, bool consumed,
                         std::uint64_t traceStartTicks, std::uint64_t traceStopTicks,
                         std::uint64_t auditTicks, std::uint64_t totalTicks)
{
    LARGE_INTEGER frequency{};
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) throw winError("QueryPerformanceFrequency");
    JsonWriter json;
    auto milliseconds = [&](std::uint64_t ticks) { json.number(1000.0 * ticks / frequency.QuadPart, 6); };
    auto interval = [&](std::uint64_t begin, std::uint64_t end) {
        if (begin != 0 && end >= begin) milliseconds(end - begin);
        else json.null();
    };
    // A quality check is null when nothing was traced, so there was nothing to check.
    auto check = [&](bool value) {
        if (capture.tracing) json.boolean(value);
        else json.null();
    };
    const auto& trace = capture.data;
    auto count = [&](unsigned int opcode) {
        const auto found = trace.heapOperations.find(opcode);
        return found == trace.heapOperations.end() ? 0 : found->second;
    };
    json.beginObject().key("mode").string("ablation");
    json.key("configuration").beginObject().key("debugger").boolean(true).key("tracing").boolean(capture.tracing);
    json.key("stacks").boolean(capture.stacksRequested).key("noDebugHeapOverride").boolean(capture.noDebugHeapOverride);
    json.key("childEnvironmentRequested").boolean(capture.noDebugHeapOverride).key("symbolLoading").boolean(false).endObject();
    json.key("etl");
    if (capture.tracing) json.string(utf8(capture.path));
    else json.null();
    json.key("targetLog").string(utf8(target.targetLog)).key("targetPid").integer(capture.pid).key("targetExitCode");
    writeIntegerOrNull(json, target.exited, target.exitCode);
    json.key("workloadCompleted").boolean(target.exited && target.exitCode == 0).key("captureComplete");
    check(capture.success);
    json.key("traceAuditComplete");
    check(capture.success);
    json.key("accountingComplete").null().key("attributionVerified").boolean(false).key("stackCorrelationVerified").boolean(false);
    json.key("totalCaptureMs");
    milliseconds(totalTicks);
    json.key("targetElapsedMs");
    writeIntegerOrNull(json, target.exited && target.started, target.ended - target.started);
    json.key("timings").beginObject().key("qpcFrequency").integer(frequency.QuadPart).key("createProcessMs");
    interval(target.createStartedQpc, target.createdQpc);
    json.key("traceStartMs");
    if (capture.tracing) milliseconds(traceStartTicks);
    else json.null();
    json.key("suspendedPreparationMs");
    interval(target.createdQpc, target.resumedQpc);
    json.key("resumeToExitMs");
    interval(target.resumedQpc, target.endedQpc);
    json.key("startupToExitMs");
    interval(target.createStartedQpc, target.endedQpc);
    json.key("traceStopMs");
    if (capture.tracing) milliseconds(traceStopTicks);
    else json.null();
    json.key("offlineAuditMs");
    if (stopped) milliseconds(auditTicks);
    else json.null();
    json.key("totalCaptureMs");
    milliseconds(totalTicks);
    json.endObject().key("bufferBudget");
    if (capture.tracing)
        json.beginObject().key("bufferSizeKiB").integer(64).key("minimumBuffers").integer(128).key("maximumBuffers").integer(512).key("maximumBufferBytes").integer(33554432).endObject();
    else
        json.null();
    json.key("limits").beginObject().key("callbacks").integer(8000000).key("rawVariants").integer(512);
    json.key("offlineAuditMs").integer(60000).key("targetMs").integer(60000);
    json.key("retainedHeapRecords").integer(0).key("retainedStackRecords").integer(0).endObject();
    json.key("callbacks").integer(trace.callbacks).key("rawVariants").integer(trace.raw.size());
    json.key("heapEvents").integer(trace.auditedHeapRecords).key("heapAllocations").integer(count(33));
    json.key("heapReallocations").integer(count(34)).key("heapFrees").integer(count(36));
    json.key("auditedStackRecords").integer(trace.auditedStackRecords).key("heapOpCounts");
    writeOpcodeCounts(json, trace.heapOperations);
    json.key("metadataCounts");
    writeOpcodeCounts(json, trace.metadata);
    json.key("unknownOpcodes");
    writeOpcodeCounts(json, trace.unsupported);
    json.key("eventsLost").integer(trace.eventsLost).key("logBuffersLost").integer(trace.buffersLost);
    json.key("qualityChecks").beginObject().key("successfulTargetExit").boolean(target.exited && target.exitCode == 0);
    json.key("traceStopped");
    check(stopped);
    json.key("offlineAuditCompleted");
    check(consumed);
    json.key("actualAllocationsObserved");
    check(count(33) != 0);
    json.key("stackRequirementMet");
    check(capture.stacksRequested ? trace.auditedStackRecords != 0 : trace.auditedStackRecords == 0);
    json.key("zeroEventLoss");
    check(trace.eventsLost == 0);
    json.key("zeroBufferLoss");
    check(trace.buffersLost == 0);
    json.key("decodeValid");
    check(trace.error.empty());
    json.key("allHeapOpcodesRecognized");
    check(trace.unsupported.empty());
    json.key("callbackBoundMet");
    check(trace.callbacks <= auditCallbackLimit);
    json.key("rawVariantBoundMet");
    check(trace.raw.size() <= 512);
    json.key("noRecordsRetained");
    check(trace.events.empty() && trace.stacks.empty());
    json.key("noTransportError").boolean(capture.error.empty()).endObject();
    json.key("error");
    if (capture.error.empty()) json.null();
    else json.string(capture.error);
    json.endObject();
    return json.text();
}

int runAblation(const std::wstring& executable, const std::wstring& command, const std::wstring& path, const AblationOptions& options)
{
    const auto started = timestampNow();
    Capture capture;
    capture.path = path;
    capture.tracing = !options.debugOnly;
    capture.stacksRequested = capture.tracing && !options.noStacks;
    capture.noDebugHeapOverride = options.noDebugHeap;
    capture.data.external = capture.data.auditOnly = true;
    capture.data.stacksRequested = capture.stacksRequested;
    DebugTarget target(capture);
    target.targetLog = path + L".target.log";
    Handle reservation;
    std::uint64_t traceStartTicks = 0, traceStopTicks = 0, auditTicks = 0;
    auto failure = [&](const std::exception& error) {
        if (!capture.error.empty()) capture.error += "; ";
        capture.error += error.what();
        std::fprintf(stderr, "ablation failed: %s\n", error.what());
    };
    try
    {
        reservation.reset(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | (options.debugOnly ? FILE_FLAG_DELETE_ON_CLOSE : 0), nullptr));
        if (reservation.value == INVALID_HANDLE_VALUE) throw winError("ablation output collision or unusable path (not overwritten)");
        if (capture.tracing) reservation.reset();
        target.create(executable, command, options.noDebugHeap);
        if (capture.tracing)
        {
            const auto before = timestampNow();
            target.startTracing();
            traceStartTicks = timestampNow() - before;
        }
        target.run();
    }
    catch (const std::exception& error) { failure(error); }
    target.cleanup();
    const bool traceStarted = capture.session != 0;
    bool stopped = false, consumed = false;
    const auto stopStarted = timestampNow();
    try { capture.stop(); stopped = traceStarted; }
    catch (const std::exception& error) { failure(error); }
    traceStopTicks = timestampNow() - stopStarted;
    if (stopped)
    {
        const auto before = timestampNow();
        try { consumeTrace(path, capture.data); consumed = true; }
        catch (const std::exception& error) { failure(error); }
        auditTicks = timestampNow() - before;
    }
    capture.success = capture.tracing ? completeAudit(capture.data, target.exited, target.exitCode, consumed, stopped,
                                                     !capture.error.empty()) : target.exited && target.exitCode == 0 && capture.error.empty();
    if (!capture.success && capture.error.empty())
    {
        if (!target.exited || target.exitCode != 0) capture.error = "target did not exit successfully";
        else if (!capture.data.unsupported.empty()) capture.error = "unclassified heap opcodes; audit incomplete";
        else if (capture.data.eventsLost || capture.data.buffersLost) capture.error = "ETW event or buffer loss detected";
        else if (capture.data.heapOperations[33] == 0) capture.error = "no actual heap allocations audited";
        else if (capture.stacksRequested) capture.error = "no target stack records audited; correlation not verified";
        else capture.error = "unexpected target stack records in no-stack mode or incomplete audit";
    }
    std::puts(ablationJson(capture, target, stopped, consumed, traceStartTicks, traceStopTicks, auditTicks, timestampNow() - started).c_str());
    return capture.success ? 0 : 1;
}

enum class MemoryMode { Help, SelfTest, Fixture, Inspect, Monitor, Window, Launch, Ablation, Capture };

MemoryMode memoryMode(int argc, const wchar_t* const* argv)
{
    if (argc == 2)
    {
        const std::wstring_view mode = argv[1];
        if (mode == L"--help" || mode == L"-h") return MemoryMode::Help;
        if (mode == L"--self-test") return MemoryMode::SelfTest;
        if (mode == L"--fixture") return MemoryMode::Fixture;
    }
    if (argc >= 2)
    {
        const std::wstring_view mode = argv[1];
        if (mode == L"--inspect-etl" && argc == 4)
        {
            durationArgument(argv[3], 1, MAXDWORD);
            return MemoryMode::Inspect;
        }
        if (mode == L"--monitor" || mode == L"--window")
        {
            experimentOptions(argc, argv);
            return mode == L"--window" ? MemoryMode::Window : MemoryMode::Monitor;
        }
        if (mode == L"--launch")
        {
            const int separator = argc > 3 && std::wstring_view(argv[3]) == L"--no-debug-heap" ? 4 : 3;
            if (argc <= separator + 1 || !*argv[2] || std::wstring_view(argv[separator]) != L"--")
                throw std::runtime_error("launch requires output.etl [--no-debug-heap] -- absolute-exe [arguments...]");
            return MemoryMode::Launch;
        }
        if (mode == L"--ablation")
        {
            ablationOptions(argc, argv);
            return MemoryMode::Ablation;
        }
        if (mode == L"--capture" && (argc == 2 || (argc == 3 && *argv[2]))) return MemoryMode::Capture;
    }
    throw std::runtime_error("invalid arguments; use forge memory --help");
}

std::string_view memoryUsage()
{
    return "usage: forge memory --self-test | --capture [output.etl] | --launch output.etl\n"
           "                    [--no-debug-heap] -- full-path-to.exe [arguments...]\n"
           "                    | --inspect-etl path pid | --help\n"
           "       forge memory --ablation output.etl [--debug-only] [--no-stacks]\n"
           "                    [--no-debug-heap] -- absolute-exe [arguments...]\n"
           "       forge memory --monitor output.json [--interval-ms N] [--timeout-ms N]\n"
           "                    [--cancel-stdin] -- absolute-local-exe [arguments...]\n"
           "       forge memory --window output.etl --duration-ms N [--interval-ms N]\n"
           "                    [--cancel-stdin] -- absolute-local-exe [arguments...]\n"
           "\n"
           "Capture a known four-worker child; JSON stdout, progress/errors stderr.\n"
           "Uses PID heap ETW, no registry changes, never auto-elevates, local PDB only.\n"
           "Heap ETW needs Performance Log Users or an elevated Administrators token.\n"
           "Default ETL is forge-memory.etl beside executable. Existing output/session\n"
           "refused. Repeated/unknown switches are rejected.\n"
           "\n"
           "launch (experimental):\n"
           "  Owned debug child, NUL input, new <etl>.target.log, 60 second deadline.\n"
           "  JSON separates capture quality from partial observed-only heap accounting;\n"
           "  no leak/fragmentation claim.\n"
           "\n"
           "ablation:\n"
           "  Defaults to alloc/realloc stacks; streaming audit only, no symbols or byte\n"
           "  accounting/correlation claims.\n"
           "  --debug-only skips ETW; ETL is null, with a temporary empty base reservation\n"
           "  removed on close and a new target log.\n"
           "  --debug-only and --no-stacks cannot combine.\n"
           "\n"
           "launch and ablation:\n"
           "  --no-debug-heap requests _NO_DEBUG_HEAP=1 only in the full inherited child\n"
           "  environment.\n"
           "\n"
           "monitor:\n"
           "  No debugger, ETW or symbols; UTF-8 JSON in new output and stdout; new\n"
           "  <output>.target.log.\n"
           "  Timeout defaults to 60000 ms (100..3600000).\n"
           "\n"
           "window:\n"
           "  Required duration 10..1000 ms from the target's entry point (a one-time\n"
           "  breakpoint; loader work before it is not counted); startup heap\n"
           "  ETW with stacks and child-only _NO_DEBUG_HEAP=1. Native x64 and x86 targets.\n"
           "  STOP/flush may extend the captured prefix; target is not killed at window\n"
           "  end, debug mapping and monitoring continue.\n"
           "  60-second target deadline, 500000 heap/stack event limits, local matching\n"
           "  PDB required, JSON stdout.\n"
           "  Window-end live bytes are not process-exit bytes or leaks; post-STOP\n"
           "  heap-hook overhead is unmeasured.\n"
           "\n"
           "monitor and window:\n"
           "  Interval defaults to 50 ms (10..10000).\n"
           "  --cancel-stdin requires redirected pipe stdin before launch; any byte or\n"
           "  pipe EOF interrupts via owned cleanup.\n"
           "  Pipe polling uses the controlling thread at interrupt checks; without\n"
           "  opt-in stdin is ignored.\n"
           "  Fail at 100000 samples, never truncate success; sampled peaks are lower\n"
           "  bounds, not allocation accounting.\n";
}

void memoryFailure(int argc, const wchar_t* const* argv, const std::exception& error, Sink out, Sink err)
{
    say(err, std::string("forge memory: ") + error.what() + "\n");
    if (argc >= 2 && (std::wcscmp(argv[1], L"--monitor") == 0 || std::wcscmp(argv[1], L"--window") == 0)) {
        JsonWriter json;
        json.beginObject().key("schemaVersion").integer(1).key("mode").string(std::wcscmp(argv[1], L"--window") == 0 ? "window" : "monitor");
        json.key("monitoringComplete").boolean(false).key("captureComplete").boolean(false).key("error").string(error.what()).endObject();
        say(out, json.text() + "\n");
    }
}

void memoryWriteStream(void* context, std::string_view text)
{
    std::fwrite(text.data(), 1, text.size(), static_cast<FILE*>(context));
}
}

std::expected<std::wstring, std::string> localProfilePath(std::wstring path)
{
    try {
        return localPath(std::move(path));
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

std::expected<void, std::string> verifyLocalProfilePdb(std::wstring_view executable)
{
    const HANDLE process = GetCurrentProcess();
    const DWORD previous = SymGetOptions();
    bool initialized = false;
    struct Restore {
        HANDLE process;
        DWORD options;
        bool& initialized;
        ~Restore()
        {
            if (initialized) SymCleanup(process);
            SymSetOptions(options);
        }
    } restore{ process, previous, initialized };
    try {
        const auto path = localPath(std::wstring(executable));
        const auto directory = path.substr(0, path.find_last_of(L"\\/"));
        if (directory.find(L';') != std::wstring::npos)
            throw std::runtime_error("local symbol directory cannot contain a semicolon");
        Handle imageFile(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        if (imageFile.value == INVALID_HANDLE_VALUE) throw winError("open profiling target");
        const auto image = readImage(imageFile.value, true);
        const auto pdb = localPath(path.substr(0, path.find_last_of(L'.')) + L".pdb");
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                      SYMOPT_IGNORE_NT_SYMPATH | SYMOPT_EXACT_SYMBOLS | SYMOPT_DISABLE_SYMSRV_AUTODETECT |
                      SYMOPT_IGNORE_CVREC | SYMOPT_NO_IMAGE_SEARCH);
        if (!SymInitializeW(process, directory.c_str(), FALSE)) throw winError("initialize local profiling symbols");
        initialized = true;
        constexpr DWORD64 base = 0x100000000ULL;
        if (!SymLoadModuleExW(process, nullptr, pdb.c_str(), nullptr, base, image.size, nullptr, 0))
            throw winError("load adjacent profiling PDB");
        IMAGEHLP_MODULEW64 module{};
        module.SizeOfStruct = sizeof(module);
        if (!SymGetModuleInfoW64(process, base, &module) ||
            !matchesLocalPdb(module, image.pdbSignature, image.pdbAge, true) ||
            _wcsicmp(localPath(module.LoadedPdbName).c_str(), pdb.c_str()) != 0)
            throw std::runtime_error("adjacent profiling PDB does not match executable RSDS GUID/age");
        return {};
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

int memoryCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    std::vector<std::wstring> owned{L"memory"};
    for (std::string_view arg : args) owned.push_back(utf8ToUtf16(arg));
    std::vector<const wchar_t*> argv;
    for (const auto& arg : owned) argv.push_back(arg.c_str());
    const int argc = static_cast<int>(argv.size());
    try
    {
        if (memoryMode(argc, argv.data()) == MemoryMode::Help)
        {
            sayHelp(out, memoryUsage());
            return 0;
        }
        say(err, "forge memory: runtime modes require the native forge.exe memory CLI (OS handles), not run()\n");
    }
    catch (const std::exception& error) { memoryFailure(argc, argv.data(), error, out, err); }
    return 1;
}

int runMemory(int argc, const wchar_t* const* argv)
{
    MemoryInvocation invocation;
    const Sink out{stdout, memoryWriteStream, terminalHelpColor(stdout)}, err{stderr, memoryWriteStream};
    try
    {
        const auto mode = memoryMode(argc, argv);
        if (argc == 2 && std::wcscmp(argv[1], L"--self-test") == 0)
            return selfTest();
        if (argc == 2 && std::wcscmp(argv[1], L"--fixture") == 0)
            return fixture();
        if (argc == 4 && std::wcscmp(argv[1], L"--inspect-etl") == 0)
        {
            wchar_t* end = nullptr;
            const auto pid = std::wcstoul(argv[3], &end, 10);
            if (pid == 0 || end == argv[3] || *end != 0)
                throw std::runtime_error("inspect-etl requires a positive target PID");
            TraceData trace;
            trace.external = true;
            trace.targetPid = pid;
            consumeTrace(argv[2], trace);
            JsonWriter json;
            json.beginObject().key("mode").string("inspect-etl").key("heapEvents").integer(trace.events.size());
            json.key("eventsLost").integer(trace.eventsLost).key("buffersLost").integer(trace.buffersLost).endObject();
            std::puts(json.text().c_str());
            return trace.eventsLost == 0 && trace.buffersLost == 0 ? 0 : 1;
        }
        if (mode == MemoryMode::Help)
        {
            sayHelp(out, memoryUsage());
            return 0;
        }
        if (argc >= 2 && (std::wcscmp(argv[1], L"--monitor") == 0 || std::wcscmp(argv[1], L"--window") == 0))
        {
            const auto options = experimentOptions(argc, argv);
            std::wstring command;
            for (int index = options.executableIndex; index < argc; ++index)
            {
                if (!command.empty()) command += L' ';
                command += commandArgument(argv[index]);
            }
            invocation.enableHandler();
            return options.window ? runWindow(argv[options.executableIndex], command, argv[2], options) :
                                    runMonitor(argv[options.executableIndex], command, argv[2], options);
        }
        if (argc >= 5 && std::wcscmp(argv[1], L"--launch") == 0)
        {
            const bool noDebugHeap = std::wcscmp(argv[3], L"--no-debug-heap") == 0;
            const int separator = noDebugHeap ? 4 : 3;
            if (argc <= separator + 1 || std::wcscmp(argv[separator], L"--") != 0)
                throw std::runtime_error("launch requires output.etl [--no-debug-heap] -- absolute-exe [arguments...]");
            std::wstring command;
            for (int index = separator + 1; index < argc; ++index)
            {
                if (!command.empty()) command += L' ';
                command += commandArgument(argv[index]);
            }
            invocation.enableHandler();
            return runLaunch(argv[separator + 1], command, argv[2], noDebugHeap);
        }
        if (argc >= 2 && std::wcscmp(argv[1], L"--ablation") == 0)
        {
            const auto options = ablationOptions(argc, argv);
            std::wstring command;
            for (int index = options.executableIndex; index < argc; ++index)
            {
                if (!command.empty()) command += L' ';
                command += commandArgument(argv[index]);
            }
            invocation.enableHandler();
            return runAblation(argv[options.executableIndex], command, argv[2], options);
        }
        std::array<wchar_t, 1024> executable{};
        DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
        if (length == 0 || length >= executable.size())
            throw winError("GetModuleFileNameW");
        std::wstring executablePath(executable.data());
        std::wstring path = argc == 3 ? argv[2] : executablePath.substr(0, executablePath.find_last_of(L"\\/") + 1) + L"forge-memory.etl";
        invocation.enableHandler();
        return runCapture(executablePath, path);
    }
    catch (const std::exception& error)
    {
        memoryFailure(argc, argv, error, out, err);
        return 1;
    }
}
#else
int memoryCommand(std::span<const std::string_view>, Sink, Sink err)
{
    say(err, "forge memory: only Windows is supported\n");
    return 1;
}
#endif