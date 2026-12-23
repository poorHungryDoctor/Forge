// forge cache (toolkit/README.md, "forge cache"): simulated caches for a program compiled with
// AddressSanitizer's instrumentation in callback mode, the callbacks renamed to forge's. The
// simulation runs inside the program, in cacheRuntime.c, which forge embeds and compiles with the
// pinned clang on first use. This file prints the flags, runs the program, merges and symbolises
// the runtime's reports, and counts in a unit's IR what the callbacks cannot see.
#include "forge.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

namespace {

// The clang options that make every load and store, of any width, call the runtime just before it:
// `__forge_cache_load<n>` or `__forge_cache_store<n>` for 1, 2, 4, 8 or 16 bytes,
// `__forge_cache_loadN` or `__forge_cache_storeN` with the size for any other size or alignment;
// memcpy, memmove and memset call `__forge_cache_memcpy` and the like in their place. This is
// AddressSanitizer's instrumentation in callback mode, the callbacks renamed. The -mllvm options
// turn off what would need AddressSanitizer's own runtime, and every exemption of an access:
//   asan-constructor-kind=none  no module constructor (it calls `__asan_init`)
//   asan-stack=0, asan-globals=0  no red zones around locals and globals, nor their registration
//   asan-opt=0  also the accesses it proves safe without a check: a global's at a constant offset,
//     a second one to an address in a block
//   asan-use-stack-safety=0  also the locals a static analysis proves in bounds
//   asan-skip-promotable-allocas=0  also locals mem2reg could promote, which code compiled without
//     optimisation keeps in memory
//   asan-max-ins-per-bb=2^31-1  no cap on the accesses instrumented in one block (default 10000)
// -fno-sanitize-ignorelist instruments also the functions clang's own list exempts
// (`asan_ignorelist.txt`: the Microsoft C++ library's `std::_Find_elem`). -fno-sanitize-link-runtime
// keeps a Linux link step from linking AddressSanitizer's runtime; on Windows clang-cl and clang
// link it whatever this says (clang 23.1.1), so a Windows build gives these to its compile step
// only.
// The two macros turn off the Microsoft C++ library's container annotations, which
// -fsanitize=address turns on: each object would then record annotate_vector=1 and
// annotate_string=1 for the linker to match against every other object (0 where compiled without
// these flags) and link `stl_asan.lib`.
constexpr std::array<std::string_view, 22> callbackFlags{ "-fsanitize=address",
                                                          "-fsanitize-address-outline-instrumentation",
                                                          "-fno-sanitize-ignorelist",
                                                          "-fno-sanitize-link-runtime",
                                                          "-mllvm",
                                                          "-asan-memory-access-callback-prefix=__forge_cache_",
                                                          "-mllvm",
                                                          "-asan-constructor-kind=none",
                                                          "-mllvm",
                                                          "-asan-stack=0",
                                                          "-mllvm",
                                                          "-asan-globals=0",
                                                          "-mllvm",
                                                          "-asan-opt=0",
                                                          "-mllvm",
                                                          "-asan-use-stack-safety=0",
                                                          "-mllvm",
                                                          "-asan-skip-promotable-allocas=0",
                                                          "-mllvm",
                                                          "-asan-max-ins-per-bb=2147483647",
                                                          "-D_DISABLE_VECTOR_ANNOTATION",
                                                          "-D_DISABLE_STRING_ANNOTATION" };

// The runtime's reuse-distance buckets: [0] distance 0; [b] 2^(b-1) <= d < 2^b for b = 1..18;
// [19] a first access, or one after the line left the runtime's window of 2^18 lines.
constexpr std::size_t reuseBuckets = 20;
// The numbers each site of a report starts with: pc, loads, stores, bytes, misses at L1, L2 and the
// last level, fills, used bytes. Coherence misses (--coherence), then reuse counts (--reuse),
// follow.
constexpr std::size_t siteFields = 9;
// The access sizes the runtime counts apart: 1, 2, 4, 8, 16, 32 and 64 bytes, then any other.
constexpr std::size_t accessSizes = 8;
// The runtime's table sizes, in its report's order; reuseWindow only with --reuse.
constexpr std::array<std::string_view, 5> limitNames{ "threads", "sites", "reuseWindow", "sharingLines", "writersPerLine" };

std::string cacheHelp()
{
    return "usage: forge cache flags [--text]\n"
           "       forge cache run [--geometry <spec>] [--reuse] [--coherence] [--top N]\n"
           "                       [--text] -- <program> [args...]\n"
           "       forge cache gaps [--changed | --base <rev> | --all | <path>...]\n"
           "                        [--compile-commands <p>] [-j N] [--top N] [--text]\n"
           "\n"
           "Simulate a program's caches: misses per level and per access site, reuse\n"
           "distances (--reuse), how much of each fetched line is used, memory lines that\n"
           "threads write in turn (false sharing), and the misses their stores cause in\n"
           "other threads (--coherence). Compile the program with\n"
           "AddressSanitizer's instrumentation in callback mode and link forge's runtime\n"
           "in place of AddressSanitizer's. On Windows give the compile flags to the\n"
           "compile step only: a link step that sees -fsanitize=address links\n"
           "AddressSanitizer's runtime.\n"
           "\n"
           "  flags    Print the compile and linker flags and the runtime object.\n"
           "  run      Run the program and report what the simulated caches saw.\n"
           "  gaps     Count, per function, the memory operations the callbacks miss.\n"
           "\n"
           "  --geometry <spec>  Caches to simulate: L1=48K/12,L2=512K/8,L3=6M/12,line=64\n"
           "                     (bytes/ways; K, M and G are powers of 1024).\n"
           "                     Default: this machine's, as the OS reports them.\n"
           "  --reuse            Also measure reuse distances: 17 MB more memory per thread\n"
           "                     and, on the README's examples, 2 to 3 times the run time.\n"
           "  --coherence        Also count coherence misses: a store invalidates its line\n"
           "                     in every other thread's L1 and L2.\n"
           "  --top N            Sites, sharing lines or functions to list (default 20).\n"
           "  --text             Print a summary for people instead of JSON.\n"
           "  --changed | --base <rev> | --all | <path>... | --compile-commands <p>\n"
           "                     Select the units gaps compiles, as forge opt does.\n"
           "  -j, --jobs N       Units gaps compiles at once (default: one per hardware\n"
           "                     thread).\n"
           "  -h, --help         Show this help.\n"
           "\n"
           "gaps compiles each unit with the pinned clang.\n" +
           std::string(codeLoadsHelp) +
           "\n"
           "Each thread has its own L1 and L2; all threads share the last level.\n"
           "Example: forge cache run --text -- ./matmul 512\n"
           "Exit 0 with a report; 2 on invalid input, or when the program writes no\n"
           "report or runs no hooked load or store.\n";
}

int cacheFail(Sink err, std::string_view message)
{
    say(err, "forge cache: ");
    say(err, message);
    say(err, "\n");
    return 2;
}

// --top N at args[index], leaving index on N. nullopt when args[index] is not --top.
std::optional<std::expected<std::size_t, std::string>> parseTop(std::span<const std::string_view> args, std::size_t& index)
{
    if (args[index] != "--top")
        return std::nullopt;
    auto count = index + 1 < args.size() ? parseUnsignedInt64(args[++index]) : std::nullopt;
    if (!count || *count == 0)
        return std::unexpected("--top takes a positive whole number");
    return static_cast<std::size_t>(*count);
}

// --- Geometry ---

// The caches the runtime simulates. lineBytes: one line size for every level. bytes, ways: L1, L2
// and the last level.
struct Geometry {
    std::uint64_t lineBytes = 0;
    std::array<std::uint64_t, 3> bytes{};
    std::array<std::uint64_t, 3> ways{};
    std::string source; // "option": from --geometry; "os": this machine's, as the OS reports them
};

std::uint64_t setsOf(const Geometry& geometry, std::size_t level)
{
    return geometry.bytes[level] / geometry.lineBytes / geometry.ways[level];
}

// Why the runtime cannot simulate geometry, or nullopt when it can: the rules of the runtime's
// `cacheSetGeometry`, checked before the program runs.
std::optional<std::string> geometryProblem(const Geometry& geometry)
{
    // The runtime records which bytes of a line were used in one 64-bit mask.
    if (geometry.lineBytes != 16 && geometry.lineBytes != 32 && geometry.lineBytes != 64)
        return "the line size must be 16, 32 or 64 bytes, not " + std::to_string(geometry.lineBytes);
    for (std::size_t level = 0; level < 3; ++level) {
        const std::string name = "L" + std::to_string(level + 1);
        const std::uint64_t bytes = geometry.bytes[level], ways = geometry.ways[level], lines = bytes / geometry.lineBytes;
        if (ways == 0 || bytes % geometry.lineBytes != 0 || lines % ways != 0 || lines < ways)
            return name + " (" + std::to_string(bytes) + " bytes, " + std::to_string(ways) + " ways) is not a whole number of sets of " +
                   std::to_string(geometry.lineBytes) + "-byte lines";
        // L1 and L2 pick a set with a mask, which needs a power-of-two count; the last level takes
        // any.
        if (level < 2 && !std::has_single_bit(lines / ways))
            return name + " has " + std::to_string(lines / ways) + " sets; L1 and L2 need a power of two";
    }
    return std::nullopt;
}

// The geometry --geometry spells:
// L1=<bytes>/<ways>,L2=<bytes>/<ways>,L3=<bytes>/<ways>,line=<bytes> in any order, each size as
// parseSysfsCacheSize reads it (48K, 6M, 4096).
std::expected<Geometry, std::string> parseGeometry(std::string_view spec)
{
    const std::string form = "--geometry takes L1=<bytes>/<ways>,L2=<bytes>/<ways>,L3=<bytes>/<ways>,line=<bytes>";
    Geometry geometry;
    geometry.source = "option";
    std::array<bool, 4> seen{};
    for (std::size_t start = 0; start <= spec.size();) {
        const std::size_t comma = std::min(spec.find(',', start), spec.size());
        const std::string_view item = spec.substr(start, comma - start);
        start = comma + 1;
        const std::size_t equals = item.find('=');
        const std::string_view key = item.substr(0, equals == std::string_view::npos ? 0 : equals);
        const int index = key == "L1" ? 0 : key == "L2" ? 1
                                        : key == "L3"   ? 2
                                        : key == "line" ? 3
                                                        : -1;
        if (index < 0 || seen[static_cast<std::size_t>(index)])
            return std::unexpected(form + ", not '" + std::string(item) + "'");
        seen[static_cast<std::size_t>(index)] = true;
        const std::string_view value = item.substr(equals + 1);
        if (index == 3) {
            auto bytes = parseUnsignedInt64(value);
            if (!bytes)
                return std::unexpected(form + ", not '" + std::string(item) + "'");
            geometry.lineBytes = *bytes;
            continue;
        }
        const std::size_t slash = value.find('/');
        auto bytes = slash == std::string_view::npos ? std::nullopt : parseSysfsCacheSize(value.substr(0, slash));
        auto ways = slash == std::string_view::npos ? std::nullopt : parseUnsignedInt64(value.substr(slash + 1));
        if (!bytes || !ways)
            return std::unexpected(form + ", not '" + std::string(item) + "'");
        geometry.bytes[static_cast<std::size_t>(index)] = *bytes;
        geometry.ways[static_cast<std::size_t>(index)] = *ways;
    }
    if (!std::ranges::all_of(seen, [](bool found) { return found; }))
        return std::unexpected(form);
    if (auto problem = geometryProblem(geometry))
        return std::unexpected(*problem);
    return geometry;
}

// This machine's L1 data cache, L2 and L3, as the operating system reports them.
std::expected<Geometry, std::string> machineGeometry()
{
    auto caches = hardwareCaches();
    if (!caches)
        return std::unexpected("cannot read this machine's caches (" + caches.error() + "); give --geometry");
    Geometry geometry;
    geometry.source = "os";
    for (unsigned level = 1; level <= 3; ++level) {
        // hardwareCaches sorts a level's data cache ahead of its unified one.
        const MachineCache* chosen = nullptr;
        for (const MachineCache& cache : *caches)
            if (cache.level == level && cache.kind != "instruction" && !chosen)
                chosen = &cache;
        const std::string name = "L" + std::to_string(level);
        if (!chosen)
            return std::unexpected("this machine reports no " + name + " data cache; give --geometry");
        if (chosen->ways == 0)
            return std::unexpected("the operating system gives no associativity for " + name + "; give --geometry");
        if (level > 1 && chosen->lineBytes != geometry.lineBytes)
            return std::unexpected("this machine's caches report different line sizes; give --geometry");
        geometry.lineBytes = chosen->lineBytes;
        geometry.bytes[level - 1] = chosen->bytes;
        geometry.ways[level - 1] = chosen->ways;
    }
    if (auto problem = geometryProblem(geometry))
        return std::unexpected("this machine's caches cannot be simulated: " + *problem + "; give --geometry");
    return geometry;
}

// --- flags ---

// The runtime's object file, compiled from the source forge embeds on first use, then cached.
std::expected<std::string, std::string> runtimeObject(Sink err)
{
#ifdef _WIN32
    // /Zl: no default-library record, so the object links into /MT and /MD programs alike. /GS-: no
    // stack-cookie check, whose helper would tie it to one C runtime.
    const std::array<std::string, 6> flags{ "--no-default-config", "/nologo", "/O2", "/Zl", "/GS-", "/clang:-std=c17" };
#else
    // -fPIC: the object links into position-independent executables and shared libraries alike.
    const std::array<std::string, 4> flags{ "--no-default-config", "-O2", "-fPIC", "-std=c17" };
#endif
    return cachedObject(std::string_view(cacheRuntimeText, cacheRuntimeSize), flags, "the forge cache runtime", err);
}

int cacheFlags(std::span<const std::string_view> args, Sink out, Sink err)
{
    bool text = false;
    for (std::string_view arg : args) {
        if (arg == "--help" || arg == "-h") {
            sayHelp(out, cacheHelp());
            return 0;
        }
        if (arg != "--text")
            return cacheFail(err, "unknown option " + std::string(arg));
        text = true;
    }
    auto runtime = runtimeObject(err);
    if (!runtime)
        return cacheFail(err, runtime.error());
    // Line tables let forge cache run name each site's file and line (Windows: through the PDB that
    // /DEBUG makes).
    std::vector<std::string> clCompile{ "/clang:-gline-tables-only" }, compile{ "-gline-tables-only" };
    for (std::string_view flag : callbackFlags) {
        clCompile.push_back("/clang:" + std::string(flag));
        compile.emplace_back(flag);
    }
    const std::vector<std::string> clLinker{ "/DEBUG" };
    if (text) {
        auto joined = [](const std::vector<std::string>& flags) {
            std::string line;
            for (const std::string& flag : flags)
                line += (line.empty() ? "" : " ") + flag;
            return line;
        };
        say(out, "runtime (link it into the program): " + *runtime + "\n"
                                                                     "clang-cl compile: " +
                     joined(clCompile) + "\n"
                                         "clang-cl linker (after /link): " +
                     joined(clLinker) + "\n"
                                        "clang, clang++ compile: " +
                     joined(compile) + "\n");
        return 0;
    }
    JsonWriter json;
    json.beginObject().key("runtime").string(*runtime);
    auto writeDriver = [&](std::string_view driver, const std::vector<std::string>& compileFlags, std::span<const std::string> linker) {
        json.key(driver).beginObject().key("compile").beginArray();
        for (const std::string& flag : compileFlags)
            json.string(flag);
        json.endArray().key("linker").beginArray();
        for (const std::string& flag : linker)
            json.string(flag);
        json.endArray().endObject();
    };
    writeDriver("clang-cl", clCompile, clLinker);
    writeDriver("clang", compile, {});
    json.endObject();
    say(out, json.text() + "\n");
    return 0;
}

// --- run ---

struct RunOptions {
    std::optional<Geometry> geometry;
    bool reuse = false;     // measure reuse distances
    bool coherence = false; // count coherence misses
    std::size_t top = 20;
    bool text = false;
    bool help = false;
    std::string program;
    std::vector<std::string> arguments;
};

std::expected<RunOptions, std::string> parseRunArgs(std::span<const std::string_view> args)
{
    RunOptions options;
    std::size_t i = 0;
    for (; i < args.size() && args[i] != "--"; ++i) {
        if (args[i] == "--help" || args[i] == "-h") {
            options.help = true;
            return options;
        }
        if (auto top = parseTop(args, i)) {
            if (!*top)
                return std::unexpected(top->error());
            options.top = **top;
        } else if (args[i] == "--geometry") {
            if (i + 1 == args.size() || args[i + 1] == "--")
                return std::unexpected("--geometry takes a value such as L1=48K/12,L2=512K/8,L3=6M/12,line=64");
            auto geometry = parseGeometry(args[++i]);
            if (!geometry)
                return std::unexpected(geometry.error());
            options.geometry = std::move(*geometry);
        } else if (args[i] == "--reuse") {
            options.reuse = true;
        } else if (args[i] == "--coherence") {
            options.coherence = true;
        } else if (args[i] == "--text") {
            options.text = true;
        } else if (args[i].starts_with('-')) {
            return std::unexpected("unknown option " + std::string(args[i]));
        } else {
            return std::unexpected("give the program after --: forge cache run [options] -- " + std::string(args[i]));
        }
    }
    if (i + 1 >= args.size())
        return std::unexpected("give the program to run after --");
    options.program = std::string(args[i + 1]);
    for (std::size_t k = i + 2; k < args.size(); ++k)
        options.arguments.emplace_back(args[k]);
    return options;
}

// One access site's counts, summed over threads and processes.
struct SiteCounts {
    std::uint64_t loads = 0;
    std::uint64_t stores = 0;
    std::uint64_t bytes = 0;
    std::array<std::uint64_t, 3> misses{};
    std::uint64_t fills = 0;     // L1 lines its misses brought in
    std::uint64_t usedBytes = 0; // the bytes of those lines used before they left L1
    std::uint64_t coherence = 0; // accesses that missed because another thread stored to their line
    std::array<std::uint64_t, reuseBuckets> reuse{};
};

// Where code is: its module's path and its offset there (the module's load address subtracted on
// Windows, its load bias on Linux). A callback's return address gives the offset of the instruction
// after the callback's call. The runtime's unattributed site has an empty module and offset 0; an
// address in no module has an empty module and the address itself.
using CodeKey = std::pair<std::string, std::uint64_t>;

// A memory line written by more than one thread of one process.
struct SharedLine {
    std::uint64_t process = 0;
    std::uint64_t address = 0;
    std::uint64_t transfers = 0; // stores by a thread other than the line's last writer
    std::uint64_t untracked = 0; // stores by threads beyond the writers the runtime records
    struct Writer {
        std::uint64_t thread = 0;
        std::uint64_t mask = 0; // the bytes of the line it stored to
        CodeKey code;           // its first store
    };
    std::vector<Writer> writers;
    bool trueSharing = false; // two writers stored to a common byte
};

// The runtime's reports of one run, merged.
struct RunReport {
    // Ids of the processes that wrote reports: one report per copy of the runtime, so a process
    // whose DLL or shared library links a copy of its own writes two.
    std::set<std::uint64_t> processes;
    std::uint64_t threads = 0; // summed over copies of the runtime
    std::uint64_t lostThreads = 0;
    std::uint64_t lostAccesses = 0;
    std::uint64_t windowEvictions = 0;
    std::uint64_t sharingUntracked = 0;
    std::array<std::uint64_t, accessSizes> loadsBySize{}; // 1, 2, 4, 8, 16, 32, 64 bytes, any other
    std::array<std::uint64_t, accessSizes> storesBySize{};
    std::map<CodeKey, SiteCounts> sites;
    std::vector<SharedLine> sharing;
    std::array<std::uint64_t, limitNames.size()> limits{};
};

std::uint64_t unsignedOf(JsonRef value)
{
    return static_cast<std::uint64_t>(std::max<std::int64_t>(0, value.intOr(0)));
}

// Adds one report file of the runtime to report. text: the file's contents; name: its path, for
// messages; geometry and options: what forge asked the runtime to simulate and measure.
std::expected<void, std::string> addReport(RunReport& report, std::string_view text, const std::string& name, const Geometry& geometry,
                                           const RunOptions& options)
{
    JsonDocument document;
    auto root = document.parse(text);
    if (!root || !root->isObject() || root->get("schema").strOr() != "forge-cache-run-1")
        return std::unexpected(name + " is not a forge cache report");
    if (!root->get("complete").boolOr(false)) {
        if (JsonRef error = root->get("error"); error.isString())
            return std::unexpected("the runtime could not start: " + std::string(error.str()));
        return std::unexpected("a process of the run wrote no report: it ended without running its exit handlers (a crash, _exit "
                               "or TerminateProcess), or was still running when the program ended");
    }
    JsonRef reported = root->get("geometry");
    bool sameGeometry = unsignedOf(reported.get("lineBytes")) == geometry.lineBytes && reported.get("levels").size() == 3;
    std::size_t level = 0;
    for (JsonRef entry : reported.get("levels").items()) {
        sameGeometry = sameGeometry && level < 3 && unsignedOf(entry.get("bytes")) == geometry.bytes[level] &&
                       unsignedOf(entry.get("ways")) == geometry.ways[level];
        ++level;
    }
    if (!sameGeometry)
        return std::unexpected(name + " simulated other caches than forge asked for");

    const std::uint64_t process = unsignedOf(root->get("pid"));
    report.processes.insert(process);
    report.threads += unsignedOf(root->get("threads"));
    report.lostThreads += unsignedOf(root->get("lostThreads"));
    report.lostAccesses += unsignedOf(root->get("lostAccesses"));
    report.windowEvictions += unsignedOf(root->get("windowEvictions"));
    report.sharingUntracked += unsignedOf(root->get("sharingUntracked"));
    for (auto [key, sizes] : { std::pair{ "loadsBySize", &report.loadsBySize }, std::pair{ "storesBySize", &report.storesBySize } }) {
        std::size_t k = 0;
        for (JsonRef count : root->get(key).items())
            if (k < accessSizes)
                (*sizes)[k++] += unsignedOf(count);
    }
    for (std::size_t k = 0; k < limitNames.size(); ++k)
        report.limits[k] = unsignedOf(root->get("limits").get(limitNames[k]));

    struct Module {
        std::string path;
        std::uint64_t base, start, end;
    };
    std::vector<Module> modules;
    for (JsonRef module : root->get("modules").items())
        modules.push_back(Module{ std::string(module.get("path").str()), unsignedOf(module.get("base")), unsignedOf(module.get("start")),
                                  unsignedOf(module.get("end")) });
    auto codeOf = [&](std::uint64_t pc) -> CodeKey {
        if (pc != 0)
            for (const Module& module : modules)
                if (pc >= module.start && pc < module.end)
                    return { module.path, pc - module.base };
        return { std::string(), pc };
    };

    for (JsonRef site : root->get("sites").items()) {
        const std::size_t reuseAt = siteFields + (options.coherence ? 1 : 0), fields = reuseAt + (options.reuse ? reuseBuckets : 0);
        if (site.size() != fields)
            return std::unexpected(name + " has a site with " + std::to_string(site.size()) + " numbers, not " + std::to_string(fields));
        std::array<std::uint64_t, siteFields + 1 + reuseBuckets> values{};
        std::size_t k = 0;
        for (JsonRef value : site.items())
            values[k++] = unsignedOf(value);
        SiteCounts& counts = report.sites[codeOf(values[0])];
        counts.loads += values[1];
        counts.stores += values[2];
        counts.bytes += values[3];
        for (std::size_t m = 0; m < 3; ++m)
            counts.misses[m] += values[4 + m];
        counts.fills += values[7];
        counts.usedBytes += values[8];
        if (options.coherence)
            counts.coherence += values[siteFields];
        for (std::size_t b = 0; b < reuseBuckets; ++b)
            counts.reuse[b] += values[reuseAt + b];
    }

    for (JsonRef entry : root->get("sharing").items()) {
        SharedLine line;
        line.process = process;
        line.address = unsignedOf(entry.get("line"));
        line.transfers = unsignedOf(entry.get("transfers"));
        line.untracked = unsignedOf(entry.get("untracked"));
        for (JsonRef writer : entry.get("writers").items()) {
            // The mask is a string, "0x" and hexadecimal digits: 64 bits do not fit a JSON number
            // exactly.
            const std::string_view hex = writer.get("mask").str();
            std::uint64_t mask = 0;
            if (!hex.starts_with("0x") || std::from_chars(hex.data() + 2, hex.data() + hex.size(), mask, 16).ptr != hex.data() + hex.size())
                return std::unexpected(name + " has a writer mask that is not hexadecimal: " + std::string(hex));
            line.writers.push_back(SharedLine::Writer{ unsignedOf(writer.get("thread")), mask, codeOf(unsignedOf(writer.get("pc"))) });
        }
        for (std::size_t a = 0; a < line.writers.size(); ++a)
            for (std::size_t b = a + 1; b < line.writers.size(); ++b)
                line.trueSharing = line.trueSharing || (line.writers[a].mask & line.writers[b].mask) != 0;
        report.sharing.push_back(std::move(line));
    }
    return {};
}

// The function, file and line of each code key, from its module's symbols; modules whose symbols
// could not be read go to failures with the reason.
std::map<CodeKey, CodeLocation> locate(const std::set<CodeKey>& codes, std::vector<std::pair<std::string, std::string>>& failures)
{
    std::map<std::string, std::vector<std::uint64_t>> byModule;
    for (const CodeKey& code : codes)
        if (!code.first.empty())
            byModule[code.first].push_back(code.second);
    std::map<CodeKey, CodeLocation> found;
    for (const auto& [module, offsets] : byModule) {
        // An offset is a callback's return address; the byte before it belongs to the call, which
        // carries the line of the access it reports (or of the memcpy it stands in for).
        std::vector<std::uint64_t> calls;
        for (std::uint64_t offset : offsets)
            calls.push_back(offset - 1);
        auto located = locateCode(module, calls);
        if (!located) {
            failures.emplace_back(module, located.error());
            continue;
        }
        for (std::size_t k = 0; k < offsets.size(); ++k)
            found[{ module, offsets[k] }] = (*located)[k];
    }
    return found;
}

std::uint64_t missTotal(const SiteCounts& counts)
{
    return counts.misses[0] + counts.misses[1] + counts.misses[2];
}

// "48 KiB", "6 MiB" or "4096 B".
std::string sizeText(std::uint64_t bytes)
{
    if (bytes != 0 && bytes % (1u << 20) == 0)
        return std::to_string(bytes >> 20) + " MiB";
    if (bytes != 0 && bytes % (1u << 10) == 0)
        return std::to_string(bytes >> 10) + " KiB";
    return std::to_string(bytes) + " B";
}

std::string percentText(std::uint64_t part, std::uint64_t whole)
{
    char text[32];
    std::snprintf(text, sizeof text, "%.1f%%", whole == 0 ? 0.0 : 100.0 * static_cast<double>(part) / static_cast<double>(whole));
    return text;
}

std::string hexText(std::uint64_t value)
{
    char text[24];
    std::snprintf(text, sizeof text, "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

// One merged run, ranked and symbolised, as forge cache run prints it.
struct RunResult {
    const RunOptions* options = nullptr;
    int exitCode = 0;
    Geometry geometry;
    RunReport report;
    SiteCounts total;
    std::vector<std::pair<CodeKey, const SiteCounts*>> sites; // ranked, the unattributed site left out
    std::vector<const SharedLine*> sharing;                    // ranked
    std::map<CodeKey, CodeLocation> locations;
    std::vector<std::pair<std::string, std::string>> unsymbolised; // module, why
};

// "fixture.c:12 stream", or the module and offset when the symbols do not say.
std::string locationText(const RunResult& result, const CodeKey& code)
{
    auto found = result.locations.find(code);
    if (found != result.locations.end() && !found->second.function.empty()) {
        const CodeLocation& location = found->second;
        if (location.file.empty())
            return location.function;
        return pathToUtf8(pathFromUtf8(location.file).filename()) + ":" + std::to_string(location.line) + " " + location.function;
    }
    return (code.first.empty() ? std::string("?") : pathToUtf8(pathFromUtf8(code.first).filename())) + "+" + hexText(code.second);
}

void writeCode(JsonWriter& json, const RunResult& result, const CodeKey& code)
{
    json.key("module");
    code.first.empty() ? json.null() : json.string(code.first);
    json.key("offset").integer(code.second);
    auto found = result.locations.find(code);
    const CodeLocation* location = found == result.locations.end() ? nullptr : &found->second;
    json.key("function");
    location && !location->function.empty() ? json.string(location->function) : json.null();
    json.key("file");
    location && !location->file.empty() ? json.string(location->file) : json.null();
    json.key("line");
    location && location->line != 0 ? json.integer(location->line) : json.null();
}

// counts as JSON fields; options: what the run measured (coherence misses and reuse counts are left
// out, not zeros, when it did not measure them).
void writeCounts(JsonWriter& json, const SiteCounts& counts, const RunOptions& options)
{
    json.key("loads").integer(counts.loads).key("stores").integer(counts.stores).key("bytes").integer(counts.bytes);
    json.key("misses").beginArray();
    for (std::uint64_t misses : counts.misses)
        json.integer(misses);
    json.endArray().key("fills").integer(counts.fills).key("usedBytes").integer(counts.usedBytes);
    if (options.coherence)
        json.key("coherence").integer(counts.coherence);
    if (!options.reuse)
        return;
    json.key("reuse").beginArray();
    for (std::uint64_t count : counts.reuse)
        json.integer(count);
    json.endArray();
}

std::string runJson(const RunResult& result)
{
    const RunReport& report = result.report;
    JsonWriter json;
    json.beginObject().key("program").string(result.options->program).key("exitCode").integer(result.exitCode);
    json.key("geometry").beginObject().key("source").string(result.geometry.source).key("lineBytes").integer(result.geometry.lineBytes);
    json.key("levels").beginArray();
    for (std::size_t level = 0; level < 3; ++level)
        json.beginObject()
            .key("level")
            .integer(level + 1)
            .key("bytes")
            .integer(result.geometry.bytes[level])
            .key("ways")
            .integer(result.geometry.ways[level])
            .key("sets")
            .integer(setsOf(result.geometry, level))
            .endObject();
    json.endArray().endObject();
    json.key("processes").integer(report.processes.size()).key("threads").integer(report.threads);
    writeCounts(json, result.total, *result.options);
    json.key("loadsBySize").beginArray();
    for (std::uint64_t count : report.loadsBySize)
        json.integer(count);
    json.endArray().key("storesBySize").beginArray();
    for (std::uint64_t count : report.storesBySize)
        json.integer(count);
    json.endArray();
    json.key("siteCount").integer(result.sites.size()).key("sites").beginArray();
    for (std::size_t k = 0; k < result.sites.size() && k < result.options->top; ++k) {
        json.beginObject();
        writeCode(json, result, result.sites[k].first);
        writeCounts(json, *result.sites[k].second, *result.options);
        json.endObject();
    }
    json.endArray();
    json.key("sharingCount").integer(result.sharing.size()).key("sharing").beginArray();
    for (std::size_t k = 0; k < result.sharing.size() && k < result.options->top; ++k) {
        const SharedLine& line = *result.sharing[k];
        json.beginObject().key("kind").string(line.trueSharing ? "true" : "false").key("process").integer(line.process);
        json.key("address").integer(line.address).key("transfers").integer(line.transfers).key("untracked").integer(line.untracked);
        json.key("writers").beginArray();
        for (const SharedLine::Writer& writer : line.writers) {
            json.beginObject().key("thread").integer(writer.thread).key("mask").string(hexText(writer.mask));
            writeCode(json, result, writer.code);
            json.endObject();
        }
        json.endArray().endObject();
    }
    json.endArray();
    const auto unattributed = report.sites.find(CodeKey{});
    json.key("overflow")
        .beginObject()
        .key("lostThreads")
        .integer(report.lostThreads)
        .key("lostAccesses")
        .integer(report.lostAccesses)
        .key("unattributedAccesses")
        .integer(unattributed == report.sites.end() ? 0 : unattributed->second.loads + unattributed->second.stores);
    if (result.options->reuse)
        json.key("reuseWindowEvictions").integer(report.windowEvictions);
    json.key("sharingUntracked").integer(report.sharingUntracked).endObject();
    json.key("limits").beginObject();
    for (std::size_t k = 0; k < limitNames.size(); ++k)
        if (limitNames[k] != "reuseWindow" || result.options->reuse)
            json.key(limitNames[k]).integer(report.limits[k]);
    json.endObject().key("unsymbolised").beginArray();
    for (const auto& [module, why] : result.unsymbolised)
        json.beginObject().key("module").string(module).key("error").string(why).endObject();
    json.endArray().endObject();
    return json.text() + "\n";
}

std::string runText(const RunResult& result)
{
    const RunReport& report = result.report;
    const SiteCounts& total = result.total;
    const std::uint64_t accesses = total.loads + total.stores;
    std::string text = "forge cache: " + result.options->program + " exited " + std::to_string(result.exitCode) + "; " +
                       std::to_string(report.processes.size()) + (report.processes.size() == 1 ? " process, " : " processes, ") +
                       std::to_string(report.threads) + (report.threads == 1 ? " thread\n" : " threads\n");
    text += "caches (" + result.geometry.source + "): " + std::to_string(result.geometry.lineBytes) + "-byte lines";
    for (std::size_t level = 0; level < 3; ++level)
        text += ", L" + std::to_string(level + 1) + " " + sizeText(result.geometry.bytes[level]) + " " +
                std::to_string(result.geometry.ways[level]) + "-way";
    text += "\nhooked: " + std::to_string(total.loads) + " loads, " + std::to_string(total.stores) + " stores, " +
            std::to_string(total.bytes) + " bytes\nmisses:";
    for (std::size_t level = 0; level < 3; ++level)
        text += " L" + std::to_string(level + 1) + " " + std::to_string(total.misses[level]) + " (" +
                percentText(total.misses[level], accesses) + ")";
    if (result.options->coherence)
        text += "\ncoherence misses: " + std::to_string(total.coherence) + " (" + percentText(total.coherence, total.misses[0]) + " of L1 misses)";
    text += "\nline use: " + percentText(total.usedBytes, total.fills * result.geometry.lineBytes) +
            " of the bytes L1 fetched were used before eviction\n";
    if (result.options->reuse) {
        text += "reuse distance in lines:";
        std::uint64_t references = 0;
        for (std::uint64_t count : total.reuse)
            references += count;
        for (std::size_t b = 0; b < reuseBuckets; ++b) {
            if (total.reuse[b] == 0)
                continue;
            const std::string range = b == 0                  ? "0"
                                      : b == reuseBuckets - 1 ? "first"
                                                              : std::to_string(1ull << (b - 1)) + "-" + std::to_string((1ull << b) - 1);
            text += " " + range + " " + percentText(total.reuse[b], references);
        }
        text += "\n";
    } else {
        text += "reuse distances: not measured (forge cache run --reuse measures them)\n";
    }
    const bool coherence = result.options->coherence;
    text += std::string("\ntop sites by misses (L1 + L2 + L3):\n         L1         L2         L3") + (coherence ? "  coherence" : "") +
            "   accesses   use  location\n";
    for (std::size_t k = 0; k < result.sites.size() && k < result.options->top; ++k) {
        const SiteCounts& site = *result.sites[k].second;
        text += std::format("{:11}{:11}{:11}", site.misses[0], site.misses[1], site.misses[2]);
        if (coherence)
            text += std::format("{:11}", site.coherence);
        text += std::format("{:11} {:>6}  ", site.loads + site.stores, percentText(site.usedBytes, site.fills * result.geometry.lineBytes)) +
                locationText(result, result.sites[k].first) + "\n";
    }
    if (result.sharing.empty()) {
        text += "\nsharing: no memory line was written by more than one thread\n";
    } else {
        text += "\nsharing: " + std::to_string(result.sharing.size()) + (result.sharing.size() == 1 ? " line" : " lines") +
                " written by more than one thread, by transfers:\n";
        for (std::size_t k = 0; k < result.sharing.size() && k < result.options->top; ++k) {
            const SharedLine& line = *result.sharing[k];
            text += std::string(line.trueSharing ? "  true " : "  false") + " transfers " + std::to_string(line.transfers) + " at " +
                    hexText(line.address) + ":";
            for (const SharedLine::Writer& writer : line.writers)
                text += " thread " + std::to_string(writer.thread) + " bytes " + hexText(writer.mask) + " (" +
                        locationText(result, writer.code) + ");";
            text += line.untracked != 0 ? " " + std::to_string(line.untracked) + " stores by other threads\n" : "\n";
        }
    }
#ifndef _WIN32
    text += "\nLine numbers are not read on Linux: the ELF symbol tables name functions only.\n";
#endif
    for (const auto& [module, why] : result.unsymbolised)
        text += "no symbols for " + module + ": " + why + "\n";
    if (report.lostThreads + report.lostAccesses + report.windowEvictions + report.sharingUntracked != 0)
        text += "overflow: " + std::to_string(report.lostThreads) + " threads and " + std::to_string(report.lostAccesses) +
                " accesses not simulated; " +
                (result.options->reuse ? std::to_string(report.windowEvictions) + " lines left the reuse window; " : std::string()) +
                std::to_string(report.sharingUntracked) + " stores to lines the sharing table had no room for\n";
    return text;
}

int cacheRun(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto options = parseRunArgs(args);
    if (!options)
        return cacheFail(err, options.error());
    if (options->help) {
        sayHelp(out, cacheHelp());
        return 0;
    }
    RunResult result;
    result.options = &*options;
    if (options->geometry) {
        result.geometry = *options->geometry;
    } else {
        auto machine = machineGeometry();
        if (!machine)
            return cacheFail(err, machine.error());
        result.geometry = std::move(*machine);
    }
    auto directory = createTempDirectory("forge-cache");
    if (!directory)
        return cacheFail(err, directory.error());
    const Geometry& g = result.geometry;
    std::string geometryText = std::to_string(g.lineBytes);
    for (std::size_t level = 0; level < 3; ++level)
        geometryText += "," + std::to_string(g.bytes[level]) + "," + std::to_string(g.ways[level]);
    // The switches are set either way, so a value the caller's environment holds cannot decide.
    using Variable = std::pair<std::string, std::string>;
    const std::array<Variable, 4> environment{ Variable{ "FORGE_CACHE_OUT", pathToUtf8(directory->path) },
                                               Variable{ "FORGE_CACHE_GEOMETRY", geometryText },
                                               Variable{ "FORGE_CACHE_REUSE", options->reuse ? "1" : "0" },
                                               Variable{ "FORGE_CACHE_COHERENCE", options->coherence ? "1" : "0" } };
    say(err, "forge cache: running " + options->program + "\n");
    // The program's output goes to stderr, so stdout carries only the report.
    auto exited = runProcessInherited(options->program, options->arguments, environment, true);
    if (!exited)
        return cacheFail(err, exited.error());
    result.exitCode = *exited;

    std::vector<std::filesystem::path> files;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory->path, error))
        if (entry.path().extension() == ".json")
            files.push_back(entry.path());
    if (error)
        return cacheFail(err, "cannot read " + pathToUtf8(directory->path) + ": " + error.message());
    std::ranges::sort(files);
    for (const std::filesystem::path& file : files) {
        auto text = readFile(pathToUtf8(file));
        if (!text)
            return cacheFail(err, text.error());
        if (auto added = addReport(result.report, *text, pathToUtf8(file), result.geometry, *options); !added)
            return cacheFail(err, added.error());
    }
    if (result.report.processes.empty())
        return cacheFail(err, options->program + " wrote no report: it does not link the forge cache runtime (forge cache flags names "
                                                 "it and the flags to compile with)");
    for (const auto& [code, counts] : result.report.sites) {
        result.total.loads += counts.loads;
        result.total.stores += counts.stores;
        result.total.bytes += counts.bytes;
        for (std::size_t level = 0; level < 3; ++level)
            result.total.misses[level] += counts.misses[level];
        result.total.fills += counts.fills;
        result.total.usedBytes += counts.usedBytes;
        result.total.coherence += counts.coherence;
        for (std::size_t b = 0; b < reuseBuckets; ++b)
            result.total.reuse[b] += counts.reuse[b];
        if (code != CodeKey{})
            result.sites.emplace_back(code, &counts);
    }
    if (result.total.loads + result.total.stores == 0)
        return cacheFail(err, options->program + " ran no hooked load or store: compile it with the flags forge cache flags prints");
    if (result.exitCode != 0)
        say(err, "forge cache: " + options->program + " exited " + std::to_string(result.exitCode) + "\n");

    // Sites by misses summed over the levels (a last-level miss counts three times), then by
    // accesses; sharing lines by transfers. Ties fall back to the key, so the order is stable.
    std::ranges::sort(result.sites, [](const auto& a, const auto& b) {
        const std::uint64_t missesA = missTotal(*a.second), missesB = missTotal(*b.second);
        if (missesA != missesB)
            return missesA > missesB;
        if (a.second->loads + a.second->stores != b.second->loads + b.second->stores)
            return a.second->loads + a.second->stores > b.second->loads + b.second->stores;
        return a.first < b.first;
    });
    for (const SharedLine& line : result.report.sharing)
        result.sharing.push_back(&line);
    std::ranges::sort(result.sharing, [](const SharedLine* a, const SharedLine* b) {
        return std::tuple(b->transfers, a->process, a->address) < std::tuple(a->transfers, b->process, b->address);
    });
    std::set<CodeKey> wanted;
    for (std::size_t k = 0; k < result.sites.size() && k < options->top; ++k)
        wanted.insert(result.sites[k].first);
    for (std::size_t k = 0; k < result.sharing.size() && k < options->top; ++k)
        for (const SharedLine::Writer& writer : result.sharing[k]->writers)
            wanted.insert(writer.code);
    result.locations = locate(wanted, result.unsymbolised);
    if (!options->text) // the text report lists them itself
        for (const auto& [module, why] : result.unsymbolised)
            say(err, "forge cache: no symbols for " + module + ": " + why + "\n");
    say(out, options->text ? runText(result) : runJson(result));
    return 0;
}

// --- gaps ---

// What one function's IR shows: the memory operations a callback reports, and those no callback
// sees, by kind.
struct GapCounts {
    std::uint64_t hooked = 0;
    std::uint64_t intrinsic = 0; // calls to x86 intrinsics with a pointer operand: gathers, scatters, AVX masked loads and stores
    std::uint64_t assembly = 0;  // inline assembly with a memory operand or a memory clobber
    std::uint64_t bulk = 0;      // memcpy, memmove and memset no callback stands in for: C library calls by name
    std::uint64_t other = 0;     // loads, stores, atomics and masked intrinsics without a callback
    std::uint64_t unseen() const { return intrinsic + assembly + bulk + other; }
};

struct GapFunction {
    std::string key;  // its IR name and source position: a function compiled into many units counts once
    std::string name; // qualified, as `ns::Box::sum`
    std::string file; // relative to the root when under it; empty, with line 0, without debug information
    int line = 0;
    GapCounts counts;
};

// op without its tail-call marker when it is a call, invoke or callbr; empty for any other
// instruction. op: the instruction from its opcode on.
std::string_view callOf(std::string_view op)
{
    for (std::string_view prefix : { "tail ", "musttail ", "notail " })
        if (op.starts_with(prefix))
            op.remove_prefix(prefix.size());
    return op.starts_with("call ") || op.starts_with("invoke ") || op.starts_with("callbr ") ? op : std::string_view();
}

// The function a call names directly (`memcpy`), or empty for an indirect call or inline assembly.
// call: callOf's answer. A direct callee is the first global the instruction names, and a '('
// follows it; an indirect call's first global, if any, is an argument.
std::string_view calleeOf(std::string_view call)
{
    const std::size_t at = call.find('@');
    if (at == std::string_view::npos)
        return {};
    auto [name, called] = irGlobalName(call, at);
    return called ? name : std::string_view();
}

// Whether call (callOf's answer) runs inline assembly that may access memory: it has assembly text,
// and an indirect (memory) operand or a memory clobber among its constraints. An empty asm with a
// memory clobber is a compiler barrier and accesses nothing.
bool asmAccessesMemory(std::string_view call)
{
    // `call <type> asm`, keywords such as `sideeffect`, then `"<text>", "<constraints>"(...)`; LLVM
    // writes a quote inside either string as \22.
    const std::size_t keyword = call.find(" asm "), text = call.find('"');
    if (keyword == std::string_view::npos || text == std::string_view::npos || keyword > text)
        return false;
    const std::size_t textEnd = call.find('"', text + 1);
    const std::size_t open = textEnd == std::string_view::npos ? textEnd : call.find('"', textEnd + 1);
    const std::size_t close = open == std::string_view::npos ? open : call.find('"', open + 1);
    if (close == std::string_view::npos)
        return false;
    const std::string_view constraints = call.substr(open + 1, close - open - 1);
    return textEnd > text + 1 &&
           (constraints.find('*') != std::string_view::npos || constraints.find("~{memory}") != std::string_view::npos);
}

// What an instruction calls, as the instrumentation left it.
enum class Call {
    none,      // it is not a call
    other,     // a call to anything else
    callback,  // `__forge_cache_load<n>` and the like: reports the access after it
    replaced,  // a callback in place of a memcpy, memmove or memset, or of an array cookie's load
    cookie,    // `__asan_poison_cxx_array_cookie`: reports the array cookie's store just before it
    bulk,      // a memcpy, memmove or memset no callback stands in for
    masked,    // a generic masked, gather, scatter, expanding, compressing or vector-predicated access
    intrinsic, // an x86 intrinsic with a pointer operand
};

// op: the instruction from its opcode on.
Call classifyCall(std::string_view op)
{
    const std::string_view call = callOf(op);
    if (call.empty())
        return Call::none;
    const std::string_view name = calleeOf(call);
    if (name.starts_with("__forge_cache_load") || name.starts_with("__forge_cache_store"))
        return Call::callback;
    if (name == "__forge_cache_memcpy" || name == "__forge_cache_memmove" || name == "__forge_cache_memset" ||
        name == "__asan_load_cxx_array_cookie")
        return Call::replaced;
    if (name == "__asan_poison_cxx_array_cookie")
        return Call::cookie;
    // Copies and fills the instrumentation left: calls to the C library by name, and the intrinsics
    // in a function it skips or in a form it does not replace (element-wise atomic,
    // memset.pattern).
    for (std::string_view prefix : { "llvm.memcpy", "llvm.memmove", "llvm.memset", "llvm.experimental.memset" })
        if (name.starts_with(prefix))
            return Call::bulk;
    if (name == "memcpy" || name == "memmove" || name == "memset")
        return Call::bulk;
    for (std::string_view prefix : { "llvm.masked.", "llvm.vp.load", "llvm.vp.store", "llvm.vp.gather", "llvm.vp.scatter",
                                     "llvm.experimental.vp.strided." })
        if (name.starts_with(prefix))
            return Call::masked;
    // x86's own intrinsics, which the instrumentation does not know: one with a pointer operand
    // reads or writes memory there (gathers, scatters, AVX masked loads and stores, `lddqu`) or
    // acts on its line (`clflush`).
    if (name.starts_with("llvm.x86.")) {
        const std::string_view arguments = call.substr(call.find('(', call.find('@')));
        if (arguments.starts_with("(ptr ") || arguments.find(", ptr ") != std::string_view::npos)
            return Call::intrinsic;
    }
    return Call::other;
}

// The function a define line begins: its names and, from its debug information when it has some,
// where its source is.
std::expected<GapFunction, std::string> describeFunction(std::string_view define, const std::vector<std::string_view>& records,
                                                         std::string_view root, const std::string& unitFile)
{
    GapFunction function;
    const std::size_t at = define.find('@');
    const std::string irName(at == std::string_view::npos ? std::string_view() : irGlobalName(define, at).first);
    const long id = definitionSubprogram(define);
    if (id >= 0) {
        auto subprogram = metadataRecord(records, id);
        if (!subprogram || !subprogram->starts_with("!DISubprogram("))
            return std::unexpected("@" + irName + ": !dbg !" + std::to_string(id) + " is not a DISubprogram");
        auto file = scopeFile(records, id);
        auto line = metadataInteger(*subprogram, "line");
        if (!file || !line)
            return std::unexpected("@" + irName + ": " + (!file ? file.error() : line.error()));
        function.name = subprogramName(*subprogram, records);
        function.line = *line;
        const std::string full = pathToUtf8(pathFromUtf8(*file).lexically_normal());
        function.file = slashes(compilePathUnderRoot(full, root).value_or(full));
    }
    if (function.name.empty())
        function.name = irName;
    // Without a file, the unit tells the function apart: an internal one of the same name in
    // another unit is another function.
    function.key = irName + "\n" + (function.file.empty() ? unitFile : function.file) + ":" + std::to_string(function.line);
    return function;
}

// The functions an IR unit defines and what the callbacks see in each. A load, store, atomic or
// generic masked access is hooked when a callback was called since the function's previous memory
// operation or call: the instrumentation puts each callback just before the access it reports (a
// masked access's, one per lane, in blocks of their own just before it), and no later pass moves
// instructions.
std::expected<std::vector<GapFunction>, std::string> scanGaps(std::string_view ir, std::string_view root, const std::string& unitFile)
{
    auto records = readMetadataRecords(ir);
    if (!records)
        return std::unexpected(records.error());
    std::vector<GapFunction> functions;
    bool inside = false;
    bool pending = false;    // a callback since the previous memory operation or call
    bool otherStore = false; // the previous instruction is a store counted as other
    for (std::string_view raw : splitLines(ir)) {
        const std::string_view line = trim(raw);
        if (!inside) {
            if (line.starts_with("define ")) {
                auto function = describeFunction(line, *records, root, unitFile);
                if (!function)
                    return std::unexpected(unitFile + ": " + function.error());
                functions.push_back(std::move(*function));
                inside = true;
                pending = otherStore = false;
            }
            continue;
        }
        if (line == "}") {
            inside = false;
            continue;
        }
        if (line.empty() || line.starts_with(';') || line.starts_with("#dbg_"))
            continue;
        GapCounts& counts = functions.back().counts;
        std::string_view op = line;
        if (op.starts_with('%'))
            if (const std::size_t equals = op.find(" = "); equals != std::string_view::npos)
                op.remove_prefix(equals + 3);
        const bool afterOtherStore = std::exchange(otherStore, false);
        auto access = [&](bool store) {
            if (std::exchange(pending, false)) {
                ++counts.hooked;
            } else {
                ++counts.other;
                otherStore = store;
            }
        };
        if (op.starts_with("load ")) {
            // The instrumentation's own read of where shadow memory is (Windows), which the backend
            // deletes as unused.
            if (op.find("@__asan_shadow_memory_dynamic_address") == std::string_view::npos)
                access(false);
            continue;
        }
        if (op.starts_with("store ") || op.starts_with("atomicrmw ") || op.starts_with("cmpxchg ")) {
            access(op.starts_with("store "));
            continue;
        }
        const Call call = classifyCall(op);
        if (call == Call::none || call == Call::callback) {
            pending = pending || call == Call::callback;
            continue;
        }
        if (call == Call::masked) {
            access(false);
            continue;
        }
        pending = false;
        if (call == Call::replaced) {
            ++counts.hooked;
        } else if (call == Call::cookie) {
            // The cookie's store, which the instrumentation left unchecked for this call to report.
            counts.other -= afterOtherStore ? 1 : 0;
            ++counts.hooked;
        } else if (call == Call::bulk) {
            ++counts.bulk;
        } else if (call == Call::intrinsic) {
            ++counts.intrinsic;
        } else if (asmAccessesMemory(callOf(op))) {
            ++counts.assembly;
        }
    }
    return functions;
}

struct GapsOptions {
    CompileTargets targets;
    std::size_t jobs = 0; // 0: one per hardware thread
    std::size_t top = 20;
    bool text = false;
    bool help = false;
};

std::expected<GapsOptions, std::string> parseGapsArgs(std::span<const std::string_view> args)
{
    GapsOptions options;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--help" || arg == "-h") {
            options.help = true;
            return options;
        }
        if (auto jobs = parseJobsOption(args, i)) {
            if (!*jobs)
                return std::unexpected(jobs->error());
            options.jobs = **jobs;
        } else if (auto top = parseTop(args, i)) {
            if (!*top)
                return std::unexpected(top->error());
            options.top = **top;
        } else if (arg == "--text") {
            options.text = true;
        } else if (arg == "--changed") {
            options.targets.changed = true;
        } else if (arg == "--all") {
            options.targets.all = true;
        } else if (arg == "--base") {
            if (options.targets.base || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--base requires exactly one local revision");
            options.targets.base = args[++i];
        } else if (auto compileCommands = parseCompileCommandsFlag(args, i, options.targets.compileCommands); !compileCommands) {
            return std::unexpected(compileCommands.error());
        } else if (*compileCommands) {
            continue;
        } else if (arg.starts_with('-')) {
            return std::unexpected("unknown option " + std::string(arg));
        } else {
            options.targets.paths.emplace_back(arg);
        }
    }
    if (options.targets.conflicting())
        return std::unexpected("give --changed, --base, --all, or file paths, not a mix");
    return options;
}

std::string gapsJson(std::size_t units, const std::vector<GapFunction>& functions, const GapCounts& total, std::size_t top)
{
    JsonWriter json;
    json.beginObject().key("units").integer(units).key("functions").integer(functions.size()).key("hooked").integer(total.hooked);
    json.key("unseen")
        .beginObject()
        .key("intrinsic")
        .integer(total.intrinsic)
        .key("asm")
        .integer(total.assembly)
        .key("bulk")
        .integer(total.bulk)
        .key("other")
        .integer(total.other)
        .endObject();
    json.key("top").beginArray();
    for (std::size_t k = 0; k < functions.size() && k < top; ++k) {
        const GapFunction& function = functions[k];
        json.beginObject().key("function").string(function.name).key("file").string(function.file).key("line").integer(function.line);
        json.key("hooked").integer(function.counts.hooked).key("intrinsic").integer(function.counts.intrinsic);
        json.key("asm").integer(function.counts.assembly).key("bulk").integer(function.counts.bulk).key("other").integer(function.counts.other);
        json.endObject();
    }
    json.endArray().endObject();
    return json.text() + "\n";
}

std::string gapsText(std::size_t units, const std::vector<GapFunction>& functions, const GapCounts& total, std::size_t top)
{
    std::string text = "forge cache gaps: " + std::to_string(units) + (units == 1 ? " unit, " : " units, ") +
                       std::to_string(functions.size()) + " functions; the callbacks see " + std::to_string(total.hooked) + " of " +
                       std::to_string(total.hooked + total.unseen()) + " memory operations\n";
    text += "unseen: " + std::to_string(total.intrinsic) + " intrinsic, " + std::to_string(total.assembly) + " asm, " +
            std::to_string(total.bulk) + " bulk, " + std::to_string(total.other) +
            " other\n\n  unseen  intrinsic     asm    bulk   other  hooked  function\n";
    for (std::size_t k = 0; k < functions.size() && k < top; ++k) {
        const GapCounts& c = functions[k].counts;
        char row[80];
        std::snprintf(row, sizeof row, "%8llu%11llu%8llu%8llu%8llu%8llu  ", static_cast<unsigned long long>(c.unseen()),
                      static_cast<unsigned long long>(c.intrinsic), static_cast<unsigned long long>(c.assembly),
                      static_cast<unsigned long long>(c.bulk), static_cast<unsigned long long>(c.other),
                      static_cast<unsigned long long>(c.hooked));
        const GapFunction& function = functions[k];
        text += row + function.name + (function.file.empty() ? "" : " (" + function.file + ":" + std::to_string(function.line) + ")") + "\n";
    }
    return text;
}

int cacheGaps(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto options = parseGapsArgs(args);
    if (!options)
        return cacheFail(err, options.error());
    if (options->help) {
        sayHelp(out, cacheHelp());
        return 0;
    }
    auto position = compileTargetPosition(options->targets);
    if (!position)
        return cacheFail(err, position.error());
    const std::string& root = position->root;
    auto database = readDatabaseUnits(root, options->targets.compileCommands);
    if (!database)
        return cacheFail(err, database.error());
    auto selected = selectCompileUnits(*database, *position, options->targets, "forge cache gaps", err);
    if (!selected)
        return cacheFail(err, selected.error());
    if (selected->empty())
        say(err, "forge cache gaps: no matching translation units\n");

    PinnedClangs pinned;
    std::vector<std::string> drivers(selected->size());
    for (std::size_t i = 0; i < selected->size(); ++i) {
        auto clang = pinned.find((*selected)[i]->command);
        if (!clang)
            return cacheFail(err, clang.error());
        drivers[i] = std::move(*clang);
    }
    auto directory = createTempDirectory("forge-cache-gaps");
    if (!directory)
        return cacheFail(err, directory.error());
    const std::vector<std::string> extra(callbackFlags.begin(), callbackFlags.end());
    std::vector<std::expected<std::vector<GapFunction>, std::string>> results(selected->size());
    std::mutex progressLock;
    std::size_t finished = 0;
    const std::size_t jobs = options->jobs != 0 ? options->jobs : std::max(1u, std::thread::hardware_concurrency());
    forEachIndex(selected->size(), static_cast<unsigned>(std::min<std::size_t>(jobs, 1024)), [&](std::size_t i) {
        const DatabaseUnit& unit = *(*selected)[i];
        const std::string irPath = pathToUtf8(directory->path / ("unit" + std::to_string(i) + ".ll"));
        auto scanned = [&]() -> std::expected<std::vector<GapFunction>, std::string> {
            auto arguments = unitCompileArguments(unit.command, UnitOutput::textIr, UnitFlags::analysis, extra, irPath);
            if (!arguments)
                return std::unexpected(unit.file + ": " + arguments.error());
            if (auto jobs = checkClangJobs(drivers[i], *arguments, unit.command, UnitOutput::textIr, std::array<std::string_view, 1>{ irPath }); !jobs)
                return std::unexpected(unit.file + ": " + jobs.error());
            if (auto compiled = runClang(drivers[i], *arguments, unit.command); !compiled)
                return std::unexpected(compiled.error());
            auto ir = readFile(irPath);
            if (!ir)
                return std::unexpected(ir.error());
            std::error_code ignored;
            std::filesystem::remove(pathFromUtf8(irPath), ignored);
            return scanGaps(*ir, root, unit.file);
        }();
        results[i] = std::move(scanned);
        std::lock_guard lock(progressLock);
        say(err, "forge cache gaps: [" + std::to_string(++finished) + "/" + std::to_string(selected->size()) + "] " + unit.file + "\n");
    });

    // In unit order, so the first unit that compiles a function owns it whatever the scheduling.
    std::vector<GapFunction> functions;
    std::unordered_set<std::string> seen;
    GapCounts total;
    for (auto& result : results) {
        if (!result)
            return cacheFail(err, result.error());
        for (GapFunction& function : *result) {
            if (!seen.insert(function.key).second)
                continue;
            total.hooked += function.counts.hooked;
            total.intrinsic += function.counts.intrinsic;
            total.assembly += function.counts.assembly;
            total.bulk += function.counts.bulk;
            total.other += function.counts.other;
            functions.push_back(std::move(function));
        }
    }
    std::ranges::sort(functions, [](const GapFunction& a, const GapFunction& b) {
        if (a.counts.unseen() != b.counts.unseen())
            return a.counts.unseen() > b.counts.unseen();
        return std::tie(a.file, a.line, a.name) < std::tie(b.file, b.line, b.name);
    });
    say(out, options->text ? gapsText(selected->size(), functions, total, options->top)
                           : gapsJson(selected->size(), functions, total, options->top));
    return 0;
}

} // namespace

int cacheCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (!args.empty() && (args[0] == "--help" || args[0] == "-h")) {
        sayHelp(out, cacheHelp());
        return 0;
    }
    if (args.empty())
        return cacheFail(err, "give flags, run or gaps (forge cache --help)");
    if (args[0] == "flags")
        return cacheFlags(args.subspan(1), out, err);
    if (args[0] == "run")
        return cacheRun(args.subspan(1), out, err);
    if (args[0] == "gaps")
        return cacheGaps(args.subspan(1), out, err);
    return cacheFail(err, "unknown subcommand " + std::string(args[0]) + "; give flags, run or gaps");
}
