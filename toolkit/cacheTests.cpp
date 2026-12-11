// Tests of cache.cpp, run by tests.cpp.
#include "tests.h"

// --- forge cache ---

// The program forge cache run's tests run. Each scenario (argv[1]) makes accesses whose simulated
// caches the test that runs it works out by hand; main and the thread plumbing carry no hooks, so
// every hooked access is the scenario's own.
constexpr std::string_view cacheFixtureSource = R"fixture(#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#endif

#define NO_HOOKS __attribute__((no_sanitize("address")))
#define SCENARIO __attribute__((noinline))
#define AT(offset) (*(volatile char*)&buffer[(offset)])

/* 4 MiB and a page: the reuse window's 2^18 lines of 16 bytes, and more. */
_Alignas(4096) static char buffer[(1 << 22) + 4096];

/* 64 bytes, and 32 bytes at any alignment: one access each, whatever the vector width the target has. */
typedef double Eight __attribute__((vector_size(64)));
typedef double Four __attribute__((vector_size(32), aligned(1)));

static SCENARIO void wide(void)
{
    const Eight eight = *(volatile Eight*)&buffer[0];
    *(volatile Four*)&buffer[4096 + 8] = (Four){ eight[0], eight[1], eight[2], eight[3] };
}

/* A copy of 100 bytes from byte 8, a move of 64 bytes to 32 bytes below its source, a fill of 128. */
static SCENARIO void bulk(void)
{
    memcpy(&buffer[8192], &buffer[8], 100);
    memmove(&buffer[12288], &buffer[12288 + 32], 64);
    memset(&buffer[16384], 1, 128);
}

static SCENARIO void stream(void)
{
    for (int pass = 0; pass < 2; ++pass)
        for (int i = 0; i < (1 << 20); i += 64)
            (void)AT(i); /* stream load */
}

static SCENARIO void fits(void)
{
    for (int round = 0; round < 100; ++round)
        for (int i = 0; i < 32 * 64; i += 64)
            (void)AT(i);
}

static SCENARIO void conflict(int distance, int rounds)
{
    for (int k = 0; k < rounds; ++k) {
        (void)AT(0);
        (void)AT(distance);
    }
}

static SCENARIO void reuse(void)
{
    (void)AT(0);
    (void)AT(64);
    (void)AT(0);
    (void)AT(128);
    (void)AT(192);
    (void)AT(256);
    (void)AT(0);
    (void)AT(0);
}

/* Every line of the reuse window and 8 more, then the first 8 again. stride: the line size. */
static SCENARIO void window(int stride)
{
    for (int i = 0; i < (1 << 18) + 8; ++i)
        (void)AT(i * stride);
    for (int i = 0; i < 8; ++i)
        (void)AT(i * stride);
}

struct Straddling {
    char before[62];
    int value;
} __attribute__((packed));

static SCENARIO void straddle(void)
{
    (void)AT(0);
    (void)((volatile struct Straddling*)buffer)->value;
}

static SCENARIO void quit(void)
{
    (void)AT(0);
}

static _Alignas(64) int adjacent[4];
static _Alignas(64) int padded[32];
static _Alignas(64) int same[4];
static _Alignas(64) char crowd[64];

/* Adds 1 to counter[0] and counter[2], 100000 times; not unrolled, so four sites. */
static SCENARIO void bump(void* counter)
{
    int* at = counter;
#pragma clang loop unroll(disable)
    for (int k = 0; k < 100000; ++k) {
        __atomic_store_n(&at[0], __atomic_load_n(&at[0], __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
        __atomic_store_n(&at[2], __atomic_load_n(&at[2], __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    }
}

/* Stores to one byte 10000 times. */
static SCENARIO void poke(void* byte)
{
    for (int k = 0; k < 10000; ++k)
        __atomic_store_n((char*)byte, (char)k, __ATOMIC_RELAXED);
}

static _Alignas(64) int packedCounters[4];
static _Alignas(64) int paddedCounters[4 * 16];
static _Alignas(64) int handoffValue;
static _Alignas(64) int turn;

/* Adds 1 to *counter: a load, then a store. */
static SCENARIO void addOne(void* counter)
{
    __atomic_store_n((int*)counter, __atomic_load_n((int*)counter, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
}

static SCENARIO void produce(void* value)
{
    __atomic_store_n((int*)value, 1, __ATOMIC_RELAXED);
}

static SCENARIO void consume(void* value)
{
    (void)__atomic_load_n((int*)value, __ATOMIC_RELAXED);
}

/* Loads the value at byte 0, then the lines 1 KiB apart that share its set in a 4-way L1 of 16 sets
   but not in L2: they push it out of L1. */
static SCENARIO void consumeEvicted(void* value)
{
    (void)__atomic_load_n((int*)value, __ATOMIC_RELAXED);
#pragma clang loop unroll(disable)
    for (int k = 1; k <= 4; ++k)
        (void)AT(1024 * k);
}

/* Stores to line 0 twice, from two sites, pushes it out of L1 as consumeEvicted does, and loads it
   again. */
static SCENARIO void own(void)
{
    AT(0) = 1;
    AT(1) = 2;
    consumeEvicted(&buffer[4]);
    (void)AT(0);
}

typedef struct {
    void (*work)(void*);
    void* argument;
} Job;

/* One of threads threads taking turns: its job once a round for 100 rounds, each after the thread
   numbered me - 1 (modulo threads), so the counts the turns give are exact. */
typedef struct {
    Job job;
    int me, threads;
} Turn;

#ifdef _WIN32
static NO_HOOKS DWORD WINAPI runJob(void* job)
{
    ((Job*)job)->work(((Job*)job)->argument);
    return 0;
}

static NO_HOOKS void yieldNow(void)
{
    SwitchToThread();
}

static NO_HOOKS void inThreads(int count, Job* jobs)
{
    HANDLE threads[16];
    for (int t = 0; t < count; ++t)
        threads[t] = CreateThread(NULL, 0, runJob, &jobs[t], 0, NULL);
    WaitForMultipleObjects(count, threads, TRUE, INFINITE);
    for (int t = 0; t < count; ++t)
        CloseHandle(threads[t]);
}
#else
static NO_HOOKS void* runJob(void* job)
{
    ((Job*)job)->work(((Job*)job)->argument);
    return NULL;
}

static NO_HOOKS void yieldNow(void)
{
    sched_yield();
}

static NO_HOOKS void inThreads(int count, Job* jobs)
{
    pthread_t threads[16];
    for (int t = 0; t < count; ++t)
        pthread_create(&threads[t], NULL, runJob, &jobs[t]);
    for (int t = 0; t < count; ++t)
        pthread_join(threads[t], NULL);
}
#endif

static NO_HOOKS void takeTurns(void* turnJob)
{
    const Turn* turnOf = turnJob;
    for (int round = 0; round < 100; ++round) {
        for (int spins = 0; __atomic_load_n(&turn, __ATOMIC_ACQUIRE) != turnOf->me; ++spins)
            if (spins > 100)
                yieldNow();
        turnOf->job.work(turnOf->job.argument);
        __atomic_store_n(&turn, (turnOf->me + 1) % turnOf->threads, __ATOMIC_RELEASE);
    }
}

NO_HOOKS int main(int argc, char** argv)
{
    const char* name = argc > 1 ? argv[1] : "";
    Job jobs[9];
    Turn turns[4];
    if (!strcmp(name, "stream"))
        stream();
    else if (!strcmp(name, "fits"))
        fits();
    else if (!strcmp(name, "conflict") && argc > 3)
        conflict(atoi(argv[2]), atoi(argv[3]));
    else if (!strcmp(name, "reuse"))
        reuse();
    else if (!strcmp(name, "window") && argc > 2)
        window(atoi(argv[2]));
    else if (!strcmp(name, "straddle"))
        straddle();
    else if (!strcmp(name, "wide"))
        wide();
    else if (!strcmp(name, "bulk")) {
        /* The callbacks that stand in for memcpy, memmove and memset still do their work. */
        for (int i = 0; i < 128; ++i) {
            buffer[8 + i] = (char)i;
            buffer[12288 + i] = (char)(i + 1);
        }
        bulk();
        for (int i = 0; i < 128; ++i)
            if ((i < 100 && buffer[8192 + i] != (char)i) || (i < 64 && buffer[12288 + i] != (char)(i + 33)) || buffer[16384 + i] != 1)
                return 4;
    } else if (!strcmp(name, "false") || !strcmp(name, "padded") || !strcmp(name, "true")) {
        /* false: ints 0 and 2, and 1 and 3, of one line; padded: a line apart; true: the same. */
        int* first = !strcmp(name, "false") ? adjacent : !strcmp(name, "padded") ? padded : same;
        const int second = !strcmp(name, "false") ? 1 : !strcmp(name, "padded") ? 16 : 0;
        jobs[0] = (Job){ bump, first };
        jobs[1] = (Job){ bump, first + second };
        inThreads(2, jobs);
    } else if (!strcmp(name, "crowd")) {
        for (int t = 0; t < 9; ++t)
            jobs[t] = (Job){ poke, &crowd[t] };
        inThreads(9, jobs);
    } else if (!strcmp(name, "turnsPacked") || !strcmp(name, "turnsPadded")) {
        /* Four threads add 1 to their own int in turn: four ints of one line, or a line apart. */
        for (int t = 0; t < 4; ++t) {
            turns[t] = (Turn){ { addOne, !strcmp(name, "turnsPacked") ? &packedCounters[t] : &paddedCounters[16 * t] }, t, 4 };
            jobs[t] = (Job){ takeTurns, &turns[t] };
        }
        inThreads(4, jobs);
    } else if (!strcmp(name, "handoff")) {
        /* One thread loads a value and another stores it, in turn, the loading thread first: its
           copy predates the line's first store. */
        turns[0] = (Turn){ { consume, &handoffValue }, 0, 2 };
        turns[1] = (Turn){ { produce, &handoffValue }, 1, 2 };
        for (int t = 0; t < 2; ++t)
            jobs[t] = (Job){ takeTurns, &turns[t] };
        inThreads(2, jobs);
    } else if (!strcmp(name, "evicted")) {
        /* One thread stores the value at byte 0 and another loads it and pushes it out of its L1,
           in turn, the storing thread first. */
        turns[0] = (Turn){ { produce, buffer }, 0, 2 };
        turns[1] = (Turn){ { consumeEvicted, buffer }, 1, 2 };
        for (int t = 0; t < 2; ++t)
            jobs[t] = (Job){ takeTurns, &turns[t] };
        inThreads(2, jobs);
    } else if (!strcmp(name, "own")) {
        own();
    } else if (!strcmp(name, "quit")) {
        quit();
        _exit(3);
    } else
        return 2;
    return 0;
}
)fixture";

// A C++ program whose code calls the runtime for more than loads, stores and bulk copies. An array
// of a class with a destructor keeps its length in a cookie ahead of it; a throw and a longjmp are
// calls that do not return; allocators and containers tell AddressSanitizer which memory is in use.
// It exits 0 when each of those did its job.
constexpr std::string_view cacheCxxFixtureSource = R"fixture(#include <csetjmp>
#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>

#define NO_HOOKS __attribute__((no_sanitize("address")))

static int destroyed;
static NO_HOOKS __attribute__((noinline)) void count() { ++destroyed; }

struct Tracked {
    char value;
    ~Tracked() { count(); }
};

/* The cookie: an 8-byte store, then an 8-byte load. */
__attribute__((noinline)) Tracked* make(int n) { return new Tracked[n]; }
__attribute__((noinline)) void destroy(Tracked* p) { delete[] p; }
/* A 4-byte store: the value thrown. */
__attribute__((noinline)) void fail(int code) { throw code; }
__attribute__((noinline)) void leave(std::jmp_buf* to) { std::longjmp(*to, 1); }

NO_HOOKS int main()
{
    static long region[8];
    ASAN_POISON_MEMORY_REGION(region, sizeof region);
    ASAN_UNPOISON_MEMORY_REGION(region, sizeof region);
    __sanitizer_annotate_contiguous_container(region, region + 8, region + 8, region + 4);
    __sanitizer_annotate_double_ended_contiguous_container(region, region + 8, region, region + 8, region + 2, region + 6);
    destroy(make(3));
    int caught = 0;
    try {
        fail(7);
    } catch (int code) {
        caught = code;
    }
    static std::jmp_buf to;
    if (!setjmp(to))
        leave(&to);
    return destroyed == 3 && caught == 7 ? 0 : 1;
}
)fixture";

// The integers of a JSON array; empty when value is not one.
std::vector<std::int64_t> cacheNumbers(const JsonValue* value)
{
    std::vector<std::int64_t> numbers;
    if (value && value->isArray())
        for (const JsonValue& item : value->arrVal)
            numbers.push_back(item.intOr(-1));
    return numbers;
}

// Twenty reuse counts, all zero but the buckets given. counts: (bucket, count) pairs.
std::vector<std::int64_t> cacheReuse(std::initializer_list<std::pair<std::size_t, std::int64_t>> counts)
{
    std::vector<std::int64_t> reuse(20, 0);
    for (auto [bucket, count] : counts)
        reuse[bucket] = count;
    return reuse;
}

// forge cache run's report for program (with arguments) on the caches geometry describes, with
// forge's further options (--reuse), or nullopt after a failed check.
std::optional<JsonValue> cacheRunReport(const std::string& program, std::string_view geometry, std::vector<std::string_view> arguments,
                                        std::vector<std::string_view> options = {})
{
    std::vector<std::string_view> args{ "cache", "run", "--geometry", geometry };
    args.insert(args.end(), options.begin(), options.end());
    args.push_back("--");
    args.push_back(program);
    args.insert(args.end(), arguments.begin(), arguments.end());
    Result result = runForge(args);
    CHECK(result.code == 0);
    if (result.code != 0)
        std::fprintf(stderr, "%s", result.err.c_str());
    auto report = parseJson(result.out);
    CHECK(report.has_value());
    return report;
}

// Compiles source (C, or C++ when it ends in .cpp) in dir into program with the pinned clang
// (clang++ on Linux for C++) and links the forge cache runtime, as the README says to: on Windows
// the compile flags go to a compile step of their own, on Linux to one step that compiles and
// links. flags: forge cache flags' report. hooks: whether to compile with its compile flags.
// Returns whether the program was built.
bool buildCacheFixture(const JsonValue& flags, const std::string& clang, const std::string& dir, const std::string& source,
                       const std::string& program, bool hooks)
{
#ifdef _WIN32
    const JsonValue* driver = flags.get("clang-cl");
    std::vector<std::string> args{ "--no-default-config", "/nologo", "/O2", "/MT", "/c" };
#else
    const JsonValue* driver = flags.get("clang");
    std::vector<std::string> args{ "--no-default-config", "-O2" };
#endif
    CHECK(driver && driver->get("compile") && driver->get("linker") && flags.get("runtime"));
    if (!driver || !driver->get("compile") || !driver->get("linker") || !flags.get("runtime"))
        return false;
    if (hooks)
        for (const JsonValue& flag : driver->get("compile")->arrVal)
            args.push_back(flag.strVal);
    auto run = [&] {
        auto ran = runProcess(clang, args, "", dir);
        CHECK(ran && ran->exitCode == 0);
        if (ran && ran->exitCode != 0)
            std::fprintf(stderr, "%s%s", ran->out.c_str(), ran->err.c_str());
        return ran && ran->exitCode == 0;
    };
#ifdef _WIN32
    if (source.ends_with(".cpp"))
        args.emplace_back("/EHsc");
    args.insert(args.end(), { source, "/Fo" + program + ".obj" });
    if (!run())
        return false;
    args = { "--no-default-config", "/nologo", program + ".obj", std::string(flags.get("runtime")->strOr()), "/Fe" + program, "/clang:-fuse-ld=lld",
             "/link" };
#else
    args.push_back(source);
    args.emplace_back(flags.get("runtime")->strOr());
    args.insert(args.end(), { "-o", program, "-pthread" });
#endif
    for (const JsonValue& flag : driver->get("linker")->arrVal)
        args.push_back(flag.strVal);
    return run();
}

// Misses, reuse distances and line use against counts derived by hand from each scenario's
// accesses. Lines are 64 bytes; L1 4 KiB 4-way (16 sets), L2 16 KiB 4-way (64 sets), L3 64 KiB
// 8-way (128 sets) unless a scenario says otherwise.
void cacheSimulationMatchesHandCountedAccesses(const std::string& program)
{
    constexpr std::string_view geometry = "L1=4K/4,L2=16K/4,L3=64K/8,line=64";
    // Two passes over 1 MiB, one byte of every line: 16384 lines, more than any level holds, so
    // every access misses everywhere. The second pass reuses each line after the 16383 others:
    // distance 16383, bucket 14 (2^13 <= d < 2^14). Each fill has one byte used.
    if (auto report = cacheRunReport(program, geometry, { "stream" }, { "--reuse" })) {
        CHECK(report->get("loads") && report->get("loads")->intOr() == 32768 && report->get("stores")->intOr() == 0);
        CHECK(cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 32768, 32768, 32768 }));
        CHECK(cacheNumbers(report->get("reuse")) == cacheReuse({ { 14, 16384 }, { 19, 16384 } }));
        CHECK(report->get("fills")->intOr() == 32768 && report->get("usedBytes")->intOr() == 32768);
        CHECK(report->get("threads")->intOr() == 1 && report->get("processes")->intOr() == 1);
        // The site is named by its function; on Windows also by the fixture's line, counted here.
        const JsonValue* sites = report->get("sites");
        CHECK(sites && !sites->arrVal.empty());
        if (sites && !sites->arrVal.empty()) {
            const JsonValue& top = sites->arrVal[0];
            CHECK(top.get("function") && top.get("function")->strOr() == "stream");
#ifdef _WIN32
            const std::size_t marker = cacheFixtureSource.find("/* stream load */");
            const auto line = 1 + std::count(cacheFixtureSource.begin(), cacheFixtureSource.begin() + static_cast<std::ptrdiff_t>(marker), '\n');
            CHECK(top.get("line") && top.get("line")->intOr() == line);
            CHECK(top.get("file") && top.get("file")->strOr().ends_with("fixture.c"));
#else
            CHECK(top.get("line") && top.get("line")->isNull());
#endif
        }
    }
    // 32 lines read 100 times: they fit L1 (2 lines in each of 16 sets of 4 ways), so only the
    // first round misses. Later rounds reuse each line after the 31 others: bucket 5.
    if (auto report = cacheRunReport(program, geometry, { "fits" }, { "--reuse" })) {
        CHECK(cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 32, 32, 32 }));
        CHECK(cacheNumbers(report->get("reuse")) == cacheReuse({ { 5, 99 * 32 }, { 19, 32 } }));
    }
    // Two lines 4 KiB apart, alternately, 1000 times each, in a direct-mapped 4 KiB L1: one set, so
    // each evicts the other and every access misses L1. L2's 4 ways hold both: 2 misses. After the
    // first two, each access reuses its line after one other: bucket 1.
    if (auto report = cacheRunReport(program, "L1=4K/1,L2=16K/4,L3=64K/8,line=64", { "conflict", "4096", "1000" }, { "--reuse" })) {
        CHECK(cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 2000, 2, 2 }));
        CHECK(cacheNumbers(report->get("reuse")) == cacheReuse({ { 1, 1998 }, { 19, 2 } }));
    }
    // A last level of 3 sets of one way: lines 3 apart share a set (line mod 3), so alternating
    // them misses every time at every level (L1 and L2 hold one line each).
    if (auto report = cacheRunReport(program, "L1=64/1,L2=64/1,L3=192/1,line=64", { "conflict", "192", "1000" }))
        CHECK(cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 2000, 2000, 2000 }));
    // A last level of one set of 2 ways holds both lines: after their first misses, every access
    // that misses L1 and L2 hits there.
    if (auto report = cacheRunReport(program, "L1=64/1,L2=64/1,L3=128/2,line=64", { "conflict", "64", "1000" }))
        CHECK(cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 2000, 2000, 2 }));
    // Two neighbouring lines alternately, 300000 times each: past the 2^19 access times the runtime
    // numbers before it renumbers the live ones, after which every distance must still be 1.
    if (auto report = cacheRunReport(program, geometry, { "conflict", "64", "300000" }, { "--reuse" })) {
        CHECK(cacheNumbers(report->get("reuse")) == cacheReuse({ { 1, 599998 }, { 19, 2 } }));
        CHECK(cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 2, 2, 2 }));
    }
    // Lines A B A C D E A A: distances first, first, 1 (B), first, first, first, 3 (C D E), 0. The
    // five loads that missed (in L1, L2 and L3) rank above the three that hit.
    if (auto report = cacheRunReport(program, geometry, { "reuse" }, { "--reuse" })) {
        CHECK(cacheNumbers(report->get("reuse")) == cacheReuse({ { 0, 1 }, { 1, 1 }, { 2, 1 }, { 19, 5 } }));
        CHECK(cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 5, 5, 5 }));
        const JsonValue* sites = report->get("sites");
        CHECK(report->get("siteCount")->intOr() == 8 && sites && sites->arrVal.size() == 8);
        for (std::size_t k = 0; sites && k < sites->arrVal.size(); ++k)
            CHECK(cacheNumbers(sites->arrVal[k].get("misses")) == std::vector<std::int64_t>(3, k < 5 ? 1 : 0));
    }
    // 2^18 + 8 lines of 16 bytes, then the first 8 again: the window holds 2^18 lines, so the first
    // 8 leave it and come back as first accesses, each pushing out the oldest: 16 out.
    if (auto report = cacheRunReport(program, "L1=4K/4,L2=16K/4,L3=64K/8,line=16", { "window", "16" }, { "--reuse" })) {
        CHECK(cacheNumbers(report->get("reuse")) == cacheReuse({ { 19, (1 << 18) + 16 } }));
        CHECK(report->get("overflow") && report->get("overflow")->get("reuseWindowEvictions")->intOr() == 16);
    }
    // A load of byte 0, then a 4-byte load at byte 62: it finds line 0 in L1 and misses line 1 at
    // every level, so it counts one miss per level. The fills are lines 0 and 1, with bytes 0, 62
    // and 63, and 0 and 1, used.
    if (auto report = cacheRunReport(program, geometry, { "straddle" }, { "--reuse" })) {
        CHECK(report->get("loads")->intOr() == 2 && cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 2, 2, 2 }));
        CHECK(report->get("fills")->intOr() == 2 && report->get("usedBytes")->intOr() == 5);
        CHECK(cacheNumbers(report->get("reuse")) == cacheReuse({ { 0, 1 }, { 19, 2 } }));
    }
    // 16-byte lines. A 64-byte load of lines 0-3, and a 32-byte store at byte 8 of line 256 that
    // ends at byte 7 of line 258: each access references and fills every line it touches (4 and 3,
    // all of their 64 and 32 bytes used) and counts one miss per level. Sizes are counted as 1, 2,
    // 4, 8, 16, 32, 64 and any other.
    if (auto report = cacheRunReport(program, "L1=4K/4,L2=16K/4,L3=64K/8,line=16", { "wide" }, { "--reuse" })) {
        CHECK(report->get("loads")->intOr() == 1 && report->get("stores")->intOr() == 1 && report->get("bytes")->intOr() == 96);
        CHECK(cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 2, 2, 2 }));
        CHECK(report->get("fills")->intOr() == 7 && report->get("usedBytes")->intOr() == 96);
        CHECK(cacheNumbers(report->get("reuse")) == cacheReuse({ { 19, 7 } }));
        CHECK(cacheNumbers(report->get("loadsBySize")) == std::vector<std::int64_t>({ 0, 0, 0, 0, 0, 0, 1, 0 }));
        CHECK(cacheNumbers(report->get("storesBySize")) == std::vector<std::int64_t>({ 0, 0, 0, 0, 0, 1, 0, 0 }));
    }
    // memcpy, memmove and memset as a loop of line moves makes them: each piece of the source in
    // one line is a load, then a store of the same bytes of the destination; each line a fill
    // writes is a store. The copy reads 56 bytes of line 0 and 44 of line 1 into line 128 and,
    // across its end, line 129: the second store finds line 128 in L1 at distance 1 (line 1) but
    // misses line 129. The move reads 32 bytes each of lines 192 and 193 into line 192, which its
    // first load brought in: its stores hit at distances 0 and 1. The fill writes lines 256 and
    // 257. Every other reference is a first touch and misses every level. Each call is one site.
    if (auto report = cacheRunReport(program, geometry, { "bulk" }, { "--reuse" })) {
        CHECK(report->get("exitCode")->intOr() == 0);
        CHECK(report->get("loads")->intOr() == 4 && report->get("stores")->intOr() == 6 && report->get("bytes")->intOr() == 456);
        CHECK(cacheNumbers(report->get("misses")) == std::vector<std::int64_t>({ 8, 8, 8 }));
        CHECK(report->get("fills")->intOr() == 8 && report->get("usedBytes")->intOr() == 424);
        CHECK(cacheNumbers(report->get("reuse")) == cacheReuse({ { 0, 1 }, { 1, 2 }, { 19, 8 } }));
        CHECK(cacheNumbers(report->get("loadsBySize")) == std::vector<std::int64_t>({ 0, 0, 0, 0, 0, 2, 0, 2 }));
        CHECK(cacheNumbers(report->get("storesBySize")) == std::vector<std::int64_t>({ 0, 0, 0, 0, 0, 2, 2, 2 }));
        // Loads, stores and L1 misses at each site: the fill's, the move's, the copy's.
        using Site = std::array<std::int64_t, 3>;
        std::vector<Site> sites;
        for (const JsonValue& site : report->get("sites")->arrVal)
            sites.push_back({ site.get("loads")->intOr(), site.get("stores")->intOr(), cacheNumbers(site.get("misses")).at(0) });
        std::ranges::sort(sites);
        CHECK(report->get("siteCount")->intOr() == 3 && sites == std::vector<Site>({ { 0, 2, 2 }, { 2, 2, 2 }, { 2, 2, 4 } }));
    }
}

// Reuse distances are measured only under --reuse: without it the report leaves out every reuse
// count, the window's evictions and its size, rather than giving zeros, --text says how to measure
// them, and the caches count the same.
void cacheReuseDistancesAreMeasuredOnlyWhenAsked(const std::string& program)
{
    constexpr std::string_view geometry = "L1=4K/4,L2=16K/4,L3=64K/8,line=64";
    auto without = cacheRunReport(program, geometry, { "reuse" });
    auto with = cacheRunReport(program, geometry, { "reuse" }, { "--reuse" });
    if (!without || !with)
        return;
    CHECK(!without->get("reuse") && with->get("reuse"));
    CHECK(!without->get("overflow")->get("reuseWindowEvictions") && with->get("overflow")->get("reuseWindowEvictions"));
    CHECK(!without->get("limits")->get("reuseWindow") && with->get("limits")->get("reuseWindow"));
    CHECK(!without->get("sites")->arrVal.empty() && !with->get("sites")->arrVal.empty());
    for (const JsonValue& site : without->get("sites")->arrVal)
        CHECK(!site.get("reuse"));
    for (const JsonValue& site : with->get("sites")->arrVal)
        CHECK(site.get("reuse"));
    CHECK(cacheNumbers(without->get("misses")) == std::vector<std::int64_t>({ 5, 5, 5 }));
    CHECK(cacheNumbers(with->get("misses")) == std::vector<std::int64_t>({ 5, 5, 5 }));
    Result text = runForge({ "cache", "run", "--text", "--geometry", geometry, "--", program, "reuse" });
    CHECK(text.code == 0 && text.out.find("\nreuse distances: not measured (forge cache run --reuse measures them)\n") != std::string::npos);
}

// Threads storing to one line: false sharing when their bytes are apart, true sharing when they
// store to the same bytes, nothing when their counters are a line apart.
void cacheSharingIsClassifiedByTheBytesEachThreadWrites(const std::string& program)
{
    constexpr std::string_view geometry = "L1=4K/4,L2=16K/4,L3=64K/8,line=64";
    // The report's one shared line: its writers' masks (sorted), kind, transfers and untracked
    // stores; no masks when the report has no shared line or several.
    struct Line {
        std::vector<std::string> masks;
        std::string kind;
        std::int64_t transfers = -1, untracked = -1;
    };
    auto line = [](const JsonValue& report) {
        Line found;
        const JsonValue* sharing = report.get("sharing");
        if (!sharing || sharing->arrVal.size() != 1)
            return found;
        const JsonValue& entry = sharing->arrVal[0];
        found.kind = std::string(entry.get("kind")->strOr());
        found.transfers = entry.get("transfers")->intOr(-1);
        found.untracked = entry.get("untracked")->intOr(-1);
        for (const JsonValue& writer : entry.get("writers")->arrVal)
            found.masks.emplace_back(writer.get("mask")->strOr());
        std::ranges::sort(found.masks);
        return found;
    };
    // `adjacent`: one thread adds to ints 0 and 2 of a 64-byte-aligned line (bytes 0-3, 8-11), the
    // other to ints 1 and 3 (bytes 4-7, 12-15). Each of the four accesses of a round is one site
    // that both threads ran, 100000 times each.
    if (auto report = cacheRunReport(program, geometry, { "false" })) {
        const Line shared = line(*report);
        CHECK(report->get("sharingCount")->intOr() == 1 && report->get("threads")->intOr() == 2);
        CHECK(shared.masks == std::vector<std::string>({ "0xf0f", "0xf0f0" }));
        CHECK(shared.kind == "false" && shared.transfers >= 1);
        CHECK(report->get("stores")->intOr() == 400000 && report->get("siteCount")->intOr() == 4);
        const JsonValue* sites = report->get("sites");
        for (std::size_t k = 0; sites && k < sites->arrVal.size(); ++k)
            CHECK(sites->arrVal[k].get("loads")->intOr() + sites->arrVal[k].get("stores")->intOr() == 200000);
    }
    if (auto report = cacheRunReport(program, geometry, { "padded" }))
        CHECK(report->get("sharingCount")->intOr() == 0 && report->get("threads")->intOr() == 2);
    if (auto report = cacheRunReport(program, geometry, { "true" })) {
        const Line shared = line(*report);
        CHECK(shared.masks == std::vector<std::string>({ "0xf0f", "0xf0f" }));
        CHECK(shared.kind == "true" && shared.transfers >= 1);
    }
    // Nine threads each storing 10000 times to its own byte of one line: eight writers are
    // recorded, and every store of the ninth counts as untracked.
    if (auto report = cacheRunReport(program, geometry, { "crowd" })) {
        const Line shared = line(*report);
        CHECK(report->get("threads")->intOr() == 9 && shared.masks.size() == 8);
        CHECK(shared.kind == "false" && shared.untracked == 10000);
    }
}

// Under --coherence a store invalidates its line in every other thread's L1 and L2, so that
// thread's next access to the line misses both, counts as a coherence miss at its site, and is
// filled from the last level; without the switch nothing of it shows. The threads take turns, 100
// rounds, so every count is exact: each thread's first access is a cold miss, and the last level
// keeps the few lines.
void cacheCoherenceMissesFollowOtherThreadsStores(const std::string& program)
{
    constexpr std::string_view geometry = "L1=4K/4,L2=16K/4,L3=64K/8,line=64";
    // Each site's loads, stores, misses at L1, L2 and the last level, and coherence misses (-1 when
    // the report has none), sorted.
    using Site = std::array<std::int64_t, 6>;
    auto sitesOf = [](const JsonValue& report) {
        std::vector<Site> sites;
        for (const JsonValue& site : report.get("sites")->arrVal) {
            std::vector<std::int64_t> misses = cacheNumbers(site.get("misses"));
            misses.resize(3, -2);
            const JsonValue* coherence = site.get("coherence");
            sites.push_back({ site.get("loads")->intOr(), site.get("stores")->intOr(), misses[0], misses[1], misses[2],
                              coherence ? coherence->intOr() : -1 });
        }
        std::ranges::sort(sites);
        return sites;
    };
    // Four threads add 1 to their own int of one line, a load and a store each round: from the
    // second round on, three others stored to the line since a thread's last turn, so its load
    // misses L1 and L2 (396 times in all) and its store hits. Only the first thread's first load
    // misses the last level. Without the switch, only the four first loads miss L1 and L2.
    if (auto report = cacheRunReport(program, geometry, { "turnsPacked" }, { "--coherence" })) {
        CHECK(report->get("coherence") && report->get("coherence")->intOr() == 396);
        CHECK(sitesOf(*report) == std::vector<Site>({ { 0, 400, 0, 0, 0, 0 }, { 400, 0, 400, 400, 1, 396 } }));
    }
    if (auto report = cacheRunReport(program, geometry, { "turnsPacked" })) {
        CHECK(!report->get("coherence"));
        CHECK(sitesOf(*report) == std::vector<Site>({ { 0, 400, 0, 0, 0, -1 }, { 400, 0, 4, 4, 1, -1 } }));
    }
    // The same with the ints a line apart: no thread stores to another's line.
    if (auto report = cacheRunReport(program, geometry, { "turnsPadded" }, { "--coherence" })) {
        CHECK(report->get("coherence") && report->get("coherence")->intOr() == 0);
        CHECK(sitesOf(*report) == std::vector<Site>({ { 0, 400, 0, 0, 0, 0 }, { 400, 0, 4, 4, 4, 0 } }));
    }
    if (auto report = cacheRunReport(program, geometry, { "turnsPadded" }))
        CHECK(sitesOf(*report) == std::vector<Site>({ { 0, 400, 0, 0, 0, -1 }, { 400, 0, 4, 4, 4, -1 } }));
    // One thread loads a value and another stores to it, the loading thread first, so its first
    // copies predate any store to the line: from the second round on the load misses L1 and L2 and
    // hits the last level; a load invalidates nothing, so the store always hits after its first
    // miss, which finds the line in the last level.
    if (auto report = cacheRunReport(program, geometry, { "handoff" }, { "--coherence" })) {
        CHECK(report->get("coherence") && report->get("coherence")->intOr() == 99);
        CHECK(sitesOf(*report) == std::vector<Site>({ { 0, 100, 1, 1, 0, 0 }, { 100, 0, 100, 100, 1, 99 } }));
    }
    if (auto report = cacheRunReport(program, geometry, { "handoff" }))
        CHECK(sitesOf(*report) == std::vector<Site>({ { 0, 100, 1, 1, 0, -1 }, { 100, 0, 1, 1, 1, -1 } }));
    // A store first, then a load that pushes the value's line out of its L1 each round (5 lines in
    // a 4-way set; the other 4 a 1 KiB stride apart, so in other sets of L2): its copy in L2 is
    // invalidated too, so the load misses L2 and is a coherence miss though L1 no longer held it.
    if (auto report = cacheRunReport(program, geometry, { "evicted" }, { "--coherence" })) {
        CHECK(report->get("coherence") && report->get("coherence")->intOr() == 99);
        CHECK(sitesOf(*report) == std::vector<Site>({ { 0, 100, 1, 1, 1, 0 }, { 100, 0, 100, 100, 0, 99 }, { 400, 0, 400, 4, 4, 0 } }));
    }
    // A thread's own stores never make its copies stale: two stores to a line (the second hits L1),
    // a load that hits, four lines that push it out of L1 but not L2, then a load of it that hits
    // L2, whose copy predates the second store.
    if (auto report = cacheRunReport(program, geometry, { "own" }, { "--coherence" })) {
        CHECK(report->get("coherence") && report->get("coherence")->intOr() == 0);
        CHECK(sitesOf(*report) == std::vector<Site>({ { 0, 1, 0, 0, 0, 0 },
                                                      { 0, 1, 1, 1, 1, 0 },
                                                      { 1, 0, 0, 0, 0, 0 },
                                                      { 1, 0, 1, 0, 0, 0 },
                                                      { 4, 0, 4, 4, 4, 0 } }));
    }
    Result text = runForge({ "cache", "run", "--text", "--coherence", "--geometry", geometry, "--", program, "handoff" });
    CHECK(text.code == 0 && text.out.find("\ncoherence misses: 99 (98.0% of L1 misses)\n") != std::string::npos);
}

// A run that cannot give a report says why and fails: a program without the runtime, one with the
// runtime but no hooked code, one that ends without its exit handlers, and caches the runtime
// cannot simulate.
void cacheRunsWithoutAReportAreNamedErrors(const std::string& program, const std::string& unhooked)
{
    constexpr std::string_view geometry = "L1=4K/4,L2=16K/4,L3=64K/8,line=64";
    const std::string executable = testExecutablePath();
#ifdef _WIN32
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
#else
    const std::string forge = executable.substr(0, executable.find_last_of('/') + 1) + "forge";
#endif
    Result noRuntime = runForge({ "cache", "run", "--geometry", geometry, "--", forge, "--version" });
    CHECK(noRuntime.code == 2 && noRuntime.out.empty() && noRuntime.err.find("does not link the forge cache runtime") != std::string::npos);
    Result noHooks = runForge({ "cache", "run", "--geometry", geometry, "--", unhooked, "stream" });
    CHECK(noHooks.code == 2 && noHooks.out.empty() && noHooks.err.find("ran no hooked load or store") != std::string::npos);
    Result quit = runForge({ "cache", "run", "--geometry", geometry, "--", program, "quit" });
    CHECK(quit.code == 2 && quit.out.empty() && quit.err.find("without running its exit handlers") != std::string::npos);
    for (auto [spec, why] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
             { "L1=4K/4,L2=16K/4,L3=64K/8", "--geometry takes" },
             { "L1=4K/4,L2=16K/4,L3=64K/8,line=128", "16, 32 or 64" },
             { "L1=48K/16,L2=16K/4,L3=64K/8,line=64", "48 sets" },
             { "L1=4K/3,L2=16K/4,L3=64K/8,line=64", "not a whole number of sets" },
             { "L1=4K,L2=16K/4,L3=64K/8,line=64", "--geometry takes" } }) {
        Result bad = runForge({ "cache", "run", "--geometry", spec, "--", program, "stream" });
        CHECK(bad.code == 2 && bad.out.empty() && bad.err.find(why) != std::string::npos);
    }
}

// The C++ fixture links, runs to its end and reports only the array cookie's store and load and the
// thrown value's store: in the Itanium C++ ABI (Linux) the cookie's accesses come through the
// runtime's stand-ins for AddressSanitizer's cookie functions, which must return the length.
void cacheRunsCxxCodeThatCallsTheRuntimeBeyondLoadsAndStores(const std::string& program)
{
    if (auto report = cacheRunReport(program, "L1=4K/4,L2=16K/4,L3=64K/8,line=64", {})) {
        CHECK(report->get("exitCode")->intOr() == 0);
        CHECK(report->get("loads")->intOr() == 1 && report->get("stores")->intOr() == 2 && report->get("bytes")->intOr() == 20);
        CHECK(cacheNumbers(report->get("loadsBySize")) == std::vector<std::int64_t>({ 0, 0, 0, 1, 0, 0, 0, 0 }));
        CHECK(cacheNumbers(report->get("storesBySize")) == std::vector<std::int64_t>({ 0, 0, 1, 1, 0, 0, 0, 0 }));
    }
}

// A program named by a relative path with a directory part runs from the current directory: on
// Windows also with NoDefaultCurrentDirectoryInExePath set, which makes CreateProcessW's search for
// a name skip the current directory.
void cacheRunStartsAProgramByARelativePath(const std::string& program)
{
    const std::filesystem::path path = pathFromUtf8(program);
    const std::string relative = pathToUtf8(path.parent_path().filename()) + "/" + pathToUtf8(path.filename());
#ifdef _WIN32
    wchar_t saved[16] = {};
    const bool wasSet = GetEnvironmentVariableW(L"NoDefaultCurrentDirectoryInExePath", saved, 16) != 0;
    SetEnvironmentVariableW(L"NoDefaultCurrentDirectoryInExePath", L"1");
#endif
    withCurrentDirectory(pathToUtf8(path.parent_path().parent_path()), [&] {
        Result result = runForge({ "cache", "run", "--geometry", "L1=4K/4,L2=16K/4,L3=64K/8,line=64", "--", relative, "fits" });
        CHECK(result.code == 0);
        if (result.code != 0)
            std::fprintf(stderr, "%s", result.err.c_str());
    });
#ifdef _WIN32
    SetEnvironmentVariableW(L"NoDefaultCurrentDirectoryInExePath", wasSet ? saved : nullptr);
#endif
}

// forge cache gaps against a unit whose functions each hold one kind of memory operation, counted
// by hand from the source.
void cacheGapsCountsWhatTheHooksCannotSee(const std::string& dir)
{
    constexpr std::string_view source = "#include <immintrin.h>\n"
                                        "#include <string.h>\n"
                                        "typedef float Wide __attribute__((vector_size(32)));\n"
                                        "typedef float Four __attribute__((vector_size(16)));\n"
                                        "void wide(Wide* to, const Wide* from) { *to = *from + *from; }\n"
                                        "void four(Four* to, const Four* from) { *to = *from; }\n"
                                        "__attribute__((target(\"avx2\"))) void gather(double* to, const double* base, const int* index)\n"
                                        "{\n"
                                        "    _mm256_storeu_pd(to, _mm256_i32gather_pd(base, _mm_loadu_si128((const __m128i*)index), 8));\n"
                                        "}\n"
                                        "__attribute__((target(\"avx512f\"))) void lanes(double* to, const double* from, __mmask8 m)\n"
                                        "{\n"
                                        "    _mm512_storeu_pd(to, _mm512_maskz_loadu_pd(m, from));\n"
                                        "}\n"
                                        "int scalar(const int* p, int* q) { q[1] = p[0] + p[2]; return q[0]; }\n"
                                        "void copy(char* to, const char* from, unsigned long n) { __builtin_memcpy(to, from, n); }\n"
                                        "__attribute__((no_builtin(\"memcpy\"))) void call(char* to, const char* from, unsigned long n) { memcpy(to, from, n); }\n"
                                        "long count(long* counter) { return __atomic_fetch_add(counter, 1, __ATOMIC_SEQ_CST); }\n"
                                        "int assembly(const int* p) { int v; __asm__(\"movl %1, %0\" : \"=r\"(v) : \"m\"(*p)); return v; }\n"
                                        "__attribute__((no_sanitize(\"address\"))) int skipped(const int* p) { return p[0]; }\n"
                                        "__attribute__((no_sanitize(\"address\"))) void skippedFour(Four* to, const Four* from) { *to = *from; }\n"
                                        "__attribute__((nodebug)) int unplaced(const int* p) { return p[1]; }\n";
    writeFixture(dir + "gaps.c", source);
    // Two C++ units that both compile a member function their header defines: it counts once, by
    // its qualified name. Line tables record the namespaces and classes in CodeView (Windows) only,
    // so elsewhere the name is the bare `sum`. An array of a class with a destructor keeps its
    // length in a cookie ahead of it: a plain store and load in the Microsoft C++ ABI, and in the
    // Itanium ABI (Linux) a store marked `nosanitize` that `__asan_poison_cxx_array_cookie` reports
    // and a call to `__asan_load_cxx_array_cookie` in place of the load. clang's own ignorelist
    // names the Microsoft C++ library's `std::_Find_elem`, here a template of that name.
    writeFixture(dir + "box.h", "namespace ns {\n"
                                "struct Box {\n"
                                "    int value;\n"
                                "    __attribute__((noinline)) int sum() const { return value; }\n"
                                "};\n"
                                "}\n");
    writeFixture(dir + "one.cpp", "#include \"box.h\"\n"
                                  "int one(const ns::Box* box) { return box->sum(); }\n"
                                  "struct Tracked {\n"
                                  "    int value;\n"
                                  "    ~Tracked();\n"
                                  "};\n"
                                  "Tracked* make(int n) { return new Tracked[n]; }\n"
                                  "void destroy(Tracked* p) { delete[] p; }\n"
                                  "namespace std {\n"
                                  "template <class T> __attribute__((noinline)) int _Find_elem(const T* p) { return p[0]; }\n"
                                  "}\n"
                                  "int find(const char* p) { return std::_Find_elem(p); }\n");
    writeFixture(dir + "two.cpp", "#include \"box.h\"\nint two(const ns::Box* box) { return box->sum(); }\n");
    // Warnings are errors, as in many real builds: a flag the IR compile leaves unused fails it.
    JsonWriter db;
    db.beginArray();
    for (std::string_view file : { "gaps.c", "one.cpp", "two.cpp" }) {
        db.beginObject().key("directory").string(slashes(dir)).key("file").string(file).key("arguments").beginArray();
#ifdef _WIN32
        db.string("clang-cl").string("/WX").string("/c").string(file);
#else
        db.string(file.ends_with(".c") ? "clang" : "clang++").string("-Werror").string("-c").string(file);
#endif
        db.endArray().endObject();
    }
    db.endArray();
    writeFixture(dir + "compile_commands.json", db.text());
    withCurrentDirectory(dir, [&] {
        Result result = runForge({ "cache", "gaps", "--all", "--compile-commands", "compile_commands.json" });
        CHECK(result.code == 0);
        if (result.code != 0)
            std::fprintf(stderr, "%s", result.err.c_str());
        auto report = parseJson(result.out);
        CHECK(report && report->get("units") && report->get("units")->intOr() == 3 && report->get("functions")->intOr() == 19);
        if (!report || !report->get("unseen") || !report->get("top"))
            return;
        // Each function's hooked operations, then its unseen ones: target intrinsics, inline
        // assembly, bulk calls, other. wide: a 32-byte load and store. four: a 16-byte one. gather:
        // the index's load and the 32-byte store are hooked, the gather intrinsic is not. lanes: a
        // masked load, hooked lane by lane, and a 64-byte store. scalar: three 4-byte loads and a
        // store. copy: one memcpy, through the runtime. call: a memcpy left a call to the C library
        // (no_builtin). count: one atomic add. assembly: an asm statement with a memory operand.
        // skipped: a 4-byte load in a function without callbacks; skippedFour: a 16-byte load and
        // store there. ns::Box::sum: one 4-byte load. make, destroy: the array cookie's store and
        // load. std::_Find_elem: one 1-byte load (find, which calls it, has none). unplaced: one
        // 4-byte load, in a function without debug information, so with no file and line 0 rather
        // than a guessed place.
        const JsonValue& unseen = *report->get("unseen");
        CHECK(report->get("hooked")->intOr() == 19 && unseen.get("intrinsic")->intOr() == 1 && unseen.get("asm")->intOr() == 1);
        CHECK(unseen.get("bulk")->intOr() == 1 && unseen.get("other")->intOr() == 3);
        using Place = std::pair<std::string, std::int64_t>; // file and line
        std::map<std::string, std::vector<std::int64_t>> counts;
        std::map<std::string, Place> places;
        for (const JsonValue& function : report->get("top")->arrVal) {
            const std::string name(function.get("function")->strOr());
            for (std::string_view key : { "hooked", "intrinsic", "asm", "bulk", "other" })
                counts[name].push_back(function.get(key)->intOr(-1));
            places[name] = { std::string(function.get("file")->strOr()), function.get("line")->intOr(-1) };
        }
        CHECK(counts["wide"] == std::vector<std::int64_t>({ 2, 0, 0, 0, 0 }));
        CHECK(counts["four"] == std::vector<std::int64_t>({ 2, 0, 0, 0, 0 }));
        CHECK(counts["gather"] == std::vector<std::int64_t>({ 2, 1, 0, 0, 0 }));
        CHECK(counts["lanes"] == std::vector<std::int64_t>({ 2, 0, 0, 0, 0 }));
        CHECK(counts["scalar"] == std::vector<std::int64_t>({ 4, 0, 0, 0, 0 }));
        CHECK(counts["copy"] == std::vector<std::int64_t>({ 1, 0, 0, 0, 0 }));
        CHECK(counts["call"] == std::vector<std::int64_t>({ 0, 0, 0, 1, 0 }));
        CHECK(counts["count"] == std::vector<std::int64_t>({ 1, 0, 0, 0, 0 }));
        CHECK(counts["assembly"] == std::vector<std::int64_t>({ 0, 0, 1, 0, 0 }));
        CHECK(counts["skipped"] == std::vector<std::int64_t>({ 0, 0, 0, 0, 1 }));
        CHECK(counts["skippedFour"] == std::vector<std::int64_t>({ 0, 0, 0, 0, 2 }));
#ifdef _WIN32
        const std::string boxSum = "ns::Box::sum";
#else
        const std::string boxSum = "sum";
#endif
        CHECK(counts[boxSum] == std::vector<std::int64_t>({ 1, 0, 0, 0, 0 }));
        CHECK(counts["make"] == std::vector<std::int64_t>({ 1, 0, 0, 0, 0 }));
        CHECK(counts["destroy"] == std::vector<std::int64_t>({ 1, 0, 0, 0, 0 }));
        // The template's name, with or without its namespace and arguments, varies by platform.
        auto findElem = std::ranges::find_if(counts, [](const auto& entry) { return entry.first.find("_Find_elem") != std::string::npos; });
        CHECK(findElem != counts.end() && findElem->second == std::vector<std::int64_t>({ 1, 0, 0, 0, 0 }));
        CHECK(counts["unplaced"] == std::vector<std::int64_t>({ 1, 0, 0, 0, 0 }));
        CHECK(places["wide"] == Place("gaps.c", 5) && places["gather"] == Place("gaps.c", 7));
        CHECK(places["skipped"] == Place("gaps.c", 20) && places[boxSum] == Place("box.h", 4));
        CHECK(places["unplaced"] == Place("", 0));
        // --text gives a function a place only when its debug information does.
        Result text = runForge({ "cache", "gaps", "--all", "--text", "--compile-commands", "compile_commands.json" });
        CHECK(text.out.find("  wide (gaps.c:5)\n") != std::string::npos && text.out.find("  unplaced\n") != std::string::npos);
    });
}

int runCacheTests()
{
    const int before = checks, failedBefore = failures;
    const std::string dir = makeTempDir();
    CompileCommand command;
#ifdef _WIN32
    command.arguments = { "clang-cl" };
#else
    command.arguments = { "clang" };
#endif
    command.file = "fixture.c";
    auto clang = findPinnedClang(command);
    command.file = "cxx.cpp";
    auto clangCxx = findPinnedClang(command);
    CHECK(clang.has_value() && clangCxx.has_value());
    Result flags = runForge({ "cache", "flags" });
    CHECK(flags.code == 0);
    auto flagsReport = parseJson(flags.out);
    CHECK(flagsReport.has_value());
    if (clang && clangCxx && flagsReport) {
        writeFixture(dir + "fixture.c", cacheFixtureSource);
        writeFixture(dir + "cxx.cpp", cacheCxxFixtureSource);
#ifdef _WIN32
        const std::string program = dir + "fixture.exe", unhooked = dir + "unhooked.exe", cxx = dir + "cxx.exe";
#else
        const std::string program = dir + "fixture", unhooked = dir + "unhooked", cxx = dir + "cxx";
#endif
        if (buildCacheFixture(*flagsReport, *clang, dir, dir + "fixture.c", program, true)) {
            cacheSimulationMatchesHandCountedAccesses(program);
            cacheReuseDistancesAreMeasuredOnlyWhenAsked(program);
            cacheSharingIsClassifiedByTheBytesEachThreadWrites(program);
            cacheCoherenceMissesFollowOtherThreadsStores(program);
            cacheRunStartsAProgramByARelativePath(program);
            if (buildCacheFixture(*flagsReport, *clang, dir, dir + "fixture.c", unhooked, false))
                cacheRunsWithoutAReportAreNamedErrors(program, unhooked);
        }
        if (buildCacheFixture(*flagsReport, *clangCxx, dir, dir + "cxx.cpp", cxx, true))
            cacheRunsCxxCodeThatCallsTheRuntimeBeyondLoadsAndStores(cxx);
        cacheGapsCountsWhatTheHooksCannotSee(dir);
    }
    removeAll(dir);
    std::fprintf(stderr, "cache: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
