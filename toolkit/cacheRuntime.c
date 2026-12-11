// The forge cache runtime (toolkit/README.md, "forge cache"). forge compiles it with the pinned
// clang, without instrumentation; a program compiled with AddressSanitizer's instrumentation in
// callback mode, the callbacks renamed to forge's (`forge cache flags`), links it in place of
// AddressSanitizer's runtime. Every load and store of any width, and every memcpy, memmove and
// memset, then runs through a simulation of the machine's caches, attributed to its access site
// (the callback's return address): each thread has a private L1 and L2, all threads share the last
// level. At exit one JSON file holds what was seen. `forge cache run` sets the environment this
// reads:
//   FORGE_CACHE_OUT       a directory; the report is <pid>-<runtime address>.json in it
//   FORGE_CACHE_GEOMETRY  line,l1Bytes,l1Ways,l2Bytes,l2Ways,l3Bytes,l3Ways (decimal)
//   FORGE_CACHE_REUSE     1 to measure reuse distances too; their tables are most of a thread's
//                         memory, and keeping them most of an access's time
//   FORGE_CACHE_COHERENCE 1 to model coherence: a store invalidates its line in every other
//                         thread's L1 and L2, whose next access to it then misses both
// Without FORGE_CACHE_OUT the callbacks do only the copies and fills the program asked for, and
// nothing is written.
//
// Every table is bounded; what does not fit is counted in the report, never dropped silently.
// Without coherence an access to the line the thread referenced last takes no lock and calls no
// operating-system function: it reads a thread-local pointer and updates that thread's tables.
#ifndef _WIN32
#define _GNU_SOURCE // dl_iterate_phdr
#endif
#include <sanitizer/asan_interface.h> // the declarations of AddressSanitizer's interface, from clang
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h> // atexit, from the C runtime the program links

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#pragma comment(lib, "kernel32")
#define CACHE_THREAD_LOCAL __declspec(thread)
#else
#include <fcntl.h>
#include <link.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>
#define CACHE_THREAD_LOCAL __thread __attribute__((tls_model("initial-exec")))
#endif

enum {
    // Threads with their own caches and tables; a later thread's accesses are only counted. A
    // thread's tables (below) take 1.7 MB and 32 bytes an L1 line and 16 an L2 line (1.9 MB for 48
    // KiB and 512 KiB); reuse distances add 17.3 MB, coherence 0.13 MB and 16 bytes an L1 and an L2
    // line (0.27 MB). They are committed at its first access (Windows charges all of it to the
    // commit limit then) and given memory page by page as they fill.
    CACHE_THREADS = 256,
    // Access sites per thread (72 bytes each, 160 more with reuse distances and 8 more with
    // coherence). Accesses at sites beyond these are counted at one unattributed site.
    CACHE_SITES = 16384,
    CACHE_SITE_SLOTS = 2 * CACHE_SITES,
    // Distinct lines whose reuse distance is exact, per thread: 2^18 lines are 16 MiB of 64-byte
    // lines, more than the last-level cache of the machine this was written on (6 MiB). A line not
    // touched while 2^18 others were leaves the window (counted), and its next access counts as a
    // first.
    CACHE_WINDOW = 1 << 18,
    // Access times in the Fenwick tree; when they run out the live times are renumbered 1..live.
    CACHE_TIMES = 2 * CACHE_WINDOW,
    CACHE_LINE_SLOTS = 2 * CACHE_WINDOW,
    // Reuse distance d in log2 buckets: [0] d = 0; [b] 2^(b-1) <= d < 2^b for b = 1..18 (d is at
    // most CACHE_WINDOW - 1); [19] a first access, or one after the line left the window.
    CACHE_BUCKETS = 20,
    // Memory lines whose writers are recorded: stripes of entries, each stripe behind its own lock,
    // 160 bytes an entry and 8 more with coherence. An entry is never freed; a stripe takes no new
    // line once three quarters full, so a lookup always ends at an empty entry. Up to 196,608
    // lines: 12 MiB of 64-byte lines. With coherence a store invalidates only lines that have an
    // entry: a line the table has no room for keeps every thread's copies valid.
    CACHE_SHARED_STRIPES = 1024,
    CACHE_SHARED_PER_STRIPE = 256,
    CACHE_SHARED_FULL = CACHE_SHARED_PER_STRIPE / 4 * 3,
    // Writer threads recorded per line: eight, so eight threads each writing its own 8-byte slot of
    // one 64-byte line are all seen. Stores by others are counted as untracked.
    CACHE_WRITERS = 8,
    CACHE_LLC_STRIPES = 256,
    // Access sizes counted apart: 1, 2, 4, 8, 16, 32 and 64 bytes, then any other.
    CACHE_SIZES = 8,
    // A lookup's result is the levels it missed, 0-3, with this flag when a copy missed because
    // another thread's store made it stale.
    CACHE_STALE = 4,
};

// One L1 way. tag: line + 1, 0 when empty. stamp: when last used; the least in a set is the least
// recently used way. used: the bytes of the line read or written since it was filled. site: whose
// miss filled it.
typedef struct {
    uint64_t tag;
    uint64_t stamp;
    uint64_t used;
    uint32_t site;
    uint32_t unused;
} CacheL1Way;

// One L2 or last-level way.
typedef struct {
    uint64_t tag;
    uint64_t stamp;
} CacheWay;

// One access site's statistics. misses[k]: accesses that missed level k + 1. fills: L1 lines its
// misses brought in; usedBytes: how many bytes of them were used before they left L1. Its reuse
// counts and coherence misses are in the thread's tables that FORGE_CACHE_REUSE and
// FORGE_CACHE_COHERENCE make.
typedef struct {
    uint64_t pc;
    uint64_t loads;
    uint64_t stores;
    uint64_t bytes;
    uint64_t misses[3];
    uint64_t fills;
    uint64_t usedBytes;
} CacheSite;

typedef uint64_t CacheReuse[CACHE_BUCKETS]; // one site's count of accesses per reuse-distance bucket

// With coherence, what one L1 or L2 way of a thread knows of its line's stores. counter: the line's
// store count in cache.versions, or NULL when the line had no sharing entry yet; seen: that count
// when the copy was last brought up to date, this thread's own stores included (with counter NULL,
// the entry count of the line's stripe then). Kept apart from the ways, which stay as they are
// without coherence.
typedef struct {
    uint64_t* counter;
    uint64_t seen;
} CacheSync;

typedef struct {
    uint64_t pc;
    uint64_t index;
} CacheSiteSlot;

// A line in the reuse window and the time of its last access.
typedef struct {
    uint64_t tag;
    uint64_t time;
} CacheLineSlot;

// The writers of one memory line. tag: line + 1, 0 while free. lastWriter: the thread that stored
// last; transfers: how often that changed. A writer's mask: the bytes it stored to; site: its first
// store's site, in that thread's table.
typedef struct {
    uint64_t tag;
    uint64_t transfers;
    uint64_t untracked;
    uint32_t lastWriter;
    uint32_t writers;
    struct {
        uint64_t mask;
        uint32_t thread;
        uint32_t site;
    } writer[CACHE_WRITERS];
} CacheShared;

typedef struct {
    uint32_t id;                     // 1, 2, ... in order of first access
    uint64_t hooked[2][CACHE_SIZES]; // [store][size class]
    uint64_t clock;
    uint64_t lastTag; // tag of the line referenced last, whose L1 way is lastWay
    CacheL1Way* lastWay;
    uint64_t now;  // reuse: the last access time given out
    uint64_t live; // lines in the window
    uint64_t windowEvictions;
    uint64_t sharingUntracked; // stores to lines the sharing table had no room for
    uint64_t siteCount;
    uint64_t lastStoreTag; // the line of the last store, its sharing entry and writer slot
    CacheShared* lastShared;
    int lastSlot;
    int lastUntracked;
    CacheL1Way* l1;
    CacheWay* l2;
    CacheSite* sites; // CACHE_SITES + 1: the last is the unattributed site
    CacheSiteSlot* siteSlots;
    // Reuse distances' tables, NULL without FORGE_CACHE_REUSE: each site's counts (CACHE_SITES + 1,
    // as sites), and the window.
    CacheReuse* reuse;
    int32_t* fenwick; // 1..CACHE_TIMES
    uint64_t* lineAt; // the line tag at each time
    CacheLineSlot* lineSlots;
    // Coherence's tables, NULL without FORGE_CACHE_COHERENCE: each L1 and L2 way's CacheSync, and
    // each site's coherence misses (CACHE_SITES + 1, as sites).
    CacheSync* l1Sync;
    CacheSync* l2Sync;
    uint64_t* coherence;
} CacheThread;

enum { CACHE_UNTOUCHED,
       CACHE_STARTING,
       CACHE_READY,
       CACHE_OFF,
       CACHE_FAILED };

static struct {
    volatile int state;
    volatile int stopped;
    int reuse;     // FORGE_CACHE_REUSE is 1
    int coherence; // FORGE_CACHE_COHERENCE is 1
    uint64_t line;
    uint32_t lineShift;
    uint64_t bytes[3];
    uint64_t ways[3];
    uint64_t sets[3];
    CacheWay* llc;
    uint64_t* llcClock;
    CacheShared* shared;
    uint64_t* versions; // with coherence: each sharing entry's count of stores, in the entry's place
    // Entries claimed per stripe: written under the stripe's lock after the entry's tag, read
    // without it (coherence) before a lookup, so a count that has not changed means no new entry.
    uint32_t sharedFill[CACHE_SHARED_STRIPES];
    volatile int llcLocks[CACHE_LLC_STRIPES][16]; // one lock per 64-byte line
    volatile int sharedLocks[CACHE_SHARED_STRIPES][16];
    volatile uint32_t nextThread;
    CacheThread* volatile threads[CACHE_THREADS + 1];
    volatile uint64_t lostAccesses;
    volatile uint32_t lostThreads;
    char error[200];
#ifdef _WIN32
    wchar_t path[4096];
#else
    char path[4096];
#endif
} cache;

static CACHE_THREAD_LOCAL CacheThread* cacheTls;
static CacheThread cacheIdle; // what a thread that is not simulated points at: no tables

static void* cacheAllocate(uint64_t bytes)
{
#ifdef _WIN32
    return VirtualAlloc(NULL, (SIZE_T)bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* memory = mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return memory == MAP_FAILED ? NULL : memory;
#endif
}

// Waits a little: spins first, then gives the processor away.
static void cachePause(unsigned spins)
{
    if (spins < 64) {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
        __builtin_ia32_pause();
#endif
    } else {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
}

static void cacheLock(volatile int* lock)
{
    for (unsigned spins = 0; __atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE); ++spins)
        while (__atomic_load_n(lock, __ATOMIC_RELAXED))
            cachePause(spins++);
}

static void cacheUnlock(volatile int* lock)
{
    __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
}

static void cacheFail(const char* message)
{
    size_t n = 0;
    for (; message[n] && n + 1 < sizeof cache.error; ++n)
        cache.error[n] = message[n];
    cache.error[n] = 0;
}

// --- The report file: a buffered writer over the operating system's file calls ---

typedef struct {
    char buffer[1 << 16];
    size_t used;
    int failed;
#ifdef _WIN32
    HANDLE file;
#else
    int file;
#endif
} CacheOut;

static CacheOut cacheOut;

static void cacheFlush(CacheOut* out)
{
    size_t done = 0;
    while (done < out->used && !out->failed) {
#ifdef _WIN32
        DWORD written = 0;
        if (!WriteFile(out->file, out->buffer + done, (DWORD)(out->used - done), &written, NULL) || written == 0)
            out->failed = 1;
#else
        ssize_t written = write(out->file, out->buffer + done, out->used - done);
        if (written <= 0)
            out->failed = 1;
#endif
        else
            done += (size_t)written;
    }
    out->used = 0;
}

static void cachePut(CacheOut* out, const char* text, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (out->used == sizeof out->buffer)
            cacheFlush(out);
        out->buffer[out->used++] = text[i];
    }
}

static void cacheText(CacheOut* out, const char* text)
{
    size_t n = 0;
    while (text[n])
        ++n;
    cachePut(out, text, n);
}

static void cacheNumber(CacheOut* out, uint64_t value)
{
    char digits[20];
    int n = 0;
    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (n)
        cachePut(out, &digits[--n], 1);
}

// name, then value in decimal.
static void cacheField(CacheOut* out, const char* name, uint64_t value)
{
    cacheText(out, name);
    cacheNumber(out, value);
}

// value as a JSON string "0x...": a 64-bit mask does not fit a double exactly.
static void cacheHex(CacheOut* out, uint64_t value)
{
    char digits[16];
    int n = 0;
    do {
        digits[n++] = "0123456789abcdef"[value & 15];
        value >>= 4;
    } while (value);
    cacheText(out, "\"0x");
    while (n)
        cachePut(out, &digits[--n], 1);
    cachePut(out, "\"", 1);
}

// text as a JSON string. text: n bytes of UTF-8.
static void cacheString(CacheOut* out, const char* text, size_t n)
{
    cachePut(out, "\"", 1);
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)text[i];
        if (c == '"' || c == '\\') {
            const char escaped[2] = { '\\', (char)c };
            cachePut(out, escaped, 2);
        } else if (c < 0x20) {
            const char escaped[6] = { '\\', 'u', '0', '0', "0123456789abcdef"[c >> 4], "0123456789abcdef"[c & 15] };
            cachePut(out, escaped, 6);
        } else
            cachePut(out, (const char*)&c, 1);
    }
    cachePut(out, "\"", 1);
}

static int cacheOpen(CacheOut* out)
{
    out->used = 0;
    out->failed = 0;
#ifdef _WIN32
    out->file = CreateFileW(cache.path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    return out->file != INVALID_HANDLE_VALUE;
#else
    out->file = open(cache.path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    return out->file >= 0;
#endif
}

static void cacheClose(CacheOut* out)
{
    cacheFlush(out);
#ifdef _WIN32
    CloseHandle(out->file);
#else
    close(out->file);
#endif
}

// The file a run starts with. The report replaces it at exit, so a file still saying
// "complete":false after the program ended means the program ended without running its exit
// handlers (a crash, _exit, TerminateProcess), or that the runtime could not start ("error").
static void cacheWriteStart(void)
{
    if (!cacheOpen(&cacheOut))
        return;
    cacheText(&cacheOut, "{\"schema\":\"forge-cache-run-1\",\"complete\":false");
    if (cache.error[0]) {
        cacheText(&cacheOut, ",\"error\":");
        size_t n = 0;
        while (cache.error[n])
            ++n;
        cacheString(&cacheOut, cache.error, n);
    }
    cacheText(&cacheOut, "}\n");
    cacheClose(&cacheOut);
}

// --- Start-up: settings, the shared last level and the sharing table ---

// Reads FORGE_CACHE_GEOMETRY's seven numbers into values; false when malformed.
static int cacheReadNumbers(const char* text, uint64_t values[7])
{
    for (int k = 0; k < 7; ++k) {
        uint64_t n = 0;
        int digits = 0;
        for (; *text >= '0' && *text <= '9'; ++text, ++digits) {
            if (n > (UINT64_MAX - 9) / 10)
                return 0;
            n = n * 10 + (uint64_t)(*text - '0');
        }
        if (!digits || (k < 6 && *text++ != ','))
            return 0;
        values[k] = n;
    }
    return *text == 0;
}

static int cachePowerOfTwo(uint64_t n)
{
    return n && !(n & (n - 1));
}

// Applies the geometry text; false with a named error in cache.error when it cannot be simulated
// (forge checks the same before it runs the program).
static int cacheSetGeometry(const char* text)
{
    uint64_t values[7];
    if (!cacheReadNumbers(text, values)) {
        cacheFail("FORGE_CACHE_GEOMETRY is not seven comma-separated numbers");
        return 0;
    }
    // A line's bytes are a mask in 64 bits.
    cache.line = values[0];
    if (cache.line != 16 && cache.line != 32 && cache.line != 64) {
        cacheFail("the line size must be 16, 32 or 64 bytes");
        return 0;
    }
    cache.lineShift = (uint32_t)__builtin_ctzll(cache.line);
    for (int level = 0; level < 3; ++level) {
        cache.bytes[level] = values[1 + 2 * level];
        cache.ways[level] = values[2 + 2 * level];
        // Divisions only, so no size overflows: lines, then sets of ways lines, at least one.
        const uint64_t ways = cache.ways[level], lines = cache.bytes[level] / cache.line;
        if (ways == 0 || cache.bytes[level] % cache.line || lines % ways || lines < ways) {
            cacheFail("a level's size is not a whole number of sets of its ways");
            return 0;
        }
        cache.sets[level] = lines / ways;
        // L1 and L2 pick a set with a mask; the last level takes any count (modulo).
        if (level < 2 && !cachePowerOfTwo(cache.sets[level])) {
            cacheFail("L1 and L2 need a power-of-two number of sets");
            return 0;
        }
    }
    return 1;
}

// Whether the environment variable name is exactly "1".
static int cacheSwitchOn(const char* name)
{
#ifdef _WIN32
    char value[2];
    return GetEnvironmentVariableA(name, value, sizeof value) == 1 && value[0] == '1';
#else
    const char* value = getenv(name);
    return value && value[0] == '1' && value[1] == 0;
#endif
}

// Reads the environment: false when FORGE_CACHE_OUT is unset (the runtime stays off); otherwise
// cache.path is the report's path, cache.reuse and cache.coherence what to measure besides misses,
// and cache.error says what is wrong with the geometry, if anything.
static int cacheReadSettings(void)
{
    char geometry[128];
    int haveGeometry = 0;
#ifdef _WIN32
    wchar_t directory[4000];
    const DWORD length = GetEnvironmentVariableW(L"FORGE_CACHE_OUT", directory, 4000);
    if (length == 0 || length >= 4000)
        return 0;
    const DWORD geometryLength = GetEnvironmentVariableA("FORGE_CACHE_GEOMETRY", geometry, sizeof geometry);
    haveGeometry = geometryLength > 0 && geometryLength < sizeof geometry;
    uint64_t n = 0;
    for (; n < length; ++n)
        cache.path[n] = directory[n];
    cache.path[n++] = L'\\';
#else
    const char* directory = getenv("FORGE_CACHE_OUT");
    uint64_t n = 0;
    while (directory && directory[n] && n < 4000)
        ++n;
    if (n == 0 || n == 4000)
        return 0;
    const char* geometryText = getenv("FORGE_CACHE_GEOMETRY");
    if (geometryText) {
        size_t k = 0;
        for (; geometryText[k] && k + 1 < sizeof geometry; ++k)
            geometry[k] = geometryText[k];
        geometry[k] = 0;
        haveGeometry = geometryText[k] == 0;
    }
    for (uint64_t k = 0; k < n; ++k)
        cache.path[k] = directory[k];
    cache.path[n++] = '/';
#endif
    // <pid>-<this runtime's address>.json: one file per process and per copy of the runtime in it.
    char digits[20];
    int count = 0;
#ifdef _WIN32
    uint64_t number = GetCurrentProcessId();
#else
    uint64_t number = (uint64_t)getpid();
#endif
    do {
        digits[count++] = (char)('0' + number % 10);
        number /= 10;
    } while (number);
    while (count)
        cache.path[n++] = digits[--count];
    cache.path[n++] = '-';
    number = (uint64_t)(uintptr_t)&cache;
    do {
        digits[count++] = "0123456789abcdef"[number & 15];
        number >>= 4;
    } while (number);
    while (count)
        cache.path[n++] = digits[--count];
    const char suffix[] = ".json";
    for (int k = 0; suffix[k]; ++k)
        cache.path[n++] = suffix[k];
    cache.path[n] = 0;
    cache.reuse = cacheSwitchOn("FORGE_CACHE_REUSE");
    cache.coherence = cacheSwitchOn("FORGE_CACHE_COHERENCE");
    if (!haveGeometry)
        cacheFail("FORGE_CACHE_GEOMETRY is not set");
    else
        cacheSetGeometry(geometry);
    return 1;
}

// Starts the runtime once; a second caller waits until the first has finished.
static void cacheStart(void)
{
    int expected = CACHE_UNTOUCHED;
    if (!__atomic_compare_exchange_n(&cache.state, &expected, CACHE_STARTING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        for (unsigned spins = 0; __atomic_load_n(&cache.state, __ATOMIC_ACQUIRE) == CACHE_STARTING;)
            cachePause(spins++);
        return;
    }
    int state = CACHE_OFF;
    if (cacheReadSettings()) {
        state = CACHE_FAILED;
        if (!cache.error[0]) {
            cache.llc = (CacheWay*)cacheAllocate(cache.sets[2] * cache.ways[2] * sizeof(CacheWay));
            cache.llcClock = (uint64_t*)cacheAllocate(cache.sets[2] * sizeof(uint64_t));
            cache.shared = (CacheShared*)cacheAllocate((uint64_t)CACHE_SHARED_STRIPES * CACHE_SHARED_PER_STRIPE * sizeof(CacheShared));
            if (cache.coherence)
                cache.versions = (uint64_t*)cacheAllocate((uint64_t)CACHE_SHARED_STRIPES * CACHE_SHARED_PER_STRIPE * sizeof(uint64_t));
            if (cache.llc && cache.llcClock && cache.shared && (cache.versions || !cache.coherence))
                state = CACHE_READY;
            else
                cacheFail("cannot allocate the last-level cache and the sharing table");
        }
        cacheWriteStart();
    }
    __atomic_store_n(&cache.state, state, __ATOMIC_RELEASE);
}

// The calling thread's state, made at its first access. A thread past CACHE_THREADS, or whose
// tables cannot be allocated, gets cacheIdle and its accesses are counted as lost.
static __attribute__((noinline)) CacheThread* cacheThreadStart(void)
{
    cacheStart();
    cacheTls = &cacheIdle;
    if (__atomic_load_n(&cache.state, __ATOMIC_ACQUIRE) != CACHE_READY)
        return &cacheIdle;
    const uint32_t id = __atomic_add_fetch(&cache.nextThread, 1, __ATOMIC_ACQ_REL);
    if (id > CACHE_THREADS) {
        __atomic_add_fetch(&cache.lostThreads, 1, __ATOMIC_RELAXED);
        return &cacheIdle;
    }
    const uint64_t l1Ways = cache.sets[0] * cache.ways[0], l2Ways = cache.sets[1] * cache.ways[1];
    // The reuse and coherence tables' sizes are 0 without them.
    const uint64_t reuse = (uint64_t)cache.reuse, coherence = (uint64_t)cache.coherence;
    const uint64_t sizes[12] = {
        sizeof(CacheThread),
        l1Ways * sizeof(CacheL1Way),
        l2Ways * sizeof(CacheWay),
        (CACHE_SITES + 1) * (uint64_t)sizeof(CacheSite),
        CACHE_SITE_SLOTS * (uint64_t)sizeof(CacheSiteSlot),
        reuse * (CACHE_SITES + 1) * sizeof(CacheReuse),
        reuse * (CACHE_TIMES + 1) * sizeof(int32_t),
        reuse * (CACHE_TIMES + 1) * sizeof(uint64_t),
        reuse * CACHE_LINE_SLOTS * sizeof(CacheLineSlot),
        coherence * l1Ways * sizeof(CacheSync),
        coherence * l2Ways * sizeof(CacheSync),
        coherence * (CACHE_SITES + 1) * sizeof(uint64_t),
    };
    uint64_t total = 0, offsets[12];
    for (int k = 0; k < 12; ++k) {
        offsets[k] = total;
        total += (sizes[k] + 63) & ~(uint64_t)63;
    }
    char* block = (char*)cacheAllocate(total);
    if (!block) {
        __atomic_add_fetch(&cache.lostThreads, 1, __ATOMIC_RELAXED);
        return &cacheIdle;
    }
    CacheThread* thread = (CacheThread*)block;
    thread->id = id;
    thread->l1 = (CacheL1Way*)(block + offsets[1]);
    thread->l2 = (CacheWay*)(block + offsets[2]);
    thread->sites = (CacheSite*)(block + offsets[3]);
    thread->siteSlots = (CacheSiteSlot*)(block + offsets[4]);
    if (cache.reuse) {
        thread->reuse = (CacheReuse*)(block + offsets[5]);
        thread->fenwick = (int32_t*)(block + offsets[6]);
        thread->lineAt = (uint64_t*)(block + offsets[7]);
        thread->lineSlots = (CacheLineSlot*)(block + offsets[8]);
    }
    if (cache.coherence) {
        thread->l1Sync = (CacheSync*)(block + offsets[9]);
        thread->l2Sync = (CacheSync*)(block + offsets[10]);
        thread->coherence = (uint64_t*)(block + offsets[11]);
    }
    thread->lastSlot = -1;
    __atomic_store_n(&cache.threads[id], thread, __ATOMIC_RELEASE);
    cacheTls = thread;
    return thread;
}

// --- Sites ---

// The index of pc's site in the thread's table, CACHE_SITES once the table is full.
static uint64_t cacheSiteOf(CacheThread* t, uint64_t pc)
{
    uint64_t slot = (pc * 0x9E3779B97F4A7C15ull) >> (64 - 15);
    for (;; slot = (slot + 1) & (CACHE_SITE_SLOTS - 1)) {
        CacheSiteSlot* s = &t->siteSlots[slot];
        if (s->pc == pc)
            return s->index;
        if (s->pc == 0) {
            if (t->siteCount == CACHE_SITES)
                return CACHE_SITES;
            s->pc = pc;
            s->index = t->siteCount;
            t->sites[t->siteCount].pc = pc;
            return t->siteCount++;
        }
    }
}

// --- Reuse distance: the stack algorithm of Mattson et al. (1970) over a Fenwick tree ---
//
// Each line in the window has one mark, at the time of its last access. The distance of an access
// is the number of marks after the line's own: the distinct lines touched since.

static uint64_t cacheFenwickPrefix(const CacheThread* t, uint64_t i)
{
    int64_t sum = 0;
    for (; i; i &= i - 1)
        sum += t->fenwick[i];
    return (uint64_t)sum;
}

static void cacheFenwickAdd(CacheThread* t, uint64_t i, int32_t delta)
{
    for (; i <= CACHE_TIMES; i += i & (0 - i))
        t->fenwick[i] += delta;
}

// The earliest marked time; the window holds at least one line.
static uint64_t cacheFenwickFirst(const CacheThread* t)
{
    uint64_t position = 0;
    for (uint64_t step = CACHE_TIMES; step; step >>= 1)
        if (position + step <= CACHE_TIMES && t->fenwick[position + step] == 0)
            position += step;
    return position + 1;
}

static uint64_t cacheLineHome(uint64_t tag)
{
    return (tag * 0x9E3779B97F4A7C15ull) >> (64 - 19);
}

// The slot holding tag, or the empty slot where it would go (linear probing).
static CacheLineSlot* cacheLineFind(CacheThread* t, uint64_t tag)
{
    for (uint64_t i = cacheLineHome(tag);; i = (i + 1) & (CACHE_LINE_SLOTS - 1))
        if (t->lineSlots[i].tag == tag || t->lineSlots[i].tag == 0)
            return &t->lineSlots[i];
}

// Empties removed, shifting back the entries probed past it.
static void cacheLineErase(CacheThread* t, CacheLineSlot* removed)
{
    const uint64_t mask = CACHE_LINE_SLOTS - 1;
    uint64_t hole = (uint64_t)(removed - t->lineSlots);
    for (uint64_t j = (hole + 1) & mask; t->lineSlots[j].tag; j = (j + 1) & mask) {
        const uint64_t home = cacheLineHome(t->lineSlots[j].tag);
        if (((j - home) & mask) >= ((j - hole) & mask)) {
            t->lineSlots[hole] = t->lineSlots[j];
            hole = j;
        }
    }
    t->lineSlots[hole].tag = 0;
    t->lineSlots[hole].time = 0;
}

// Renumbers the live times 1..live in order, when the times run out.
static __attribute__((noinline)) void cacheCompact(CacheThread* t)
{
    uint64_t live = 0;
    for (uint64_t time = 1; time <= CACHE_TIMES; ++time) {
        const uint64_t tag = t->lineAt[time];
        if (!tag)
            continue;
        CacheLineSlot* slot = cacheLineFind(t, tag);
        if (slot->tag != tag || slot->time != time)
            continue; // touched later, or left the window
        t->lineAt[++live] = tag;
        slot->time = live;
    }
    for (uint64_t time = live + 1; time <= CACHE_TIMES; ++time)
        t->lineAt[time] = 0;
    // Marks on 1..live: node i covers (i - lowbit(i), i].
    for (uint64_t i = 1; i <= CACHE_TIMES; ++i) {
        const uint64_t low = i - (i & (0 - i)), high = i < live ? i : live;
        t->fenwick[i] = high > low ? (int32_t)(high - low) : 0;
    }
    t->now = live;
}

// Counts the reuse distance of an access to tag at the site siteIndex, and moves tag's mark to now.
static void cacheReuse(CacheThread* t, uint32_t siteIndex, uint64_t tag)
{
    if (t->now == CACHE_TIMES)
        cacheCompact(t);
    const uint64_t now = ++t->now;
    CacheLineSlot* slot = cacheLineFind(t, tag);
    if (slot->tag == tag) {
        const uint64_t distance = t->live - cacheFenwickPrefix(t, slot->time);
        ++t->reuse[siteIndex][distance == 0 ? 0 : 64 - __builtin_clzll(distance)];
        cacheFenwickAdd(t, slot->time, -1);
        slot->time = now;
    } else {
        ++t->reuse[siteIndex][CACHE_BUCKETS - 1];
        if (t->live == CACHE_WINDOW) {
            const uint64_t oldest = cacheFenwickFirst(t);
            cacheLineErase(t, cacheLineFind(t, t->lineAt[oldest]));
            cacheFenwickAdd(t, oldest, -1);
            --t->live;
            ++t->windowEvictions;
            slot = cacheLineFind(t, tag);
        }
        slot->tag = tag;
        slot->time = now;
        ++t->live;
    }
    cacheFenwickAdd(t, now, 1);
    t->lineAt[now] = tag;
}

// --- Sharing: which threads write which bytes of each line ---

static uint64_t cacheSharedHash(uint64_t tag)
{
    return (tag * 0x9E3779B97F4A7C15ull) >> 32;
}

// The entry for tag, or NULL when the line has none. Lock-free: entries are never freed, and a tag,
// once claimed, never changes.
static CacheShared* cacheSharedFind(uint64_t tag, uint64_t hash)
{
    CacheShared* stripe = cache.shared + (hash % CACHE_SHARED_STRIPES) * CACHE_SHARED_PER_STRIPE;
    const uint64_t start = hash / CACHE_SHARED_STRIPES;
    for (uint64_t k = 0; k < CACHE_SHARED_PER_STRIPE; ++k) {
        CacheShared* entry = stripe + ((start + k) % CACHE_SHARED_PER_STRIPE);
        const uint64_t found = __atomic_load_n(&entry->tag, __ATOMIC_ACQUIRE);
        if (found == tag)
            return entry;
        if (found == 0)
            return NULL;
    }
    return NULL;
}

// The writer slot of thread in entry, or -1.
static int cacheWriterSlot(CacheShared* entry, uint32_t thread)
{
    const uint32_t writers = __atomic_load_n(&entry->writers, __ATOMIC_ACQUIRE);
    for (uint32_t k = 0; k < writers; ++k)
        if (__atomic_load_n(&entry->writer[k].thread, __ATOMIC_RELAXED) == thread)
            return (int)k;
    return -1;
}

// Records a store under the line's stripe lock: claims an entry for a new line, counts a change of
// writer, and adds the bytes to the thread's mask.
static __attribute__((noinline)) void cacheShareSlow(CacheThread* t, uint64_t tag, uint64_t mask, uint32_t siteIndex)
{
    const uint64_t hash = cacheSharedHash(tag);
    const uint64_t stripeIndex = hash % CACHE_SHARED_STRIPES;
    volatile int* lock = cache.sharedLocks[stripeIndex];
    cacheLock(lock);
    CacheShared* entry = cacheSharedFind(tag, hash);
    const uint32_t fill = __atomic_load_n(&cache.sharedFill[stripeIndex], __ATOMIC_RELAXED);
    if (!entry && fill < CACHE_SHARED_FULL) {
        CacheShared* stripe = cache.shared + stripeIndex * CACHE_SHARED_PER_STRIPE;
        const uint64_t start = hash / CACHE_SHARED_STRIPES;
        for (uint64_t k = 0;; ++k) {
            CacheShared* candidate = stripe + ((start + k) % CACHE_SHARED_PER_STRIPE);
            if (candidate->tag == 0) {
                entry = candidate;
                break;
            }
        }
        __atomic_store_n(&entry->tag, tag, __ATOMIC_RELEASE);
        // After the tag: a lookup that reads the new count first then finds the entry.
        __atomic_store_n(&cache.sharedFill[stripeIndex], fill + 1, __ATOMIC_RELEASE);
    }
    t->lastStoreTag = tag;
    t->lastShared = entry;
    t->lastUntracked = entry == NULL;
    if (!entry) {
        cacheUnlock(lock);
        ++t->sharingUntracked;
        return;
    }
    if (entry->lastWriter != t->id) {
        if (entry->lastWriter)
            ++entry->transfers;
        __atomic_store_n(&entry->lastWriter, t->id, __ATOMIC_RELAXED);
    }
    int slot = cacheWriterSlot(entry, t->id);
    if (slot < 0 && entry->writers < CACHE_WRITERS) {
        slot = (int)entry->writers;
        entry->writer[slot].site = siteIndex;
        __atomic_store_n(&entry->writer[slot].thread, t->id, __ATOMIC_RELAXED);
        __atomic_store_n(&entry->writers, (uint32_t)slot + 1, __ATOMIC_RELEASE);
    }
    if (slot >= 0)
        __atomic_store_n(&entry->writer[slot].mask, entry->writer[slot].mask | mask, __ATOMIC_RELAXED);
    else
        ++entry->untracked;
    t->lastSlot = slot;
    cacheUnlock(lock);
}

// A store to the bytes mask of line. The lock is taken only when the store changes the line's
// record: a new line, a change of writer, or bytes this thread had not stored to before.
static inline void cacheShare(CacheThread* t, uint64_t line, uint64_t mask, uint32_t siteIndex)
{
    const uint64_t tag = line + 1;
    if (tag != t->lastStoreTag) {
        t->lastStoreTag = tag;
        t->lastShared = cacheSharedFind(tag, cacheSharedHash(tag));
        t->lastSlot = t->lastShared ? cacheWriterSlot(t->lastShared, t->id) : -1;
        t->lastUntracked = 0;
    } else if (t->lastUntracked) {
        ++t->sharingUntracked;
        return;
    }
    CacheShared* entry = t->lastShared;
    if (entry && t->lastSlot >= 0 && __atomic_load_n(&entry->lastWriter, __ATOMIC_RELAXED) == t->id &&
        (__atomic_load_n(&entry->writer[t->lastSlot].mask, __ATOMIC_RELAXED) & mask) == mask)
        return;
    cacheShareSlow(t, tag, mask, siteIndex);
}

// --- Coherence: a store invalidates its line in every other thread's L1 and L2 ---
//
// Lazily: each line with a sharing entry counts its stores, and each way of a thread's L1 and L2
// keeps the count it last saw (CacheSync). A copy is stale when the count moved on without it: a
// store by another thread. The thread's own stores move what its L1 copy saw along, and that copy
// hands it to the L2 copy when it leaves L1. Only the accessing thread compares counts, so a store
// writes nothing in another thread's tables, and which accesses miss depends on how the threads'
// accesses interleave, as in the program.

// A line's store count as one access sees it. counter: the line's counter, NULL while the line has
// no sharing entry; value: the count before the access (a store has added itself), or with counter
// NULL the entry count of the line's stripe; store: whether the access stores, which moves its own
// copies past its store; known: whether counter and value are set yet: a load learns them from the
// first copy of the line it checks, or from the sharing table.
typedef struct {
    uint64_t* counter;
    uint64_t value;
    int store;
    int known;
} CacheVersion;

// Completes version for the line tag from the sharing table. skip: a stripe count at which the line
// had no entry: while the count is the same no entry was claimed since, and nothing is looked up.
// The count is read first, so an entry claimed after the read raises the count a later access
// compares.
static void cacheVersionFind(CacheVersion* version, uint64_t tag, uint64_t skip)
{
    const uint64_t hash = cacheSharedHash(tag);
    const uint64_t count = __atomic_load_n(&cache.sharedFill[hash % CACHE_SHARED_STRIPES], __ATOMIC_ACQUIRE);
    CacheShared* entry = count == skip ? NULL : cacheSharedFind(tag, hash);
    version->counter = entry ? &cache.versions[entry - cache.shared] : NULL;
    version->value = entry ? __atomic_load_n(version->counter, __ATOMIC_RELAXED) : count;
    version->known = 1;
}

// Sets sync, a copy just filled or brought up to date, to what the access with version leaves it.
static void cacheSyncSet(CacheSync* sync, const CacheVersion* version)
{
    sync->counter = version->counter;
    sync->seen = version->value + (uint64_t)(version->counter && version->store);
}

// Whether the copy of the line tag that sync describes is stale: another thread stored to the line
// since the copy was last brought up to date. Brings it up to date, completing a load's version
// from it first.
static int cacheStale(CacheSync* sync, uint64_t tag, CacheVersion* version)
{
    if (!version->known) {
        if (sync->counter) {
            version->counter = sync->counter;
            version->value = __atomic_load_n(sync->counter, __ATOMIC_RELAXED);
            version->known = 1;
        } else
            cacheVersionFind(version, tag, sync->seen);
    }
    // A copy brought up to date while its line had no entry predates every store the count holds.
    const int stale = version->counter && version->value != (sync->counter ? sync->seen : 0);
    cacheSyncSet(sync, version);
    return stale;
}

// A line leaving L1 hands what its copy saw to the thread's L2 copy of it, if any: the stores the
// thread made through L1 are its own, and do not make the L2 copy stale.
static void cacheL1Evict(CacheThread* t, const CacheL1Way* way)
{
    CacheWay* set = t->l2 + ((way->tag - 1) & (cache.sets[1] - 1)) * cache.ways[1];
    for (uint64_t w = 0; w < cache.ways[1]; ++w)
        if (set[w].tag == way->tag) {
            t->l2Sync[&set[w] - t->l2] = t->l1Sync[way - t->l1];
            return;
        }
}

// --- Caches: set-associative; a miss, also a store's, replaces the least recently used way ---

// Looks line up in the thread's L2, filling it on a miss. version: with coherence, the line's store
// count as the access sees it, else NULL. Returns 1 on a hit, 0 on a miss, CACHE_STALE on a miss
// because another thread's store made the copy stale; the copy is then refilled in place.
static int cacheL2(CacheThread* t, uint64_t line, CacheVersion* version)
{
    const uint64_t tag = line + 1;
    CacheWay* set = t->l2 + (line & (cache.sets[1] - 1)) * cache.ways[1];
    CacheWay* victim = set;
    for (uint64_t w = 0; w < cache.ways[1]; ++w) {
        if (set[w].tag == tag) {
            set[w].stamp = ++t->clock;
            return version && cacheStale(&t->l2Sync[&set[w] - t->l2], tag, version) ? CACHE_STALE : 1;
        }
        if (set[w].stamp < victim->stamp)
            victim = &set[w];
    }
    victim->tag = tag;
    victim->stamp = ++t->clock;
    if (version) {
        if (!version->known)
            cacheVersionFind(version, tag, UINT64_MAX);
        cacheSyncSet(&t->l2Sync[victim - t->l2], version);
    }
    return 0;
}

static int cacheLastLevel(uint64_t line)
{
    const uint64_t index = cachePowerOfTwo(cache.sets[2]) ? line & (cache.sets[2] - 1) : line % cache.sets[2];
    volatile int* lock = cache.llcLocks[index % CACHE_LLC_STRIPES];
    cacheLock(lock);
    CacheWay* set = cache.llc + index * cache.ways[2];
    CacheWay* victim = set;
    int hit = 0;
    for (uint64_t w = 0; w < cache.ways[2]; ++w) {
        if (set[w].tag == line + 1) {
            set[w].stamp = ++cache.llcClock[index];
            hit = 1;
            break;
        }
        if (set[w].stamp < victim->stamp)
            victim = &set[w];
    }
    if (!hit) {
        victim->tag = line + 1;
        victim->stamp = ++cache.llcClock[index];
    }
    cacheUnlock(lock);
    return hit;
}

// One reference to line: its reuse distance (with FORGE_CACHE_REUSE), then L1, L2 and the last
// level until one holds it. mask: the bytes referenced; version: with coherence, the line's store
// count as the access sees it, else NULL. Returns the levels missed, 0-3, with CACHE_STALE when a
// copy missed because another thread's store made it stale.
static __attribute__((noinline)) int cacheLookup(CacheThread* t, CacheSite* site, uint32_t siteIndex, uint64_t line, uint64_t mask,
                                                 CacheVersion* version)
{
    const uint64_t tag = line + 1;
    t->lastTag = tag;
    if (t->reuse)
        cacheReuse(t, siteIndex, tag);
    CacheL1Way* set = t->l1 + (line & (cache.sets[0] - 1)) * cache.ways[0];
    CacheL1Way* victim = set;
    int stale = 0;
    for (uint64_t w = 0; w < cache.ways[0]; ++w) {
        if (set[w].tag == tag) {
            if (version && cacheStale(&t->l1Sync[&set[w] - t->l1], tag, version)) {
                stale = CACHE_STALE; // a miss: the copy is refilled in place
                victim = &set[w];
                break;
            }
            set[w].stamp = ++t->clock;
            set[w].used |= mask;
            t->lastWay = &set[w];
            return 0;
        }
        if (set[w].stamp < victim->stamp)
            victim = &set[w];
    }
    if (victim->tag) {
        t->sites[victim->site].usedBytes += (uint64_t)__builtin_popcountll(victim->used);
        if (version && victim->tag != tag)
            cacheL1Evict(t, victim);
    }
    victim->tag = tag;
    victim->stamp = ++t->clock;
    victim->used = mask;
    victim->site = siteIndex;
    ++site->fills;
    t->lastWay = victim;
    const int l2 = cacheL2(t, line, version); // completes a load's version
    if (version)
        cacheSyncSet(&t->l1Sync[victim - t->l1], version);
    if (l2 == 1)
        return 1 | stale;
    return (cacheLastLevel(line) ? 2 : 3) | stale | l2;
}

// --- The callbacks ---

static __attribute__((noinline)) void cacheLost(void)
{
    if (__atomic_load_n(&cache.state, __ATOMIC_ACQUIRE) == CACHE_READY && !cache.stopped)
        __atomic_add_fetch(&cache.lostAccesses, 1, __ATOMIC_RELAXED);
}

// The calling thread, made at its first access; NULL, with the call counted as lost, when its
// accesses are not simulated: the runtime is off or stopped, or the thread has no tables.
static inline __attribute__((always_inline)) CacheThread* cacheEnter(void)
{
    CacheThread* t = cacheTls;
    if (__builtin_expect(t == NULL, 0))
        t = cacheThreadStart();
    if (__builtin_expect(t->sites == NULL || cache.stopped, 0)) {
        cacheLost();
        return NULL;
    }
    return t;
}

// The bytes [offset, offset + n) of a line as a mask; offset + n is at most 64.
static inline uint64_t cacheBytes(uint32_t offset, uint32_t n)
{
    return (n >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << n) - 1)) << offset;
}

// The index of size among 1, 2, 4, 8, 16, 32 and 64 bytes, or CACHE_SIZES - 1 for any other. size
// is at least 1.
static inline int cacheSizeClass(uint64_t size)
{
    return size <= 64 && !(size & (size - 1)) ? __builtin_ctzll(size) : CACHE_SIZES - 1;
}

// One line of an access: a store's sharing record first, then the caches. mask: the bytes of the
// line the access touches. Returns what cacheLookup returns.
static inline __attribute__((always_inline)) int cacheLine(CacheThread* t, CacheSite* site, uint32_t siteIndex, uint64_t line, uint64_t mask,
                                                           int store)
{
    if (store)
        cacheShare(t, line, mask, siteIndex);
    if (!cache.coherence) {
        // A reference to the line referenced last is an L1 hit at distance 0: that line is in L1
        // and the most recently used of its set already.
        if (line + 1 == t->lastTag) {
            t->lastWay->used |= mask;
            if (t->reuse)
                ++t->reuse[siteIndex][0];
            return 0;
        }
        return cacheLookup(t, site, siteIndex, line, mask, NULL);
    }
    // With coherence even the line referenced last may have gone stale, so every reference looks.
    CacheVersion version = { NULL, 0, store, 0 };
    if (store && t->lastShared) {
        // The store counts itself now; the copies it finds are compared with the count before it.
        version.counter = &cache.versions[t->lastShared - cache.shared];
        version.value = __atomic_fetch_add(version.counter, 1, __ATOMIC_RELAXED);
        version.known = 1;
    }
    return cacheLookup(t, site, siteIndex, line, mask, &version);
}

// One access of size bytes (at least 1) at address by the code at site: it references every line of
// [address, address + size) with the bytes it touches there, and counts as a miss at a level when
// any of those lines missed there, and as a coherence miss when a copy of any was stale.
static inline __attribute__((always_inline)) void cacheRange(CacheThread* t, CacheSite* site, uint32_t siteIndex, uint64_t address,
                                                             uint64_t size, int store)
{
    ++t->hooked[store][cacheSizeClass(size)];
    if (store)
        ++site->stores;
    else
        ++site->loads;
    site->bytes += size;
    uint64_t line = address >> cache.lineShift;
    const uint64_t last = (address + size - 1) >> cache.lineShift;
    const uint32_t offset = (uint32_t)(address & (cache.line - 1));
    const uint64_t head = line == last ? size : cache.line - offset;
    int result = cacheLine(t, site, siteIndex, line, cacheBytes(offset, (uint32_t)head), store);
    int missed = result & 3, stale = result & CACHE_STALE;
    for (uint64_t left = size - head; line != last;) {
        const uint32_t n = (uint32_t)(left < cache.line ? left : cache.line);
        result = cacheLine(t, site, siteIndex, ++line, cacheBytes(0, n), store);
        missed = (result & 3) > missed ? result & 3 : missed;
        stale |= result & CACHE_STALE;
        left -= n;
    }
    for (int level = 0; level < missed; ++level)
        ++site->misses[level];
    if (stale)
        ++t->coherence[siteIndex];
}

// One load or store of size bytes (at least 1) at address, by the code at pc.
static inline __attribute__((always_inline)) void cacheAccess(uintptr_t address, uint64_t size, int store, uint64_t pc)
{
    CacheThread* t = cacheEnter();
    if (!t)
        return;
    const uint32_t siteIndex = (uint32_t)cacheSiteOf(t, pc);
    cacheRange(t, &t->sites[siteIndex], siteIndex, address, size, store);
}

// n bytes written at destination by the code at pc, as a loop of line moves writes them: each piece
// of source (destination itself, for a fill) within one line is one access. A copy (copy: 1) reads
// the piece of source, then writes the same bytes of the destination, which may span two lines; a
// fill writes the piece.
static void cacheBulk(uintptr_t destination, uintptr_t source, uint64_t n, int copy, uint64_t pc)
{
    CacheThread* t = n ? cacheEnter() : NULL;
    if (!t)
        return;
    const uint32_t siteIndex = (uint32_t)cacheSiteOf(t, pc);
    CacheSite* site = &t->sites[siteIndex];
    for (uint64_t done = 0; done < n;) {
        const uint64_t at = source + done, room = cache.line - (at & (cache.line - 1));
        const uint64_t piece = n - done < room ? n - done : room;
        if (copy)
            cacheRange(t, site, siteIndex, at, piece, 0);
        cacheRange(t, site, siteIndex, destination + done, piece, 1);
        done += piece;
    }
}

#define CACHE_RETURN_ADDRESS ((uint64_t)(uintptr_t)__builtin_return_address(0))

// AddressSanitizer's callbacks, renamed: a load or store of 1, 2, 4, 8 or 16 bytes calls
// `__forge_cache_load<n>` or `__forge_cache_store<n>`, one of another size or alignment
// `__forge_cache_loadN` or `__forge_cache_storeN`, just before it.
#define CACHE_CALLBACKS(n)                                                                              \
    void __forge_cache_load##n(uintptr_t address);                                                      \
    void __forge_cache_store##n(uintptr_t address);                                                     \
    void __forge_cache_load##n(uintptr_t address) { cacheAccess(address, n, 0, CACHE_RETURN_ADDRESS); } \
    void __forge_cache_store##n(uintptr_t address) { cacheAccess(address, n, 1, CACHE_RETURN_ADDRESS); }
CACHE_CALLBACKS(1)
CACHE_CALLBACKS(2)
CACHE_CALLBACKS(4)
CACHE_CALLBACKS(8)
CACHE_CALLBACKS(16)

void __forge_cache_loadN(uintptr_t address, uintptr_t size);
void __forge_cache_storeN(uintptr_t address, uintptr_t size);
void __forge_cache_loadN(uintptr_t address, uintptr_t size)
{
    if (size)
        cacheAccess(address, size, 0, CACHE_RETURN_ADDRESS);
}
void __forge_cache_storeN(uintptr_t address, uintptr_t size)
{
    if (size)
        cacheAccess(address, size, 1, CACHE_RETURN_ADDRESS);
}

// memcpy, memmove and memset, which the instrumentation replaces with these: each does what the
// program asked, through the C library, and is simulated as a loop of line moves. A memmove whose
// ranges overlap is simulated as a forward copy.
void* __forge_cache_memcpy(void* destination, const void* source, size_t n);
void* __forge_cache_memmove(void* destination, const void* source, size_t n);
void* __forge_cache_memset(void* destination, int value, size_t n);
void* __forge_cache_memcpy(void* destination, const void* source, size_t n)
{
    cacheBulk((uintptr_t)destination, (uintptr_t)source, n, 1, CACHE_RETURN_ADDRESS);
    return __builtin_memcpy(destination, source, n);
}
void* __forge_cache_memmove(void* destination, const void* source, size_t n)
{
    cacheBulk((uintptr_t)destination, (uintptr_t)source, n, 1, CACHE_RETURN_ADDRESS);
    return __builtin_memmove(destination, source, n);
}
void* __forge_cache_memset(void* destination, int value, size_t n)
{
    cacheBulk((uintptr_t)destination, (uintptr_t)destination, n, 0, CACHE_RETURN_ADDRESS);
    return __builtin_memset(destination, value, n);
}

// The Itanium C++ ABI's array cookie, the element count ahead of an array of a class with a
// destructor (Linux): the instrumentation leaves the cookie's store unchecked and calls the first
// after it, and reads the cookie through the second. Each is the access it stands for.
void __asan_poison_cxx_array_cookie(uintptr_t cookie);
uintptr_t __asan_load_cxx_array_cookie(uintptr_t* cookie);
void __asan_poison_cxx_array_cookie(uintptr_t cookie)
{
    cacheAccess(cookie, sizeof(uintptr_t), 1, CACHE_RETURN_ADDRESS);
}
uintptr_t __asan_load_cxx_array_cookie(uintptr_t* cookie)
{
    cacheAccess((uintptr_t)cookie, sizeof(uintptr_t), 0, CACHE_RETURN_ADDRESS);
    return *cookie;
}

// Called before each call that does not return (a throw, longjmp, exit), where AddressSanitizer
// clears the stack's poison; this runtime keeps none.
void __asan_handle_no_return(void)
{
}

// AddressSanitizer's interface for code that manages memory itself, which it calls when compiled
// with -fsanitize=address: an allocator poisons the memory it holds (`ASAN_POISON_MEMORY_REGION`),
// a container the capacity it has not filled (libc++'s vector and deque). This runtime checks no
// access, so each does nothing.
void __asan_poison_memory_region(void const volatile* address, size_t size)
{
    (void)address;
    (void)size;
}
void __asan_unpoison_memory_region(void const volatile* address, size_t size)
{
    (void)address;
    (void)size;
}
void __sanitizer_annotate_contiguous_container(const void* begin, const void* end, const void* oldMiddle, const void* newMiddle)
{
    (void)begin;
    (void)end;
    (void)oldMiddle;
    (void)newMiddle;
}
void __sanitizer_annotate_double_ended_contiguous_container(const void* storageBegin, const void* storageEnd, const void* oldBegin,
                                                            const void* oldEnd, const void* newBegin, const void* newEnd)
{
    (void)storageBegin;
    (void)storageEnd;
    (void)oldBegin;
    (void)oldEnd;
    (void)newBegin;
    (void)newEnd;
}

// --- The report ---

// One site of the report: its counts summed over threads, its coherence misses and reuse counts.
typedef struct {
    CacheSite counts;
    uint64_t coherence;
    CacheReuse reuse;
} CacheSiteTotal;

// Adds thread t's site s (CACHE_SITES: its unattributed site) to total.
static void cacheAddSite(CacheSiteTotal* total, const CacheThread* t, uint64_t s)
{
    CacheSite* to = &total->counts;
    const CacheSite* from = &t->sites[s];
    to->loads += from->loads;
    to->stores += from->stores;
    to->bytes += from->bytes;
    for (int level = 0; level < 3; ++level)
        to->misses[level] += from->misses[level];
    to->fills += from->fills;
    to->usedBytes += from->usedBytes;
    if (t->coherence)
        total->coherence += t->coherence[s];
    for (int b = 0; t->reuse && b < CACHE_BUCKETS; ++b)
        total->reuse[b] += t->reuse[s][b];
}

// Every thread's sites summed by address into table, slots entries (a power of two, at least twice
// the sites) that start empty (pc 0); every thread's unattributed site into *unattributed.
static void cacheMergeSites(CacheSiteTotal* table, uint64_t slots, CacheSiteTotal* unattributed, uint32_t threads)
{
    const int shift = 64 - __builtin_ctzll(slots);
    for (uint32_t id = 1; id <= threads; ++id) {
        const CacheThread* t = cache.threads[id];
        if (!t)
            continue;
        for (uint64_t s = 0; s < t->siteCount; ++s) {
            const uint64_t pc = t->sites[s].pc;
            uint64_t slot = (pc * 0x9E3779B97F4A7C15ull) >> shift;
            while (table[slot].counts.pc != 0 && table[slot].counts.pc != pc)
                slot = (slot + 1) & (slots - 1);
            table[slot].counts.pc = pc;
            cacheAddSite(&table[slot], t, s);
        }
        cacheAddSite(unattributed, t, CACHE_SITES);
    }
}

static void cacheModule(CacheOut* out, int* first, const char* path, size_t n, uint64_t base, uint64_t start, uint64_t end)
{
    cacheText(out, *first ? "{\"path\":" : ",{\"path\":");
    *first = 0;
    cacheString(out, path, n);
    cacheField(out, ",\"base\":", base);
    cacheField(out, ",\"start\":", start);
    cacheField(out, ",\"end\":", end);
    cacheText(out, "}");
}

#ifdef _WIN32
// The module holding each site, once: its path, load address and the addresses its image spans.
static void cacheModules(CacheOut* out, const CacheSiteTotal* sites, uint64_t slots)
{
    enum { MODULES = 1024 };
    static uint64_t starts[MODULES], ends[MODULES];
    static wchar_t wide[32768];
    static char narrow[3 * 32768];
    int count = 0, first = 1;
    for (uint64_t s = 0; s < slots; ++s) {
        const uint64_t pc = sites[s].counts.pc;
        int known = pc == 0;
        for (int m = 0; m < count && !known; ++m)
            known = pc >= starts[m] && pc < ends[m];
        HMODULE module = NULL;
        if (known || count == MODULES ||
            !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCWSTR)(uintptr_t)pc, &module))
            continue;
        const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)module;
        const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)((const char*)module + dos->e_lfanew);
        starts[count] = (uint64_t)(uintptr_t)module;
        ends[count] = starts[count] + nt->OptionalHeader.SizeOfImage;
        const DWORD length = GetModuleFileNameW(module, wide, 32768);
        const int bytes = length ? WideCharToMultiByte(CP_UTF8, 0, wide, (int)length, narrow, (int)sizeof narrow, NULL, NULL) : 0;
        cacheModule(out, &first, narrow, bytes > 0 ? (size_t)bytes : 0, starts[count], starts[count], ends[count]);
        ++count;
    }
}
#else
static int cacheModuleOfObject(struct dl_phdr_info* info, size_t size, void* context)
{
    (void)size;
    void** state = (void**)context;
    CacheOut* out = (CacheOut*)state[0];
    int* first = (int*)state[1];
    uint64_t start = UINT64_MAX, end = 0;
    for (int k = 0; k < info->dlpi_phnum; ++k) {
        const ElfW(Phdr)* header = &info->dlpi_phdr[k];
        if (header->p_type != PT_LOAD)
            continue;
        const uint64_t from = info->dlpi_addr + header->p_vaddr, to = from + header->p_memsz;
        start = from < start ? from : start;
        end = to > end ? to : end;
    }
    if (end == 0)
        return 0;
    const char* name = info->dlpi_name;
    static char self[4096];
    size_t n = 0;
    if (!name || !name[0]) { // the executable itself
        const ssize_t length = readlink("/proc/self/exe", self, sizeof self);
        name = self;
        n = length > 0 ? (size_t)length : 0;
    } else
        while (name[n])
            ++n;
    cacheModule(out, first, name, n, info->dlpi_addr, start, end);
    return 0;
}

// Every loaded object: its path, load bias and the addresses its segments span.
static void cacheModules(CacheOut* out, const CacheSiteTotal* sites, uint64_t slots)
{
    (void)sites;
    (void)slots;
    int first = 1;
    void* state[2] = { out, &first };
    dl_iterate_phdr(cacheModuleOfObject, state);
}
#endif

// Writes the report over the start file. Runs from atexit, after the program's own exit handlers.
static void cacheFinish(void)
{
    if (__atomic_load_n(&cache.state, __ATOMIC_ACQUIRE) != CACHE_READY)
        return;
    // Threads still running stop simulating here; an access already under way may still land in a
    // table this reads.
    __atomic_store_n(&cache.stopped, 1, __ATOMIC_SEQ_CST);
    uint32_t threads = __atomic_load_n(&cache.nextThread, __ATOMIC_ACQUIRE);
    threads = threads < CACHE_THREADS ? threads : CACHE_THREADS;
    uint64_t siteCount = 0, hooked[2][CACHE_SIZES] = { { 0 } }, windowEvictions = 0, sharingUntracked = 0, simulated = 0;
    for (uint32_t id = 1; id <= threads; ++id) {
        CacheThread* t = cache.threads[id];
        if (!t)
            continue;
        ++simulated;
        siteCount += t->siteCount;
        for (int store = 0; store < 2; ++store)
            for (int k = 0; k < CACHE_SIZES; ++k)
                hooked[store][k] += t->hooked[store][k];
        windowEvictions += t->windowEvictions;
        sharingUntracked += t->sharingUntracked;
        // Lines still in L1 count their used bytes now.
        for (uint64_t w = 0; w < cache.sets[0] * cache.ways[0]; ++w)
            if (t->l1[w].tag)
                t->sites[t->l1[w].site].usedBytes += (uint64_t)__builtin_popcountll(t->l1[w].used);
    }
    uint64_t slots = 2;
    while (slots < 2 * siteCount)
        slots *= 2;
    CacheSiteTotal* sites = (CacheSiteTotal*)cacheAllocate(slots * sizeof(CacheSiteTotal));
    static CacheSiteTotal unattributed;
    if (!sites)
        return; // the start file stays: the report says the run did not complete
    cacheMergeSites(sites, slots, &unattributed, threads);

    CacheOut* out = &cacheOut;
    if (!cacheOpen(out))
        return;
    cacheText(out, "{\"schema\":\"forge-cache-run-1\",\"complete\":true");
#ifdef _WIN32
    cacheField(out, ",\"pid\":", GetCurrentProcessId());
#else
    cacheField(out, ",\"pid\":", (uint64_t)getpid());
#endif
    cacheField(out, ",\"geometry\":{\"lineBytes\":", cache.line);
    cacheText(out, ",\"levels\":[");
    for (int level = 0; level < 3; ++level) {
        cacheField(out, level ? ",{\"bytes\":" : "{\"bytes\":", cache.bytes[level]);
        cacheField(out, ",\"ways\":", cache.ways[level]);
        cacheText(out, "}");
    }
    cacheField(out, "]},\"limits\":{\"threads\":", CACHE_THREADS);
    cacheField(out, ",\"sites\":", CACHE_SITES);
    if (cache.reuse)
        cacheField(out, ",\"reuseWindow\":", CACHE_WINDOW);
    cacheField(out, ",\"sharingLines\":", (uint64_t)CACHE_SHARED_STRIPES * CACHE_SHARED_FULL);
    cacheField(out, ",\"writersPerLine\":", CACHE_WRITERS);
    cacheField(out, "},\"threads\":", simulated);
    cacheField(out, ",\"lostThreads\":", cache.lostThreads);
    cacheField(out, ",\"lostAccesses\":", cache.lostAccesses);
    if (cache.reuse)
        cacheField(out, ",\"windowEvictions\":", windowEvictions);
    cacheField(out, ",\"sharingUntracked\":", sharingUntracked);
    for (int store = 0; store < 2; ++store) {
        cacheText(out, store ? "],\"storesBySize\":[" : ",\"loadsBySize\":[");
        for (int k = 0; k < CACHE_SIZES; ++k)
            cacheField(out, k ? "," : "", hooked[store][k]);
    }
    cacheText(out, "],\"modules\":[");
    cacheModules(out, sites, slots);
    // Each site: pc, loads, stores, bytes, misses at L1, L2 and the last level, fills, used bytes,
    // then coherence misses with FORGE_CACHE_COHERENCE, then the CACHE_BUCKETS reuse counts with
    // FORGE_CACHE_REUSE. Accesses at no attributed site come last, with pc 0.
    cacheText(out, "],\"sites\":[");
    int firstSite = 1;
    for (uint64_t s = 0; s <= slots; ++s) {
        const CacheSiteTotal* total = s < slots ? &sites[s] : &unattributed;
        const CacheSite* site = &total->counts;
        if (s < slots ? site->pc == 0 : site->loads + site->stores == 0)
            continue;
        cacheField(out, firstSite ? "[" : ",[", site->pc);
        firstSite = 0;
        cacheField(out, ",", site->loads);
        cacheField(out, ",", site->stores);
        cacheField(out, ",", site->bytes);
        for (int level = 0; level < 3; ++level)
            cacheField(out, ",", site->misses[level]);
        cacheField(out, ",", site->fills);
        cacheField(out, ",", site->usedBytes);
        if (cache.coherence)
            cacheField(out, ",", total->coherence);
        for (int b = 0; cache.reuse && b < CACHE_BUCKETS; ++b)
            cacheField(out, ",", total->reuse[b]);
        cacheText(out, "]");
    }
    // Lines written by more than one thread, or by more threads than are recorded.
    cacheText(out, "],\"sharing\":[");
    int firstLine = 1;
    for (uint64_t stripe = 0; stripe < CACHE_SHARED_STRIPES; ++stripe) {
        if (!__atomic_load_n(&cache.sharedFill[stripe], __ATOMIC_RELAXED))
            continue; // never touched: its memory stays unread
        for (uint64_t e = 0; e < CACHE_SHARED_PER_STRIPE; ++e) {
            const CacheShared* entry = &cache.shared[stripe * CACHE_SHARED_PER_STRIPE + e];
            if (!entry->tag || (entry->writers < 2 && !entry->untracked))
                continue;
            cacheField(out, firstLine ? "{\"line\":" : ",{\"line\":", (entry->tag - 1) << cache.lineShift);
            firstLine = 0;
            cacheField(out, ",\"transfers\":", entry->transfers);
            cacheField(out, ",\"untracked\":", entry->untracked);
            cacheText(out, ",\"writers\":[");
            for (uint32_t k = 0; k < entry->writers; ++k) {
                const CacheThread* writer = cache.threads[entry->writer[k].thread];
                cacheField(out, k ? ",{\"thread\":" : "{\"thread\":", entry->writer[k].thread);
                cacheText(out, ",\"mask\":");
                cacheHex(out, entry->writer[k].mask);
                cacheField(out, ",\"pc\":", writer ? writer->sites[entry->writer[k].site].pc : 0);
                cacheText(out, "}");
            }
            cacheText(out, "]}");
        }
    }
    cacheText(out, "]}\n");
    cacheClose(out);
}

// Runs before the program's own constructors (priority 101), so the report, registered here with
// atexit, is written after the exit handlers and static destructors they register.
__attribute__((constructor(101))) static void cacheConstructor(void)
{
    cacheStart();
    atexit(cacheFinish);
}
