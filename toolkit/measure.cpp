// forge hardware measure: the constants other analyses need, measured on the machine at hand.
//
// Method in one paragraph. Every quantity is a Probe: a closure that runs a loop for a calibrated
// number of iterations and returns seconds. Probes are run round after round, interleaved, and the
// minimum over the rounds is kept (the worst/best ratio is the spread reported): on a shared laptop
// the minimum is the run nothing disturbed. Seconds become core cycles through the core clock,
// itself measured with a probe in the same phase. Operation kernels are compiled once per ISA tier
// with a target attribute and chosen at run time from CPUID and XGETBV.
#include "forge.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#define FORGE_MEASURE_X86 1
#include <immintrin.h>
#ifdef _WIN32
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#endif

namespace {
// Formats value with decimals digits after the point.
std::string fixed(double value, int decimals)
{
    char text[64];
    std::snprintf(text, sizeof(text), "%.*f", decimals, value);
    return text;
}
} // namespace

std::vector<std::uint32_t> measureChaseCycle(std::size_t lines, std::uint64_t seed)
{
    std::vector<std::uint32_t> next(lines);
    for (std::size_t i = 0; i < lines; ++i)
        next[i] = static_cast<std::uint32_t>(i);
    // Sattolo's algorithm: Fisher-Yates with the partner drawn from the i elements below i, never i
    // itself, which makes the permutation one cycle. The modulo bias is below 2^-32 for the line
    // counts used here and does not affect the cycle property.
    std::uint64_t draw = 0;
    for (std::size_t i = lines; i > 1; --i)
        std::swap(next[i - 1], next[splitmix64(seed + draw++ * 0x9e3779b97f4a7c15ull) % (i - 1)]);
    return next;
}

std::vector<std::uint64_t> measureCurveSizes(std::uint64_t lastLevelBytes)
{
    const std::uint64_t top = 4 * lastLevelBytes;
    std::vector<std::uint64_t> sizes;
    for (int step = 0;; ++step) {
        double size = 4096.0 * std::exp2(step / 2.0);
        std::uint64_t rounded = static_cast<std::uint64_t>(size) & ~std::uint64_t{ 255 };
        if (rounded >= top) break;
        sizes.push_back(rounded);
    }
    sizes.push_back(top);
    return sizes;
}

std::optional<std::size_t> measurePickLevel(std::span<const std::uint64_t> sizes, std::uint64_t cacheBytes,
                                            std::uint64_t smallerBytes)
{
    for (std::size_t i = sizes.size(); i-- > 0;) {
        if (2 * sizes[i] > cacheBytes) continue;
        if (sizes[i] > smallerBytes) return i;
        return std::nullopt;
    }
    return std::nullopt;
}

bool measureHasAvx2Fma(std::uint32_t ecx1, std::uint32_t ebx7, std::uint64_t xcr0)
{
    const bool osSavesYmm = (ecx1 >> 27 & 1) && (ecx1 >> 28 & 1) && (xcr0 & 6) == 6;
    return osSavesYmm && (ecx1 >> 12 & 1) && (ebx7 >> 5 & 1);
}

std::string machineModelJson(const MachineModel& model)
{
    JsonWriter json;
    json.beginObject().key("schema").string("forge-machine-1");
    json.key("cpu").beginObject().key("name").string(model.cpuName).key("logical").integer(model.logical).endObject();
    json.key("clock").beginObject().key("cyclesPerSecond").number(model.cyclesPerSecond, 0);
    json.key("method").string(model.clockMethod).endObject();
    json.key("ops").beginObject();
    for (const MachineOp& op : model.ops)
        json.key(op.name).beginObject().key("latency").number(op.latency, 3).key("perCycle").number(op.perCycle, 3).endObject();
    json.endObject();
    for (const MachineCache& cache : model.caches)
        if (cache.latencyCycles) {
            json.key("load").beginObject().key("latencyCycles").number(*cache.latencyCycles, 3).endObject();
            break;
        }
    json.key("caches").beginArray();
    for (const MachineCache& cache : model.caches) {
        json.beginObject().key("level").integer(cache.level).key("kind").string(cache.kind);
        json.key("bytes").integer(cache.bytes).key("lineBytes").integer(cache.lineBytes);
        if (cache.latencyCycles) json.key("latencyCycles").number(*cache.latencyCycles, 3);
        if (cache.readBytesPerCycle) json.key("readBytesPerCycle").number(*cache.readBytesPerCycle, 3);
        json.endObject();
    }
    json.endArray();
    json.key("memory").beginObject().key("latencyNs").number(model.memoryLatencyNs, 3);
    json.key("readGBs").number(model.memoryReadGBs, 3).endObject();
    json.key("coreToCore").beginObject().key("logical").beginArray();
    for (unsigned cpu : model.coreLogical)
        json.integer(cpu);
    json.endArray().key("oneWayNs").beginArray();
    for (const std::vector<double>& row : model.coreNs) {
        json.beginArray();
        for (double ns : row)
            json.number(ns, 3);
        json.endArray();
    }
    json.endArray().endObject().endObject();
    return json.text();
}

std::string machineModelText(const MachineModel& model)
{
    std::string text = model.cpuName + ", " + std::to_string(model.logical) + " logical, core clock " +
                       fixed(model.cyclesPerSecond / 1e9, 3) + " GHz\n" + model.clockMethod + "\n\n";
    text += "operation      latency (cycles)  per cycle  spread\n";
    for (const MachineOp& op : model.ops) {
        std::string row = op.name;
        row.resize(15, ' ');
        text += row + fixed(op.latency, 2) + std::string(18 - fixed(op.latency, 2).size(), ' ') + fixed(op.perCycle, 2) +
                std::string(11 - fixed(op.perCycle, 2).size(), ' ') + fixed(op.spread * 100, 1) + "%\n";
    }
    text += "\ncache          bytes      line  latency (cycles)  read bytes/cycle  spread\n";
    for (const MachineCache& cache : model.caches) {
        std::string row = "L" + std::to_string(cache.level) + " " + cache.kind;
        row.resize(15, ' ');
        std::string bytes = std::to_string(cache.bytes);
        text += row + bytes + std::string(11 - std::min<std::size_t>(10, bytes.size()), ' ') + std::to_string(cache.lineBytes) + "    ";
        text += cache.latencyCycles ? fixed(*cache.latencyCycles, 2) : "-";
        text += "  ";
        text += cache.readBytesPerCycle ? fixed(*cache.readBytesPerCycle, 2) : "-";
        text += "  " + fixed(cache.spread * 100, 1) + "%\n";
    }
    text += "\nmemory: " + fixed(model.memoryLatencyNs, 1) + " ns load-to-use, " + fixed(model.memoryReadGBs, 2) +
            " GB/s read (one thread), spread " + fixed(model.memorySpread * 100, 1) + "%\n";
    text += "\ncore to core, one-way ns (rows and columns: logical processor)\n      ";
    for (unsigned cpu : model.coreLogical) {
        std::string head = std::to_string(cpu);
        text += std::string(7 - std::min<std::size_t>(6, head.size()), ' ') + head;
    }
    text += "\n";
    for (std::size_t i = 0; i < model.coreNs.size(); ++i) {
        std::string head = std::to_string(model.coreLogical[i]);
        text += std::string(6 - std::min<std::size_t>(5, head.size()), ' ') + head;
        for (double ns : model.coreNs[i]) {
            std::string cell = fixed(ns, 1);
            text += std::string(7 - std::min<std::size_t>(6, cell.size()), ' ') + cell;
        }
        text += "\n";
    }
    return text;
}

std::string_view measureUsage()
{
    return "usage: forge hardware measure [--quick] [--text] [--out FILE] [--help]\n"
           "\n"
           "Measures this machine and prints the forge-machine-1 JSON that forge opt reads:\n"
           "the core clock, the latency and per-cycle throughput of fadd fmul fma fdiv iadd\n"
           "imul at scalar, v128 and v256 width, load-to-use latency and read bandwidth of\n"
           "each cache level and of memory, and the one-way cost of moving a cache line\n"
           "between each pair of logical processors. Each value is the minimum over several\n"
           "interleaved repetitions. A value the CPU cannot give (no AVX2: no v256) is absent.\n"
           "Runs a few seconds; keep the machine otherwise idle. x86-64 only.\n"
           "\n"
           "options:\n"
           "  --quick     under a second, roughly right: for tests\n"
           "  --text      print a table instead of JSON\n"
           "  --out FILE  also write the JSON to FILE\n"
           "  --help      print this usage message\n"
           "\n"
           "Exit 0 on success, 1 on a measurement error, 2 on invalid arguments.\n";
}

int measureCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    bool quick = false, text = false;
    std::string_view outPath;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "--help" || arg == "-h") {
            sayHelp(out, measureUsage());
            return 0;
        }
        if (arg == "--quick") {
            quick = true;
        } else if (arg == "--text") {
            text = true;
        } else if (arg == "--out" && i + 1 < args.size() && !args[i + 1].empty()) {
            outPath = args[++i];
        } else {
            say(err, "forge hardware measure: " + std::string(arg == "--out" ? "--out needs a file" : "unknown option '" + std::string(arg) + "'") + "\n");
            return 2;
        }
    }
    auto model = measureMachine(quick, err);
    if (!model) {
        say(err, "forge hardware measure: " + model.error() + "\n");
        return 1;
    }
    std::string json = machineModelJson(*model) + "\n";
    if (!outPath.empty()) {
        auto written = writeFileAtomically(outPath, json);
        if (!written) {
            say(err, "forge hardware measure: " + written.error() + "\n");
            return 1;
        }
    }
    say(out, text ? machineModelText(*model) : json);
    return 0;
}

#ifndef FORGE_MEASURE_X86
std::expected<MachineModel, std::string> measureMachine(bool, Sink)
{
    return std::unexpected("only x86-64 is supported");
}
#else
namespace {
using MeasureClock = std::chrono::steady_clock;

// A measurement: run() returns the seconds one calibrated run takes, units is what one run does
// (operations, loads or bytes). best and worst are over the rounds.
struct Probe {
    std::function<double()> run;
    double units = 1.0;
    double best = std::numeric_limits<double>::infinity();
    double worst = 0.0;
    double perUnit() const { return best / units; }
    double spread() const { return worst / best - 1.0; }
};

// A probe of run(iterations), which returns seconds. Iterations double (eight-fold while a run is
// under a sixteenth of the target) from 64 until one run takes at least targetSeconds, which also
// warms code and data. unitsPerIteration: what one iteration does.
Probe makeProbe(std::function<double(std::uint64_t)> run, double unitsPerIteration, double targetSeconds)
{
    std::uint64_t iterations = 64;
    for (double seconds = run(iterations); seconds < targetSeconds; seconds = run(iterations))
        iterations *= seconds < targetSeconds / 16 ? 8 : 2;
    Probe probe;
    probe.run = [run = std::move(run), iterations] { return run(iterations); };
    probe.units = unitsPerIteration * static_cast<double>(iterations);
    return probe;
}

// Seconds for one call of work().
template <class Work>
double timed(Work&& work)
{
    auto start = MeasureClock::now();
    work();
    return std::chrono::duration<double>(MeasureClock::now() - start).count();
}

// Runs every probe once per round for rounds rounds, interleaved, updating best and worst.
void runRounds(std::span<Probe> probes, int rounds)
{
    for (int round = 0; round < rounds; ++round)
        for (Probe& probe : probes) {
            double seconds = probe.run();
            probe.best = std::min(probe.best, seconds);
            probe.worst = std::max(probe.worst, seconds);
        }
}

enum class MeasureOp { fadd,
                       fmul,
                       fma,
                       fdiv,
                       iadd,
                       imul };
enum class MeasureWidth { scalar,
                          v128,
                          v256 };
constexpr std::array<const char*, 6> measureOpNames = { "fadd", "fmul", "fma", "fdiv", "iadd", "imul" };
constexpr std::array<const char*, 3> measureWidthNames = { "scalar", "v128", "v256" };

constexpr bool measureIsInt(MeasureOp op) { return op == MeasureOp::iadd || op == MeasureOp::imul; }
// FMA and 256-bit kernels need the AVX2 + FMA tier; the rest run on the x86-64 baseline (SSE2).
constexpr bool measureNeedsWide(MeasureOp op, MeasureWidth width) { return op == MeasureOp::fma || width == MeasureWidth::v256; }

template <MeasureOp op, MeasureWidth width>
using MeasureValue = std::conditional_t<
    width == MeasureWidth::scalar, std::conditional_t<measureIsInt(op), std::uint64_t, double>,
    std::conditional_t<width == MeasureWidth::v128, std::conditional_t<measureIsInt(op), __m128i, __m128d>,
                       std::conditional_t<measureIsInt(op), __m256i, __m256d>>>;

// The kernel bodies are macros because a target attribute cannot depend on a template parameter and
// the AVX2 intrinsics must be compiled inside a function that has it: one body, stamped once per
// tier. V, op and width are the names the stamped template defines.

// Sets x to real in every lane of a floating-point V, or integer in every 64-bit lane of an integer
// V.
#define FORGE_MEASURE_SET(x, real, integer)                                 \
    if constexpr (width == MeasureWidth::scalar) {                          \
        if constexpr (std::is_same_v<V, double>) x = real;                  \
        else x = static_cast<V>(integer);                                   \
    } else if constexpr (width == MeasureWidth::v128) {                     \
        if constexpr (std::is_same_v<V, __m128d>) x = _mm_set1_pd(real);    \
        else x = _mm_set1_epi64x(integer);                                  \
    } else {                                                                \
        if constexpr (std::is_same_v<V, __m256d>) x = _mm256_set1_pd(real); \
        else x = _mm256_set1_epi64x(integer);                               \
    }

// An empty asm that "changes" x: the compiler cannot fold, reassociate or vectorize across it, nor
// know the value of x after it. It emits no instruction (checked in the compiled listing).
#define FORGE_MEASURE_BARRIER(x)                                                    \
    if constexpr (std::is_same_v<V, std::uint64_t>) __asm__ volatile("" : "+r"(x)); \
    else __asm__ volatile("" : "+x"(x))

// x = one operation of class op on x, with constants c (and d for fma). fdiv divides c by x so the
// operands are full-mantissa values that alternate between two numbers; the others keep x constant.
// Integer vector multiply is pmuludq (32 x 32 -> 64, SSE2): pmulld needs SSE4.1 and is two uops.
#define FORGE_MEASURE_STEP(x)                                                         \
    if constexpr (width == MeasureWidth::scalar) {                                    \
        if constexpr (op == MeasureOp::fadd || op == MeasureOp::iadd) x = x + c;      \
        else if constexpr (op == MeasureOp::fmul || op == MeasureOp::imul) x = x * c; \
        else if constexpr (op == MeasureOp::fma) x = __builtin_fma(x, c, d);          \
        else x = c / x;                                                               \
    } else if constexpr (width == MeasureWidth::v128) {                               \
        if constexpr (op == MeasureOp::fadd) x = _mm_add_pd(x, c);                    \
        else if constexpr (op == MeasureOp::fmul) x = _mm_mul_pd(x, c);               \
        else if constexpr (op == MeasureOp::fma) x = _mm_fmadd_pd(x, c, d);           \
        else if constexpr (op == MeasureOp::fdiv) x = _mm_div_pd(c, x);               \
        else if constexpr (op == MeasureOp::iadd) x = _mm_add_epi64(x, c);            \
        else x = _mm_mul_epu32(x, c);                                                 \
    } else {                                                                          \
        if constexpr (op == MeasureOp::fadd) x = _mm256_add_pd(x, c);                 \
        else if constexpr (op == MeasureOp::fmul) x = _mm256_mul_pd(x, c);            \
        else if constexpr (op == MeasureOp::fma) x = _mm256_fmadd_pd(x, c, d);        \
        else if constexpr (op == MeasureOp::fdiv) x = _mm256_div_pd(c, x);            \
        else if constexpr (op == MeasureOp::iadd) x = _mm256_add_epi64(x, c);         \
        else x = _mm256_mul_epu32(x, c);                                              \
    }

// Defines name<op, width, chains>(iterations): iterations x measureUnroll x chains operations of
// class op, in chains independent dependency chains. One chain gives latency; enough chains give
// throughput. features: the target attribute of the tier.
#define FORGE_MEASURE_KERNEL(name, features)                                                              \
    template <MeasureOp op, MeasureWidth width, int chains>                                               \
    __attribute__((target(features), noinline)) void name(std::uint64_t iterations)                       \
    {                                                                                                     \
        using V = MeasureValue<op, width>;                                                                \
        constexpr double realA = op == MeasureOp::fdiv ? 0.8 : 1.0;                                       \
        constexpr double realC = op == MeasureOp::fadd ? 0.0 : op == MeasureOp::fdiv ? 1.2345678901234567 \
                                                                                     : 1.0;               \
        constexpr long long intA = op == MeasureOp::imul ? 3 : 1;                                         \
        constexpr long long intC = op == MeasureOp::iadd ? 0 : 1;                                         \
        V a[chains], c, d;                                                                                \
        for (V& x : a) {                                                                                  \
            FORGE_MEASURE_SET(x, realA, intA)                                                             \
        }                                                                                                 \
        FORGE_MEASURE_SET(c, realC, intC)                                                                 \
        FORGE_MEASURE_SET(d, 0.0, 0)                                                                      \
        FORGE_MEASURE_BARRIER(c);                                                                         \
        FORGE_MEASURE_BARRIER(d);                                                                         \
        for (std::uint64_t i = 0; i < iterations; ++i) {                                                  \
            _Pragma("clang loop unroll(full)") for (int rep = 0; rep < measureUnroll; ++rep)              \
            {                                                                                             \
                _Pragma("clang loop unroll(full)") for (int k = 0; k < chains; ++k)                       \
                {                                                                                         \
                    FORGE_MEASURE_STEP(a[k])                                                              \
                    FORGE_MEASURE_BARRIER(a[k]);                                                          \
                }                                                                                         \
            }                                                                                             \
        }                                                                                                 \
    }

// Defines name(base, bytes, passes): passes sequential read passes over bytes (a multiple of 8 *
// sizeof(V)) with eight independent accumulators, so latency of the add never limits it. The memory
// clobber stops the compiler hoisting the loads out of the pass loop.
#define FORGE_MEASURE_READ_KERNEL(name, features, V, load, add)                                                        \
    __attribute__((target(features), noinline)) void name(const void* base, std::uint64_t bytes, std::uint64_t passes) \
    {                                                                                                                  \
        V acc[8] = {};                                                                                                 \
        const unsigned char* end = static_cast<const unsigned char*>(base) + bytes;                                    \
        for (std::uint64_t pass = 0; pass < passes; ++pass) {                                                          \
            for (const unsigned char* p = static_cast<const unsigned char*>(base); p < end; p += 8 * sizeof(V)) {      \
                for (int j = 0; j < 8; ++j)                                                                            \
                    acc[j] = add(acc[j], load(reinterpret_cast<const V*>(p) + j));                                     \
            }                                                                                                          \
            __asm__ volatile("" ::: "memory");                                                                         \
        }                                                                                                              \
        for (V& x : acc)                                                                                               \
            __asm__ volatile("" : "+x"(x));                                                                            \
    }

constexpr int measureUnroll = 4;
// More chains than latency x units on any x86-64 core: the slowest case, fma at 4 cycles x 2 units,
// needs 8; fdiv, imul and the vector integer multiply need fewer.
constexpr int measureChains = 12;

FORGE_MEASURE_KERNEL(measureKernelBase, "sse2")
FORGE_MEASURE_KERNEL(measureKernelWide, "avx2,fma")
FORGE_MEASURE_READ_KERNEL(measureReadBase, "sse2", __m128i, _mm_loadu_si128, _mm_add_epi64)
FORGE_MEASURE_READ_KERNEL(measureReadWide, "avx2", __m256i, _mm256_loadu_si256, _mm256_add_epi64)

using OpKernel = void (*)(std::uint64_t);

// {latency kernel, throughput kernel} for the operation class and width numbered index (class * 3 +
// width).
template <std::size_t index>
std::array<OpKernel, 2> opKernels()
{
    constexpr MeasureOp op = static_cast<MeasureOp>(index / 3);
    constexpr MeasureWidth width = static_cast<MeasureWidth>(index % 3);
    if constexpr (measureNeedsWide(op, width))
        return { &measureKernelWide<op, width, 1>, &measureKernelWide<op, width, measureChains> };
    else
        return { &measureKernelBase<op, width, 1>, &measureKernelBase<op, width, measureChains> };
}

const std::array<std::array<OpKernel, 2>, 18>& opKernelTable()
{
    static const auto table = []<std::size_t... index>(std::index_sequence<index...>) {
        return std::array<std::array<OpKernel, 2>, sizeof...(index)>{ opKernels<index>()... };
    }(std::make_index_sequence<18>{});
    return table;
}

struct CpuidRegisters {
    std::uint32_t a = 0, b = 0, c = 0, d = 0;
};

CpuidRegisters cpuid(std::uint32_t leaf, std::uint32_t subleaf)
{
    CpuidRegisters r;
#ifdef _WIN32
    int regs[4];
    __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
    r = { static_cast<std::uint32_t>(regs[0]), static_cast<std::uint32_t>(regs[1]), static_cast<std::uint32_t>(regs[2]),
          static_cast<std::uint32_t>(regs[3]) };
#else
    __cpuid_count(leaf, subleaf, r.a, r.b, r.c, r.d);
#endif
    return r;
}

// Whether the 256-bit/FMA tier may run on this CPU and OS.
bool cpuHasWideTier()
{
    CpuidRegisters leaf1 = cpuid(1, 0);
    std::uint64_t xcr0 = 0;
    if (leaf1.c >> 27 & 1) { // OSXSAVE: XGETBV is legal only when it is set
        std::uint32_t low, high;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0u));
        xcr0 = static_cast<std::uint64_t>(high) << 32 | low;
    }
    std::uint32_t ebx7 = cpuid(0, 0).a >= 7 ? cpuid(7, 0).b : 0;
    return measureHasAvx2Fma(leaf1.c, ebx7, xcr0);
}

std::string cpuBrand()
{
    if (cpuid(0x80000000u, 0).a < 0x80000004u) return "unknown";
    char text[49] = {};
    for (std::uint32_t i = 0; i < 3; ++i) {
        CpuidRegisters r = cpuid(0x80000002u + i, 0);
        std::memcpy(text + 16 * i, &r, 16);
    }
    std::string brand = text;
    brand.erase(0, brand.find_first_not_of(' '));
    brand.erase(brand.find_last_not_of(' ') + 1);
    return brand;
}

// The logical processors this process may run on (Windows: the current processor group only).
std::vector<unsigned> allowedProcessors()
{
    std::vector<unsigned> cpus;
#ifdef _WIN32
    DWORD_PTR process = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system))
        for (unsigned bit = 0; bit < 64; ++bit)
            if (process >> bit & 1) cpus.push_back(bit);
#else
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof(set), &set) == 0)
        for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu)
            if (CPU_ISSET(cpu, &set)) cpus.push_back(cpu);
#endif
    return cpus;
}

// Pins the calling thread to one logical processor; false when the OS refuses.
bool pinThisThread(unsigned cpu)
{
#ifdef _WIN32
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{ 1 } << cpu) != 0;
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#endif
}

// One-way ns to move a cache line between logical processors a and b: two pinned threads take turns
// writing one atomic counter in its own cache line, roundTrips times; a round trip is two one-way
// moves, so one-way is the elapsed time over 2 x roundTrips. The two directions are not told apart
// (one number per unordered pair). No pause instruction in the wait: on Skylake-class cores it
// takes about 140 cycles, which would be added to every move.
std::expected<double, std::string> bounceLine(unsigned a, unsigned b, std::uint64_t roundTrips)
{
    struct alignas(64) Line {
        std::atomic<std::uint64_t> flag{ 0 };
    } line;
    std::atomic<int> ready{ 0 }, go{ 0 };
    std::atomic<bool> pinFailed{ false };
    double seconds = 0.0;
    auto arrive = [&](unsigned cpu) {
        if (!pinThisThread(cpu)) pinFailed = true;
        ++ready;
        while (go.load() == 0) std::this_thread::yield();
    };
    std::thread responder([&] {
        arrive(b);
        if (go.load() != 1) return;
        for (std::uint64_t i = 1; i <= roundTrips; ++i) {
            while (line.flag.load(std::memory_order_acquire) != 2 * i - 1) {
            }
            line.flag.store(2 * i, std::memory_order_release);
        }
    });
    std::thread starter([&] {
        arrive(a);
        if (go.load() != 1) return;
        auto start = MeasureClock::now();
        for (std::uint64_t i = 1; i <= roundTrips; ++i) {
            line.flag.store(2 * i - 1, std::memory_order_release);
            while (line.flag.load(std::memory_order_acquire) != 2 * i) {
            }
        }
        seconds = std::chrono::duration<double>(MeasureClock::now() - start).count();
    });
    while (ready.load() < 2) std::this_thread::yield();
    go = pinFailed ? 2 : 1;
    responder.join();
    starter.join();
    if (pinFailed) return std::unexpected("cannot pin a thread to logical processor " + std::to_string(a) + " or " + std::to_string(b));
    return seconds / (2.0 * static_cast<double>(roundTrips)) * 1e9;
}

struct AlignedFree {
    void operator()(unsigned char* p) const { ::operator delete(p, std::align_val_t{ 4096 }); }
};
using AlignedBytes = std::unique_ptr<unsigned char, AlignedFree>;

AlignedBytes allocateAligned(std::uint64_t bytes)
{
    return AlignedBytes(static_cast<unsigned char*>(::operator new(bytes, std::align_val_t{ 4096 })));
}

// Fills the first bytes of buffer with one pointer per line, each to the next line of one random
// cycle through all of them, so that following the pointers is a chain of dependent loads that no
// prefetcher can predict. Returns the first line's address.
std::uintptr_t buildChase(unsigned char* buffer, std::uint64_t bytes, unsigned lineBytes, std::uint64_t seed)
{
    const std::size_t lines = bytes / lineBytes;
    std::vector<std::uint32_t> next = measureChaseCycle(lines, seed);
    for (std::size_t line = 0; line < lines; ++line) {
        std::uintptr_t target = reinterpret_cast<std::uintptr_t>(buffer) + std::size_t{ next[line] } * lineBytes;
        std::memcpy(buffer + line * lineBytes, &target, sizeof(target));
    }
    return reinterpret_cast<std::uintptr_t>(buffer);
}

// Follows steps pointers from p and returns the address reached.
__attribute__((noinline)) std::uintptr_t chase(std::uintptr_t p, std::uint64_t steps)
{
    for (std::uint64_t i = 0; i < steps; ++i)
        p = *reinterpret_cast<const std::uintptr_t*>(p);
    return p;
}

// A probe of load-to-use latency over a chase built by buildChase: units are loads. warmLines: the
// lines of the buffer, which are walked (up to four times the timed steps) before each timed run so
// the buffer is in whatever level holds it; 0 for no warm-up (memory).
Probe chaseProbe(std::uintptr_t start, std::size_t warmLines, double targetSeconds)
{
    auto position = std::make_shared<std::uintptr_t>(start);
    return makeProbe(
        [position, warmLines](std::uint64_t steps) {
            *position = chase(*position, std::min<std::uint64_t>(warmLines, 4 * steps));
            return timed([&] { *position = chase(*position, steps); });
        },
        1.0, targetSeconds);
}

// A probe of sequential read bandwidth over bytes of base: units are bytes. One untimed pass first.
Probe readProbe(const unsigned char* base, std::uint64_t bytes, bool wide, double targetSeconds)
{
    return makeProbe(
        [=](std::uint64_t passes) {
            (wide ? measureReadWide : measureReadBase)(base, bytes, 1);
            return timed([&] { (wide ? measureReadWide : measureReadBase)(base, bytes, passes); });
        },
        static_cast<double>(bytes), targetSeconds);
}

// The core clock probe: a chain of dependent 64-bit adds. A dependent add takes one cycle on every
// x86-64 core since the Pentium 4's successors: Intel 64 and IA-32 Optimization Reference Manual,
// instruction latency tables (ADD r64, r64: latency 1); Agner Fog, "Instruction tables"; uops.info.
// The register operand is opaque to the compiler, so no immediate-add collapsing at rename applies.
Probe clockProbe(double targetSeconds)
{
    return makeProbe(
        [](std::uint64_t iterations) { return timed([&] { measureKernelBase<MeasureOp::iadd, MeasureWidth::scalar, 1>(iterations); }); },
        measureUnroll, targetSeconds);
}

// Core cycles per second from a clockProbe, or a named error when it is implausible.
std::expected<double, std::string> clockHz(const Probe& clock)
{
    double hz = 1.0 / clock.perUnit();
    if (!(hz > 1e8 && hz < 2e10)) return std::unexpected("core clock measured as " + fixed(hz / 1e9, 3) + " GHz: not credible");
    return hz;
}

struct Timing {
    bool quick;
    int rounds;
    double opSeconds, chaseSeconds, readSeconds;
};

std::expected<void, std::string> measureOps(const Timing& timing, bool wide, Sink progress, MachineModel& model, double& hz)
{
    say(progress, "measure: operations\n");
    std::vector<Probe> probes;
    probes.push_back(clockProbe(timing.opSeconds * 3));
    std::vector<std::size_t> indices;
    for (std::size_t index = 0; index < 18; ++index) {
        if (measureNeedsWide(static_cast<MeasureOp>(index / 3), static_cast<MeasureWidth>(index % 3)) && !wide) continue;
        indices.push_back(index);
        for (OpKernel kernel : opKernelTable()[index])
            probes.push_back(makeProbe(
                [kernel](std::uint64_t iterations) { return timed([&] { kernel(iterations); }); },
                measureUnroll * (kernel == opKernelTable()[index][0] ? 1 : measureChains), timing.opSeconds));
    }
    runRounds(probes, timing.rounds);
    auto clockResult = clockHz(probes[0]);
    if (!clockResult) return std::unexpected(clockResult.error());
    hz = *clockResult;
    model.cyclesPerSecond = hz;
    model.clockMethod = "minimum over " + std::to_string(timing.rounds) + " interleaved runs of a chain of dependent 64-bit adds, taken as 1 cycle each; spread " +
                        fixed(probes[0].spread() * 100, 1) + "%; cycles elsewhere use the clock measured in the same phase";
    for (std::size_t n = 0; n < indices.size(); ++n) {
        const Probe& latency = probes[1 + 2 * n];
        const Probe& throughput = probes[2 + 2 * n];
        model.ops.push_back({ std::string(measureOpNames[indices[n] / 3]) + "." + measureWidthNames[indices[n] % 3],
                              latency.perUnit() * hz, 1.0 / (throughput.perUnit() * hz),
                              std::max(latency.spread(), throughput.spread()) });
    }
    return {};
}

// The cache levels that hold data, ascending: one per level, "unified" or "data".
std::vector<std::size_t> dataLevels(const std::vector<MachineCache>& caches)
{
    std::vector<std::size_t> levels;
    for (std::size_t i = 0; i < caches.size(); ++i)
        if (caches[i].kind != "instruction") levels.push_back(i);
    return levels;
}

std::expected<void, std::string> measureCaches(const Timing& timing, bool wide, Sink progress, MachineModel& model)
{
    say(progress, "measure: caches\n");
    std::vector<std::size_t> levels = dataLevels(model.caches);
    if (levels.empty()) return std::unexpected("no data cache found");
    const std::uint64_t lastLevel = model.caches[levels.back()].bytes;
    const unsigned lineBytes = model.caches[levels.front()].lineBytes;
    if (lineBytes == 0 || lineBytes % 64 != 0 || lineBytes > 256) return std::unexpected("cache line size " + std::to_string(lineBytes) + " is not supported");
    const std::vector<std::uint64_t> sizes = measureCurveSizes(lastLevel);

    std::vector<AlignedBytes> buffers;
    std::vector<Probe> probes;
    probes.push_back(clockProbe(timing.opSeconds * 3));
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        buffers.push_back(allocateAligned(sizes[i]));
        std::uintptr_t start = buildChase(buffers.back().get(), sizes[i], lineBytes, 1000 + i);
        probes.push_back(chaseProbe(start, sizes[i] / lineBytes, timing.chaseSeconds));
    }
    // Bandwidth probes: one per level, over the same buffers.
    std::vector<std::size_t> pickedSize(levels.size());
    std::uint64_t smaller = 0;
    for (std::size_t n = 0; n < levels.size(); ++n) {
        MachineCache& cache = model.caches[levels[n]];
        auto pick = measurePickLevel(sizes, cache.bytes, smaller);
        if (!pick) return std::unexpected("no buffer size well inside the L" + std::to_string(cache.level) + " cache of " + std::to_string(cache.bytes) + " bytes");
        pickedSize[n] = *pick;
        smaller = cache.bytes;
        probes.push_back(readProbe(buffers[*pick].get(), sizes[*pick], wide, timing.readSeconds));
    }
    runRounds(probes, timing.rounds);
    auto clockResult = clockHz(probes[0]);
    if (!clockResult) return std::unexpected(clockResult.error());
    for (std::size_t n = 0; n < levels.size(); ++n) {
        MachineCache& cache = model.caches[levels[n]];
        const Probe& latency = probes[1 + pickedSize[n]];
        const Probe& read = probes[1 + sizes.size() + n];
        cache.latencyCycles = latency.perUnit() * *clockResult;
        cache.readBytesPerCycle = 1.0 / (read.perUnit() * *clockResult);
        cache.spread = std::max(latency.spread(), read.spread());
    }
    return {};
}

std::expected<void, std::string> measureMemory(const Timing& timing, bool wide, Sink progress, MachineModel& model)
{
    say(progress, "measure: memory\n");
    std::vector<std::size_t> levels = dataLevels(model.caches);
    const std::uint64_t lastLevel = model.caches[levels.back()].bytes;
    const unsigned lineBytes = model.caches[levels.front()].lineBytes;
    // Sixteen times the last level leaves about 6% of the loads to hit in it; a quick run takes
    // four times, and nothing is capped below four times. 256 MiB bounds the memory a run takes.
    std::uint64_t bytes = std::max<std::uint64_t>(4 * lastLevel, std::min<std::uint64_t>(timing.quick ? 0 : 16 * lastLevel, 256ull << 20));
    AlignedBytes buffer = allocateAligned(bytes);
    std::uintptr_t start = buildChase(buffer.get(), bytes, lineBytes, 99);
    std::vector<Probe> probes;
    probes.push_back(clockProbe(timing.opSeconds * 3));
    probes.push_back(chaseProbe(start, 0, timing.chaseSeconds));
    probes.push_back(readProbe(buffer.get(), bytes / 256 * 256, wide, timing.readSeconds));
    runRounds(probes, timing.rounds);
    auto clockResult = clockHz(probes[0]);
    if (!clockResult) return std::unexpected(clockResult.error());
    model.memoryLatencyNs = probes[1].perUnit() * 1e9;
    model.memoryReadGBs = 1.0 / probes[2].perUnit() / 1e9;
    model.memorySpread = std::max(probes[1].spread(), probes[2].spread());
    return {};
}

std::expected<void, std::string> measureCoreToCore(const Timing& timing, Sink progress, MachineModel& model)
{
    say(progress, "measure: core to core\n");
    model.coreLogical = allowedProcessors();
    const std::size_t n = model.coreLogical.size();
    if (n == 0) return std::unexpected("cannot read which logical processors this process may use");
    model.logical = static_cast<unsigned>(n);
    model.coreNs.assign(n, std::vector<double>(n, 0.0));
    std::vector<std::vector<double>> best(n, std::vector<double>(n, std::numeric_limits<double>::infinity()));
    const int sweeps = timing.quick ? 1 : 3;
    const std::uint64_t roundTrips = timing.quick ? 500 : 20000;
    for (int sweep = 0; sweep < sweeps; ++sweep)
        for (std::size_t i = 0; i < n; ++i)
            for (std::size_t j = i + 1; j < n; ++j) {
                auto ns = bounceLine(model.coreLogical[i], model.coreLogical[j], roundTrips);
                if (!ns) return std::unexpected(ns.error());
                best[i][j] = std::min(best[i][j], *ns);
            }
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = i + 1; j < n; ++j)
            model.coreNs[i][j] = model.coreNs[j][i] = best[i][j];
    return {};
}
} // namespace

std::expected<MachineModel, std::string> measureMachine(bool quick, Sink progress)
{
    try {
        const Timing timing{ quick, quick ? 2 : 5, quick ? 0.0003 : 0.005, quick ? 0.0002 : 0.003, quick ? 0.0003 : 0.004 };
        const bool wide = cpuHasWideTier();
        MachineModel model;
        model.cpuName = cpuBrand();
        auto caches = hardwareCaches();
        if (!caches) return std::unexpected(caches.error());
        model.caches = *caches;
        double hz = 0.0;
        if (auto done = measureOps(timing, wide, progress, model, hz); !done) return std::unexpected(done.error());
        if (auto done = measureCaches(timing, wide, progress, model); !done) return std::unexpected(done.error());
        if (auto done = measureMemory(timing, wide, progress, model); !done) return std::unexpected(done.error());
        if (auto done = measureCoreToCore(timing, progress, model); !done) return std::unexpected(done.error());
        return model;
    } catch (const std::bad_alloc&) {
        return std::unexpected("out of memory for the measurement buffers");
    }
}
#endif
