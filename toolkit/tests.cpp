// forge's tests: every case runs, and the process exits 1 if any check failed.
#include "forge.h"
#include "version.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <psapi.h> // K32GetProcessMemoryInfo: resolves from kernel32.dll, no extra library to link

#include <cstring> // memcpy: the guarded buffer below
#include <fcntl.h>
#include <io.h>
#else
#include <dirent.h>
#include <sys/mman.h> // mmap/mprotect: the guarded buffer below
#include <sys/resource.h> // getrusage
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits> // PATH_MAX
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
int psNativeTests(Sink err);
int seekNativeTests(Sink err);
#define FORGE_TEST_NOINLINE __declspec(noinline)
#else
#define FORGE_TEST_NOINLINE __attribute__((noinline))
#endif

static volatile std::uint64_t forgeCpuBusySink = 0;

FORGE_TEST_NOINLINE std::uint64_t forgeCpuTestHotspot(int durationMs)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(durationMs);
    std::uint64_t acc = 1;
    while (std::chrono::steady_clock::now() < deadline) {
        for (int i = 0; i < 4096; ++i) {
            acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
            forgeCpuBusySink = acc;
        }
    }
    return acc;
}

FORGE_TEST_NOINLINE std::uint64_t forgeCpuTestCaller(int durationMs)
{
    const std::uint64_t value = forgeCpuTestHotspot(durationMs);
    forgeCpuBusySink = value ^ 0x55AA55AAULL;
    return value;
}

#ifdef _WIN32
// A TLS callback: the loader runs it at process start, before main, on the initial thread inside
// `LdrInitializeThunk`, the bottom frame of the process's start. For the `loader-spin` child it
// spins 200 ms there, so that samples of the process's start are many, not one by chance. It reads
// the command line, not main's arguments: main has not run yet.
void NTAPI forgeCpuTestTlsCallback(PVOID, DWORD reason, PVOID)
{
    if (reason == DLL_PROCESS_ATTACH && std::wcsstr(GetCommandLineW(), L"loader-spin"))
        forgeCpuBusySink = forgeCpuTestHotspot(200);
}

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:forgeCpuTestTlsCallbackEntry")
#pragma section(".CRT$XLF", read)
extern "C" __declspec(allocate(".CRT$XLF")) const PIMAGE_TLS_CALLBACK forgeCpuTestTlsCallbackEntry =
    forgeCpuTestTlsCallback;
#endif

// Fixed CPU work: rounds blocks of 4096 dependent multiply-adds. Appends to stallsUs every gap over
// 20 us between consecutive rounds (a round takes about 1 us), that is each time the thread was
// stopped: by a sampler holding it, or by the scheduler.
FORGE_TEST_NOINLINE std::uint64_t forgeCpuTestWork(std::uint64_t rounds, std::vector<double>& stallsUs)
{
    std::uint64_t acc = 1;
    auto last = std::chrono::steady_clock::now();
    for (std::uint64_t round = 0; round < rounds; ++round) {
        for (int i = 0; i < 4096; ++i) acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
        forgeCpuBusySink = acc;
        const auto now = std::chrono::steady_clock::now();
        const double gapUs = std::chrono::duration<double, std::micro>(now - last).count();
        if (gapUs > 20) stallsUs.push_back(gapUs);
        last = now;
    }
    return acc;
}

// Recurses depth frames, then runs forgeCpuTestWork(rounds, stallsUs). The volatile local is read
// after the call, so the compiler cannot turn the recursion into a loop.
FORGE_TEST_NOINLINE std::uint64_t forgeCpuTestRecurse(int depth, std::uint64_t rounds, std::vector<double>& stallsUs)
{
    if (depth == 0) return forgeCpuTestWork(rounds, stallsUs);
    volatile int frame = depth;
    const std::uint64_t value = forgeCpuTestRecurse(depth - 1, rounds, stallsUs);
    return value + static_cast<std::uint64_t>(frame);
}

namespace {
int checks = 0;
int failures = 0;

// Records one expectation. ok: whether it held. expression, file, line: where it is written.
void check(bool ok, const char* expression, const char* file, int line)
{
    ++checks;
    if (ok)
        return;
    ++failures;
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expression);
}

#define CHECK(expression) check(static_cast<bool>(expression), #expression, __FILE__, __LINE__)

// Appends written text to the std::string passed as context.
void writeString(void* context, std::string_view text)
{
    static_cast<std::string*>(context)->append(text);
}

// One run of forge: its exit code and everything it wrote.
struct Result {
    int code = 0;
    std::string out;
    std::string err;
};

// Runs forge in-process and captures its output. args: the arguments after the program name.
Result runForge(std::vector<std::string_view> args)
{
    Result result;
    result.code = run(args, Sink{ &result.out, writeString }, Sink{ &result.err, writeString });
    return result;
}

void helpPrintsUsageToStdoutAndSucceeds()
{
    Result r = runForge({ "--help" });
    CHECK(r.code == 0);
    CHECK(r.out.starts_with("usage: forge"));
    CHECK(r.err.empty());
    CHECK(r.out.find('\x1b') == std::string::npos);
    CHECK(runForge({ "help" }).out == r.out);
    CHECK(runForge({ "help" }).code == 0);
#ifdef _WIN32
    CHECK(r.out.find("memory") != std::string::npos);
#endif
}

void helpStylingChangesOnlyPresentation()
{
    for (const auto& args : std::vector<std::vector<std::string_view>>{ { "help" }, { "format", "--help" }, { "spell", "--help" }, { "inspect", "--help" }, { "seek", "--help" }, { "retro", "--help" }, { "tidy", "--help" }, { "opt", "--help" }, { "layout", "--help" }, { "bloat", "--help" }, { "buildtime", "--help" }, { "odr", "--help" }, { "traits", "--help" }, { "traps", "--help" }, { "locks", "--help" }, { "eval", "--help" }, { "shrink", "--help" }, { "shake", "--help" }
#ifdef _WIN32
                                                                        ,
                                                                        { "memory", "--help" }
#endif
         }) {
        Result plain = runForge(args);
        std::string styled, error;
        CHECK(run(args, Sink{ &styled, writeString, true }, Sink{ &error, writeString }) == plain.code);
        CHECK(error == plain.err);
        CHECK(styled.find("\x1b[1;36m") != std::string::npos);
        if (args[0] == "help")
            CHECK(styled.find("\x1b[2m(Windows)\x1b[0m\n") != std::string::npos);
        for (std::string_view escape : { "\x1b[1;36m", "\x1b[1;32m", "\x1b[2m", "\x1b[0m" }) {
            for (auto at = styled.find(escape); at != std::string::npos; at = styled.find(escape))
                styled.erase(at, escape.size());
        }
        CHECK(styled == plain.out);
    }
    // A colon inside a path or URL does not make a heading: only "label: " or "label:" at a line's
    // end does, and a label holds no comma or full stop.
    for (std::string_view text : { "on PATH, in C:\\Program Files\\LLVM\\bin or at https://example.invalid\n",
                                   "Use --group, --ctx, or both. Input: JSONL\n", "with libclang 23.1.1 for footguns:\n" }) {
        std::string prose;
        sayHelp(Sink{ &prose, writeString, true }, text);
        CHECK(prose == text);
    }
}

void versionReportsEmbeddedBuildWithoutHelpStyling()
{
    Result result = runForge({ "--version" });
    CHECK(result.code == 0);
    CHECK(result.out == "forge " + std::string(forgeVersion) + "\n");
    CHECK(result.err.empty());
    CHECK(!forgeVersion.empty());
    CHECK(result.out.find('\x1b') == std::string::npos);
    std::string styled, error;
    CHECK(run(std::vector<std::string_view>{ "--version" }, Sink{ &styled, writeString, true },
              Sink{ &error, writeString }) == 0);
    CHECK(styled == result.out);
    CHECK(error.empty());
    Result invalid = runForge({ "--version", "extra" });
    CHECK(invalid.code == 1);
    CHECK(invalid.out.empty());
    CHECK(invalid.err == "forge --version: no arguments expected\n");
}

void noArgumentsPrintsUsageToStderrAndFails()
{
    Result r = runForge({});
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err.starts_with("usage: forge"));
}

void unknownCommandIsNamedAndFails()
{
    Result r = runForge({ "frobnicate" });
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err.starts_with("forge: unknown command 'frobnicate'"));
}

void hardwareReportsTopologyOrUnsupportedPlatform()
{
    Result help = runForge({ "hardware", "--help" });
    CHECK(help.code == 0);
    CHECK(help.err.empty());
    CHECK(help.out.starts_with("usage: forge hardware"));
    CHECK(help.out.find("--all") != std::string::npos);

    Result invalid = runForge({ "hardware", "extra" });
    CHECK(invalid.code == 2);
    CHECK(invalid.out.empty());
    CHECK(invalid.err == "forge hardware: unknown option or section 'extra'\n");

    Result report = runForge({ "hardware" });
#ifdef _WIN32
    CHECK(report.code == 0);
    CHECK(report.err.empty());
    auto doc = parseJson(report.out);
    CHECK(doc.has_value() && doc->isObject());
    // Legacy top-level keys remain intact on bare `forge hardware`
    CHECK(doc->get("cpu") && doc->get("cpu")->get("usableInstructions") && doc->get("cpu")->get("clocks"));
    CHECK(doc->get("physicalCores") && doc->get("logicalProcessors"));
    CHECK(doc->get("groups") && doc->get("packages") && doc->get("cores"));
    CHECK(doc->get("numaNodes") && doc->get("caches"));
    CHECK(doc->get("memory") && doc->get("memory")->get("totalPhysicalBytes") && doc->get("memory")->get("dimms"));
    CHECK(doc->get("dxgi") && doc->get("dxgi")->get("status") && doc->get("cuda") && doc->get("cuda")->get("status"));
    // Fast new sections present; slow thermals excluded from default
    CHECK(doc->get("system") && doc->get("system")->get("firmwareType"));
    CHECK(doc->get("displays") && doc->get("displays")->get("displays"));
    CHECK(doc->get("storage") && doc->get("storage")->get("disks") && doc->get("storage")->get("volumes"));
    CHECK(doc->get("network") && doc->get("network")->get("adapters"));
    CHECK(doc->get("pci") && doc->get("pci")->get("devices"));
    CHECK(doc->get("usb") && doc->get("usb")->get("devices"));
    CHECK(doc->get("power") && doc->get("power")->get("batteries"));
    CHECK(doc->get("problems") && doc->get("problems")->get("totalPresentDevices"));
    CHECK(!doc->get("thermals"));

    // Real-hardware invariants on the host machine
    if (auto* storage = doc->get("storage")) {
        auto* disks = storage->get("disks");
        auto* vols = storage->get("volumes");
        CHECK(disks && disks->isArray() && !disks->arrVal.empty());
        CHECK(vols && vols->isArray() && !vols->arrVal.empty());
        if (!disks->arrVal.empty()) {
            const auto& d0 = disks->arrVal[0];
            CHECK(d0.get("sizeBytes") && d0.get("sizeBytes")->intOr(0) > 0);
            CHECK(d0.get("busType") && !d0.get("busType")->strOr().empty());
        }
    }
    if (auto* pci = doc->get("pci"); pci && pci->get("devices") && !pci->get("devices")->arrVal.empty()) {
        bool anyClass = false, anyVendor = false;
        for (const auto& d : pci->get("devices")->arrVal) {
            if (d.get("class") && !d.get("class")->strOr().empty()) anyClass = true;
            if (d.get("vendorId") && d.get("vendorId")->strOr().starts_with("0x")) anyVendor = true;
        }
        CHECK(anyClass && anyVendor);
    }
    if (auto* problems = doc->get("problems"))
        CHECK(problems->get("totalPresentDevices")->intOr(0) > 0);

    // Selective section isolation: `forge hardware storage` emits only `storage`
    Result onlyStorage = runForge({ "hardware", "storage" });
    CHECK(onlyStorage.code == 0 && onlyStorage.err.empty());
    auto sdoc = parseJson(onlyStorage.out);
    CHECK(sdoc.has_value() && sdoc->objKeys.size() == 1 && sdoc->get("storage") != nullptr);

    // Explicit `thermals` section and `--all`
    Result therm = runForge({ "hardware", "thermals" });
    CHECK(therm.code == 0 && therm.err.empty());
    auto tdoc = parseJson(therm.out);
    CHECK(tdoc.has_value() && tdoc->objKeys.size() == 1 && tdoc->get("thermals") && tdoc->get("thermals")->get("zones"));

    Result allRep = runForge({ "hardware", "--all" });
    CHECK(allRep.code == 0 && allRep.err.empty());
    auto adoc = parseJson(allRep.out);
    CHECK(adoc.has_value() && adoc->get("cpu") && adoc->get("storage") && adoc->get("thermals"));
#else
    CHECK(report.code == 1);
    CHECK(report.out.empty());
    CHECK(report.err == "forge hardware: only Windows is supported\n");
#endif
}

void hardwarePureParsersAndCli()
{
    // CLI parsing
    {
        auto def = parseHardwareArgs({});
        CHECK(def.has_value() && !def->help && !def->explicitSections);
        CHECK(def->sections == HARDWARE_SECTION_FAST_DEFAULT);
        CHECK((def->sections & HARDWARE_SECTION_THERMALS) == 0);
        CHECK((def->sections & HARDWARE_SECTION_STORAGE) != 0);

        std::vector<std::string_view> allArgs{ "--all" };
        auto all = parseHardwareArgs(allArgs);
        CHECK(all.has_value() && !all->help && all->sections == HARDWARE_SECTION_ALL);
        CHECK((all->sections & HARDWARE_SECTION_THERMALS) != 0);

        std::vector<std::string_view> subArgs{ "storage", "pci", "storage" };
        auto sub = parseHardwareArgs(subArgs);
        CHECK(sub.has_value() && sub->explicitSections);
        CHECK(sub->sections == (HARDWARE_SECTION_STORAGE | HARDWARE_SECTION_PCI));

        std::vector<std::string_view> mixedAll{ "cpu", "--all" };
        auto ma = parseHardwareArgs(mixedAll);
        CHECK(ma.has_value() && ma->sections == HARDWARE_SECTION_ALL);

        std::vector<std::string_view> helpArgs{ "-h" };
        auto h = parseHardwareArgs(helpArgs);
        CHECK(h.has_value() && h->help);

        std::vector<std::string_view> badArgs{ "cpu", "bogus" };
        auto bad = parseHardwareArgs(badArgs);
        CHECK(!bad.has_value() && bad.error().find("bogus") != std::string::npos);
    }

    // Helper to append little-endian values into a byte vector
    auto put16 = [](std::vector<std::uint8_t>& b, std::uint16_t v) {
        b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        b.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    };
    auto put32 = [](std::vector<std::uint8_t>& b, std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            b.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
    };
    auto addStrs = [](std::vector<std::uint8_t>& b, std::initializer_list<std::string_view> strs) {
        if (strs.size() == 0) {
            b.push_back(0);
            b.push_back(0);
            return;
        }
        for (std::string_view s : strs) {
            b.insert(b.end(), s.begin(), s.end());
            b.push_back(0);
        }
        b.push_back(0);
    };

    // SMBIOS binary table parser
    {
        std::vector<std::uint8_t> table;
        // Type 0: BIOS (len 0x12)
        {
            std::vector<std::uint8_t> rec(0x12, 0);
            rec[0] = 0;
            rec[1] = 0x12;
            rec[4] = 1;
            rec[5] = 2;
            rec[8] = 3;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "Acme BIOS ", "1.2.3", "07/21/2025" });
        }
        // Type 1: System (len 0x1B)
        {
            std::vector<std::uint8_t> rec(0x1B, 0);
            rec[0] = 1;
            rec[1] = 0x1B;
            rec[4] = 1;
            rec[5] = 2;
            rec[6] = 3;
            rec[0x19] = 4;
            rec[0x1A] = 5;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "Acme Corp", "Workstation X", "RevA", "SKU-99", "Pro" });
        }
        // Type 2: Baseboard (len 0x08)
        {
            std::vector<std::uint8_t> rec(0x08, 0);
            rec[0] = 2;
            rec[1] = 0x08;
            rec[4] = 1;
            rec[5] = 2;
            rec[6] = 3;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "BoardMfg", "B550-Pro", "2.0" });
        }
        // Type 3: Chassis (len 0x09, type = 0x89 -> lock bit masked -> 9 = laptop)
        {
            std::vector<std::uint8_t> rec(0x09, 0);
            rec[0] = 3;
            rec[1] = 0x09;
            rec[4] = 1;
            rec[5] = 0x89;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "ChassisCo" });
        }
        // Type 4: Processor (len 0x1A)
        {
            std::vector<std::uint8_t> rec(0x1A, 0);
            rec[0] = 4;
            rec[1] = 0x1A;
            rec[4] = 1;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "AM5  " });
        }
        // Type 16: System Memory Array with 64-bit extended capacity (0x80000000 -> offset 0x0F)
        {
            std::vector<std::uint8_t> rec(0x17, 0);
            rec[0] = 16;
            rec[1] = 0x17;
            rec[5] = 3;
            rec[6] = 5; // single_bit_ecc
            std::uint32_t extMarker = 0x80000000u;
            std::memcpy(rec.data() + 7, &extMarker, 4);
            std::uint16_t slots = 4;
            std::memcpy(rec.data() + 13, &slots, 2);
            std::uint64_t cap = 256ull * 1024ull * 1024ull * 1024ull;
            std::memcpy(rec.data() + 15, &cap, 8);
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, {});
        }
        // Trailing Type 16 (non-system memory use=5, e.g. Flash) must NOT overwrite system RAM
        // array
        {
            std::vector<std::uint8_t> rec(0x0F, 0);
            rec[0] = 16;
            rec[1] = 0x0F;
            rec[5] = 5;
            rec[6] = 3;
            rec[13] = 99;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, {});
        }
        // Type 17 DIMM 0: 4096 MiB LPDDR4 Row of Chips, trailing spaces in part number
        {
            std::vector<std::uint8_t> rec(0x22, 0);
            rec[0] = 17;
            rec[1] = 0x22;
            std::uint16_t sz = 4096;
            std::memcpy(rec.data() + 0x0C, &sz, 2);
            rec[0x0E] = 11;
            rec[0x10] = 1;
            rec[0x11] = 2;
            rec[0x12] = 30;
            std::uint16_t spd = 4267;
            std::memcpy(rec.data() + 0x15, &spd, 2);
            rec[0x17] = 3;
            rec[0x1A] = 4;
            std::uint16_t cspd = 3733;
            std::memcpy(rec.data() + 0x20, &cspd, 2);
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "ChannelA-DIMM0", "BANK 0", "Samsung", "K4U6E3S4AA-MGCL     " });
        }
        // Type 17 DIMM 1: 64 GiB extended size (0x7FFF -> offset 0x1C), DDR5, empty bank
        {
            std::vector<std::uint8_t> rec(0x22, 0);
            rec[0] = 17;
            rec[1] = 0x22;
            std::uint16_t sz = 0x7FFFu;
            std::memcpy(rec.data() + 0x0C, &sz, 2);
            std::uint32_t extMib = 65536;
            std::memcpy(rec.data() + 0x1C, &extMib, 4);
            rec[0x0E] = 9;
            rec[0x10] = 1;
            rec[0x12] = 34;
            std::uint16_t spd = 6400;
            std::memcpy(rec.data() + 0x15, &spd, 2);
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "DIMM_B1" });
        }
        // Type 17 DIMM 2: empty slot (size == 0)
        {
            std::vector<std::uint8_t> rec(0x15, 0);
            rec[0] = 17;
            rec[1] = 0x15;
            rec[0x0E] = 13;
            rec[0x10] = 1;
            table.insert(table.end(), rec.begin(), rec.end());
            addStrs(table, { "DIMM_B2" });
        }
        // Type 127: End of table + trailing junk byte that must be ignored
        {
            std::vector<std::uint8_t> rec = { 127, 4, 0, 0, 0, 0, 99 };
            table.insert(table.end(), rec.begin(), rec.end());
        }

        std::vector<std::uint8_t> raw = { 0, 3, 3, 0 };
        put32(raw, static_cast<std::uint32_t>(table.size()));
        raw.insert(raw.end(), table.begin(), table.end());

        auto parsed = parseSmbiosTable(raw);
        CHECK(parsed.has_value());
        CHECK(parsed->version == "3.3");
        CHECK(parsed->bios.vendor == "Acme BIOS" && parsed->bios.version == "1.2.3" && parsed->bios.releaseDate == "07/21/2025");
        CHECK(parsed->manufacturer == "Acme Corp" && parsed->product == "Workstation X" && parsed->sku == "SKU-99" && parsed->family == "Pro");
        CHECK(parsed->board.manufacturer == "BoardMfg" && parsed->board.product == "B550-Pro");
        CHECK(parsed->chassis.manufacturer == "ChassisCo" && parsed->chassis.type == "laptop");
        CHECK(parsed->processorSocket == "AM5");
        CHECK(parsed->memoryArray.present && parsed->memoryArray.slots == 4 && parsed->memoryArray.ecc == "single_bit_ecc");
        CHECK(parsed->memoryArray.maxCapacityBytes == 256ull * 1024ull * 1024ull * 1024ull);
        CHECK(parsed->dimms.size() == 3);
        CHECK(parsed->dimms[0].populated && parsed->dimms[0].sizeBytes == 4096ull * 1024ull * 1024ull);
        CHECK(parsed->dimms[0].type == "LPDDR4" && parsed->dimms[0].formFactor == "Row of Chips");
        CHECK(parsed->dimms[0].speedMtps == 4267u && parsed->dimms[0].configuredSpeedMtps == 3733u);
        CHECK(parsed->dimms[0].partNumber == "K4U6E3S4AA-MGCL");
        CHECK(parsed->dimms[1].populated && parsed->dimms[1].sizeBytes == 65536ull * 1024ull * 1024ull);
        CHECK(parsed->dimms[1].type == "DDR5" && parsed->dimms[1].formFactor == "DIMM" && parsed->dimms[1].speedMtps == 6400u);
        CHECK(!parsed->dimms[2].populated && parsed->dimms[2].sizeBytes == 0u && parsed->dimms[2].formFactor == "SODIMM");

        // Error cases: short header, bad len, unterminated string table
        std::vector<std::uint8_t> tooShort{ 0, 3, 3 };
        CHECK(!parseSmbiosTable(tooShort).has_value());
        std::vector<std::uint8_t> badLen{ 0, 3, 3, 0, 4, 0, 0, 0, 1, 2, 0, 0 };
        CHECK(!parseSmbiosTable(badLen).has_value());
        std::vector<std::uint8_t> unterm{ 0, 3, 3, 0, 6, 0, 0, 0, 1, 4, 0, 0, 'A', 0 };
        CHECK(!parseSmbiosTable(unterm).has_value());
    }

    // NVMe SMART / Health Information Log parser
    {
        std::vector<std::uint8_t> log(512, 0);
        log[0] = 0x05;
        std::uint16_t tempK = 293;
        std::memcpy(log.data() + 1, &tempK, 2);
        log[3] = 98;
        log[4] = 10;
        log[5] = 12;
        std::uint64_t rUnits = 100, wUnits = 200, cycles = 42, hours = 16496, unsafe = 7, media = 1, errs = 3;
        std::memcpy(log.data() + 32, &rUnits, 8);
        std::memcpy(log.data() + 48, &wUnits, 8);
        std::memcpy(log.data() + 112, &cycles, 8);
        std::memcpy(log.data() + 128, &hours, 8);
        std::memcpy(log.data() + 144, &unsafe, 8);
        std::memcpy(log.data() + 160, &media, 8);
        std::memcpy(log.data() + 176, &errs, 8);

        auto parsed = parseNvmeHealthLog(log);
        CHECK(parsed.has_value());
        CHECK(parsed->criticalWarning == 0x05);
        CHECK(parsed->temperatureCelsius == 20);
        CHECK(parsed->availableSparePercent == 98 && parsed->availableSpareThresholdPercent == 10 && parsed->percentageUsed == 12);
        CHECK(parsed->dataReadBytes == 51200000ull && parsed->dataWrittenBytes == 102400000ull);
        CHECK(parsed->powerCycles == 42 && parsed->powerOnHours == 16496 && parsed->unsafeShutdowns == 7);
        CHECK(parsed->mediaErrors == 1 && parsed->errorLogEntries == 3);

        // Zero temp -> nullopt; high 64-bit non-zero -> nullopt overflow guard; short buffer ->
        // error
        log[1] = 0;
        log[2] = 0;
        std::uint64_t hiOne = 1;
        std::memcpy(log.data() + 40, &hiOne, 8);
        auto edge = parseNvmeHealthLog(log);
        CHECK(edge.has_value() && !edge->temperatureCelsius.has_value() && !edge->dataReadBytes.has_value());
        std::vector<std::uint8_t> shortLog(100, 0);
        CHECK(!parseNvmeHealthLog(shortLog).has_value());
    }

    // Indirect INF string expander
    {
        CHECK(expandIndirectInfString("@oem12.inf,%desc%;Intel(R) Integrated Sensor Solution") ==
              "Intel(R) Integrated Sensor Solution");
        CHECK(expandIndirectInfString("@usbxhci.inf,%tok%;%1 USB %2 eXtensible Host Controller - %3 (Microsoft);(Intel(R),3.10,1.10)") ==
              "Intel(R) USB 3.10 eXtensible Host Controller - 1.10 (Microsoft)");
        CHECK(expandIndirectInfString("@pci.inf,%loc%;PCI bus %1, device %2, function %3;(0,18,0)") ==
              "PCI bus 0, device 18, function 0");
        CHECK(expandIndirectInfString("100%% ready %1 %9;(now)") == "100% ready now %9");
        CHECK(expandIndirectInfString("  Plain Device  ") == "Plain Device");
    }

    // PCI & USB ID parsers
    {
        auto pci = parsePciHardwareId("PCI\\VEN_1E0F&DEV_0001&SUBSYS_00011E0F&REV_0A\\4&35599581&0&00E8");
        CHECK(pci.vendorId == "0x1e0f" && pci.deviceId == "0x0001" && pci.subsystemId == "0x00011e0f" && pci.revision == "0x0a");
        auto pciBad = parsePciHardwareId("PCI\\VEN_12345&DEV_ZZ01");
        CHECK(pciBad.vendorId.empty() && pciBad.deviceId.empty());

        auto usb = parseUsbHardwareId("USB\\VID_045E&PID_09C2&REV_0100\\5&7993a9c&0&8");
        CHECK(usb.vendorId == "0x045e" && usb.productId == "0x09c2" && usb.revision == "0x0100");
        auto usbRoot = parseUsbHardwareId("USB\\ROOT_HUB30\\4&18b7230f&0&0");
        CHECK(usbRoot.vendorId.empty() && usbRoot.productId.empty());
    }

    // EDID manufacturer, GPT GUIDs, battery health
    {
        CHECK(decodeEdidManufacturer(0xe430) == "LGD");
        CHECK(decodeEdidManufacturer(0x0000).empty());
        CHECK(decodeEdidManufacturer(0xFFFF).empty());

        std::array<std::uint8_t, 16> efi = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
        std::array<std::uint8_t, 16> basic = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };
        std::array<std::uint8_t, 16> custom = { 0x78, 0x56, 0x34, 0x12, 0xBC, 0x9A, 0xF0, 0xDE, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
        CHECK(classifyPartitionGuid(efi) == "efi_system");
        CHECK(classifyPartitionGuid(basic) == "basic_data");
        CHECK(classifyPartitionGuid(custom) == "12345678-9abc-def0-1122-334455667788");

        auto hp = batteryHealthPercent(35200, 43200);
        CHECK(hp.has_value() && *hp == 81.5);
        CHECK(!batteryHealthPercent(100, 0).has_value());
    }

    // PerfLib v2 Thermal Zone binary parser
    {
        auto appendInstance = [&](std::vector<std::uint8_t>& out, std::string_view asciiName,
                                  std::uint32_t c0, std::uint32_t c1, std::uint32_t c2, std::uint32_t c3) {
            std::size_t nameBytes = (asciiName.size() + 1) * 2;
            std::size_t instSize = (8 + nameBytes + 7) & ~std::size_t(7);
            std::size_t start = out.size();
            put32(out, static_cast<std::uint32_t>(instSize));
            put32(out, 1);
            for (char ch : asciiName) put16(out, static_cast<std::uint16_t>(static_cast<unsigned char>(ch)));
            put16(out, 0);
            while (out.size() - start < instSize) out.push_back(0);
            for (std::uint32_t v : { c0, c1, c2, c3 }) {
                put32(out, 4);  // dwDataSize
                put32(out, 16); // dwSize (8 + 4 + 4 padding)
                put32(out, v);
                put32(out, 0);
            }
        };

        std::vector<std::uint8_t> block;
        // PERF_COUNTER_HEADER (16 B) placeholder
        for (int i = 0; i < 4; ++i) put32(block, 0);
        // PERF_MULTI_COUNTERS: size=24, count=4, ids={0,1,2,3}
        put32(block, 24);
        put32(block, 4);
        put32(block, 0);
        put32(block, 1);
        put32(block, 2);
        put32(block, 3);
        // PERF_MULTI_INSTANCES header
        std::size_t miOff = block.size();
        put32(block, 0); // dwTotalSize placeholder
        put32(block, 2); // 2 instances
        appendInstance(block, "TZ01", 301, 100, 0, 3012);
        appendInstance(block, "TZ02", 300, 80, 2, 0);
        std::uint32_t miTotal = static_cast<std::uint32_t>(block.size() - miOff);
        std::memcpy(block.data() + miOff, &miTotal, 4);
        std::uint32_t blkType = 6, blkSize = static_cast<std::uint32_t>(block.size());
        std::memcpy(block.data() + 4, &blkType, 4);
        std::memcpy(block.data() + 8, &blkSize, 4);

        std::vector<std::uint8_t> raw(48, 0);
        raw.insert(raw.end(), block.begin(), block.end());
        std::uint32_t totalSize = static_cast<std::uint32_t>(raw.size()), numBlocks = 1;
        std::memcpy(raw.data(), &totalSize, 4);
        std::memcpy(raw.data() + 4, &numBlocks, 4);

        auto zones = parseThermalPerfData(raw);
        CHECK(zones.has_value() && zones->size() == 2);
        CHECK((*zones)[0].name == "TZ01" && (*zones)[0].celsius == 28.05 && (*zones)[0].passiveLimitPercent == 100u && (*zones)[0].throttleReasons == 0u);
        CHECK((*zones)[1].name == "TZ02" && (*zones)[1].celsius == 26.85 && (*zones)[1].passiveLimitPercent == 80u && (*zones)[1].throttleReasons == 2u);

        // Truncation error check
        CHECK(!parseThermalPerfData(std::span<const std::uint8_t>(raw.data(), 20)).has_value());
        CHECK(!parseThermalPerfData(std::span<const std::uint8_t>(raw.data(), raw.size() - 8)).has_value());
    }
}

int runHardwareTests()
{
    int before = checks, failedBefore = failures;
    hardwarePureParsersAndCli();
    hardwareReportsTopologyOrUnsupportedPlatform();
    std::fprintf(stderr, "hardware: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}

void memoryHelpValidationAndNativeBoundaryHonorSinks()
{
#ifdef _WIN32
    Result help = runForge({ "memory", "--help" });
    CHECK(help.code == 0);
    CHECK(help.err.empty());
    CHECK(help.out.starts_with("usage: forge memory"));
    CHECK(help.out.find("--monitor") != std::string::npos);
    CHECK(help.out.find("--window") != std::string::npos);
    CHECK(help.out.find("--cancel-stdin") != std::string::npos);
    CHECK(help.out.find("--fixture") == std::string::npos);
    CHECK(help.out.find("memoryProbe") == std::string::npos);
    CHECK(runForge({ "memory", "-h" }).out == help.out);
    for (auto args : { std::vector<std::string_view>{ "memory" }, { "memory", "--unknown" }, { "memory", "--capture", "one", "two" }, { "memory", "--launch" }, { "memory", "--inspect-etl", "missing.etl", "-1" } }) {
        Result result = runForge(args);
        CHECK(result.code == 1);
        CHECK(result.out.empty());
        CHECK(result.err.starts_with("forge memory: "));
    }
    for (std::string_view mode : { "--monitor", "--window" }) {
        Result result = runForge({ "memory", mode });
        CHECK(result.code == 1);
        CHECK(result.err.starts_with("forge memory: "));
        CHECK(result.out.starts_with("{\"schemaVersion\":1,\"mode\":"));
        CHECK(result.out.find("\"monitoringComplete\":false") != std::string::npos);
        CHECK(result.out.find("\"captureComplete\":false") != std::string::npos);
    }
    for (std::string_view mode : { "--self-test", "--fixture", "--capture" }) {
        Result result = runForge({ "memory", mode });
        CHECK(result.code == 1);
        CHECK(result.out.empty());
        CHECK(result.err.find("runtime modes require the native forge.exe memory CLI") != std::string::npos);
    }
    CHECK(runForge({ "--fixture" }).err.starts_with("forge: unknown command '--fixture'"));
#else
    CHECK(runForge({ "--help" }).out.find("  memory ") == std::string::npos);
    for (auto args : { std::vector<std::string_view>{ "memory" }, { "memory", "--help" }, { "memory", "--monitor" } }) {
        Result result = runForge(args);
        CHECK(result.code == 1);
        CHECK(result.out.empty());
        CHECK(result.err == "forge memory: only Windows is supported\n");
    }
#endif
}

// --- Running child processes and finding clang-format (design "Layout and build", "Finding
// tools"). The tests binary acts as its own test child (mode "--child ..."), so no second program
// is needed; wmain/main below dispatches to runChildMode before the normal test suite runs. ---

// Bytes moved each way by the flood child, chosen to exceed a pipe's OS buffer (typically 64 KiB)
// so a sequential write-then-read would deadlock; runProcess must read and write concurrently.
constexpr std::size_t floodSize = 1u << 20;

} // namespace

// This test binary's own path, so the process tests can spawn it as a controllable child.
std::string testExecutablePath()
{
#ifdef _WIN32
    wchar_t buffer[MAX_PATH];
    DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    return utf16ToUtf8(std::wstring_view(buffer, length));
#else
    char buffer[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer));
    CHECK(length > 0);
    return length > 0 ? std::string(buffer, static_cast<std::size_t>(length)) : std::string();
#endif
}

// This process's id, for a child that publishes it to the test.
static unsigned long testProcessId()
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<unsigned long>(getpid());
#endif
}

// <toolkit>/fixtures/, the PE fixtures `forge inspect`'s own tests read (design "Tests, written
// first"), found beside testExecutablePath()'s <toolkit>/build/tests(.exe).
std::string fixturesDirectory()
{
    auto buildDir = pathFromUtf8(testExecutablePath()).parent_path();
    if (buildDir.filename() == "san")
        buildDir = buildDir.parent_path();
    return joinPath(pathToUtf8(buildDir.parent_path()), "fixtures/");
}

namespace {

// The hardware page size, so GuardedBuffer places its guard page on a real page boundary.
std::size_t systemPageSize()
{
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return static_cast<std::size_t>(info.dwPageSize);
#else
    long size = sysconf(_SC_PAGESIZE);
    return size > 0 ? static_cast<std::size_t>(size) : 4096;
#endif
}

// Memory whose last usable byte is followed by an inaccessible page, so a read one byte past it
// crashes (design "Tests" item 4): Windows VirtualAlloc then VirtualProtect(PAGE_NOACCESS) on the
// last page; POSIX mmap then mprotect(PROT_NONE). content is copied so it ends exactly at that
// page, proven by guardedBufferCrashesOnAReadPastTheEnd below.
class GuardedBuffer
{
public:
    explicit GuardedBuffer(std::string_view content)
    {
        std::size_t pageSize = systemPageSize();
        std::size_t dataPages = (content.size() + pageSize - 1) / pageSize;
        if (dataPages == 0)
            dataPages = 1; // still need a page to anchor an empty view right before the guard page
        regionSize_ = (dataPages + 1) * pageSize;
#ifdef _WIN32
        region_ = VirtualAlloc(nullptr, regionSize_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        CHECK(region_ != nullptr);
        DWORD oldProtect = 0;
        CHECK(VirtualProtect(static_cast<char*>(region_) + dataPages * pageSize, pageSize, PAGE_NOACCESS, &oldProtect) != 0);
#else
        region_ = mmap(nullptr, regionSize_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(region_ != MAP_FAILED);
        CHECK(mprotect(static_cast<char*>(region_) + dataPages * pageSize, pageSize, PROT_NONE) == 0);
#endif
        end_ = static_cast<char*>(region_) + dataPages * pageSize;
        size_ = content.size();
        std::memcpy(end_ - size_, content.data(), size_);
    }
    GuardedBuffer(const GuardedBuffer&) = delete;
    GuardedBuffer& operator=(const GuardedBuffer&) = delete;
    ~GuardedBuffer()
    {
#ifdef _WIN32
        VirtualFree(region_, 0, MEM_RELEASE);
#else
        munmap(region_, regionSize_);
#endif
    }

    // content's bytes, ending at the guard page: bytes().data()[bytes().size()] crashes.
    std::string_view bytes() const
    {
        return std::string_view(end_ - size_, size_);
    }

private:
    void* region_ = nullptr;
    std::size_t regionSize_ = 0;
    char* end_ = nullptr;
    std::size_t size_ = 0;
};

// Acts as a controllable child process for the runProcess tests. Mode "echo": args[2] is the exit
// code, args[3..] are written one per line, then everything read from stdin is copied to stdout,
// then a fixed line goes to stderr. Mode "flood": floodSize bytes go to stdout before stdin is read
// at all (proving the pipes are full-duplex, not sequential), then the stdin byte count goes to
// stderr. Mode "guard": reads one byte past the end of a GuardedBuffer, proving it crashes (design
// "Tests" item 4) rather than exiting 0. args: this process's own arguments; args[0] is "--child",
// args[1] the mode.
std::optional<std::string> getEnvVar(const char* name);

int runChildMode(const std::vector<std::string>& args)
{
    std::string mode = args.size() > 1 ? args[1] : std::string();
#ifdef _WIN32
    if (mode == "loader-spin") return 0; // the work is in forgeCpuTestTlsCallback
    if (mode == "pool-churn") {
        // Keeps the thread pool's worker factory creating threads (each callback blocks 2 ms), so a
        // process suspend races thread creation; the ps suspend test uses it.
        for (;;) {
            TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE, PVOID) { Sleep(2); }, nullptr, nullptr);
            Sleep(0);
        }
    }
#endif
    if (mode == "echo") {
        int exitCode = args.size() > 2 ? std::atoi(args[2].c_str()) : 0;
        for (std::size_t i = 3; i < args.size(); ++i) {
            std::fwrite(args[i].data(), 1, args[i].size(), stdout);
            std::fputc('\n', stdout);
        }
        char buffer[65536];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0)
            std::fwrite(buffer, 1, n, stdout);
        std::fputs("child stderr line\n", stderr);
        return exitCode;
    }
    if (mode == "flood") {
        std::string chunk(floodSize, 'F');
        std::fwrite(chunk.data(), 1, chunk.size(), stdout);
        std::size_t total = 0;
        char buffer[65536];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0)
            total += n;
        std::fprintf(stderr, "%zu", total);
        return 0;
    }
    if (mode == "bench" && (args.size() == 5 || args.size() == 6)) {
        int delay = std::atoi(args[4].c_str());
        if (args.size() == 6 && readFile(args[2]).value_or("").find(args[3]) == std::string::npos)
            delay = std::atoi(args[5].c_str());
        std::ofstream log(pathFromUtf8(args[2]), std::ios::app | std::ios::binary);
        log << args[3];
        log.close();
        if (!log || std::getchar() != EOF)
            return 9;
        std::puts("child stdout");
        std::fputs("child stderr", stderr);
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        return 0;
    }
    if (mode == "guard") {
#ifdef _WIN32
        // Without this, an unhandled access violation would pop a Windows Error Reporting dialog
        // and hang the build instead of just exiting with the exception code.
        SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
#endif
        GuardedBuffer buffer("x");
        std::string_view bytes = buffer.bytes();
        volatile char crash = *(bytes.data() + bytes.size()); // one byte past the end: the guard page
        (void)crash;
        return 0; // unreached if the guard page is truly inaccessible
    }
    if (mode == "drift") {
        // Stands in for a clang-format that never settles (formatText's fixpoint loop, design "Per
        // file" 2): copies stdin to stdout with one extra space before the first newline (or at the
        // end, if there is none), so every pass's output differs from its input.
        std::string input;
        char buffer[65536];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0)
            input.append(buffer, n);
        std::size_t newlineAt = input.find('\n');
        if (newlineAt == std::string::npos)
            input += ' ';
        else
            input.insert(newlineAt, " ");
        std::fwrite(input.data(), 1, input.size(), stdout);
        return 0;
    }
    if (mode == "fail") {
        // Stands in for a clang-format that errors out (formatText's exit-code error, design "Per
        // file" 2).
        std::fputs("fail: pretend clang-format failure\n", stderr);
        return 3;
    }
    if (mode == "shrink-bug") {
        std::string input;
        if (args.size() > 2 && !args[2].empty()) {
            auto r = readFile(args[2]);
            if (!r)
                return 4;
            input = std::move(*r);
        } else {
            char buffer[65536];
            std::size_t n;
            while ((n = std::fread(buffer, 1, sizeof(buffer), stdin)) > 0)
                input.append(buffer, n);
        }
        if (input.find("SYNTAX_ERR") != std::string::npos) {
            std::fputs("parse error: malformed candidate\n", stderr);
            return 2;
        }
        if (input.find("TRIGGER_ALPHA") != std::string::npos && input.find("TRIGGER_BETA") != std::string::npos) {
            std::fputs("Assertion failed: alpha+beta interaction\n", stderr);
            return 42;
        }
        return 0;
    }
    if (mode == "shake-build" && args.size() > 2) {
        // Compile args[2] with the pinned clang into the current directory (shake's worktree), run
        // the program, and pass the compiler's stderr on, where shake looks for the driver's "###
        // Adding argument" proof line.
#ifdef _WIN32
        const std::string compiler = joinPath(toolchainDirectory(toolchainCacheRoot()), "clang-cl.exe");
        const std::vector<std::string> flags{ "--no-default-config", "/nologo", "/clang:-O2", "/MT", "/EHsc", args[2], "/Feprog.exe" };
        const std::string program = ".\\prog.exe";
#else
        const std::string compiler = joinPath(toolchainDirectory(toolchainCacheRoot()), "clang++");
        const std::vector<std::string> flags{ "-O2", args[2], "-o", "prog" };
        const std::string program = "./prog";
#endif
        auto compiled = runProcess(compiler, flags, "");
        if (!compiled)
            return 5;
        std::fputs(compiled->err.c_str(), stderr);
        if (compiled->exitCode != 0)
            return 6;
        auto ran = runProcess(program, {}, "");
        if (!ran)
            return 7;
        std::fputs(ran->out.c_str(), stdout);
        return ran->exitCode;
    }
    if (mode == "shake-probe" && args.size() > 2) {
        std::string kind = args[2];
        std::error_code ec;
        std::filesystem::create_directories("out", ec);
        std::string payload = "deterministic-base\n";
        if (kind == "pure") {
            std::vector<std::string> rels;
            if (std::filesystem::exists("in", ec)) {
                for (std::filesystem::recursive_directory_iterator it("in", ec), end; !ec && it != end; it.increment(ec)) {
                    if (it->is_regular_file(ec)) {
                        std::string rel = pathToUtf8(std::filesystem::relative(it->path(), ".", ec));
                        rels.push_back(rel + "=" + readFile(pathToUtf8(it->path())).value_or(""));
                    }
                }
            }
            std::sort(rels.begin(), rels.end());
            for (const std::string& r : rels)
                payload += r + ";";
        } else if (kind == "tz") {
            payload += std::string("TZ=") + getEnvVar("TZ").value_or("<unset>") + "\n";
        } else if (kind == "path") {
            payload += pathToUtf8(std::filesystem::current_path(ec)) + "\n";
        } else if (kind == "order") {
            // Sensitive to input file modification timestamp ordering staged by --in.
            auto ta = std::filesystem::last_write_time("in/a.txt", ec);
            auto tb = std::filesystem::last_write_time("in/b.txt", ec);
            payload += (ta < tb ? "a_older\n" : (tb < ta ? "b_older\n" : "tied\n"));
        } else if (kind == "threads") {
            std::string tv = getEnvVar("FORGE_TEST_THREADS").value_or("1");
            std::fwrite(tv.data(), 1, tv.size(), stdout);
            payload += "threads=" + tv + "\n";
        }
        std::ofstream ofs("out/artifact.txt", std::ios::binary | std::ios::trunc);
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        ofs.close();
        std::fputs("ok\n", stdout);
        return ofs ? 0 : 5;
    }
    if (mode == "plan-step" && args.size() >= 6) {
        // A `forge plan run` task: args[2] the directory for <name>.times, args[3] the name,
        // args[4] the ms to sleep, args[5] the exit code, args[6..] files to write. <name>.times
        // holds the steady-clock start and end in ns, system-wide on both platforms
        // (QueryPerformanceCounter, CLOCK_MONOTONIC), so the tests can compare intervals across
        // processes.
        auto nowNs = [] {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        };
        const long long start = nowNs();
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(args[4].c_str())));
        for (std::size_t i = 6; i < args.size(); ++i) {
            std::error_code ec;
            std::filesystem::create_directories(pathFromUtf8(args[i]).parent_path(), ec);
            std::ofstream(pathFromUtf8(args[i]), std::ios::binary) << args[3];
        }
        const long long end = nowNs();
        std::ofstream(pathFromUtf8(args[2] + args[3] + ".times"), std::ios::binary) << start << " " << end << "\n";
        std::printf("step %s\n", args[3].c_str());
        return std::atoi(args[5].c_str());
    }
    if (mode == "plan-sleep" && args.size() == 3) {
        // Publishes its pid in args[2] (written aside, then renamed, so a reader never sees half of
        // it) and sleeps far past any test's timeout.
        std::ofstream(pathFromUtf8(args[2] + ".tmp"), std::ios::binary) << testProcessId();
        std::error_code ec;
        std::filesystem::rename(pathFromUtf8(args[2] + ".tmp"), pathFromUtf8(args[2]), ec);
        std::this_thread::sleep_for(std::chrono::seconds(60));
        return 0;
    }
    if (mode == "plan-tree" && (args.size() == 3 || args.size() == 4)) {
        // Starts a plan-sleep grandchild, waits until it has published its pid, then sleeps: a
        // timeout must kill both. It publishes its own pid beside the grandchild's. A fourth
        // argument makes it exit at once, leaving the grandchild running.
        std::ofstream(pathFromUtf8(args[2] + ".self"), std::ios::binary) << testProcessId();
        std::thread([pidFile = args[2]] {
            (void)runProcess(testExecutablePath(), std::vector<std::string>{ "--child", "plan-sleep", pidFile }, "");
        }).detach();
        std::error_code ec;
        for (int i = 0; i < 1000 && !std::filesystem::exists(pathFromUtf8(args[2]), ec); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (args.size() == 3)
            std::this_thread::sleep_for(std::chrono::seconds(60));
        return 0;
    }
    if (mode == "plan-run" && args.size() > 3) {
        // Acts as forge: publishes its pid in args[2], then runs `forge plan` with args[3..], so a
        // test can kill the forge process while its task runs.
        std::ofstream(pathFromUtf8(args[2]), std::ios::binary) << testProcessId();
        std::vector<std::string_view> views{ "plan" };
        views.insert(views.end(), args.begin() + 3, args.end());
        std::string out, err;
        return run(views, Sink{ &out, writeString }, Sink{ &err, writeString });
    }
    if (mode == "cpu-busy") {
        int ms = args.size() > 2 ? std::atoi(args[2].c_str()) : 150;
        if (ms < 10) ms = 10;
        if (ms > 10000) ms = 10000;
        const std::uint64_t res = forgeCpuTestCaller(ms);
        std::fputs(res ? "done\n" : "zero\n", stdout);
        return 0;
    }
    if (mode == "cpu-deep" && args.size() == 4) {
        // Prints its run time in ms, its stall count and its median stall in us.
        std::vector<double> stallsUs;
        stallsUs.reserve(100000);
        const auto start = std::chrono::steady_clock::now();
        const std::uint64_t res = forgeCpuTestRecurse(std::atoi(args[3].c_str()), std::strtoull(args[2].c_str(), nullptr, 10), stallsUs);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        double medianUs = 0;
        if (!stallsUs.empty()) {
            std::nth_element(stallsUs.begin(), stallsUs.begin() + stallsUs.size() / 2, stallsUs.end());
            medianUs = stallsUs[stallsUs.size() / 2];
        }
        std::printf("%.1f %zu %.1f %d\n", ms, stallsUs.size(), medianUs, static_cast<int>(res & 1));
        return 0;
    }
    std::fprintf(stderr, "unknown --child mode '%s'\n", mode.c_str());
    return 1;
}

// Name of the environment variable that selects a "drift" or "fail" clang-format-substitute
// behavior for this binary when it runs as formatText's clangFormat. formatText's clangFormat
// argument is one program-path token, not a token plus its own arguments, so it cannot carry
// "--child <mode>" on top of formatText's fixed --style/--assume-filename arguments; the mode
// travels through the child's inherited environment instead of argv. Only the drift/fail tests set
// it, and only for the duration of their own call.
constexpr const char* childModeEnvVar = "FORGE_FORMAT_TEST_CHILD_MODE";

// The value of environment variable name, or nothing if unset.
std::optional<std::string> getEnvVar(const char* name)
{
#ifdef _WIN32
    // std::getenv is deprecated by the MSVC CRT under /W4 /WX; _dupenv_s is the replacement it
    // points to.
    char* value = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || value == nullptr)
        return std::nullopt;
    std::string result(value);
    std::free(value);
    return result;
#else
    const char* value = std::getenv(name);
    return value ? std::optional<std::string>(value) : std::nullopt;
#endif
}

// Sets childModeEnvVar to value, or clears it when value is empty: setChildMode wraps the
// platform's own call (_putenv_s on Windows, setenv/unsetenv on POSIX) so the drift/fail tests
// below need no #ifdef of their own.
void setChildMode(const char* value)
{
#ifdef _WIN32
    _putenv_s(childModeEnvVar, value);
#else
    if (*value)
        setenv(childModeEnvVar, value, 1);
    else
        unsetenv(childModeEnvVar);
#endif
}

// The variables that point git at a repository other than the one around the working directory, as
// `git rev-parse --local-env-vars` lists them (git 2.29.2). The tests run git init, commit and
// config in their own temporary folders; with GIT_DIR inherited, those commands wrote to the
// repository it named (2026-10-27: a mutant run moved this repository's main and wrote [user]
// name=Tester into its .git/config).
constexpr const char* gitRedirectingVariables[] = { "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_CONFIG", "GIT_CONFIG_PARAMETERS",
                                                    "GIT_OBJECT_DIRECTORY", "GIT_DIR", "GIT_WORK_TREE", "GIT_IMPLICIT_WORK_TREE",
                                                    "GIT_GRAFT_FILE", "GIT_INDEX_FILE", "GIT_NO_REPLACE_OBJECTS", "GIT_REPLACE_REF_BASE",
                                                    "GIT_PREFIX", "GIT_INTERNAL_SUPER_PREFIX", "GIT_SHALLOW_FILE", "GIT_COMMON_DIR" };

// Clears gitRedirectingVariables from this process's environment, which every git the tests start
// inherits.
void isolateFromCallersRepository()
{
    for (const char* name : gitRedirectingVariables) {
#ifdef _WIN32
        _putenv_s(name, "");
#else
        unsetenv(name);
#endif
    }
}

void callersGitVariablesAreCleared()
{
#ifdef _WIN32
    _putenv_s("GIT_DIR", "C:/nowhere/.git");
    _putenv_s("GIT_WORK_TREE", "C:/nowhere");
#else
    setenv("GIT_DIR", "/nowhere/.git", 1);
    setenv("GIT_WORK_TREE", "/nowhere", 1);
#endif
    isolateFromCallersRepository();
    CHECK(!getEnvVar("GIT_DIR") && !getEnvVar("GIT_WORK_TREE"));
}

// Runs the test executable itself in child mode and arguments, with no stdin.
ProcessResult runSelfChild(std::vector<std::string> arguments)
{
    auto result = runProcess(testExecutablePath(), arguments, "");
    CHECK(result.has_value());
    return result ? *result : ProcessResult{};
}

void argumentsArriveExactly()
{
    std::vector<std::string> tricky = {
        "",
        "has space",
        "has\ttab",
        "has\"quote",
        "a\\b",
        "a path with a trailing backslash\\", // needs quoting (space) and ends in backslash: exercises
                                              // the doubling before the closing quote, not just
                                              // before a '"'
        "\\\"",
        "non-ascii \xC2\xA7\xE2\x80\x94"
    };
    std::vector<std::string> args = { "--child", "echo", "0" };
    args.insert(args.end(), tricky.begin(), tricky.end());
    auto result = runProcess(testExecutablePath(), args, "");
    CHECK(result.has_value());
    if (!result)
        return;
    std::string expected;
    for (const std::string& arg : tricky)
        expected += arg + "\n";
    CHECK(result->out == expected);
}

void stdinComesBackIntact()
{
    std::string_view input = "line one\nline two\nnon-ascii \xC2\xA7\xE2\x80\x94 end";
    auto result = runProcess(testExecutablePath(), std::vector<std::string>{ "--child", "echo", "0" }, input);
    CHECK(result.has_value());
    if (result)
        CHECK(result->out == input);
}

void floodChildFinishesWithBothOutputsComplete()
{
    std::string input(floodSize, 'I');
    auto result = runProcess(testExecutablePath(), std::vector<std::string>{ "--child", "flood" }, input);
    CHECK(result.has_value());
    if (!result)
        return;
    CHECK(result->out == std::string(floodSize, 'F'));
    CHECK(std::strtoull(result->err.c_str(), nullptr, 10) == floodSize);
}

void stderrIsKeptSeparateFromStdout()
{
    ProcessResult r = runSelfChild({ "--child", "echo", "0", "stdout line" });
    CHECK(r.out == "stdout line\n");
    CHECK(r.err == "child stderr line\n");
}

void exitCodeIsPassedThrough()
{
    ProcessResult r = runSelfChild({ "--child", "echo", "42" });
    CHECK(r.exitCode == 42);
}

void nonexistentProgramIsANamedError()
{
    auto result = runProcess("definitely-does-not-exist-forge-test-binary.exe", std::vector<std::string>{}, "");
    CHECK(!result.has_value());
    if (!result) {
        std::string prefix = "cannot start definitely-does-not-exist-forge-test-binary.exe: ";
        CHECK(result.error().starts_with(prefix));
#ifdef _WIN32
        CHECK(result.error().substr(prefix.size()).starts_with("Windows error "));
#else
        CHECK(result.error().substr(prefix.size()) == std::strerror(ENOENT));
#endif
    }
}

void parseToolVersionExtractsXDotYDotZ()
{
    CHECK(parseToolVersion("clang-format version 17.0.3") == "17.0.3");
    CHECK(parseToolVersion("clang-format version 17.0.3 (https://github.com/llvm/llvm-project 123abc)") == "17.0.3");
    // Ubuntu's package suffix ("-1ubuntu1") is not part of X.Y.Z and is dropped.
    CHECK(parseToolVersion("Ubuntu clang-format version 14.0.0-1ubuntu1") == "14.0.0");
}

void parseToolVersionOnTextWithNoVersionIsEmpty()
{
    CHECK(parseToolVersion("clang-format: unrecognized option").empty());
}

void selectClangFormatChoosesFirstMatchAfterNonMatch()
{
    std::vector<ToolCandidate> candidates = {
        ToolCandidate{ "C:\\a\\clang-format.exe", "16.0.0" },
        ToolCandidate{ "C:\\b\\clang-format.exe", std::string(clangFormatVersion) },
        ToolCandidate{ "C:\\c\\clang-format.exe", std::string(clangFormatVersion) },
    };
    auto result = selectTool("clang-format", candidates);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "C:\\b\\clang-format.exe");
}

void selectClangFormatErrorListsCandidates()
{
    std::vector<ToolCandidate> candidates = {
        ToolCandidate{ "C:\\a\\clang-format.exe", "16.0.0" },
        ToolCandidate{ "C:\\b\\clang-format.exe", "" },
    };
    auto result = selectTool("clang-format", candidates);
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() ==
              "clang-format 23.1.1 not found; found: C:\\a\\clang-format.exe (16.0.0), C:\\b\\clang-format.exe (unknown)");
}

void selectClangFormatErrorForNone()
{
    auto result = selectTool("clang-format", std::span<const ToolCandidate>{});
    CHECK(!result.has_value());
    if (!result)
#ifdef _WIN32
        CHECK(result.error() ==
              "clang-format 23.1.1 not found; none in %LOCALAPPDATA%\\toolchains\\llvm-23.1.1\\bin, on PATH, in "
              "C:\\Program Files\\LLVM\\bin, or under Visual Studio's VC\\Tools\\Llvm");
#else
        CHECK(result.error() ==
              "clang-format 23.1.1 not found; none in $XDG_CACHE_HOME/toolchains/llvm-23.1.1/bin (or ~/.cache/...), on PATH");
#endif
}

// The per-user toolchain cache (inspect design, "LLVM 23.1.1"): the pinned LLVM's bin directory
// under cacheRoot, joined with the platform's own separator, and empty when cacheRoot is empty.
void toolchainDirectoryIsThePinnedLlvmUnderTheCacheRoot()
{
#ifdef _WIN32
    CHECK(toolchainDirectory("C:\\Users\\x\\AppData\\Local") ==
          "C:\\Users\\x\\AppData\\Local\\toolchains\\llvm-" + std::string(clangFormatVersion) + "\\bin");
#else
    CHECK(toolchainDirectory("/home/x/.cache") == "/home/x/.cache/toolchains/llvm-" + std::string(clangFormatVersion) + "/bin");
#endif
    CHECK(toolchainDirectory("").empty());
}

// The one test that depends on the build machine (design "Test-first"): it is expected to have the
// pinned clang-format, the same LLVM that provides clang-cl (build.sh requires clang-cl of the
// pinned major version or newer).
void findsPinnedClangFormatOnThisMachine()
{
    std::vector<ToolCandidate> candidates = findToolCandidates("clang-format");
    bool foundPinned = false;
    for (const ToolCandidate& candidate : candidates)
        foundPinned = foundPinned || candidate.version == clangFormatVersion;
    CHECK(foundPinned);
    auto selected = selectTool("clang-format", candidates);
    CHECK(selected.has_value());
}

// --- Source decoding: byte-order mark, line endings, UTF-8 (design "Per file" steps 1 and 3;
// "Style", text encoding). ---

// A one-byte string holding value, for building UTF-8 fixtures byte by byte: a hex escape in a
// string literal is greedy and would swallow a following hex digit ('a'-'f', '0'-'9'), so invalid
// sequences are built this way rather than as escapes in one literal.
std::string byte(int value)
{
    return std::string(1, static_cast<char>(value));
}

// Checks that decodeSource(bytes) succeeds with exactly the given text, line endings and BOM flag.
void checkDecode(std::string_view bytes, std::string_view text, LineEndings lineEndings, bool bom, int line)
{
    auto result = decodeSource(bytes);
    check(result.has_value(), "decodeSource succeeded", __FILE__, line);
    if (!result)
        return;
    check(result->text == text, "decoded text", __FILE__, line);
    check(result->lineEndings == lineEndings, "decoded line endings", __FILE__, line);
    check(result->byteOrderMark == bom, "decoded byte-order mark", __FILE__, line);
}

#define CHECK_DECODE(bytes, text, lineEndings, bom) checkDecode(bytes, text, lineEndings, bom, __LINE__)

// Checks that encodeSource(decodeSource(bytes)) reproduces bytes exactly (design "Per file" step
// 3).
void checkRoundTrip(std::string_view bytes, int line)
{
    auto decoded = decodeSource(bytes);
    check(decoded.has_value(), "decodeSource succeeded", __FILE__, line);
    if (!decoded)
        return;
    std::string encoded = encodeSource(decoded->text, decoded->lineEndings, decoded->byteOrderMark);
    check(encoded == std::string(bytes), "round trip", __FILE__, line);
}

#define CHECK_ROUND_TRIP(bytes) checkRoundTrip(bytes, __LINE__)

// Checks that decodeSource(bytes) reports the named error.
void checkRejected(std::string_view bytes, std::string_view error, int line)
{
    auto result = decodeSource(bytes);
    check(!result.has_value(), "decodeSource rejected invalid UTF-8", __FILE__, line);
    if (!result)
        check(result.error() == error, "error text", __FILE__, line);
}

#define CHECK_REJECTED(bytes, error) checkRejected(bytes, error, __LINE__)

void lfRoundTrips()
{
    CHECK_DECODE("a\nb\n", "a\nb\n", LineEndings::lf, false);
    CHECK_ROUND_TRIP("a\nb\n");
}

void crlfDecodesToLfAndRoundTrips()
{
    CHECK_DECODE("a\r\nb\r\n", "a\nb\n", LineEndings::crlf, false);
    CHECK_ROUND_TRIP("a\r\nb\r\n");
}

void mixedDecodesToLfAndIsWrittenAsLf()
{
    std::string_view bytes = "a\r\nb\nc\r\n";
    CHECK_DECODE(bytes, "a\nb\nc\n", LineEndings::mixed, false);
    auto decoded = decodeSource(bytes);
    CHECK(decoded.has_value());
    if (decoded)
        CHECK(encodeSource(decoded->text, decoded->lineEndings, decoded->byteOrderMark) == "a\nb\nc\n");
}

// A lone CR (not followed by LF) is ordinary text, never a line ending.
void loneCrSurvivesBothWays()
{
    CHECK_DECODE("a\rb\n", "a\rb\n", LineEndings::lf, false);
    CHECK_ROUND_TRIP("a\rb\n");
}

// \r\r\n decodes to \r\n: a lone CR, then the CRLF line ending.
void crCrLfDecodesToLoneCrThenLf()
{
    CHECK_DECODE("\r\r\n", "\r\n", LineEndings::crlf, false);
    CHECK_ROUND_TRIP("\r\r\n");
}

void bomRemovedThenRestored()
{
    std::string bytes = "\xEF\xBB\xBF"
                        "a\nb\n";
    CHECK_DECODE(bytes, "a\nb\n", LineEndings::lf, true);
    CHECK_ROUND_TRIP(bytes);
}

// A byte-order mark that is not the file's first three bytes is ordinary text;
// EF BB BF is itself valid UTF-8 (U+FEFF), so it is kept, not rejected.
void bomNotAtStartIsOrdinaryText()
{
    std::string bytes = "a"
                        "\xEF\xBB\xBF"
                        "\n";
    CHECK_DECODE(bytes, bytes, LineEndings::lf, false);
    CHECK_ROUND_TRIP(bytes);
}

// Each UTF-8 rejection once. The exact error text (line and byte) is checked on this one, the
// simplest case, and by name only on the rest.
void continuationByteWhereLeadExpectedGivesLineAndByte()
{
    std::string bytes = "first line\nsecond " + byte(0x80) + "third";
    CHECK_REJECTED(bytes, "not valid UTF-8 at line 2, byte 8");
}

// Each lead byte is followed by valid continuation bytes, so only the lead-byte rule can reject it:
// C0 and C1 start only overlong 2-byte forms, and F5-FF would start code points above U+10FFFF.
void invalidLeadBytesAreRejected()
{
    CHECK(!decodeSource("a" + byte(0xC0) + byte(0x80)).has_value());
    CHECK(!decodeSource("a" + byte(0xC1) + byte(0xBF)).has_value());
    CHECK(!decodeSource("a" + byte(0xF5) + byte(0x80) + byte(0x80) + byte(0x80)).has_value());
    CHECK(!decodeSource("a" + byte(0xFF) + byte(0x80) + byte(0x80) + byte(0x80)).has_value());
}

void sequenceCutShortByNonContinuationByteIsRejected()
{
    std::string bytes = "a" + byte(0xE2) + "b";
    auto result = decodeSource(bytes);
    CHECK(!result.has_value());
}

void sequenceCutShortByEndIsRejected()
{
    std::string bytes = "a" + byte(0xE2);
    auto result = decodeSource(bytes);
    CHECK(!result.has_value());
}

// E0 80 80 is a 3-byte form of U+0000 and F0 8F BF BF a 4-byte form of U+FFFF; both are overlong.
void overlongEncodingsAreRejected()
{
    CHECK(!decodeSource("a" + byte(0xE0) + byte(0x80) + byte(0x80)).has_value());
    CHECK(!decodeSource("a" + byte(0xF0) + byte(0x8F) + byte(0xBF) + byte(0xBF)).has_value());
}

void surrogateIsRejected()
{
    std::string bytes = "a" + byte(0xED) + byte(0xA0) + byte(0x80);
    auto result = decodeSource(bytes);
    CHECK(!result.has_value());
}

void aboveMaxCodePointIsRejected()
{
    std::string bytes = "a" + byte(0xF4) + byte(0x90) + byte(0x80) + byte(0x80);
    auto result = decodeSource(bytes);
    CHECK(!result.has_value());
}

// Valid multi-byte text: a 2-byte (section sign), two 3-byte (em dash, rightward arrow) and a
// 4-byte (U+1F600) code point.
void validMultiByteTextIsAccepted()
{
    std::string bytes = "a " + byte(0xC2) + byte(0xA7) + " " + byte(0xE2) + byte(0x80) + byte(0x94) + " " +
                        byte(0xE2) + byte(0x86) + byte(0x92) + " " + byte(0xF0) + byte(0x9F) + byte(0x98) +
                        byte(0x80) + "\n";
    CHECK_ROUND_TRIP(bytes);
}

void emptyInputDecodesToEmptyLf()
{
    CHECK_DECODE("", "", LineEndings::lf, false);
    CHECK_ROUND_TRIP("");
}

// The exact bytes of one comment. source: the lexed text. c: a comment found in it.
std::string_view commentText(std::string_view source, const Comment& c)
{
    return source.substr(c.begin, c.end - c.begin);
}

// Finds the comments in source, recording a failed check if it cannot be lexed. source: C or C++
// text. Returns its comments, or none when lexing failed.
std::vector<Comment> lex(std::string_view source)
{
    auto result = findComments(source);
    CHECK(result.has_value());
    return result ? std::move(*result) : std::vector<Comment>{};
}

// Checks that source holds exactly one comment with the given kind and text.
// source: C or C++ text. kind, text: the expected comment. line: the calling test's line.
void checkOneComment(std::string_view source, CommentKind kind, std::string_view text, int line)
{
    std::vector<Comment> comments = lex(source);
    check(comments.size() == 1, "exactly one comment", __FILE__, line);
    if (comments.size() != 1)
        return;
    check(comments[0].kind == kind, "comment kind", __FILE__, line);
    check(commentText(source, comments[0]) == text, "comment text", __FILE__, line);
}

#define CHECK_ONE_COMMENT(source, kind, text) checkOneComment(source, kind, text, __LINE__)

void lineCommentInsideStringLiteralIsNotAComment()
{
    CHECK(lex(R"lex(const char* s = "// not a comment";)lex").empty());
}

void lineCommentInsideCharLiteralIsNotAComment()
{
    CHECK(lex(R"lex(int x = '//';)lex").empty());
}

void blockCommentStartInsideStringLiteralIsNotAComment()
{
    CHECK(lex(R"lex(const char* s = "/* not a comment";)lex").empty());
}

void blockCommentStartInsideCharLiteralIsNotAComment()
{
    CHECK(lex(R"lex(int x = '/*';)lex").empty());
}

void quoteCharLiteralBeforeLineCommentIsRecognized()
{
    CHECK_ONE_COMMENT(R"lex(char q = '"';  // after a quote character)lex", CommentKind::line, "// after a quote character");
}

void backslashStringLiteralBeforeLineCommentIsRecognized()
{
    CHECK_ONE_COMMENT(R"lex(const char* s = "\\";  // after a backslash string)lex", CommentKind::line, "// after a backslash string");
}

void escapedQuoteInsideStringDoesNotEndLiteral()
{
    CHECK_ONE_COMMENT(R"lex("a\"b" // real comment)lex", CommentKind::line, "// real comment");
}

void encodingPrefixesDoNotChangeStringLexing()
{
    CHECK_ONE_COMMENT(R"lex(auto a = u8"//x"; auto b = u"//y"; auto c = U"//z"; auto d = L"//w"; // trailing)lex", CommentKind::line, "// trailing");
}

void encodingPrefixesDoNotChangeCharLexing()
{
    CHECK_ONE_COMMENT(R"lex(auto a = u8'x'; auto b = u'y'; auto c = U'z'; auto d = L'w'; // trailing)lex", CommentKind::line, "// trailing");
}

// One separator each: with two, the apostrophes pair into a closed character literal and the test
// passes even when separators are not handled.
void digitSeparatorBeforeDigitIsNotACharLiteral()
{
    CHECK_ONE_COMMENT(R"lex(int x = 1'000; // c)lex", CommentKind::line, "// c");
}

void digitSeparatorBeforeLetterIsNotACharLiteral()
{
    CHECK_ONE_COMMENT(R"lex(int y = 0x1'F; // hex)lex", CommentKind::line, "// hex");
}

void rawStringWithCustomDelimiterProtectsCloseParenQuoteAndCommentMarkers()
{
    CHECK_ONE_COMMENT(R"rawtest(auto s = R"tag(has )" and /* and // inside)tag"; // real comment)rawtest", CommentKind::line, "// real comment");
}

void rawStringSpanningLinesIsOneLiteral()
{
    constexpr std::string_view source = R"rawtest(auto s = R"(line one
line two // not a comment
line three)"; // real comment)rawtest";
    CHECK_ONE_COMMENT(source, CommentKind::line, "// real comment");
}

void identifierEndingInRIsNotARawStringPrefix()
{
    constexpr std::string_view source = R"lex(auto s = FOOR"x" /* real block */ // real line)lex";
    std::vector<Comment> comments = lex(source);
    CHECK(comments.size() == 2);
    if (comments.size() != 2)
        return;
    CHECK(commentText(source, comments[0]) == "/* real block */");
    CHECK(commentText(source, comments[1]) == "// real line");
}

void blockCommentSpanningLinesIgnoresLineCommentMarker()
{
    CHECK_ONE_COMMENT("/* line one\n// not a real comment\nline three */\ncode;", CommentKind::block, "/* line one\n// not a real comment\nline three */");
}

void lineCommentIgnoresBlockCommentMarkers()
{
    CHECK_ONE_COMMENT("// look, /* not a block */ comment\ncode;", CommentKind::line, "// look, /* not a block */ comment");
}

void backslashNewlineContinuesLineComment()
{
    CHECK_ONE_COMMENT("// first \\\nsecond \\\nthird\ncode;", CommentKind::line, "// first \\\nsecond \\\nthird");
}

void unterminatedBlockCommentIsANamedError()
{
    auto result = findComments("code;\n/* never closes");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "unterminated /* comment starting at line 2");
}

void unterminatedRawStringIsANamedError()
{
    auto result = findComments("code;\nauto s = R\"(never closes");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "unterminated raw string starting at line 2");
}

void rawStringDelimiterWithASpaceIsANamedError()
{
    auto result = findComments("auto s = R\"a b(x)a b\";");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "invalid raw string delimiter at line 1");
}

void emptyInputHasNoComments()
{
    CHECK(lex("").empty());
}

// Real comments, a second fixture source beside the hand-written cases. They carry apostrophes
// inside comments (can't, don't, N'_), which must not start character literals.

void realBlockComment()
{
    // Verbatim from a real C source file.
    constexpr std::string_view source = R"cv1(/* True iff [vp.x, vp.x+vp.w) x [vp.y, vp.y+vp.h) lies entirely within
 * the target image. Compares in int64_t so negative offsets and the
 * signed/unsigned mix (x/y are int32_t, w/h and img->w/h are uint32_t)
 * can't overflow or misbehave under /W4. */)cv1";
    CHECK_ONE_COMMENT(source, CommentKind::block, source);
}

void realLineComments()
{
    // Verbatim from a real C++ header.
    constexpr std::string_view source = R"mat1(// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the
// Windows min/max macros don't collide with the min()/max() free functions below.)mat1";
    std::vector<Comment> comments = lex(source);
    CHECK(comments.size() == 2);
    if (comments.size() != 2)
        return;
    CHECK(commentText(source, comments[0]) == "// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the");
    CHECK(commentText(source, comments[1]) == "// Windows min/max macros don't collide with the min()/max() free functions below.");
}

void realFormulaComment()
{
    // Verbatim from a real C++ source file.
    constexpr std::string_view source = R"geom1(/* First derivative from the degree-1 basis (NURBS Book eq. 2.9):
       N'_{i,p}(t) = p/(k_{i+p}-k_i) N_{i,p-1}(t) - p/(k_{i+p+1}-k_{i+1}) N_{i+1,p-1}(t) */)geom1";
    CHECK_ONE_COMMENT(source, CommentKind::block, source);
}

// Comment-reflow units: grouping comments into units and paragraphs, and classifying protection.

// Finds the comment units in source, recording a failed check if it cannot be lexed.
std::vector<CommentUnit> lexUnits(std::string_view source)
{
    auto result = findCommentUnits(source);
    CHECK(result.has_value());
    return result ? std::move(*result) : std::vector<CommentUnit>{};
}

// The sole paragraph of source's sole comment unit. Records failed checks (at the calling test's
// line) if there is not exactly one unit holding exactly one paragraph; returns nothing then.
std::optional<Paragraph> soleParagraph(std::string_view source, int line)
{
    std::vector<CommentUnit> units = lexUnits(source);
    check(units.size() == 1, "exactly one comment unit", __FILE__, line);
    if (units.size() != 1)
        return std::nullopt;
    check(units[0].paragraphs.size() == 1, "exactly one paragraph", __FILE__, line);
    if (units[0].paragraphs.size() != 1)
        return std::nullopt;
    return units[0].paragraphs[0];
}

#define SOLE_PARAGRAPH(source) soleParagraph(source, __LINE__)

// --- Unit grouping ---

void lineRunSplitsWhenMarkerChanges()
{
    std::vector<CommentUnit> units = lexUnits("// a\n// b\n/// c\n");
    CHECK(units.size() == 2);
    if (units.size() != 2)
        return;
    CHECK(units[0].prefix == "//");
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 2);
    CHECK(units[1].prefix == "///");
    CHECK(units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1);
}

void lineRunSplitsWhenIndentationChanges()
{
    std::vector<CommentUnit> units = lexUnits("// a\n    // b\n");
    CHECK(units.size() == 2);
}

void trailingLineCommentIsExcludedFromUnits()
{
    std::vector<CommentUnit> units = lexUnits("// a\ncode(); // b\n// c\n");
    CHECK(units.size() == 2);
    if (units.size() != 2)
        return;
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1);
    if (units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1)
        CHECK(units[0].paragraphs[0].lines[0].text == "a");
    CHECK(units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1);
    if (units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1)
        CHECK(units[1].paragraphs[0].lines[0].text == "c");
}

void trailingBlockCommentIsExcludedFromUnits()
{
    std::vector<CommentUnit> units = lexUnits("code(); /* x */\n/* y */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1);
    if (units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1)
        CHECK(units[0].paragraphs[0].lines[0].text == "y");
}

void blockCommentWithCodeAfterCloseIsExcludedFromUnits()
{
    std::vector<CommentUnit> units = lexUnits("/* x */ code();\n/* y */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1);
    if (units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1)
        CHECK(units[0].paragraphs[0].lines[0].text == "y");
}

void backslashContinuedLineCommentIsExcludedAndEndsARun()
{
    std::vector<CommentUnit> units = lexUnits("// a\n// first \\\nsecond\n// b\n");
    CHECK(units.size() == 2);
    if (units.size() != 2)
        return;
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1);
    if (units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1)
        CHECK(units[0].paragraphs[0].lines[0].text == "a");
    CHECK(units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1);
    if (units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1)
        CHECK(units[1].paragraphs[0].lines[0].text == "b");
}

void oneLineBlockIsASingleUnit()
{
    std::vector<CommentUnit> units = lexUnits("/* single line text */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].kind == CommentKind::block);
    CHECK(units[0].opener == "/*");
    CHECK(units[0].prefix == "");
    CHECK(units[0].paragraphs.size() == 1);
    if (units[0].paragraphs.size() == 1) {
        CHECK(units[0].paragraphs[0].lines.size() == 1);
        if (units[0].paragraphs[0].lines.size() == 1)
            CHECK(units[0].paragraphs[0].lines[0].text == "single line text");
    }
}

void blockClosingOnItsOwnLineHasNoEmptyTrailingContentLine()
{
    std::vector<CommentUnit> units = lexUnits("/* text\n */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 1);
    if (units[0].paragraphs.size() == 1) {
        CHECK(units[0].paragraphs[0].lines.size() == 1);
        if (units[0].paragraphs[0].lines.size() == 1)
            CHECK(units[0].paragraphs[0].lines[0].text == "text");
    }
}

void blockClosingOnTheLastTextLineKeepsThatLinesText()
{
    std::vector<CommentUnit> units = lexUnits("/* first\n * last text */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].prefix == "*");
    CHECK(units[0].paragraphs.size() == 1);
    if (units[0].paragraphs.size() != 1)
        return;
    CHECK(units[0].paragraphs[0].lines.size() == 2);
    if (units[0].paragraphs[0].lines.size() == 2) {
        CHECK(units[0].paragraphs[0].lines[0].text == "first");
        CHECK(units[0].paragraphs[0].lines[1].text == "last text");
    }
}

void openerIsStarStarForDoubleStarOpener()
{
    std::vector<CommentUnit> units = lexUnits("/** doc */\n");
    CHECK(units.size() == 1);
    if (units.size() == 1)
        CHECK(units[0].opener == "/**");
}

void openerIsStarForTripleStarOpener()
{
    std::vector<CommentUnit> units = lexUnits("/*** banner ***/\n");
    CHECK(units.size() == 1);
    if (units.size() == 1)
        CHECK(units[0].opener == "/*");
}

// --- Paragraph splitting ---

void lineRunParagraphsSplitAtEmptyCommentLine()
{
    std::vector<CommentUnit> units = lexUnits("// first\n// second\n//\n// third\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 2);
    if (units[0].paragraphs.size() != 2)
        return;
    CHECK(units[0].paragraphs[0].lines.size() == 2);
    CHECK(units[0].paragraphs[1].lines.size() == 1);
    if (units[0].paragraphs[1].lines.size() == 1)
        CHECK(units[0].paragraphs[1].lines[0].text == "third");
}

void blockParagraphsSplitAtEmptyContinuationLine()
{
    std::vector<CommentUnit> units = lexUnits("/* first\n * second\n *\n * third\n */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 2);
    if (units[0].paragraphs.size() != 2)
        return;
    CHECK(units[0].paragraphs[0].lines.size() == 2);
    CHECK(units[0].paragraphs[1].lines.size() == 1);
    if (units[0].paragraphs[1].lines.size() == 1)
        CHECK(units[0].paragraphs[1].lines[0].text == "third");
}

// --- Protection: one test per category, with contrastive "left none" cases where the rule is
// subtle (indented +1 vs +2, one run of two spaces vs two runs, a label on the first line vs
// later). ---

void indentedByTwoColumnsIsProtected()
{
    auto paragraph = SOLE_PARAGRAPH("// text\n//   more\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::indented);
}

void indentedByOnlyOneColumnIsNotProtected()
{
    auto paragraph = SOLE_PARAGRAPH("// text\n//  more\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
}

void twoRunsOfDoubleSpacesAreProtectedAsTable()
{
    auto paragraph = SOLE_PARAGRAPH("// alpha  beta  gamma\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::table);
}

void oneRunOfDoubleSpacesIsNotProtected()
{
    auto paragraph = SOLE_PARAGRAPH("// alpha  beta gamma\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
}

void bannerProtectsATenCharRuler()
{
    auto paragraph = SOLE_PARAGRAPH("// ==========\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::banner);
}

void codeProtectsALineEndingInSemicolon()
{
    auto paragraph = SOLE_PARAGRAPH("// x = compute();\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::code);
}

void numberedProtectsADigitDotItem()
{
    auto paragraph = SOLE_PARAGRAPH("// 1. first step\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::numbered);
}

void introProtectsAColonBeforeABulletList()
{
    auto paragraph = SOLE_PARAGRAPH("// Rules:\n// - one\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::intro);
}

void bulletProtectsADashItem()
{
    auto paragraph = SOLE_PARAGRAPH("// - one item\n// - two item\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::bullet);
}

void urlProtectsAnHttpLink()
{
    auto paragraph = SOLE_PARAGRAPH("// see https://example.com/docs for details\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::url);
}

void labelWordOnFirstLineDoesNotProtect()
{
    // Verbatim from a real C++ header. NOTE is both the paragraph's first word and its first line,
    // so the label rule (which excludes the first line) does not fire; the paragraph is left
    // eligible for reflow.
    auto paragraph = SOLE_PARAGRAPH(
        "// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the\n"
        "// Windows min/max macros don't collide with the min()/max() free functions below.\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
}

void labelWordOnLaterLineProtects()
{
    auto paragraph = SOLE_PARAGRAPH("// continues here\n// NOTE: watch this\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::label);
}

void directiveLineProtectsEveryParagraphInTheUnit()
{
    std::vector<CommentUnit> units =
        lexUnits("// clang-format off\n//\n// prose paragraph that would otherwise be eligible for reflow\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 2);
    for (const Paragraph& p : units[0].paragraphs)
        CHECK(p.protection == Protection::directive);
}

void mixedContinuationPrefixProtectsEveryParagraphInTheUnit()
{
    // "gamma" is a genuine unprefixed line among star-prefixed ones (not merely a bare closing
    // "*/", which the prefix-style tally ignores as carrying no style of its own).
    std::vector<CommentUnit> units = lexUnits("/* alpha\n * beta\ngamma\n *\n * delta\n*/\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 2);
    for (const Paragraph& p : units[0].paragraphs)
        CHECK(p.protection == Protection::mixedPrefix);
}

// --- Hard breaks ---

void hardBreakNeedsAnEarlyLineThatEndsASentence()
{
    // Widths 13, 8, 37 (widest). Line 0 ends a sentence and its next word ("early") would have
    // fitted: a break. Line 1's next word ("x") would also have fitted, but "early" ends no
    // sentence: no break.
    auto paragraph = SOLE_PARAGRAPH("// ends here.\n// early\n// x aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n");
    if (!paragraph)
        return;
    CHECK(paragraph->breakAfter.size() == 3);
    if (paragraph->breakAfter.size() != 3)
        return;
    CHECK(paragraph->breakAfter[0] == true);
    CHECK(paragraph->breakAfter[1] == false);
    CHECK(paragraph->breakAfter[2] == false);
}

void closingTailDoesNotWidenTheWidestLine()
{
    // Widths to the end of the text: 11 and 12. "bb." ends a sentence, but "c" would only have
    // fitted if the closing " */" counted (width 15): no break.
    auto paragraph = SOLE_PARAGRAPH("/* aaaa bb.\n   c ddddddd */\n");
    if (!paragraph)
        return;
    CHECK(paragraph->breakAfter.size() == 2);
    if (paragraph->breakAfter.size() == 2)
        CHECK(paragraph->breakAfter[0] == false);
}

void realHardBreakAfterIndependentSentence()
{
    // Verbatim from a real C++ header.
    auto paragraph = SOLE_PARAGRAPH(
        "    /* Are these `count` points (2 <= count <= dim) affinely independent -- do\n"
        "       they span a (count-1)-dimensional affine subspace? begin() needs this for\n"
        "       the seed PREFIX, before it has kSimplexSize points and can call orient()\n"
        "       at all. In 2D there is exactly one prefix case, count == 2: two points\n"
        "       are independent iff they are distinct.\n"
        "       A 3D TetTraits must additionally answer count == 3 (the third point must\n"
        "       not be collinear with the first two), which is why this is a traits hook\n"
        "       rather than coordinate arithmetic inlined into DelaunayMesh. Exact\n"
        "       comparison, consistent with the rest of the predicate layer: no epsilon. */\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
    CHECK(paragraph->lines.size() == 9);
    if (paragraph->lines.size() != 9)
        return;
    CHECK(paragraph->lines[4].text == "are independent iff they are distinct.");
    CHECK(paragraph->breakAfter.size() == 9);
    if (paragraph->breakAfter.size() == 9) {
        CHECK(paragraph->breakAfter[4] == true);
        CHECK(paragraph->breakAfter[8] == false);
    }
}

void realHardBreakAfterFormulaColon()
{
    // Verbatim from a real C++ source file.
    auto paragraph = SOLE_PARAGRAPH(
        "    /* First derivative from the degree-1 basis (NURBS Book eq. 2.9):\n"
        "       N'_{i,p}(t) = p/(k_{i+p}-k_i) N_{i,p-1}(t) - p/(k_{i+p+1}-k_{i+1}) N_{i+1,p-1}(t) */\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
    CHECK(paragraph->lines.size() == 2);
    if (paragraph->lines.size() != 2)
        return;
    CHECK(paragraph->lines[0].text == "First derivative from the degree-1 basis (NURBS Book eq. 2.9):");
    CHECK(paragraph->breakAfter.size() == 2);
    if (paragraph->breakAfter.size() == 2) {
        CHECK(paragraph->breakAfter[0] == true);
        CHECK(paragraph->breakAfter[1] == false);
    }
}

// --- Real fixtures: doxygen and a table/diagram ---

void realDoxygenParamBlockIsProtected()
{
    // Verbatim from a real C header.
    std::vector<CommentUnit> units = lexUnits(
        "/** @brief Rotate q and k in place for positions pos0..pos0+T-1.\n"
        " *\n"
        " *  Exposed for `tests` only; the model calls it internally. A separate pass\n"
        " *  over q and k rather than something fused into attention, deliberately:\n"
        " *  attention is the largest hand-written kernel in the CUDA port and this\n"
        " *  does not touch it.\n"
        " *\n"
        " *  @param x    (B,T,H,HS) q with H=NH, or k with H=NKV\n"
        " *  @param pos0 absolute position of t=0. Not 0 with a KV cache\n"
        " *  @param inv  0 rotates by +angle, 1 by -angle (the backward)\n"
        " */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].opener == "/**");
    CHECK(units[0].prefix == "*");
    CHECK(units[0].paragraphs.size() == 3);
    if (units[0].paragraphs.size() != 3)
        return;
    CHECK(units[0].paragraphs[2].lines.size() == 3);
    CHECK(units[0].paragraphs[2].protection == Protection::doxygen);
}

void realNotationTableIsProtected()
{
    // Verbatim excerpt from a real C header: the "paper (spec)/code/is" table inside a longer /* */
    // block.
    std::vector<CommentUnit> units = lexUnits(
        "/*\n"
        " *   paper (spec)   code        is\n"
        " *   ------------   ---------   -----------------------------------------\n"
        " *   n              N, or B*T   rows: every position of every sequence\n"
        " *   d              C           model width, the residual stream\n"
        " *   d_h            HS = C/NH   head width\n"
        " *   h              NH          query heads\n"
        " */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 1);
    if (units[0].paragraphs.size() != 1)
        return;
    CHECK(units[0].paragraphs[0].lines.size() == 6);
    CHECK(units[0].paragraphs[0].protection == Protection::table);
}

// --- changedLines: Myers' line diff (design "Changed-lines mode", "Linear-space diff"). ---

// A single range covering any file's lines (design "Changed-lines mode": whole-file callers pass a
// range covering every line), for tests of reflowComments that predate ranges and are not about
// them.
constexpr LineRange wholeFileRange[] = { LineRange{ 1, std::numeric_limits<int>::max() } };

void identicalTextsHaveNoChangedLines()
{
    CHECK(changedLines("a\nb\nc\n", "a\nb\nc\n").empty());
}

void emptyBaseAgainstTrailingNewlineGivesOneRangeCoveringEveryLine()
{
    auto ranges = changedLines("", "a\nb\n");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 1 && ranges[0].last == 2));
}

void emptyBaseAgainstNoTrailingNewlineGivesOneRangeCoveringEveryLine()
{
    auto ranges = changedLines("", "a\nb");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 1 && ranges[0].last == 2));
}

void bothEmptyHaveNoChangedLines()
{
    CHECK(changedLines("", "").empty());
}

void finalNewlineAddedOrRemovedChangesNoLine()
{
    CHECK(changedLines("a\nb\n", "a\nb").empty());
    CHECK(changedLines("a\nb", "a\nb\n").empty());
}

void insertionGivesARangeOnlyOnTheInsertedLine()
{
    auto ranges = changedLines("a\nc\n", "a\nb\nc\n");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 2 && ranges[0].last == 2));
}

void deletionOnlyGivesNoRange()
{
    CHECK(changedLines("a\nb\nc\n", "a\nc\n").empty());
}

void replacementGivesARangeOnTheReplacedLine()
{
    auto ranges = changedLines("a\nX\nc\n", "a\nY\nc\n");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 2 && ranges[0].last == 2));
}

void twoSeparatedHunksGiveTwoRanges()
{
    auto ranges = changedLines("a\nb\nc\nd\ne\n", "a\nX\nc\nY\ne\n");
    CHECK(ranges.size() == 2);
    if (ranges.size() == 2) {
        CHECK((ranges[0].first == 2 && ranges[0].last == 2));
        CHECK((ranges[1].first == 4 && ranges[1].last == 4));
    }
}

// A 2-line deletion and a 3-line insertion at the same spot: distinct from a 1-for-1 replacement,
// this exercises that current's unmatched lines still coalesce into one range even when base and
// current's edited spans have different lengths.
void unequalInsertionAndDeletionAtTheSameSpotGiveOneRange()
{
    auto ranges = changedLines("a\nb\nc\nd\n", "a\nX\nY\nZ\nd\n");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 2 && ranges[0].last == 4));
}

// Property test (design "Tests" property 7, extended to changed-lines mode): checked against an
// O(N*M) dynamic-programming LCS reference on random inputs. seed: stated so a failure reproduces.
void changedLinesMatchesADynamicProgrammingLcsReferenceOnRandomInputs()
{
    constexpr unsigned seed = 20260910u;
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> lengthDist(0, 30);
    std::uniform_int_distribution<int> textDist(0, 2);
    constexpr std::string_view texts[] = { "alpha", "beta", "gamma" }; // only 3 values over <=30 lines: many ties

    for (int trial = 0; trial < 2000; ++trial) {
        int baseLen = lengthDist(rng);
        int curLen = lengthDist(rng);
        std::vector<std::string> baseLines, curLines;
        for (int i = 0; i < baseLen; ++i)
            baseLines.push_back(std::string(texts[static_cast<std::size_t>(textDist(rng))]));
        for (int i = 0; i < curLen; ++i)
            curLines.push_back(std::string(texts[static_cast<std::size_t>(textDist(rng))]));

        std::string base, current;
        for (const std::string& l : baseLines)
            base += l + "\n";
        for (const std::string& l : curLines)
            current += l + "\n";

        auto ranges = changedLines(base, current);

        for (std::size_t i = 0; i < ranges.size(); ++i) {
            CHECK(ranges[i].first <= ranges[i].last);
            CHECK(ranges[i].first >= 1);
            CHECK(ranges[i].last <= curLen);
            if (i > 0)
                CHECK(ranges[i].first > ranges[i - 1].last + 1); // ascending, non-overlapping, not adjacent
        }

        std::vector<bool> changed(static_cast<std::size_t>(curLen), false);
        for (const LineRange& r : ranges)
            for (int line = r.first; line <= r.last; ++line)
                changed[static_cast<std::size_t>(line - 1)] = true;

        std::vector<std::string> unchangedSeq;
        for (int i = 0; i < curLen; ++i)
            if (!changed[static_cast<std::size_t>(i)])
                unchangedSeq.push_back(curLines[static_cast<std::size_t>(i)]);

        // A subsequence check: greedily match unchangedSeq's lines, in order, against base's lines.
        std::size_t bi = 0;
        for (const std::string& line : unchangedSeq) {
            while (bi < baseLines.size() && baseLines[bi] != line)
                ++bi;
            CHECK(bi < baseLines.size());
            if (bi < baseLines.size())
                ++bi;
        }

        std::vector<std::vector<int>> dp(baseLines.size() + 1, std::vector<int>(curLines.size() + 1, 0));
        for (std::size_t i = 1; i <= baseLines.size(); ++i)
            for (std::size_t j = 1; j <= curLines.size(); ++j)
                dp[i][j] = baseLines[i - 1] == curLines[j - 1] ? dp[i - 1][j - 1] + 1 : std::max(dp[i - 1][j], dp[i][j - 1]);

        CHECK(static_cast<int>(unchangedSeq.size()) == dp[baseLines.size()][curLines.size()]);
    }
}

// Design "Linear-space diff": the basic algorithm's trace would need about (16,000+1)^2 4-byte ints
// (about 1 GB) for two 8,000-line texts with no line in common (the worst case for D, the number of
// differing lines); Myers' linear-space refinement needs only a few MB. A vector of (N+M)^2 ints
// filled inside changedLines, standing in for that trace, makes this test fail.
void changedLinesOnLargeDisjointTextsUsesLinearSpaceAndReportsItsTime()
{
    constexpr int lineCount = 8000;
    std::string base, current;
    for (int i = 0; i < lineCount; ++i)
        base += "base" + std::to_string(i) + "\n";
    for (int i = 0; i < lineCount; ++i)
        current += "current" + std::to_string(i) + "\n";

#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS before{};
    before.cb = sizeof(before);
    K32GetProcessMemoryInfo(GetCurrentProcess(), &before, sizeof(before));
#else
    struct rusage before{};
    getrusage(RUSAGE_SELF, &before);
#endif

    auto started = std::chrono::steady_clock::now();
    auto ranges = changedLines(base, current);
    auto elapsed = std::chrono::steady_clock::now() - started;

    // PeakWorkingSetSize and ru_maxrss are both a peak since process start (not an instantaneous
    // size), so before/after still isolates the growth this one call caused. ru_maxrss is kilobytes
    // on Linux (unlike PeakWorkingSetSize, already bytes); scaled up to compare.
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS after{};
    after.cb = sizeof(after);
    K32GetProcessMemoryInfo(GetCurrentProcess(), &after, sizeof(after));
    std::size_t beforeBytes = before.PeakWorkingSetSize;
    std::size_t afterBytes = after.PeakWorkingSetSize;
#else
    struct rusage after{};
    getrusage(RUSAGE_SELF, &after);
    std::size_t beforeBytes = static_cast<std::size_t>(before.ru_maxrss) * 1024;
    std::size_t afterBytes = static_cast<std::size_t>(after.ru_maxrss) * 1024;
#endif

    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 1 && ranges[0].last == lineCount));

    std::size_t grew = afterBytes > beforeBytes ? afterBytes - beforeBytes : 0;
    CHECK(grew < 64u * 1024 * 1024);

    double ms = std::chrono::duration<double, std::milli>(elapsed).count();
    std::fprintf(stderr, "changedLines on two %d-line disjoint texts: %.1f ms, working set grew %zu bytes\n", lineCount,
                 ms, grew);
}

// --- Comment reflow (design rule 6, 100 columns) ---

// Checks that reflowComments(source, wholeFileRange) succeeds and equals expected exactly.
void checkReflow(std::string_view source, std::string_view expected, int line)
{
    auto result = reflowComments(source, wholeFileRange);
    check(result.has_value(), "reflowComments succeeded", __FILE__, line);
    if (!result)
        return;
    check(*result == expected, "reflowComments result", __FILE__, line);
}

#define CHECK_REFLOW(source, expected) checkReflow(source, expected, __LINE__)

void lineRunJoinsIntoFewerLines()
{
    CHECK_REFLOW("// short\n// words\n", "// short words\n");
}

// A block whose opening line is bare: the paragraph's own first line already carries the "*"
// continuation style, so that same style is also the paragraph's first-output-line prefix.
void starBlockContinuationLineKeepsStarPrefix()
{
    CHECK_REFLOW("/*\n"
                 " * AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA "
                 "AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA */\n",
                 "/*\n"
                 " * AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA\n"
                 " * AAAAAAAAAA AAAAAAAAAA */\n");
}

// Same shape, but the block's continuation lines carry no "*": plain indentation is the prefix.
void unprefixedBlockContinuationLineKeepsPlainPrefix()
{
    CHECK_REFLOW("/*\n"
                 "   AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA "
                 "AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA */\n",
                 "/*\n"
                 "   AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA\n"
                 "   AAAAAAAAAA AAAAAAAAAA */\n");
}

// The paragraph starts on the block's own opening physical line: its first output line uses the
// opener bytes ("/* "), every later line the block's "*" continuation prefix. Also exercises a hard
// break (design rule 5): the original break after "three." survives the rewrap.
void paragraphOnBlocksFirstLineUsesOpenerThenContinuationPrefix()
{
    CHECK_REFLOW("/* one two three.\n"
                 " * BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB "
                 "BBBBBBBBBB BBBBBBBBBB */\n",
                 "/* one two three.\n"
                 " * BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB\n"
                 " * BBBBBBBBBB */\n");
}

// The author's early break at "short." (it ends a sentence, and its next word would have fitted) is
// kept: the fill never crosses it, so "next word here" joins the line after it, but not "short.".
void hardBreakIsKept()
{
    CHECK_REFLOW("// short.\n// next word here\n// aaaaaaaaaaaaaaaaaaaa\n",
                 "// short.\n// next word here aaaaaaaaaaaaaaaaaaaa\n");
}

// A word too long for an empty line still gets a line to itself; words are never split.
void wordLongerThanWidthIsAloneOnItsLine()
{
    CHECK_REFLOW("// short " + std::string(105, 'A') + " end\n",
                 "// short\n// " + std::string(105, 'A') + "\n// end\n");
}

// The " */" sharing the last line counts toward its 100 columns (design rule 6): here the last word
// does not fit alongside it, so the word moves to a new line and the tail follows it.
void closingTailForcesLastWordToNewLine()
{
    CHECK_REFLOW("/* " + std::string(90, 'X') + " ab cd */\n",
                 "/* " + std::string(90, 'X') + " ab\n   cd */\n");
}

void protectedParagraphIsUntouched()
{
    CHECK_REFLOW("// - first bullet item here\n// - second bullet item here\n",
                 "// - first bullet item here\n// - second bullet item here\n");
}

void codeOutsideCommentsIsUntouched()
{
    CHECK_REFLOW("int x = 1;\n// short\n// words\nint y = 2;\n", "int x = 1;\n// short words\nint y = 2;\n");
}

void tabInPrefixIsCopiedAsTab()
{
    CHECK_REFLOW("\t// short\n\t// words\n", "\t// short words\n");
}

// reflowComments of its own output returns it unchanged, on the three real fixtures below.
void idempotenceOnRealFixtures()
{
    std::string_view sources[] = {
        // Verbatim from a real C source file.
        "/* True iff [vp.x, vp.x+vp.w) x [vp.y, vp.y+vp.h) lies entirely within\n"
        " * the target image. Compares in int64_t so negative offsets and the\n"
        " * signed/unsigned mix (x/y are int32_t, w/h and img->w/h are uint32_t)\n"
        " * can't overflow or misbehave under /W4. */\n",
        // Verbatim from a real C++ header.
        "// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the\n"
        "// Windows min/max macros don't collide with the min()/max() free functions below.\n",
        // Verbatim from a real C++ header.
        "    /* Are these `count` points (2 <= count <= dim) affinely independent -- do\n"
        "       they span a (count-1)-dimensional affine subspace? begin() needs this for\n"
        "       the seed PREFIX, before it has kSimplexSize points and can call orient()\n"
        "       at all. In 2D there is exactly one prefix case, count == 2: two points\n"
        "       are independent iff they are distinct.\n"
        "       A 3D TetTraits must additionally answer count == 3 (the third point must\n"
        "       not be collinear with the first two), which is why this is a traits hook\n"
        "       rather than coordinate arithmetic inlined into DelaunayMesh. Exact\n"
        "       comparison, consistent with the rest of the predicate layer: no epsilon. */\n",
    };
    for (std::string_view source : sources) {
        auto once = reflowComments(source, wholeFileRange);
        CHECK(once.has_value());
        if (!once)
            continue;
        auto twice = reflowComments(*once, wholeFileRange);
        CHECK(twice.has_value());
        if (twice)
            CHECK(*twice == *once);
    }
}

// --- Golden cases: the design doc's three real examples, worked out by the rules (not copied from
// the doc, whose outputs predate rule 5's hard breaks and rule 6's " */" budget). ---

void reflowsRealBlockComment()
{
    // Verbatim from a real C source file.
    CHECK_REFLOW("/* True iff [vp.x, vp.x+vp.w) x [vp.y, vp.y+vp.h) lies entirely within\n"
                 " * the target image. Compares in int64_t so negative offsets and the\n"
                 " * signed/unsigned mix (x/y are int32_t, w/h and img->w/h are uint32_t)\n"
                 " * can't overflow or misbehave under /W4. */\n",
                 "/* True iff [vp.x, vp.x+vp.w) x [vp.y, vp.y+vp.h) lies entirely within the target image. "
                 "Compares in\n"
                 " * int64_t so negative offsets and the signed/unsigned mix (x/y are int32_t, w/h and "
                 "img->w/h are\n"
                 " * uint32_t) can't overflow or misbehave under /W4. */\n");
}

void reflowsRealLineComments()
{
    // Verbatim from a real C++ header.
    CHECK_REFLOW("// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the\n"
                 "// Windows min/max macros don't collide with the min()/max() free functions below.\n",
                 "// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the Windows "
                 "min/max\n"
                 "// macros don't collide with the min()/max() free functions below.\n");
}

void reflowsRealKeepsBreakAfterDistinctSentence()
{
    // Verbatim from a real C++ header. The break after "are independent iff they are distinct."
    // (design rule 5) must stay.
    CHECK_REFLOW("    /* Are these `count` points (2 <= count <= dim) affinely independent -- do\n"
                 "       they span a (count-1)-dimensional affine subspace? begin() needs this for\n"
                 "       the seed PREFIX, before it has kSimplexSize points and can call orient()\n"
                 "       at all. In 2D there is exactly one prefix case, count == 2: two points\n"
                 "       are independent iff they are distinct.\n"
                 "       A 3D TetTraits must additionally answer count == 3 (the third point must\n"
                 "       not be collinear with the first two), which is why this is a traits hook\n"
                 "       rather than coordinate arithmetic inlined into DelaunayMesh. Exact\n"
                 "       comparison, consistent with the rest of the predicate layer: no epsilon. */\n",
                 "    /* Are these `count` points (2 <= count <= dim) affinely independent -- do they span a\n"
                 "       (count-1)-dimensional affine subspace? begin() needs this for the seed PREFIX, before it has\n"
                 "       kSimplexSize points and can call orient() at all. In 2D there is exactly one prefix case,\n"
                 "       count == 2: two points are independent iff they are distinct.\n"
                 "       A 3D TetTraits must additionally answer count == 3 (the third point must not be collinear\n"
                 "       with the first two), which is why this is a traits hook rather than coordinate arithmetic\n"
                 "       inlined into DelaunayMesh. Exact comparison, consistent with the rest of the predicate layer:\n"
                 "       no epsilon. */\n");
}
// A block paragraph's continuation prefix comes from its own lines, not from another paragraph
// whose lines the reflow merges away; otherwise a second pass rewrites it (seen in a real C source
// file).
void continuationPrefixSurvivesASecondPass()
{
    constexpr std::string_view source = "/* one two\n"
                                        " * three\n"
                                        " *\n"
                                        " *   - a bullet item that is protected\n"
                                        " *\n"
                                        " * alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi omicron pi rho sigma tau\n"
                                        " * upsilon phi chi psi omega */\n";
    auto once = reflowComments(source, wholeFileRange);
    CHECK(once.has_value());
    if (!once)
        return;
    auto twice = reflowComments(*once, wholeFileRange);
    CHECK(twice.has_value());
    if (twice)
        CHECK(*twice == *once);
}

// --- reflowComments' ranges (design "Changed-lines mode"). ---

// Two paragraphs, each on its own line-comment run so a blank source line separates them; a range
// touching only the second paragraph's last line still reflows that whole paragraph (design
// "Changed-lines mode" reflows the paragraphs that overlap a range), and the first stays untouched.
void reflowRangeTouchingOnlyTheSecondParagraphsLastLineReflowsOnlyIt()
{
    std::string_view source = "// alpha one\n"
                              "// alpha two\n"
                              "\n"
                              "// beta one\n"
                              "// beta two\n";
    LineRange ranges[] = { { 5, 5 } };
    auto result = reflowComments(source, ranges);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "// alpha one\n// alpha two\n\n// beta one beta two\n");
}

void reflowWithEmptyRangesChangesNothing()
{
    std::string_view source = "// alpha one\n"
                              "// alpha two\n"
                              "\n"
                              "// beta one\n"
                              "// beta two\n";
    auto result = reflowComments(source, std::span<const LineRange>());
    CHECK(result.has_value());
    if (result)
        CHECK(*result == source);
}

// Runs `git -C directory <args...>`, checking it started and exited 0. directory: its `-C` target.
// args: the arguments after "-C directory". line: the calling test's line, for CHECK's location.
// Returns stdout.
std::string runGit(const std::string& directory, std::vector<std::string> args, int line)
{
    std::vector<std::string> full = { "-C", directory };
    full.insert(full.end(), args.begin(), args.end());
    auto result = runProcess("git", full, "");
    check(result.has_value(), "git ran", __FILE__, line);
    if (!result)
        return std::string();
    check(result->exitCode == 0, "git exit 0", __FILE__, line);
    return result->out;
}

// Stages files and commits them in the repository at directory, with no signing, the identity t@t,
// and no line-ending conversion, so a fixture's bytes are what HEAD holds. files: git add's
// arguments. message: the commit message. line: as for runGit.
void commitFiles(const std::string& directory, std::vector<std::string> files, const std::string& message, int line)
{
    std::vector<std::string> add = { "-c", "core.autocrlf=false", "add" };
    add.insert(add.end(), files.begin(), files.end());
    runGit(directory, add, line);
    runGit(directory,
           { "-c", "core.autocrlf=false", "-c", "commit.gpgsign=false", "-c", "user.email=t@t", "-c", "user.name=t",
             "commit", "-q", "-m", message },
           line);
}

// Makes directory a repository whose one commit holds files, written beforehand. Arguments as for
// commitFiles.
void makeRepository(const std::string& directory, std::vector<std::string> files, const std::string& message, int line)
{
    runGit(directory, { "-c", "core.autocrlf=false", "init", "-q" }, line);
    commitFiles(directory, std::move(files), message, line);
}

// Runs body with the process's current directory set to dir, then restores it: needed because
// `forge format --all` resolves listTrackedFiles' "." (and listChangedFiles' "." in the bare form)
// against the process's actual working directory. dir: the directory to switch to.
template <typename Body>
void withCurrentDirectory(const std::string& dir, Body body)
{
#ifdef _WIN32
    wchar_t previous[MAX_PATH];
    DWORD length = GetCurrentDirectoryW(MAX_PATH, previous);
    CHECK(length != 0);
    CHECK(SetCurrentDirectoryW(utf8ToUtf16(dir).c_str()) != 0);
    body();
    CHECK(SetCurrentDirectoryW(previous) != 0);
#else
    char previous[PATH_MAX];
    CHECK(getcwd(previous, sizeof(previous)) != nullptr);
    CHECK(chdir(dir.c_str()) == 0);
    body();
    CHECK(chdir(previous) == 0);
#endif
}

// --- forge format: clang-format + comment reflow fixpoint, and atomic file writes (design "Per
// file", "Style", "Tests"). ---

// Misformatted, comment-free C++ that clang-format's own pass changes and then stabilizes in one
// further pass (checked once, in clangFormatChangesAreApplied); reused as the formatFile fixtures'
// starting content so those tests also exercise a real reformat.
constexpr std::string_view misformattedCpp = "int foo(int x,int y){\nif(x>y){\nreturn x;\n}\nreturn y;\n}\n";

void clangFormatChangesAreApplied(std::string_view clangFormat)
{
    std::string_view fileName = "misformatted.cpp";
    std::vector<std::string> args = { "--style=" + std::string(formatStyle), "--assume-filename=" + std::string(fileName) };
    auto direct = runProcess(clangFormat, args, misformattedCpp);
    CHECK(direct.has_value());
    if (!direct)
        return;
    CHECK(direct->exitCode == 0);
    auto result = formatText(clangFormat, formatStyle, fileName, misformattedCpp, "");
    CHECK(result.has_value());
    if (result) {
        CHECK(*result == direct->out);
        CHECK(*result != misformattedCpp);
    }
}

// clang-format 23.1.1 reads "ReflowComments: false" as Never and then moves a block comment's first
// line without its continuation lines: 8 misaligned block comments on the four repos' 124 files,
// against 2 in the inputs and under 17.0.3. The embedded style's IndentOnly moves them together
// (inspect design, "LLVM 23.1.1").
void formatStyleKeepsBlockCommentContinuationAligned(std::string_view clangFormat)
{
    std::vector<std::string> args = { "--style=" + std::string(formatStyle), "--assume-filename=comment.c" };
    auto result = runProcess(clangFormat, args, "int f(int n)\n{\n/* Explains the return,\n * over two lines. */\n    return n;\n}\n");
    CHECK(result.has_value());
    if (!result)
        return;
    CHECK(result->exitCode == 0);
    CHECK(result->out == "int f(int n)\n{\n    /* Explains the return,\n     * over two lines. */\n    return n;\n}\n");
}

// IndentOnly alone also rewrites "//x" as "// x" (seen on Performance's commented-out code); the
// embedded style's SpacesInLineCommentPrefix keeps a line comment's prefix as written, as
// ReflowComments: false did under 17.0.3.
void formatStyleKeepsLineCommentPrefixAsWritten(std::string_view clangFormat)
{
    std::string_view source = "int h(void)\n{\n    //x is kept as written\n    return 0;\n}\n";
    std::vector<std::string> args = { "--style=" + std::string(formatStyle), "--assume-filename=comment.c" };
    auto result = runProcess(clangFormat, args, source);
    CHECK(result.has_value());
    if (!result)
        return;
    CHECK(result->exitCode == 0);
    CHECK(result->out == source);
}

// clang-format adds an end comment to a namespace longer than one line, and with the style's
// SpacesInLineCommentPrefix minimum at 0, 23.1.1 writes it as "} //namespace" (seen in a real C++
// test file). The embedded style adds none, so clang-format writes no comment text of its own
// (inspect design, "LLVM 23.1.1").
void formatStyleAddsNoNamespaceEndComment(std::string_view clangFormat)
{
    std::string_view source = "namespace {\nint x = 0;\nint y = 1;\n}\n";
    std::vector<std::string> args = { "--style=" + std::string(formatStyle), "--assume-filename=namespace.cpp" };
    auto result = runProcess(clangFormat, args, source);
    CHECK(result.has_value());
    if (!result)
        return;
    CHECK(result->exitCode == 0);
    CHECK(result->out == source);
}

// clang-format alone leaves this already-tidy two-line comment untouched (the embedded style only
// re-indents comments); joining it to one line only happens if the reflow pass also ran.
void reflowAppliesAfterClangFormat(std::string_view clangFormat)
{
    auto result = formatText(clangFormat, formatStyle, "reflow.cpp", "// short\n// words\n", "");
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "// short words\n");
}

// From a real C header: the aligned short `case` lines the design names as needing clang-format's
// own pass 2 (design "Per file", "Why 3 passes"), cut to the smallest excerpt that still needs it
// [verified against the real pinned clang-format: pass 1 moves "break;" to its own line under
// CVREF_OP_SMOOTH, pass 2 also re-aligns the other case bodies and is then stable] and wrapped in a
// function so it parses.
void textNeedingASecondPassSettles(std::string_view clangFormat)
{
    std::string_view fileName = "cv_field_inl_excerpt.cpp";
    std::string_view source = "void f()\n"
                              "{\n"
                              "    switch (s[i].op) {\n"
                              "    case CVREF_OP_UNION:  v = fminf(reg[s[i].a],  reg[s[i].b]); break;\n"
                              "    case CVREF_OP_SUB:    v = fmaxf(reg[s[i].a], -reg[s[i].b]); break;\n"
                              "    case CVREF_OP_SMOOTH: v = cvref_smin(reg[s[i].a], reg[s[i].b],\n"
                              "                                         s[i].imm[0]);          break;\n"
                              "    case CVREF_OP_INTERSECT: v = fmaxf(reg[s[i].a], reg[s[i].b]); break;\n"
                              "    case CVREF_OP_SHELL:     v = fabsf(reg[s[i].a]) - s[i].imm[0]; break;\n"
                              "    }\n"
                              "}\n";
    auto once = formatText(clangFormat, formatStyle, fileName, source, "");
    CHECK(once.has_value());
    if (!once)
        return;
    CHECK(*once != source);
    auto twice = formatText(clangFormat, formatStyle, fileName, *once, "");
    CHECK(twice.has_value());
    if (twice)
        CHECK(*twice == *once);
}

void driftGivesNonConvergenceError()
{
    setChildMode("drift");
    auto result = formatText(testExecutablePath(), formatStyle, "drift.cpp", "int x = 1;\n", "");
    setChildMode("");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "did not converge after 3 passes: drift.cpp");
}

void failGivesTheClangFormatErrorWithItsStderr()
{
    setChildMode("fail");
    auto result = formatText(testExecutablePath(), formatStyle, "fail.cpp", "int x = 1;\n", "");
    setChildMode("");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "clang-format failed on fail.cpp: exit 3: fail: pretend clang-format failure");
}

// --- formatText's changed-lines mode against a real HEAD version (design "Changed-lines mode").
// ---

void formatTextWithBaseEqualToCurrentReturnsCurrentWithoutRunningClangFormat(std::string_view clangFormat)
{
    auto result = formatText(clangFormat, formatStyle, "unchanged.cpp", misformattedCpp, misformattedCpp);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == misformattedCpp);

    // No line differs from base, so clang-format is never run: even a path that does not exist
    // gives no error.
    auto resultBadPath =
        formatText("definitely-does-not-exist-forge-test-binary.exe", formatStyle, "unchanged.cpp", misformattedCpp, misformattedCpp);
    CHECK(resultBadPath.has_value());
    if (resultBadPath)
        CHECK(*resultBadPath == misformattedCpp);
}

// One misformatted line inserted into an otherwise-misformatted base: only the inserted line is
// formatted; base's own (still misformatted) lines are byte-identical in the output.
void formatTextFormatsOnlyAnInsertedMisformattedLine(std::string_view clangFormat)
{
    std::string_view base = "int a=1;\nint b=2;\n";
    std::string_view current = "int a=1;\nint c=3;\nint b=2;\n";
    auto result = formatText(clangFormat, formatStyle, "inserted.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "int a=1;\nint c = 3;\nint b=2;\n");
}

// Two comment paragraphs; only the second is edited from base. The edited one is reflowed; the
// unchanged one, though equally eligible, stays exactly as base had it (still two lines).
void formatTextReflowsOnlyTheParagraphContainingAnEditedLine(std::string_view clangFormat)
{
    std::string_view base = "// keep alpha\n"
                            "// keep beta\n"
                            "\n"
                            "// change gamma\n"
                            "// change delta\n";
    std::string_view current = "// keep alpha\n"
                               "// keep beta\n"
                               "\n"
                               "// change GAMMA\n"
                               "// change delta\n";
    auto result = formatText(clangFormat, formatStyle, "reflow_scope.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "// keep alpha\n// keep beta\n\n// change GAMMA change delta\n");
}

// A deletion-only edit gives no ranges at all, so nothing runs, even though both remaining lines
// are themselves misformatted.
void formatTextOnADeletionOnlyEditReturnsCurrentUnchanged(std::string_view clangFormat)
{
    std::string_view base = "int a=1;\nint b=2;\nint c=3;\n";
    std::string_view current = "int a=1;\nint c=3;\n"; // "int b=2;" deleted
    auto result = formatText(clangFormat, formatStyle, "deletion_only.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == current);
}

// clang-format splits an edited "int a; int b;" line into two, shifting every later line down by
// one; the edited comment paragraph right after it is still found and reflowed. Ranges taken before
// clang-format ran would find it too; the blank-lines test below is the one that needs them
// recomputed.
void formatTextRecomputesRangesAfterClangFormatShiftsLines(std::string_view clangFormat)
{
    std::string_view base = "int keep_before;\n"
                            "int placeholder;\n"
                            "// old comment\n"
                            "// paragraph here\n"
                            "int keep_after;\n";
    std::string_view current = "int keep_before;\n"
                               "int a; int b;\n"
                               "// new comment\n"
                               "// paragraph edit\n"
                               "int keep_after;\n";
    auto result = formatText(clangFormat, formatStyle, "shift.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "int keep_before;\nint a;\nint b;\n// new comment paragraph edit\nint keep_after;\n");
}

// The embedded style keeps at most 2 blank lines, so clang-format turns 4 inserted blank lines into
// 2 and the unchanged paragraph after them moves up 2 lines. Ranges taken before clang-format ran
// would then cover that paragraph and reflow it; ranges recomputed against clang-format's output
// (design "Changed-lines mode") leave it as base had it.
void formatTextLeavesAnUnchangedParagraphAloneWhenClangFormatRemovesLinesBeforeIt(std::string_view clangFormat)
{
    std::string_view base = "int x;\n"
                            "// alpha one\n"
                            "// alpha two\n"
                            "int y;\n";
    std::string_view current = "int x;\n"
                               "\n"
                               "\n"
                               "\n"
                               "\n"
                               "// alpha one\n"
                               "// alpha two\n"
                               "int y;\n";
    auto result = formatText(clangFormat, formatStyle, "blank_lines.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "int x;\n\n\n// alpha one\n// alpha two\nint y;\n");
}

#ifdef _WIN32
// Design "Command-line length": every other line of an 8,000-line file changed gives too many
// --lines arguments for Windows' command line. Windows only: the ubuntu-24.04 runner accepted 4 MB
// of arguments, far more than a file's --lines reach, and a failed spawn on Linux takes the path
// nonexistentProgramIsANamedError covers.
void formatTextWithMoreRangesThanFitOnACommandLineGivesANamedErrorWithNoCrash(std::string_view clangFormat)
{
    constexpr int lineCount = 8000;
    std::string base, current;
    for (int i = 0; i < lineCount; ++i) {
        base += "int line" + std::to_string(i) + " = 0;\n";
        current += i % 2 == 0 ? "int line" + std::to_string(i) + " = 1;\n" : "int line" + std::to_string(i) + " = 0;\n";
    }
    auto result = formatText(clangFormat, formatStyle, "toolong.cpp", current, base);
    CHECK(!result.has_value());
    if (!result) {
        CHECK(result.error().starts_with("toolong.cpp: "));
        std::fprintf(stderr, "more ranges than fit on a command line give: %s\n", result.error().c_str());
    }
}
#endif

// The path separator this platform's fixture paths join with; makeTempDir's result already ends
// with one, so a name appended to it needs no separator of its own unless it is itself a directory
// that later gets its own children.
#ifdef _WIN32
constexpr std::string_view pathSeparator = "\\";
#else
constexpr std::string_view pathSeparator = "/";
#endif

// A fresh, empty directory under the system temp path, unique per call (design "Tests",
// formatFile), as a UTF-8 path ending in pathSeparator.
#ifdef _WIN32
// Names are <process id>-<counter>, so a name that exists, left by an earlier run whose process had
// the same id, is skipped.
std::string makeTempDir()
{
    wchar_t base[MAX_PATH];
    DWORD length = GetTempPathW(MAX_PATH, base);
    CHECK(length != 0);
    static int counter = 0;
    std::string prefix =
        utf16ToUtf8(std::wstring_view(base, length)) + "forge-format-test-" + std::to_string(GetCurrentProcessId()) + "-";
    std::string dir;
    BOOL created = FALSE;
    do {
        dir = prefix + std::to_string(++counter) + "\\";
        created = CreateDirectoryW(utf8ToUtf16(dir).c_str(), nullptr);
    } while (!created && GetLastError() == ERROR_ALREADY_EXISTS);
    CHECK(created != 0);
    return dir;
}
#else
// mkdtemp both picks a unique name and creates the directory atomically, so unlike the Windows
// retry loop above, no separate existence check or counter is needed here.
std::string makeTempDir()
{
    const char* tmpdir = std::getenv("TMPDIR");
    std::string base = (tmpdir != nullptr && *tmpdir != '\0') ? tmpdir : "/tmp";
    std::string templatePath = base + "/forge-format-test-XXXXXX";
    std::vector<char> buffer(templatePath.begin(), templatePath.end());
    buffer.push_back('\0');
    char* dir = mkdtemp(buffer.data());
    CHECK(dir != nullptr);
    return dir != nullptr ? std::string(dir) + "/" : std::string();
}
#endif

// The non-"." ".." entries directly inside dir.
#ifdef _WIN32
std::vector<std::string> filesInDir(const std::string& dir)
{
    std::vector<std::string> names;
    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileW(utf8ToUtf16(dir + "*").c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE)
        return names;
    do {
        std::string name = utf16ToUtf8(data.cFileName);
        if (name != "." && name != "..")
            names.push_back(name);
    } while (FindNextFileW(handle, &data));
    FindClose(handle);
    return names;
}
#else
std::vector<std::string> filesInDir(const std::string& dir)
{
    std::vector<std::string> names;
    DIR* handle = opendir(dir.c_str());
    if (handle == nullptr)
        return names;
    dirent* entry;
    while ((entry = readdir(handle)) != nullptr) {
        std::string name = entry->d_name;
        if (name != "." && name != "..")
            names.push_back(name);
    }
    closedir(handle);
    return names;
}
#endif

// Deletes dir and everything under it: the fixtures and git repositories the tests created. dir:
// ends with pathSeparator.
#ifdef _WIN32
// A read-only file (git writes its object files read-only) is made writable first; a directory link
// is removed, not followed.
void removeAll(const std::string& dir)
{
    for (const std::string& name : filesInDir(dir)) {
        std::string path = dir + name;
        std::wstring widePath = utf8ToUtf16(path);
        DWORD attributes = GetFileAttributesW(widePath.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
                RemoveDirectoryW(widePath.c_str());
            else
                removeAll(path + "\\");
            continue;
        }
        SetFileAttributesW(widePath.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(widePath.c_str());
    }
    RemoveDirectoryW(utf8ToUtf16(dir).c_str());
}
#else
// POSIX needs write permission on the containing directory to delete an entry, not write permission
// on the entry itself, so (unlike Windows) a read-only fixture file needs no special handling here.
void removeAll(const std::string& dir)
{
    std::error_code error;
    std::filesystem::remove_all(dir, error);
}
#endif

// Creates or overwrites path with bytes exactly: fixture setup, not the atomic-write path under
// test.
#ifdef _WIN32
void writeFixture(const std::string& path, std::string_view bytes)
{
    HANDLE handle =
        CreateFileW(utf8ToUtf16(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(handle != INVALID_HANDLE_VALUE);
    if (handle == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(handle);
}
#else
void writeFixture(const std::string& path, std::string_view bytes)
{
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    if (fd < 0)
        return;
    ssize_t written = write(fd, bytes.data(), bytes.size());
    CHECK(written == static_cast<ssize_t>(bytes.size()));
    close(fd);
}
#endif

// Where a snapshot with one volume keeps its first entry: the 40-byte header, then one 24-byte
// volume.
constexpr std::size_t seekFirstEntry = 40 + 24;

// A snapshot of paths on C:, each given a distinct file ID, with that volume's journal state.
std::expected<std::string, std::string> seekIndexOnC(const std::vector<std::string>& paths, std::uint64_t timestamp)
{
    std::vector<SeekName> names;
    for (const auto& path : paths) names.push_back({ path, names.size() + 1 });
    return makeSeekIndex(names, std::vector<SeekVolume>{ { 'C', 77, 1000 } }, timestamp);
}

// snapshot with the byte at index at replaced by value: one field damaged, everything else intact.
std::string seekDamaged(std::string snapshot, std::size_t at, char value)
{
    snapshot[at] = value;
    return snapshot;
}

void seekSnapshotsCarryFileIdsAndVolumeCheckpoints()
{
    // Two names share an ID: hard links. The D: name sorts last although it is given first.
    const std::vector<SeekName> names{ { "D:\\data\\b.txt", 9 },
                                       { "C:\\work\\a.txt", 0x0001000000000005ull },
                                       { "C:\\work\\alias.txt", 0x0001000000000005ull } };
    const std::vector<SeekVolume> volumes{ { 'C', 0x01d629ffe712f85cull, 22869759896ll }, { 'D', 5, 0 } };
    auto snapshot = makeSeekIndex(names, volumes, 99);
    CHECK(snapshot.has_value());
    if (!snapshot) return;
    auto read = readSeekIndex(*snapshot);
    CHECK(read.has_value());
    if (read) {
        CHECK(read->timestamp == 99);
        CHECK(read->volumes == volumes);
        CHECK(read->names == std::vector<SeekName>({ names[1], names[2], names[0] }));
    }
    auto found = searchSeekIndex(*snapshot, "b.txt", 5, 1);
    CHECK(found && *found == std::vector<std::string>{ "D:\\data\\b.txt" });

    // A name on a volume with no checkpoint could never be brought up to date.
    CHECK(!makeSeekIndex(names, std::vector<SeekVolume>{ volumes[0] }, 1));
    CHECK(!makeSeekIndex(names, std::vector<SeekVolume>{ volumes[0], volumes[1], volumes[0] }, 1));
    CHECK(!makeSeekIndex(names, std::vector<SeekVolume>{ { 'c', 1, 1 }, volumes[1] }, 1));
    CHECK(!makeSeekIndex(names, std::vector<SeekVolume>{ { 'C', 1, -1 }, volumes[1] }, 1));
    // One path given twice keeps the lower ID, in either order.
    for (auto ids : { std::pair<std::uint64_t, std::uint64_t>{ 7, 3 }, { 3, 7 } }) {
        auto twice = makeSeekIndex(std::vector<SeekName>{ { "C:\\x", ids.first }, { "C:\\x", ids.second } },
                                   std::vector<SeekVolume>{ volumes[0] }, 1);
        auto once = twice ? readSeekIndex(*twice) : std::expected<SeekSnapshot, std::string>(std::unexpected("not built"));
        CHECK(once && once->names.size() == 1 && once->names[0].id == 3);
    }
    // A path may spell its drive in lower case; the volume is still C.
    CHECK(makeSeekIndex(std::vector<SeekName>{ { "c:\\x", 1 } }, std::vector<SeekVolume>{ volumes[0] }, 1).has_value());

    // A format 1 snapshot has no IDs; it is refused with the way to rebuild, not searched.
    std::string old = *snapshot;
    old[7] = '1';
    auto refused = searchSeekIndex(old, "a", 5, 1);
    CHECK(!refused && refused.error().find("--index") != std::string::npos);

    // Where the first entry's path starts, read from that entry: its fourth byte is the 'w' of
    // "work".
    std::uint64_t firstPath = 0;
    std::memcpy(&firstPath, snapshot->data() + 40 + 2 * 24, sizeof(firstPath));
    CHECK(firstPath + 3 < snapshot->size() && (*snapshot)[static_cast<std::size_t>(firstPath) + 3] == 'w');
    for (auto [at, value] : { std::pair<std::size_t, char>{ 32, 27 }, // 27 volumes: more than the file holds
                              { 32, 1 },                              // one volume: D:'s entries lose theirs
                              { 40, 'c' },                            // a drive that is not A..Z
                              { 40 + 24, 'C' },                       // the second volume repeats the first
                              { 40 + 16 + 7, '\x80' },                // a negative checkpoint
                              // D: becomes E:, a valid table, but D:'s entry is then on no volume
                              // in it.
                              { 40 + 24, 'E' },
                              // Entries are in path order, which catching up relies on to find what
                              // is below a directory by bisection. "work" becomes `zork`, after the
                              // next path.
                              { static_cast<std::size_t>(firstPath) + 3, 'z' } }) {
        if (at >= snapshot->size()) continue;
        std::string damaged = seekDamaged(*snapshot, at, value);
        CHECK(!searchSeekIndex(damaged, "a", 5, 1));
        CHECK(!readSeekIndex(damaged));
    }

    // Two records for C: are refused even when no entry is left without a volume: which checkpoint
    // would C: be complete up to? Above, the repeat also orphaned D:'s entry; here nothing is on
    // D:.
    auto onlyC = makeSeekIndex(std::vector<SeekName>{ names[1] }, volumes, 1);
    CHECK(onlyC && searchSeekIndex(*onlyC, "a", 5, 1) && !searchSeekIndex(seekDamaged(*onlyC, 40 + 24, 'C'), "a", 5, 1));

    // Cut short at every length, each copy ending at an inaccessible page: a count or offset
    // believed before it is checked against the size reads past the end and crashes the tests.
    for (std::size_t length = 0; length < snapshot->size(); ++length) {
        GuardedBuffer cut(std::string_view(*snapshot).substr(0, length));
        CHECK(!searchSeekIndex(cut.bytes(), "a", 5, 1));
        CHECK(!readSeekIndex(cut.bytes()));
    }
}

// A filesystem on C: reduced to what forge seek indexes: names with file IDs, directories, hard
// links, and directories whose contents the user may not list. Every operation records the IDs an
// NTFS journal would report for it, and no others: renaming a directory touches that directory, not
// what is inside it. listing() is what a fresh index would hold, so it is the reference that
// applySeekChanges on an older listing must reproduce.
struct SeekModel {
    std::map<std::string, std::uint64_t> paths; // every name, files and directories alike
    std::set<std::uint64_t> directories;
    std::set<std::uint64_t> denied; // directories whose contents are not listable
    std::vector<SeekChange> touched;
    std::uint64_t nextId = 100;

    static bool under(std::string_view path, std::string_view directory)
    {
        return path.size() > directory.size() && path.starts_with(directory) && path[directory.size()] == '\\';
    }

    // Whether no directory above path refuses listing. The name of a denied directory is itself
    // visible.
    bool visible(std::string_view path) const
    {
        for (const auto& [other, id] : paths)
            if (denied.contains(id) && under(path, other)) return false;
        return true;
    }

    std::uint64_t create(const std::string& path, bool directory = false)
    {
        std::uint64_t id = nextId++;
        paths[path] = id;
        if (directory) directories.insert(id);
        touched.push_back({ id, false });
        return id;
    }

    void link(const std::string& existing, const std::string& added)
    {
        paths[added] = paths.at(existing);
        touched.push_back({ paths.at(existing), false });
    }

    // Removes one name; a directory takes everything inside it along, each with its own record.
    void remove(const std::string& path)
    {
        std::vector<std::string> inside;
        for (const auto& [other, id] : paths)
            if (under(other, path)) inside.push_back(other);
        for (auto name = inside.rbegin(); name != inside.rend(); ++name) remove(*name);
        std::uint64_t id = paths.at(path);
        touched.push_back({ id, false });
        paths.erase(path);
        directories.erase(id);
        denied.erase(id);
    }

    // Moves one name; what is inside a directory moves with it and is not recorded.
    void rename(const std::string& from, const std::string& to)
    {
        if (paths.contains(to)) remove(to);
        std::map<std::string, std::uint64_t> moved;
        for (const auto& [other, id] : paths)
            if (other == from || under(other, from)) moved[to + other.substr(from.size())] = id;
        std::erase_if(paths, [&](const auto& item) { return item.first == from || under(item.first, from); });
        paths.insert(moved.begin(), moved.end());
        touched.push_back({ paths.at(to), false });
    }

    // A permission change on a directory: the journal reports it as a security change.
    void setDenied(const std::string& directory, bool refuse)
    {
        std::uint64_t id = paths.at(directory);
        if (refuse) denied.insert(id);
        else denied.erase(id);
        touched.push_back({ id, true });
    }

    std::vector<SeekName> listing() const
    {
        std::vector<SeekName> names;
        for (const auto& [path, id] : paths)
            if (visible(path)) names.push_back({ path, id });
        return names;
    }

    std::optional<SeekResolved> resolve(std::uint64_t id) const
    {
        SeekResolved resolved{ {}, directories.contains(id) };
        for (const auto& [path, other] : paths)
            if (other == id && visible(path)) resolved.paths.push_back(path);
        if (resolved.paths.empty()) return std::nullopt;
        return resolved;
    }

    std::vector<SeekName> walk(std::string_view directory) const
    {
        std::vector<SeekName> names;
        for (const auto& [path, id] : paths)
            if (under(path, directory) && visible(path)) names.push_back({ path, id });
        return names;
    }

    // The listing before `change`, brought up to date with only the IDs `change` touched.
    std::vector<SeekName> caughtUp(const std::function<void(SeekModel&)>& change)
    {
        std::vector<SeekName> before = listing();
        touched.clear();
        change(*this);
        return applySeekChanges('C', before, touched, [&](std::uint64_t id) { return resolve(id); }, [&](std::string_view directory) { return walk(directory); });
    }
};

// C:\work with two files and a subdirectory, C:\workshop beside it (a name that only shares a
// prefix with C:\work), and C:\other.
SeekModel seekModelFixture()
{
    SeekModel model;
    model.create("C:\\work", true);
    model.create("C:\\work\\a.txt");
    model.create("C:\\work\\b.txt");
    model.create("C:\\work\\sub", true);
    model.create("C:\\work\\sub\\deep.txt");
    model.create("C:\\workshop", true);
    model.create("C:\\workshop\\tool.txt");
    model.create("C:\\other", true);
    model.create("C:\\other\\c.txt");
    return model;
}

void seekChangesBringAnOldListingUpToDate()
{
    // Each case changes the fixture; the old listing plus the touched IDs must give the new
    // listing.
    const std::vector<std::pair<const char*, std::function<void(SeekModel&)>>> cases{
        { "nothing touched", [](SeekModel&) {} },
        { "file created", [](SeekModel& m) { m.create("C:\\work\\new.txt"); } },
        { "file deleted", [](SeekModel& m) { m.remove("C:\\work\\a.txt"); } },
        { "file deleted and its name reused by a new file",
          [](SeekModel& m) {
              m.remove("C:\\work\\a.txt");
              m.create("C:\\work\\a.txt");
          } },
        { "file created and deleted again",
          [](SeekModel& m) {
              m.create("C:\\work\\temp.txt");
              m.remove("C:\\work\\temp.txt");
          } },
        { "file renamed", [](SeekModel& m) { m.rename("C:\\work\\a.txt", "C:\\other\\z.txt"); } },
        { "file renamed over another", [](SeekModel& m) { m.rename("C:\\work\\a.txt", "C:\\work\\b.txt"); } },
        { "file renamed by case only", [](SeekModel& m) { m.rename("C:\\work\\a.txt", "C:\\work\\A.txt"); } },
        { "hard link added", [](SeekModel& m) { m.link("C:\\work\\a.txt", "C:\\other\\alias.txt"); } },
        { "hard link removed, the other name stays",
          [](SeekModel& m) {
              m.link("C:\\work\\a.txt", "C:\\other\\alias.txt");
              m.remove("C:\\work\\a.txt");
          } },
        { "directory renamed: what is inside follows, C:\\workshop does not",
          [](SeekModel& m) { m.rename("C:\\work", "C:\\moved"); } },
        { "directory moved into another", [](SeekModel& m) { m.rename("C:\\work", "C:\\other\\work"); } },
        { "two directories swap names",
          [](SeekModel& m) {
              m.rename("C:\\work", "C:\\temp");
              m.rename("C:\\other", "C:\\work");
              m.rename("C:\\temp", "C:\\other");
          } },
        { "directory and a directory inside it both renamed",
          [](SeekModel& m) {
              m.rename("C:\\work\\sub", "C:\\work\\inner");
              m.rename("C:\\work", "C:\\outer");
          } },
        { "directory moved out, then its old parent deleted",
          [](SeekModel& m) {
              m.rename("C:\\work\\sub", "C:\\other\\sub");
              m.remove("C:\\work");
          } },
        { "directory deleted with everything in it", [](SeekModel& m) { m.remove("C:\\work"); } },
        { "directory deleted and a new one made under its name",
          [](SeekModel& m) {
              m.remove("C:\\work");
              m.create("C:\\work", true);
              m.create("C:\\work\\fresh.txt");
          } },
        { "directory created with files in it",
          [](SeekModel& m) {
              m.create("C:\\made", true);
              m.create("C:\\made\\one.txt");
              m.create("C:\\made\\inner", true);
              m.create("C:\\made\\inner\\two.txt");
          } },
        { "directory made unlistable: its contents leave the listing, its name stays",
          [](SeekModel& m) { m.setDenied("C:\\work", true); } },
        { "file created inside an unlistable directory",
          [](SeekModel& m) {
              m.setDenied("C:\\work", true);
              m.create("C:\\work\\hidden.txt");
          } },
        { "renamed directory made unlistable",
          [](SeekModel& m) {
              m.rename("C:\\work", "C:\\moved");
              m.setDenied("C:\\moved", true);
          } },
        { "directory made unlistable, then renamed: the earlier record still asks for the walk",
          [](SeekModel& m) {
              m.setDenied("C:\\work", true);
              m.rename("C:\\work", "C:\\moved");
          } },
        { "directory moved into an unlistable one: it and its contents leave with no record for the contents",
          [](SeekModel& m) {
              m.setDenied("C:\\other", true);
              m.rename("C:\\work", "C:\\other\\work");
          } },
    };
    for (const auto& [name, change] : cases) {
        SeekModel model = seekModelFixture();
        auto result = model.caughtUp(change);
        if (result != model.listing()) std::fprintf(stderr, "seek changes: %s\n", name);
        CHECK(result == model.listing());
    }

    // Contents nobody could list before appear without any record of their own when the directory
    // becomes listable: only a walk can find them.
    SeekModel hidden = seekModelFixture();
    hidden.setDenied("C:\\work", true);
    CHECK(hidden.listing().size() == 5); // C:\work, C:\workshop and its file, C:\other and its file
    auto revealed = hidden.caughtUp([](SeekModel& m) { m.setDenied("C:\\work", false); });
    CHECK(revealed == hidden.listing());
    CHECK(revealed.size() == 9);

    // A directory that was never listed arrives where it can be: the record is its rename, and
    // nothing says what it holds.
    SeekModel arriving = seekModelFixture();
    arriving.setDenied("C:\\work", true);
    auto arrived = arriving.caughtUp([](SeekModel& m) { m.rename("C:\\work\\sub", "C:\\sub"); });
    CHECK(arrived == arriving.listing());
    CHECK(std::any_of(arrived.begin(), arrived.end(), [](const SeekName& name) { return name.path == "C:\\sub\\deep.txt"; }));
    // The same arrival beside a D: name that happens to carry the directory's ID: the directory is
    // still new to C:, so it is still walked.
    SeekModel beside = seekModelFixture();
    beside.setDenied("C:\\work", true);
    std::vector<SeekName> besideBefore = beside.listing();
    besideBefore.push_back({ "D:\\elsewhere", beside.paths.at("C:\\work\\sub") });
    beside.touched.clear();
    beside.rename("C:\\work\\sub", "C:\\sub");
    auto besideAfter = applySeekChanges('C', besideBefore, beside.touched, [&](std::uint64_t id) { return beside.resolve(id); }, [&](std::string_view directory) { return beside.walk(directory); });
    CHECK(std::any_of(besideAfter.begin(), besideAfter.end(), [](const SeekName& name) { return name.path == "C:\\sub\\deep.txt"; }));

    // A new directory holding a new directory is walked once, from the top: the walk already sees
    // inside.
    SeekModel nested = seekModelFixture();
    std::vector<SeekName> nestedBefore = nested.listing();
    nested.touched.clear();
    nested.create("C:\\made", true);
    nested.create("C:\\made\\inner", true);
    nested.create("C:\\made\\inner\\two.txt");
    nested.create("C:\\other\\lone.txt"); // a new file is not a directory: nothing to walk
    std::vector<std::string> walks;
    auto walkedOnce = applySeekChanges('C', nestedBefore, nested.touched, [&](std::uint64_t id) { return nested.resolve(id); }, [&](std::string_view directory) {
                                           walks.emplace_back(directory);
                                           return nested.walk(directory); });
    CHECK(walkedOnce == nested.listing());
    CHECK(walks == std::vector<std::string>{ "C:\\made" });

    // Only what a change reaches is handed over for replacement: nothing for a new file, and for a
    // renamed directory itself and the three names below it, not C:\workshop beside it.
    auto affectedBy = [](const std::function<void(SeekModel&)>& change) {
        SeekModel m = seekModelFixture();
        std::vector<SeekName> old = m.listing();
        m.touched.clear();
        change(m);
        SeekCatchUp catchUp('C', m.touched, [&](std::uint64_t id) { return m.resolve(id); });
        for (const auto& name : old) catchUp.note(name.path, name.id);
        catchUp.seal();
        std::vector<std::string> affected;
        for (const auto& name : old)
            if (catchUp.affects(name.path, name.id)) affected.push_back(name.path);
        return affected;
    };
    CHECK(affectedBy([](SeekModel& m) { m.create("C:\\work\\new.txt"); }).empty());
    CHECK(affectedBy([](SeekModel& m) { m.rename("C:\\work\\sub", "C:\\work\\inner"); }) ==
          std::vector<std::string>({ "C:\\work\\sub", "C:\\work\\sub\\deep.txt" }));
    CHECK(affectedBy([](SeekModel& m) { m.rename("C:\\work", "C:\\moved"); }) ==
          std::vector<std::string>({ "C:\\work", "C:\\work\\a.txt", "C:\\work\\b.txt", "C:\\work\\sub", "C:\\work\\sub\\deep.txt" }));
    CHECK(affectedBy([](SeekModel& m) { m.setDenied("C:\\other", true); }) == std::vector<std::string>({ "C:\\other", "C:\\other\\c.txt" }));

    // IDs belong to a volume: a D: name with the ID of a deleted C: file is not that file.
    SeekModel model = seekModelFixture();
    std::vector<SeekName> before = model.listing();
    before.push_back({ "D:\\work\\a.txt", model.paths.at("C:\\work\\a.txt") });
    model.touched.clear();
    model.remove("C:\\work\\a.txt");
    auto kept = applySeekChanges('C', before, model.touched, [&](std::uint64_t id) { return model.resolve(id); }, [&](std::string_view directory) { return model.walk(directory); });
    std::vector<SeekName> expected = model.listing();
    expected.push_back(before.back());
    CHECK(kept == expected);
}

// One to four random operations on the model, of every kind it has. pick(n) returns a number below
// n.
void seekRandomOperations(SeekModel& m, const std::function<std::size_t(std::size_t)>& pick)
{
    for (std::size_t operation = 0, count = 1 + pick(4); operation < count; ++operation) {
        std::vector<std::string> all, folders{ "C:" };
        for (const auto& [path, id] : m.paths) {
            all.push_back(path);
            if (m.directories.contains(id)) folders.push_back(path);
        }
        // The counter moves on every operation, so a fresh name is never one already in use.
        std::string fresh = folders[pick(folders.size())] + "\\n" + std::to_string(m.nextId++);
        std::string any = all.empty() ? "" : all[pick(all.size())];
        switch (pick(7)) {
        case 0: m.create(fresh); break;
        case 1: m.create(fresh, true); break;
        case 2:
            if (!any.empty()) m.remove(any);
            break;
        case 3: // rename or move, never into itself
            if (!any.empty() && fresh != any && !SeekModel::under(fresh, any)) m.rename(any, fresh);
            break;
        case 4: // rename over an existing file
            if (all.size() > 1) {
                std::string target = all[pick(all.size())];
                bool files = !m.directories.contains(m.paths.at(any)) && !m.directories.contains(m.paths.at(target));
                if (files && m.paths.at(any) != m.paths.at(target)) m.rename(any, target);
            }
            break;
        case 5:
            if (!any.empty() && !m.directories.contains(m.paths.at(any))) m.link(any, fresh);
            break;
        default:
            if (folders.size() > 1) {
                const std::string& folder = folders[1 + pick(folders.size() - 1)];
                m.setDenied(folder, !m.denied.contains(m.paths.at(folder)));
            }
        }
    }
}

// Random sequences of every operation the model has, from a fixed seed: after each batch the
// caught-up listing must equal the model's own. The named cases above say what is covered; this
// finds the orderings nobody thought to name.
void seekChangesMatchAFreshListingOverRandomHistories()
{
    std::mt19937 random(20261118);
    auto pick = [&](std::size_t count) { return static_cast<std::size_t>(random() % count); };
    std::size_t failures = 0, batches = 0;
    for (unsigned history = 0; history < 200; ++history) {
        SeekModel model = seekModelFixture();
        for (unsigned batch = 0; batch < 8 && failures == 0; ++batch) {
            auto result = model.caughtUp([&](SeekModel& m) {
                seekRandomOperations(m, pick);
            });
            ++batches;
            if (result != model.listing()) {
                ++failures;
                std::fprintf(stderr, "seek changes: history %u batch %u differs from a fresh listing\n", history, batch);
            }
        }
    }
    CHECK(failures == 0);
    CHECK(batches == 1600);
}

// A snapshot of the model as first listed, and an overlay that successive catch-ups extend: what a
// query keeps between runs. advance() applies a change to the model and then to the overlay, with
// the journal position the catch-up is said to have reached.
struct SeekOverlayModel {
    SeekModel model = seekModelFixture();
    std::string base = makeSeekIndex(model.listing(), std::vector<SeekVolume>{ { 'C', 7, 100 } }, 1).value();
    std::string overlay; // empty until the first catch-up
    std::int64_t reached = 100;

    bool advance(const std::function<void(SeekModel&)>& change)
    {
        model.touched.clear();
        change(model);
        reached += 10;
        std::vector<SeekVolumeChanges> volumes{ { { 'C', 7, reached }, model.touched } };
        auto next = advanceSeekOverlay(
            base, overlay, volumes, [&](char, std::uint64_t id) { return model.resolve(id); },
            [&](std::string_view directory) { return model.walk(directory); }, 2);
        if (next) overlay = *next;
        return next.has_value();
    }

    // Whether snapshot and overlay together hold exactly the model's listing, at the reached
    // checkpoint.
    bool current() const
    {
        auto read = readSeekIndex(base, overlay);
        // The snapshot was made at time 1; every overlay is stamped 2.
        return read && read->names == model.listing() && read->volumes == std::vector<SeekVolume>{ { 'C', 7, reached } } &&
               read->timestamp == (overlay.empty() ? 1u : 2u);
    }

    std::vector<std::string> search(std::string_view query) const { return searchSeekIndex(base, query, 1000, 2, overlay).value(); }
};

void seekOverlaysCarryCatchUpsBetweenQueries()
{
    SeekOverlayModel seek;
    CHECK(seek.current()); // no overlay yet: the snapshot alone
    CHECK(seek.search("new.txt").empty());

    CHECK(seek.advance([](SeekModel& m) { m.create("C:\\work\\new.txt"); }));
    CHECK(seek.current());
    CHECK(seek.search("new.txt") == std::vector<std::string>{ "C:\\work\\new.txt" });
    CHECK(searchSeekIndex(seek.base, "new.txt", 5, 1).value().empty()); // the snapshot itself is untouched

    // The second catch-up starts from the first one's overlay: a snapshot name goes, a directory
    // moves with what the first catch-up added inside it.
    CHECK(seek.advance([](SeekModel& m) {
        m.remove("C:\\work\\a.txt");
        m.rename("C:\\work", "C:\\moved");
    }));
    CHECK(seek.current());
    CHECK(seek.search("a.txt").empty());
    CHECK(seek.search("new.txt") == std::vector<std::string>{ "C:\\moved\\new.txt" });
    CHECK(seek.search("deep.txt") == std::vector<std::string>{ "C:\\moved\\sub\\deep.txt" });

    // A name only the overlay held is removed from it.
    CHECK(seek.advance([](SeekModel& m) { m.remove("C:\\moved\\new.txt"); }));
    CHECK(seek.current());
    CHECK(seek.search("new.txt").empty());

    // A snapshot entry an earlier catch-up replaced is out of the picture for good. Here C:\other
    // was renamed away and a new C:\other made; when the renamed directory moves again, the file in
    // the new C:\other must not follow it just because the snapshot once had that directory at that
    // path.
    CHECK(seek.advance([](SeekModel& m) {
        m.rename("C:\\other", "C:\\elsewhere");
        m.create("C:\\other", true);
        m.create("C:\\other\\mine.txt");
    }));
    CHECK(seek.current());
    CHECK(seek.advance([](SeekModel& m) { m.rename("C:\\elsewhere", "C:\\further"); }));
    CHECK(seek.current());
    CHECK(seek.search("mine.txt") == std::vector<std::string>{ "C:\\other\\mine.txt" });

    // A catch-up with nothing touched still moves the checkpoint.
    CHECK(seek.advance([](SeekModel&) {}));
    CHECK(seek.current());

    // Searching snapshot and overlay together gives what searching a fresh snapshot of the same
    // names gives, in the same order: the ranking does not know which of the two a name came from.
    std::mt19937 random(20261119);
    auto pick = [&](std::size_t count) { return static_cast<std::size_t>(random() % count); };
    std::size_t stale = 0, misranked = 0;
    for (unsigned history = 0; history < 60; ++history) {
        SeekOverlayModel chained;
        for (unsigned step = 0; step < 6; ++step) {
            if (!chained.advance([&](SeekModel& m) { seekRandomOperations(m, pick); }) || !chained.current()) ++stale;
            auto fresh = makeSeekIndex(chained.model.listing(), std::vector<SeekVolume>{ { 'C', 7, 0 } }, 3);
            for (std::string_view query : { "n", "txt", "work\\", "1" })
                if (!fresh || chained.search(query) != searchSeekIndex(*fresh, query, 1000, 1).value()) ++misranked;
        }
    }
    CHECK(stale == 0);
    CHECK(misranked == 0);

    // An overlay belongs to one snapshot and one set of volumes.
    auto other = makeSeekIndex(seek.model.listing(), std::vector<SeekVolume>{ { 'C', 7, 100 } }, 9);
    CHECK(other && !readSeekIndex(*other, seek.overlay) && !searchSeekIndex(*other, "a", 5, 1, seek.overlay));
    SeekModel& model = seek.model;
    auto resolve = [&](char, std::uint64_t id) { return model.resolve(id); };
    auto walk = [&](std::string_view directory) { return model.walk(directory); };
    for (const auto& volumes : { std::vector<SeekVolumeChanges>{}, // C: not caught up
                                 std::vector<SeekVolumeChanges>{ { { 'D', 7, 500 }, {} } },
                                 std::vector<SeekVolumeChanges>{ { { 'C', 7, 500 }, {} }, { { 'D', 1, 1 }, {} } },
                                 std::vector<SeekVolumeChanges>{ { { 'C', 8, 500 }, {} } },    // another journal
                                 // behind the overlay's checkpoint, though ahead of the snapshot's
                                 // 100
                                 std::vector<SeekVolumeChanges>{ { { 'C', 7, seek.reached - 1 }, {} } } })
        CHECK(!advanceSeekOverlay(seek.base, seek.overlay, volumes, resolve, walk, 4));
    const std::vector<SeekVolumeChanges> forward{ { { 'C', 7, 500 }, {} } };
    CHECK(advanceSeekOverlay(seek.base, seek.overlay, forward, resolve, walk, 4).has_value());

    // Cut short at every length, and with each byte of its header and bitmap changed: refused or,
    // where the byte is one the format does not constrain, still the size it says it is.
    for (std::size_t length = 1; length < seek.overlay.size(); ++length) {
        GuardedBuffer cut(std::string_view(seek.overlay).substr(0, length));
        CHECK(!readSeekIndex(seek.base, cut.bytes()));
        CHECK(!searchSeekIndex(seek.base, "a", 5, 1, cut.bytes()));
    }
    for (std::size_t at : { std::size_t(0), std::size_t(8), std::size_t(16), std::size_t(24), std::size_t(32) })
        CHECK(!readSeekIndex(seek.base, seekDamaged(seek.overlay, at, static_cast<char>(seek.overlay[at] ^ 1))));
    // The fixture has nine entries, so the bitmap's second byte may use one bit; the others say an
    // entry that does not exist was dropped.
    CHECK(!readSeekIndex(seek.base, seekDamaged(seek.overlay, 41, '\x02')));
    // The added names must be on the snapshot's volumes: here the overlay's own header and bitmap,
    // followed by a valid but empty snapshot of D:.
    auto onD = makeSeekIndex({}, std::vector<SeekVolume>{ { 'D', 7, 500 } }, 2);
    CHECK(onD && !readSeekIndex(seek.base, seek.overlay.substr(0, 42) + *onD));
}

void seekSnapshotsRankNamesPathsAndFuzzySubsequences()
{
    const std::vector<std::string> paths{
        "C:\\work\\forge.cpp", "C:\\work\\forge.cpp.bak", "C:\\work\\myforge.cpp",
        "C:\\work\\frameGraph.cpp", "C:\\forge.cpp\\unrelated.txt", "C:\\other\\forge.cpp",
        "C:\\work\\quarterly report.pdf"
    };
    auto snapshot = seekIndexOnC(paths, 123);
    CHECK(snapshot.has_value());
    if (!snapshot) return;
    auto matches = searchSeekIndex(*snapshot, "FORGE.CPP", 20, 1);
    CHECK(matches.has_value());
    if (matches)
        CHECK(*matches == std::vector<std::string>({ "C:\\other\\forge.cpp", "C:\\work\\forge.cpp", "C:\\work\\forge.cpp.bak",
                                                     "C:\\work\\myforge.cpp", "C:\\forge.cpp\\unrelated.txt" }));
    auto fuzzy = searchSeekIndex(*snapshot, "frgcpp", 20, 3);
    CHECK(fuzzy.has_value());
    if (fuzzy) {
        CHECK(fuzzy->size() == 6);
        CHECK(fuzzy->front() == "C:\\other\\forge.cpp");
    }
    auto context = searchSeekIndex(*snapshot, "work/forge.cpp", 20, 2);
    CHECK(context.has_value());
    if (context) {
        CHECK(context->size() == 3);
        CHECK(context->front() == "C:\\work\\forge.cpp");
    }
    auto spaces = searchSeekIndex(*snapshot, "quarterly report", 20, 1);
    CHECK(spaces.has_value());
    if (spaces) CHECK(*spaces == std::vector<std::string>{ "C:\\work\\quarterly report.pdf" });
    auto absent = searchSeekIndex(*snapshot, "zzzzzz", 20, 1);
    CHECK(absent.has_value());
    if (absent) CHECK(absent->empty());
}

void seekSnapshotsRejectMalformedInputAndHaveStableParallelTopK()
{
    std::vector<std::string> paths;
    for (unsigned i = 0; i < 100000; ++i)
        paths.push_back("C:\\project" + std::to_string(i) + "\\frameGraph" + std::to_string(i % 7) + ".cpp");
    paths.push_back(paths.front());
    auto snapshot = seekIndexOnC(paths, 456);
    CHECK(snapshot.has_value());
    if (!snapshot) return;
    auto serial = searchSeekIndex(*snapshot, "frgcpp", 31, 1);
    CHECK(serial.has_value());
    if (serial) CHECK(serial->size() == 31);
    for (unsigned workers : { 2u, 4u, 8u }) {
        auto parallel = searchSeekIndex(*snapshot, "frgcpp", 31, workers);
        CHECK(parallel.has_value());
        if (serial && parallel) CHECK(*serial == *parallel);
    }
    CHECK(!searchSeekIndex(*snapshot, "", 10, 1));
    CHECK(!searchSeekIndex(*snapshot, "x", 0, 1));
    CHECK(!searchSeekIndex(*snapshot, "x", 10, 0));
    CHECK(!searchSeekIndex(*snapshot, "\xc0\x80", 10, 1));
    // The magic, the entry count, the first entry, the last payload byte, and an entry in the
    // middle of what a second worker validates.
    const std::size_t middle = seekFirstEntry + 50000 * 40;
    for (auto [at, value, workers] :
         { std::tuple<std::size_t, char, unsigned>{ 0, '?', 1 },
           { 16, '\xff', 1 },
           { seekFirstEntry, '\xff', 1 },
           { snapshot->size() - 1, '\xff', 4 },
           { middle, static_cast<char>((*snapshot)[middle] ^ '\x40'), 4 } })
        CHECK(!searchSeekIndex(seekDamaged(*snapshot, at, value), "x", 10, workers));
    CHECK(!seekIndexOnC(std::vector<std::string>{ "relative.txt" }, 1));
    CHECK(!seekIndexOnC(std::vector<std::string>{ "C:\\x\ninjected" }, 1));
    CHECK(!seekIndexOnC(std::vector<std::string>{ "C:\\\xc0\x80" }, 1));
    auto empty = seekIndexOnC({}, 1);
    CHECK(empty.has_value());
    if (empty) {
        auto result = searchSeekIndex(*empty, "anything", 10, 1);
        CHECK(result.has_value());
        if (result) CHECK(result->empty());
        empty->push_back('x');
        CHECK(!searchSeekIndex(*empty, "anything", 10, 1));
    }
#ifdef _WIN32
    auto unicode = seekIndexOnC(std::vector<std::string>{ "C:\\work\\\xc3\x89tude.txt" }, 1);
    CHECK(unicode.has_value());
    if (unicode) {
        auto result = searchSeekIndex(*unicode, "\xc3\xa9TUDE", 10, 2);
        CHECK(result.has_value());
        if (result) CHECK(result->size() == 1);
    }
    auto codePoints = seekIndexOnC(std::vector<std::string>{ "C:\\work\\\xc3\xb1\xc2\xa9.txt" }, 1);
    CHECK(codePoints.has_value());
    if (codePoints) {
        auto result = searchSeekIndex(*codePoints, "\xc3\xa9", 10, 1);
        CHECK(result.has_value());
        if (result) CHECK(result->empty());
    }
#endif
}

void seekCommandHelpErrorsAndSnapshotQueries()
{
    Result help = runForge({ "seek", "--help" });
    CHECK(help.code == 0);
    CHECK(help.out.find("--as-indexed") != std::string::npos);
    CHECK(help.err.empty());
#ifdef _WIN32
    for (auto args : { std::vector<std::string_view>{ "seek" },
                       { "seek", "--unknown" },
                       { "seek", "--index", "--watch" },
                       { "seek", "--threads", "0", "x" },
                       { "seek", "--limit", "-1", "x" },
                       { "seek", "--threads", "x", "x" },
                       { "seek", "--database" },
                       { "seek", "x", "y" },
                       { "seek", "--index", "relative" } }) {
        Result result = runForge(args);
        CHECK(result.code == 2);
        CHECK(result.out.empty());
        CHECK(result.err.starts_with("forge seek:"));
    }
    std::string dir = makeTempDir();
    std::string file = dir + "index.bin";
    auto snapshot = seekIndexOnC(std::vector<std::string>{ "C:\\work\\forge.cpp" }, 123);
    CHECK(snapshot.has_value());
    if (snapshot) {
        writeFixture(file, *snapshot);
        // Every query here is --as-indexed. The fixture's checkpoint is on a journal that does not
        // exist (ID 77), and a query without it would answer that, or a missing or unreadable
        // snapshot, by listing every file on the drive to build a new one. seekNativeTests covers
        // that path with the listing confined to a scratch tree.
        Result found = runForge({ "seek", "--database", file, "--as-indexed", "frgcpp" });
        CHECK(found.code == 0);
        CHECK(found.out == "C:\\work\\forge.cpp\n");
        CHECK(found.err.find("as indexed, not brought up to date") != std::string::npos);
        Result indexing = runForge({ "seek", "--index", "--as-indexed" });
        CHECK(indexing.code == 2);
        Result missing = runForge({ "seek", "--database", file, "--as-indexed", "zzzz" });
        CHECK(missing.code == 1);
        CHECK(missing.out.empty());
        writeFixture(file, "broken");
        Result corrupt = runForge({ "seek", "--database", file, "--as-indexed", "x" });
        CHECK(corrupt.code == 2);
        CHECK(corrupt.out.empty());
        CHECK(corrupt.err.find("invalid seek snapshot") != std::string::npos);
        DeleteFileW(utf8ToUtf16(file).c_str());
    }
    Result absent = runForge({ "seek", "--database", file, "--as-indexed", "x" });
    CHECK(absent.code == 2);
    CHECK(absent.err.find("--index") != std::string::npos);
    removeAll(dir);
    std::string errors;
    CHECK(seekNativeTests(Sink{ &errors, writeString }) == 0);
    if (!errors.empty()) std::fprintf(stderr, "%s", errors.c_str());
#else
    Result unsupported = runForge({ "seek", "x" });
    CHECK(unsupported.code == 2);
    CHECK(unsupported.err.find("only Windows") != std::string::npos);
#endif
}

// Creates a subdirectory under a makeTempDir directory, for a test fixture that needs one.
#ifdef _WIN32
void makeDirectory(const std::string& path)
{
    CHECK(CreateDirectoryW(utf8ToUtf16(path).c_str(), nullptr) != 0);
}
#else
void makeDirectory(const std::string& path)
{
    CHECK(mkdir(path.c_str(), 0755) == 0);
}
#endif

#ifdef _WIN32
void nativeMemoryDispatchAndLiteralUnicodeTarget()
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    for (auto args : { std::vector<std::string>{}, { "memory" }, { "memory", "--help" }, { "memory", "-h" }, { "memory", "--unknown" }, { "memory", "--capture", "one", "two" }, { "memory", "--monitor" }, { "memory", "--window" }, { "memory", "--launch" }, { "memory", "--ablation" }, { "memory", "--inspect-etl", "missing.etl", "4294967296" }, { "memory", "--monitor", "unused.json", "--interval-ms", "-10", "--", "target" }, { "memory", "--window", "unused.etl", "--duration-ms", "1001", "--", "target" }, { "memory", "--monitor", "unused.json", "--cancel-stdin", "--cancel-stdin", "--", "target" } }) {
        std::vector<std::string_view> views(args.begin(), args.end());
        Result expected = runForge(views);
        auto result = runProcess(forge, args, "");
        CHECK(result.has_value());
        if (!result) continue;
        CHECK(result->exitCode == expected.code);
        CHECK(result->out == expected.out);
        CHECK(result->err == expected.err);
    }

    const std::string dir = makeTempDir();
    const std::string target = dir + "child with space-\xE6\xB5\x8B\xF0\x9F\x94\xA7.exe";
    const std::string output = dir + "report-\xC2\xA7.json";
    auto bytes = readFile(executable);
    CHECK(bytes.has_value());
    if (bytes) {
        writeFixture(target, *bytes);
#if __has_feature(address_sanitizer)
        const auto runtime = pathFromUtf8(executable).parent_path() / "clang_rt.asan_dynamic-x86_64.dll";
        std::error_code ec;
        CHECK(std::filesystem::copy_file(runtime, pathFromUtf8(dir) / runtime.filename(), ec));
#endif
        const std::vector<std::string> literals{ "", "has space", "has\ttab", "has\"quote", "\\\"",
                                                 "trailing space slash\\", "Unicode \xE6\xB5\x8B\xF0\x9F\x94\xA7", "--window" };
        std::vector<std::string> args{ "memory", "--monitor", output, "--", target, "--child", "echo", "0" };
        args.insert(args.end(), literals.begin(), literals.end());
        auto result = runProcess(forge, args, "");
        CHECK(result.has_value());
        if (result) {
            CHECK(result->exitCode == 0);
            CHECK(result->err.empty());
            CHECK(result->out.starts_with("{\"schemaVersion\":1,\"mode\":\"monitor\""));
            CHECK(result->out.find("\"monitoringComplete\":true") != std::string::npos);
            CHECK(result->out.find("\"childExitCode\":0") != std::string::npos);
            auto report = readFile(output);
            CHECK(report.has_value());
            if (report) CHECK(*report == result->out);
            auto log = readFile(output + ".target.log");
            CHECK(log.has_value());
            std::string expected;
            for (const auto& literal : literals) expected += literal + "\n";
            if (log) CHECK(*log == "child stderr line\n" + expected);
        }
    }
    for (const std::string& input : { std::string(), std::string(1, '\0') }) {
        const std::string cancelledOutput = dir + (input.empty() ? "cancel-eof.json" : "cancel-byte.json");
        const std::vector<std::string> args{ "memory", "--monitor", cancelledOutput, "--cancel-stdin", "--", forge, "memory", "--help" };
        auto result = runProcess(forge, args, input);
        CHECK(result.has_value());
        if (!result) continue;
        CHECK(result->exitCode == 1);
        CHECK(result->out.find("monitor interrupted") != std::string::npos);
        CHECK(result->out.find("\"monitoringComplete\":false") != std::string::npos);
        CHECK(result->out.find("\"childExitCode\":1223") != std::string::npos);
        auto report = readFile(cancelledOutput);
        CHECK(report.has_value());
        if (report) CHECK(*report == result->out);
    }
    removeAll(dir);
}
#endif

// path's current last-write time, for checking a call left a file untouched.
#ifdef _WIN32
FILETIME lastWriteTime(const std::string& path)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    GetFileAttributesExW(utf8ToUtf16(path).c_str(), GetFileExInfoStandard, &data);
    return data.ftLastWriteTime;
}

bool sameTime(FILETIME a, FILETIME b)
{
    return a.dwLowDateTime == b.dwLowDateTime && a.dwHighDateTime == b.dwHighDateTime;
}
#else
struct timespec lastWriteTime(const std::string& path)
{
    struct stat info{};
    stat(path.c_str(), &info);
    return info.st_mtim;
}

bool sameTime(struct timespec a, struct timespec b)
{
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}
#endif

// removeAll deletes a tree holding a subdirectory and a read-only file, as a git repository does.
void removeAllDeletesSubdirectoriesAndReadOnlyFiles()
{
    std::string dir = makeTempDir();
    std::string objects = dir + "objects" + std::string(pathSeparator);
#ifdef _WIN32
    CHECK(CreateDirectoryW(utf8ToUtf16(objects).c_str(), nullptr) != 0);
#else
    CHECK(mkdir(objects.c_str(), 0755) == 0);
#endif
    writeFixture(objects + "blob", "x");
#ifdef _WIN32
    CHECK(SetFileAttributesW(utf8ToUtf16(objects + "blob").c_str(), FILE_ATTRIBUTE_READONLY) != 0);
#else
    CHECK(chmod((objects + "blob").c_str(), 0444) == 0);
#endif
    removeAll(dir);
#ifdef _WIN32
    CHECK(GetFileAttributesW(utf8ToUtf16(dir).c_str()) == INVALID_FILE_ATTRIBUTES);
#else
    struct stat info{};
    CHECK(stat(dir.c_str(), &info) != 0);
#endif
}

// makeTempDir skips names that already exist, as an earlier run with the same process id leaves
// (Windows only: POSIX's makeTempDir uses mkdtemp, which needs no such retry).
#ifdef _WIN32
void makeTempDirSkipsNamesThatExist()
{
    std::string first = makeTempDir();
    std::size_t dash = first.find_last_of('-');
    int counter = std::stoi(first.substr(dash + 1));
    std::string takenA = first.substr(0, dash + 1) + std::to_string(counter + 1) + "\\";
    std::string takenB = first.substr(0, dash + 1) + std::to_string(counter + 2) + "\\";
    CHECK(CreateDirectoryW(utf8ToUtf16(takenA).c_str(), nullptr) != 0);
    CHECK(CreateDirectoryW(utf8ToUtf16(takenB).c_str(), nullptr) != 0);
    std::string next = makeTempDir(); // its own check fails if every name it tries exists
    CHECK(next != takenA && next != takenB);
    for (const std::string& made : { first, takenA, takenB, next })
        removeAll(made);
}
#endif

void crlfFileWithBomComesBackFormattedWithCrlfAndTheMark(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    writeFixture(path, encodeSource(misformattedCpp, LineEndings::crlf, true));
    std::string narrowPath = path;

    auto changed = formatFile(clangFormat, FormatTarget{ narrowPath, std::string() });
    CHECK(changed.has_value());
    if (changed)
        CHECK(*changed == true);

    auto rawAfter = readFile(narrowPath);
    CHECK(rawAfter.has_value());
    if (rawAfter) {
        CHECK(rawAfter->starts_with("\xEF\xBB\xBF"));
        CHECK(rawAfter->find("\r\n") != std::string::npos);
        auto decoded = decodeSource(*rawAfter);
        CHECK(decoded.has_value());
        if (decoded) {
            CHECK(decoded->lineEndings == LineEndings::crlf);
            CHECK(decoded->byteOrderMark == true);
        }
    }
    removeAll(dir);
}

void secondFormatFileReturnsFalseAndLeavesTheFileUnchanged(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    writeFixture(path, misformattedCpp);
    std::string narrowPath = path;
    FormatTarget target{ narrowPath, std::string() };

    auto first = formatFile(clangFormat, target);
    CHECK(first.has_value());
    CHECK(first.value_or(false) == true);

    auto beforeBytes = readFile(narrowPath);
    auto beforeTime = lastWriteTime(path);
    CHECK(beforeBytes.has_value());

    auto second = formatFile(clangFormat, target);
    CHECK(second.has_value());
    if (second)
        CHECK(*second == false);

    auto afterBytes = readFile(narrowPath);
    auto afterTime = lastWriteTime(path);
    CHECK(afterBytes.has_value());
    if (beforeBytes && afterBytes)
        CHECK(*beforeBytes == *afterBytes);
    CHECK(sameTime(beforeTime, afterTime));

    removeAll(dir);
}

void invalidUtf8FileGivesTheDecodeErrorAndIsUntouched(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    std::string original = "int x = 1;\n" + byte(0x80) + "\n";
    writeFixture(path, original);
    std::string narrowPath = path;

    auto result = formatFile(clangFormat, FormatTarget{ narrowPath, std::string() });
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error().starts_with(narrowPath + ": not valid UTF-8"));

    auto after = readFile(narrowPath);
    CHECK(after.has_value());
    if (after)
        CHECK(*after == original);

    removeAll(dir);
}

#ifdef _WIN32
void lockedFileGivesAWriteOrReadErrorAndLeavesNoTempFile(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    writeFixture(path, misformattedCpp);

    // No FILE_SHARE_DELETE: readFile's own open (GENERIC_READ, FILE_SHARE_READ) is still compatible
    // and succeeds, but replaceFileContents' ReplaceFileW cannot complete while this handle stays
    // open, so the failure is proven on the write side without ever corrupting the read path.
    HANDLE lock = CreateFileW(utf8ToUtf16(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(lock != INVALID_HANDLE_VALUE);

    auto result = formatFile(clangFormat, FormatTarget{ path, std::string() });
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error().starts_with("cannot write " + path) || result.error().starts_with("cannot read " + path));

    CloseHandle(lock);

    CHECK(filesInDir(dir).size() == 1); // only fixture.cpp: no leftover *.forge-*.tmp file
    removeAll(dir);
}
#else
// An open file does not block rename on POSIX, so
// lockedFileGivesAWriteOrReadErrorAndLeavesNoTempFile's mechanism has no POSIX meaning; a read-only
// directory instead makes replaceFileContents' temporary file impossible to create at all
// (open(O_CREAT) fails outright).
void unwritableDirectoryGivesAWriteErrorAndLeavesNoTempFile(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    writeFixture(path, misformattedCpp);
    CHECK(chmod(dir.c_str(), 0555) == 0);

    auto result = formatFile(clangFormat, FormatTarget{ path, std::string() });
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error().starts_with("cannot write " + path));

    auto bytes = readFile(path); // reading needs only the directory's search bit, which 0555 keeps
    CHECK(bytes.has_value());
    if (bytes)
        CHECK(*bytes == misformattedCpp);
    CHECK(filesInDir(dir).size() == 1); // only fixture.cpp: no leftover *.forge-*.tmp file

    CHECK(chmod(dir.c_str(), 0755) == 0); // restored before removeAll needs to delete inside dir
    removeAll(dir);
}
#endif

// A file committed with CRLF line endings, edited on one line: the base is decoded like the file
// (design "Changed-lines mode"), so only that line changes.
void formatFileWithACrlfHeadVersionChangesOnlyTheEditedLine(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string narrowDir = dir;
    std::string path = dir + "crlf.cpp";

    writeFixture(path, encodeSource("int a=1;\nint b=2;\n", LineEndings::crlf, false));
    makeRepository(narrowDir, { "crlf.cpp" }, "initial", __LINE__);
    std::string headBase = runGit(narrowDir, { "cat-file", "blob", "HEAD:crlf.cpp" }, __LINE__);

    writeFixture(path, encodeSource("int a=1;\nint c=3;\n", LineEndings::crlf, false));
    std::string narrowPath = path;

    auto changed = formatFile(clangFormat, FormatTarget{ narrowPath, headBase });
    CHECK(changed.has_value());
    CHECK(changed.value_or(false) == true);

    auto after = readFile(narrowPath);
    CHECK(after.has_value());
    if (after)
        CHECK(*after == encodeSource("int a=1;\nint c = 3;\n", LineEndings::crlf, false));

    removeAll(dir);
}

// --- listChangedFiles: files that differ from HEAD, plus untracked files (design "Changed-lines
// mode", "Files and HEAD versions"). ---

// One of each kind in a single fixture repository: modified unstaged, modified staged, added,
// deleted, renamed with a small edit, untracked, ignored, a changed non-C/C++ file, and an
// unchanged tracked file. Exactly the expected targets, in git's order, with their exact bases.
void listChangedFilesFindsExactlyTheExpectedTargetsInOrderWithTheirBases()
{
    std::string dir = makeTempDir();
    std::string narrowDir = dir;

    writeFixture(dir + "mod_unstaged.cpp", "a\nb\nc\nd\ne\n");
    writeFixture(dir + "mod_staged.cpp", "a\nb\nc\nd\ne\n");
    writeFixture(dir + "deleted.cpp", "to be deleted\n");
    writeFixture(dir + "renamed_old.cpp", "x1\nx2\nx3\nx4\nx5\n");
    writeFixture(dir + "unchanged.cpp", "unchanged content\n");
    writeFixture(dir + "changed.txt", "plain text\n");
    writeFixture(dir + "ignored.cpp", "ignored content\n");
    writeFixture(dir + ".gitignore", "ignored.cpp\n");
    makeRepository(narrowDir,
                   { "mod_unstaged.cpp", "mod_staged.cpp", "deleted.cpp", "renamed_old.cpp", "unchanged.cpp", "changed.txt",
                     ".gitignore" },
                   "initial", __LINE__);

    writeFixture(dir + "mod_unstaged.cpp", "a\nCHANGED_UNSTAGED\nc\nd\ne\n");
    writeFixture(dir + "mod_staged.cpp", "a\nCHANGED_STAGED\nc\nd\ne\n");
    runGit(narrowDir, { "-c", "core.autocrlf=false", "add", "mod_staged.cpp" }, __LINE__);
    writeFixture(dir + "added.cpp", "added content\n");
    runGit(narrowDir, { "-c", "core.autocrlf=false", "add", "added.cpp" }, __LINE__);
    runGit(narrowDir, { "rm", "-q", "deleted.cpp" }, __LINE__);
    runGit(narrowDir, { "mv", "renamed_old.cpp", "renamed_new.cpp" }, __LINE__);
    writeFixture(dir + "renamed_new.cpp", "x1\nx2\nx3\nx4\nx5\nx6\n");
    runGit(narrowDir, { "-c", "core.autocrlf=false", "add", "renamed_new.cpp" }, __LINE__);
    writeFixture(dir + "changed.txt", "CHANGED TEXT\n");
    writeFixture(dir + "untracked.cpp", "untracked content\n");

    withCurrentDirectory(dir,
                         [&] {
                             auto targets = listChangedFiles(".");
                             CHECK(targets.has_value());
                             if (!targets)
                                 return;
                             CHECK(targets->size() == 5);
                             if (targets->size() != 5)
                                 return;
                             CHECK((*targets)[0].path.ends_with("added.cpp") && (*targets)[0].base.empty());
                             CHECK((*targets)[1].path.ends_with("mod_staged.cpp") && (*targets)[1].base == "a\nb\nc\nd\ne\n");
                             CHECK((*targets)[2].path.ends_with("mod_unstaged.cpp") && (*targets)[2].base == "a\nb\nc\nd\ne\n");
                             CHECK((*targets)[3].path.ends_with("renamed_new.cpp") &&
                                   (*targets)[3].base == "x1\nx2\nx3\nx4\nx5\n");
                             CHECK((*targets)[4].path.ends_with("untracked.cpp") && (*targets)[4].base.empty());
                         });
    removeAll(dir);
}

// Creates an unresolved merge conflict on `file` in a fixture repository already committed at HEAD
// by diverging two branches with conflicting contents and running `git merge` directly.
void createMergeConflict(const std::string& dir, const std::string& file, std::string_view sideA,
                         std::string_view sideB, int line)
{
    std::string path = dir + file;
    std::string baseSha(trim(runGit(dir, { "rev-parse", "HEAD" }, line)));

    runGit(dir, { "checkout", "-q", "-b", "branchA" }, line);
    writeFixture(path, sideA);
    commitFiles(dir, { file }, "branchA", line);

    runGit(dir, { "checkout", "-q", "-b", "branchB", baseSha }, line);
    writeFixture(path, sideB);
    commitFiles(dir, { file }, "branchB", line);

    // A real conflict makes `git merge` exit 1, so this is run directly rather than through runGit
    // (which asserts exit 0). The identity is given as for the commits: without one, git stops with
    // exit 128 before merging and leaves no conflict, as on the windows-2025 runner.
    auto merge = runProcess(
        "git",
        std::vector<std::string>{ "-C", dir, "-c", "user.email=t@t", "-c", "user.name=t", "merge", "branchA", "-q" },
        "");
    CHECK(merge.has_value() && merge->exitCode == 1);
}

// A real merge conflict in a fixture gives the named error.
void unmergedFileGivesTheNamedError()
{
    std::string dir = makeTempDir();
    writeFixture(dir + "conflict.cpp", "base\n");
    makeRepository(dir, { "conflict.cpp" }, "base", __LINE__);
    createMergeConflict(dir, "conflict.cpp", "base\nA-side\n", "base\nB-side\n", __LINE__);

    withCurrentDirectory(dir,
                         [&] {
                             auto targets = listChangedFiles(".");
                             CHECK(!targets.has_value());
                             if (!targets) {
                                 CHECK(targets.error().find("conflict.cpp") != std::string::npos);
                                 CHECK(targets.error().find("resolve") != std::string::npos);
                             }
                         });
    removeAll(dir);
}

// --- forge format: --all, paths and the worker pool (design "Command line"). ---

void formatAllWithPathsGivesItsError()
{
    Result r = runForge({ "format", "--all", "a.cpp" });
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err == "forge format: give --all or file paths, not both\n");
}

// A non-C/C++ path is rejected before any file is formatted, even one listed first that would
// otherwise change.
void nonCppPathIsRejectedBeforeAnythingIsFormatted()
{
    std::string dir = makeTempDir();
    std::string cppPath = dir + "a.cpp";
    std::string txtPath = dir + "b.txt";
    writeFixture(cppPath, misformattedCpp);
    writeFixture(txtPath, "not c++\n");
    std::string narrowCpp = cppPath;
    std::string narrowTxt = txtPath;

    Result r = runForge({ "format", narrowCpp, narrowTxt });
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err == "forge format: not a C or C++ file: " + narrowTxt + "\n");

    auto cppAfter = readFile(narrowCpp);
    CHECK(cppAfter.has_value());
    if (cppAfter)
        CHECK(*cppAfter == misformattedCpp); // untouched, even though it comes first in argv

    removeAll(dir);
}

void formatAllOutsideGitRepositoryGivesTheGitError()
{
    std::string dir = makeTempDir();
    withCurrentDirectory(dir,
                         [&] {
                             Result r = runForge({ "format", "--all" });
                             CHECK(r.code == 1);
                             CHECK(r.out.empty());
                             CHECK(r.err.starts_with("forge format: git failed in .: "));
                             CHECK(r.err.find("git repository") != std::string::npos);
                         });
    removeAll(dir);
}

// The top help is an index: grouped one-line rows that fit 80 columns, pointing at each command's
// own --help and the README. A command's contract (its forms, what stdout and stderr carry, the
// exit codes, what it needs) is in that command's help, which runs nothing.
void topHelpIsAnIndexAndCommandHelpsCarryTheContract()
{
    Result top = runForge({ "--help" });
    CHECK(top.code == 0);
    CHECK(top.err.empty());
    for (std::string_view line : splitLines(top.out))
        CHECK(line.size() <= 80);
    CHECK(top.out.find("\nsource:\n  format ") != std::string::npos);
    CHECK(top.out.find("\n  spell ") != std::string::npos);
    CHECK(top.out.find("\n  inspect ") != std::string::npos);
    CHECK(top.out.find("forge <command> --help") != std::string::npos);
    CHECK(top.out.find("toolkit/README.md") != std::string::npos);
    CHECK(top.out.find("Exit ") == std::string::npos);
    CHECK(top.out.find("; forge ") == std::string::npos);

    // Every command the index lists has a help of its own, which starts with its usage and fits 80
    // columns as well.
    std::size_t listed = 0;
    for (std::string_view row : splitLines(top.out)) {
        if (!row.starts_with("  ") || row.size() < 3 || row[2] == ' ')
            continue;
        std::string name(row.substr(2, row.find(' ', 2) - 2));
        ++listed;
        Result help = runForge({ name, "--help" });
        CHECK(help.code == 0);
        CHECK(help.out.starts_with("usage: forge " + name));
        for (std::string_view line : splitLines(help.out)) {
            CHECK(line.size() <= 80);
            if (line.size() > 80)
                std::fprintf(stderr, "forge %s --help: %zu columns: %.*s\n", name.c_str(), line.size(),
                             static_cast<int>(line.size()), line.data());
        }
    }
    CHECK(listed >= 40);

    Result format = runForge({ "format", "--help" });
    CHECK(format.code == 0);
    CHECK(format.err.empty());
    CHECK(format.out.starts_with("usage: forge format"));
    for (std::string_view form : { "forge format --all", "forge format <path>...", "forge format --changed [<path>...]", "\n  --check " })
        CHECK(format.out.find(form) != std::string::npos);
    CHECK(format.out.find("clang-format " + std::string(clangFormatVersion)) != std::string::npos);
#ifdef _WIN32
    CHECK(format.out.find("%LOCALAPPDATA%\\toolchains\\llvm-" + std::string(clangFormatVersion) + "\\bin") != std::string::npos);
#else
    CHECK(format.out.find("$XDG_CACHE_HOME/toolchains/llvm-" + std::string(clangFormatVersion) + "/bin") != std::string::npos);
#endif
    CHECK(format.out.find("the .clang-format at the top of the file's repository") != std::string::npos);
    CHECK(format.out.find("stdout: ") != std::string::npos);
    CHECK(format.out.find("stderr: ") != std::string::npos);
    CHECK(format.out.find("Exit 0 on success, 1 on any error") != std::string::npos);

    Result spell = runForge({ "spell", "-h" });
    CHECK(spell.code == 0);
    CHECK(spell.err.empty());
    CHECK(spell.out.starts_with("usage: forge spell"));
    for (std::string_view form : { "forge spell --all", "forge spell <path>...", "forge spell --changed [<path>...]" })
        CHECK(spell.out.find(form) != std::string::npos);
    CHECK(spell.out.find("stdout: <path>:<line>:<column>: <word>") != std::string::npos);
    CHECK(spell.out.find("Exit 0 when every word is known") != std::string::npos);

    Result inspect = runForge({ "inspect", "--help" });
    CHECK(inspect.code == 0);
    CHECK(inspect.err.empty());
    CHECK(inspect.out.starts_with("usage: forge inspect <path>..."));
    CHECK(inspect.out.find("forge inspect --resolve") != std::string::npos);
    CHECK(inspect.out.find("forge inspect --path") != std::string::npos);
    CHECK(inspect.out.find("Exit 0 when every path was read, 2 when any could not be") != std::string::npos);
}

// Args in the order Z, Y, X: Z and X are misformatted (change), Y is already tidy (does not). The
// expected output keeps Z before X, their order in argv, which a completion-order bug could
// scramble since both format concurrently.
void formatPathsFormatsNamedFilesInArgumentOrderAndSecondRunPrintsNothing()
{
    std::string dir = makeTempDir();
    std::string pathZ = dir + "z.cpp";
    std::string pathY = dir + "y.cpp";
    std::string pathX = dir + "x.cpp";
    writeFixture(pathZ, misformattedCpp);
    writeFixture(pathY, "int x = 1;\n");
    writeFixture(pathX, misformattedCpp);
    std::string narrowZ = pathZ;
    std::string narrowY = pathY;
    std::string narrowX = pathX;

    Result checked = runForge({ "format", narrowZ, "--check", narrowY, narrowX });
    CHECK(checked.code == 1);
    CHECK(checked.out == narrowZ + "\n" + narrowX + "\n");
    CHECK(checked.err.find("2 would change, 1 unchanged, 0 errors") != std::string::npos);
    CHECK(readFile(narrowZ) == misformattedCpp && readFile(narrowX) == misformattedCpp);

    Result r = runForge({ "format", narrowZ, narrowY, narrowX });
    CHECK(r.code == 0);
    CHECK(r.out == narrowZ + "\n" + narrowX + "\n");

    Result r2 = runForge({ "format", narrowZ, narrowY, narrowX });
    CHECK(r2.code == 0);
    CHECK(r2.out.empty());

    Result clean = runForge({ "format", "--check", narrowZ, narrowY, narrowX });
    CHECK(clean.code == 0 && clean.out.empty());

    removeAll(dir);
}

// The comment reflow width is the repository's effective ColumnLimit, read with clang-format
// --dump-config so BasedOnStyle inheritance counts; ColumnLimit 0 (no limit) keeps 100.
std::size_t longestLine(std::string_view text)
{
    std::size_t longest = 0;
    std::size_t begin = 0;
    while (begin < text.size()) {
        std::size_t end = text.find('\n', begin);
        if (end == std::string_view::npos)
            end = text.size();
        longest = std::max(longest, end - begin);
        begin = end + 1;
    }
    return longest;
}

std::string longCommentSource()
{
    std::string source = "// ";
    for (int i = 0; i < 60; ++i)
        source += "word" + std::to_string(i % 10) + " ";
    source += "end\nint x;\n";
    return source;
}

// formatText of the long comment under a .clang-format holding config; returns the formatted text.
std::string formatLongCommentUnder(std::string_view clangFormat, std::string_view config)
{
    std::string dir = makeTempDir(); // its own directory: commentWidth caches per .clang-format path
    writeFixture(dir + ".clang-format", std::string(config));
    auto result = formatText(clangFormat, "file:" + dir + ".clang-format", dir + "a.cpp", longCommentSource(), std::string());
    CHECK(result.has_value());
    removeAll(dir);
    return result.value_or(std::string());
}

void commentsWrapAtTheRepositoryColumnLimit(std::string_view clangFormat)
{
    // Inherited: Google's limit is 80; the paragraph must fill close to it, not stop at 100.
    std::string google = formatLongCommentUnder(clangFormat, "BasedOnStyle: Google\n");
    CHECK(longestLine(google) <= 80 && longestLine(google) >= 70);

    std::string sixty = formatLongCommentUnder(clangFormat, "BasedOnStyle: LLVM\nColumnLimit: 60\n");
    CHECK(longestLine(sixty) <= 60 && longestLine(sixty) >= 50);

    // No limit: comments keep 100.
    std::string none = formatLongCommentUnder(clangFormat, "BasedOnStyle: LLVM\nColumnLimit: 0\n");
    CHECK(longestLine(none) <= 100 && longestLine(none) >= 90);

    // A .clang-format that clang-format rejects is an error, not a silent default.
    std::string dir = makeTempDir();
    writeFixture(dir + ".clang-format", "ColumnLimit: [\n");
    auto broken = formatText(clangFormat, "file:" + dir + ".clang-format", dir + "a.cpp", longCommentSource(), std::string());
    CHECK(!broken.has_value());
    removeAll(dir);
}

// A repository's .clang-format is the master and forge's style the default (inspect design, "A
// repository's .clang-format"): the file's style when the root holds one, forge's otherwise.
void styleForRootNamesTheRepositoryFileOrTheBuiltInStyle()
{
    std::string dir = makeTempDir();
    std::string root = dir.substr(0, dir.size() - 1); // without the trailing separator
    CHECK(styleForRoot(root) == formatStyle);
    writeFixture(dir + ".clang-format", "BasedOnStyle: LLVM\nIndentWidth: 2\n");
    CHECK(styleForRoot(root) == "file:" + root + "/.clang-format");
    removeAll(dir);
}

// The repository's .clang-format (two-space LLVM here) formats its file in every form: --all, a
// path given from a directory outside the repository, and the bare form (inspect design, "A
// repository's .clang-format"). twoSpace is clang-format 23.1.1's output for that style [verified].
void everyFormUsesTheRepositoryClangFormat()
{
    constexpr std::string_view twoSpace = "int foo(int x, int y) {\n  if (x > y) {\n    return x;\n  }\n  return y;\n}\n";
    std::string dir = makeTempDir();
    std::string outside = makeTempDir();
    std::string narrowDir = dir;
    std::string cppPath = dir + "a.cpp";
    std::string narrowCpp = cppPath;
    writeFixture(dir + ".clang-format", "BasedOnStyle: LLVM\nIndentWidth: 2\n");
    writeFixture(cppPath, "int x;\n");
    makeRepository(narrowDir, { ".clang-format", "a.cpp" }, "initial", __LINE__);

    writeFixture(cppPath, misformattedCpp);
    withCurrentDirectory(dir, [&] { CHECK(runForge({ "format", "--all" }).code == 0); });
    CHECK(readFile(narrowCpp).value_or(std::string()) == twoSpace);

    writeFixture(cppPath, misformattedCpp);
    withCurrentDirectory(outside, [&] { CHECK(runForge({ "format", narrowCpp }).code == 0); });
    CHECK(readFile(narrowCpp).value_or(std::string()) == twoSpace);

    writeFixture(cppPath, misformattedCpp);
    withCurrentDirectory(dir, [&] { CHECK(runForge({ "format" }).code == 0); });
    CHECK(readFile(narrowCpp).value_or(std::string()) == twoSpace);

    removeAll(dir);
    removeAll(outside);
}

// tracked.txt carries misformatted C++ text too, so a dropped extension filter would visibly
// reformat it (plain prose would pass through clang-format unchanged and hide the bug).
void allFormatsTrackedCppFilesOnlyLeavingUntrackedCppAndTrackedTxtUntouched()
{
    std::string dir = makeTempDir();
    std::string narrowDir = dir;
    std::string trackedCppPath = dir + "tracked.cpp";
    std::string untrackedCppPath = dir + "untracked.cpp";
    std::string trackedTxtPath = dir + "tracked.txt";
    writeFixture(trackedCppPath, misformattedCpp);
    writeFixture(untrackedCppPath, misformattedCpp);
    writeFixture(trackedTxtPath, misformattedCpp);

    makeRepository(narrowDir, { "tracked.cpp", "tracked.txt" }, "initial", __LINE__);

    std::string untrackedBefore = readFile(untrackedCppPath).value_or(std::string());
    std::string txtBefore = readFile(trackedTxtPath).value_or(std::string());

    withCurrentDirectory(dir,
                         [&] {
                             Result checked = runForge({ "format", "--all", "--check" });
                             CHECK(checked.code == 1 && checked.out.ends_with("tracked.cpp\n"));
                             CHECK(readFile(trackedCppPath) == misformattedCpp);
                             Result r = runForge({ "format", "--all" });
                             CHECK(r.code == 0);
                             CHECK(checked.out == r.out);
                             int newlineCount = 0;
                             for (char c : r.out)
                                 if (c == '\n')
                                     ++newlineCount;
                             CHECK(newlineCount == 1); // only tracked.cpp: not untracked.cpp, not tracked.txt
                             CHECK(r.out.ends_with("tracked.cpp\n"));
                             CHECK(r.out.find("untracked.cpp") == std::string::npos);
                         });

    auto trackedCppAfter = readFile(trackedCppPath);
    CHECK(trackedCppAfter.has_value());
    if (trackedCppAfter)
        CHECK(*trackedCppAfter != misformattedCpp);

    auto untrackedAfter = readFile(untrackedCppPath);
    CHECK(untrackedAfter.has_value());
    if (untrackedAfter)
        CHECK(*untrackedAfter == untrackedBefore);

    auto txtAfter = readFile(trackedTxtPath);
    CHECK(txtAfter.has_value());
    if (txtAfter)
        CHECK(*txtAfter == txtBefore);

    removeAll(dir);
}

// --- `forge format` with no arguments: changed-lines mode end to end (design "Command line"). ---

// A committed misformatted file with one inserted misformatted line, plus an untracked misformatted
// file: stdout lists both; the committed file's other lines are unchanged; the untracked file is
// formatted whole; a second run prints nothing on stdout.
void formatWithNoArgumentsFormatsChangedLinesAndUntrackedFilesThenPrintsNothingOnASecondRun()
{
    std::string dir = makeTempDir();
    std::string narrowDir = dir;
    std::string committedPath = dir + "committed.cpp";
    std::string untrackedPath = dir + "untracked.cpp";

    writeFixture(committedPath, "int a = 1;\nint b = 2;\n");
    makeRepository(narrowDir, { "committed.cpp" }, "initial", __LINE__);

    writeFixture(committedPath, "int a = 1;\nint c=3;\nint b = 2;\n"); // one misformatted line inserted
    writeFixture(untrackedPath, misformattedCpp);
    std::string narrowCommitted = committedPath;
    std::string narrowUntracked = untrackedPath;

    withCurrentDirectory(dir,
                         [&] {
                             Result checked = runForge({ "format", "--check" });
                             CHECK(checked.code == 1);
                             CHECK(readFile(narrowCommitted) == "int a = 1;\nint c=3;\nint b = 2;\n");
                             CHECK(readFile(narrowUntracked) == misformattedCpp);
                             Result r = runForge({ "format" });
                             CHECK(r.code == 0);
                             CHECK(checked.out == r.out);
                             CHECK(r.out.find("committed.cpp") != std::string::npos);
                             CHECK(r.out.find("untracked.cpp") != std::string::npos);
                         });

    auto committedAfter = readFile(narrowCommitted);
    CHECK(committedAfter.has_value());
    if (committedAfter) {
        CHECK(committedAfter->starts_with("int a = 1;\n"));
        CHECK(committedAfter->find("int c = 3;\n") != std::string::npos);
        CHECK(committedAfter->ends_with("int b = 2;\n"));
    }

    auto untrackedAfter = readFile(narrowUntracked);
    CHECK(untrackedAfter.has_value());
    if (untrackedAfter)
        CHECK(*untrackedAfter != misformattedCpp);

    withCurrentDirectory(dir,
                         [&] {
                             Result r2 = runForge({ "format" });
                             CHECK(r2.code == 0);
                             CHECK(r2.out.empty());
                         });

    removeAll(dir);
}

void formatWithNoArgumentsOnACleanTreeGivesTheNoFilesMessage()
{
    std::string dir = makeTempDir();
    std::string narrowDir = dir;
    writeFixture(dir + "clean.cpp", "int x = 1;\n");
    makeRepository(narrowDir, { "clean.cpp" }, "initial", __LINE__);

    withCurrentDirectory(dir,
                         [&] {
                             Result r = runForge({ "format" });
                             CHECK(r.code == 0);
                             CHECK(r.out.empty());
                             CHECK(r.err == "forge format: no C/C++ file differs from HEAD\n");
                         });
    removeAll(dir);
}

// Replaces formatWithNoArgumentsGivesItsError (design "Command line": the bare form now runs
// listChangedFiles instead of rejecting the missing --all/paths).
void formatWithNoArgumentsOutsideARepositoryGivesTheGitError()
{
    std::string dir = makeTempDir();
    withCurrentDirectory(dir,
                         [&] {
                             Result r = runForge({ "format" });
                             CHECK(r.code == 1);
                             CHECK(r.out.empty());
                             CHECK(r.err.starts_with("forge format: git failed in .: "));
                             CHECK(r.err.find("git repository") != std::string::npos);
                         });
    removeAll(dir);
}

// `forge format --changed <path>...` formats only changed lines of named tracked files (plus
// untracked named files whole), leaving untouched lines in named files and all unnamed dirty or
// untracked files in the repository untouched.
void formatChangedWithPathsScopesDiffToNamedFilesAndLeavesOtherFilesUntouched()
{
    Result allAndChanged = runForge({ "format", "--all", "--changed" });
    CHECK(allAndChanged.code == 1);
    CHECK(allAndChanged.err == "forge format: give --all or --changed, not both\n");

    std::string outside = makeTempDir();
    writeFixture(outside + "a.cpp", misformattedCpp);
    withCurrentDirectory(outside, [&] {
        Result r = runForge({ "format", "--changed", "a.cpp" });
        CHECK(r.code == 1);
        CHECK(r.out.empty());
        CHECK(r.err.starts_with("forge format: git failed in "));
    });

    std::string dir = makeTempDir();
    std::string targetPath = dir + "target.cpp";
    std::string cleanPath = dir + "clean.cpp";
    std::string oldPath = dir + "oldName.cpp";
    std::string renamedPath = dir + "renamed.cpp";
    std::string namedUntrackedPath = dir + "namedUntracked.cpp";
    std::string otherDirtyPath = dir + "otherDirty.cpp";
    std::string otherUntrackedPath = dir + "otherUntracked.cpp";
    std::string txtPath = dir + "notes.txt";

    // Pre-existing misformatted lines in HEAD stay untouched when only an inserted line changes.
    const std::string targetBase = "int a=1;\nint b=2;\n";
    const std::string targetEdited = "int a=1;\nint c=3;\nint b=2;\n";
    const std::string cleanBase = "int k=9;\n";
    const std::string renamedBase = "int r0=0;\nint r1=1;\n";
    const std::string renamedEdited = "int r0=0;\nint r2=2;\nint r1=1;\n";
    const std::string otherDirtyEdited = "int x=1;\nint y=2;\n";

    writeFixture(targetPath, targetBase);
    writeFixture(cleanPath, cleanBase);
    writeFixture(oldPath, renamedBase);
    writeFixture(otherDirtyPath, "int x=1;\n");
    makeRepository(dir, { "target.cpp", "clean.cpp", "oldName.cpp", "otherDirty.cpp" }, "initial", __LINE__);

    runGit(dir, { "mv", "oldName.cpp", "renamed.cpp" }, __LINE__);
    writeFixture(targetPath, targetEdited);
    writeFixture(renamedPath, renamedEdited);
    writeFixture(namedUntrackedPath, misformattedCpp);
    writeFixture(otherDirtyPath, otherDirtyEdited);
    writeFixture(otherUntrackedPath, misformattedCpp);
    writeFixture(txtPath, "not c++\n");

    withCurrentDirectory(dir, [&] {
        Result badExt = runForge({ "format", "--changed", "target.cpp", "notes.txt" });
        CHECK(badExt.code == 1);
        CHECK(badExt.err == "forge format: not a C or C++ file: notes.txt\n");
        CHECK(readFile(targetPath) == targetEdited);

        Result checked = runForge({ "format", "--changed", "--check", "target.cpp", "clean.cpp",
                                    "renamed.cpp", "namedUntracked.cpp" });
        CHECK(checked.code == 1);
        CHECK(checked.out == "target.cpp\nrenamed.cpp\nnamedUntracked.cpp\n");
        CHECK(checked.err.find("3 would change, 1 unchanged, 0 errors") != std::string::npos);
        CHECK(readFile(targetPath) == targetEdited);

        Result formatted = runForge({ "format", "--changed", "target.cpp", "clean.cpp",
                                      "renamed.cpp", "namedUntracked.cpp" });
        CHECK(formatted.code == 0);
        CHECK(formatted.out == checked.out);
        CHECK(formatted.err.find("3 changed, 1 unchanged, 0 errors") != std::string::npos);

        Result second = runForge({ "format", "--changed", "target.cpp", "clean.cpp",
                                   "renamed.cpp", "namedUntracked.cpp" });
        CHECK(second.code == 0);
        CHECK(second.out.empty());
        CHECK(second.err.find("0 changed, 4 unchanged, 0 errors") != std::string::npos);
    });

    CHECK(readFile(targetPath) == "int a=1;\nint c = 3;\nint b=2;\n");
    CHECK(readFile(cleanPath) == cleanBase);
    CHECK(readFile(renamedPath) == "int r0=0;\nint r2 = 2;\nint r1=1;\n");
    CHECK(readFile(namedUntrackedPath) != misformattedCpp);
    CHECK(readFile(otherDirtyPath) == otherDirtyEdited);
    CHECK(readFile(otherUntrackedPath) == misformattedCpp);

    removeAll(dir);
    removeAll(outside);
}

// An unmerged file unrelated to the named paths does not block `forge format --changed <path>...`,
// while naming the conflicted file itself reports the merge conflict error.
void formatChangedWithPathsIgnoresUnrelatedConflictAndFailsOnNamedConflict()
{
    std::string dir = makeTempDir();
    std::string okPath = dir + "ok.cpp";
    writeFixture(dir + "conflict.cpp", "int x = 0;\n");
    writeFixture(okPath, "int y = 0;\n");
    makeRepository(dir, { "conflict.cpp", "ok.cpp" }, "base", __LINE__);
    createMergeConflict(dir, "conflict.cpp", "int x = 1;\n", "int x = 2;\n", __LINE__);

    writeFixture(okPath, "int y = 0;\nint z=1;\n");

    withCurrentDirectory(dir, [&] {
        Result rOk = runForge({ "format", "--changed", "ok.cpp" });
        CHECK(rOk.code == 0);
        CHECK(rOk.out == "ok.cpp\n");

        Result rConflict = runForge({ "format", "--changed", "conflict.cpp" });
        CHECK(rConflict.code == 1);
        CHECK(rConflict.err.find("conflict.cpp: unresolved merge conflict") != std::string::npos);
    });

    CHECK(readFile(okPath) == "int y = 0;\nint z = 1;\n");
    removeAll(dir);
}

// 1 worker never races, so its output is already in argument order: the oracle for what the
// 8-worker run over an identical copy must also produce (design "Per file": "The bytes written do
// not depend on the pool size").
void oneWorkerAndEightWorkersProduceByteIdenticalResults(std::string_view clangFormat)
{
    constexpr int fileCount = 12;
    std::string dirA = makeTempDir();
    std::string dirB = makeTempDir();
    std::vector<std::string> names;
    std::vector<std::string> pathsA;
    std::vector<std::string> pathsB;
    for (int i = 0; i < fileCount; ++i) {
        std::string name = "file" + std::to_string(i) + ".cpp";
        names.push_back(name);
        // Every third file starts already formatted; the rest are misformatted, so 8 of 12 change.
        std::string_view content = (i % 3 == 0) ? std::string_view("int x = 1;\n") : misformattedCpp;
        writeFixture(dirA + name, content);
        writeFixture(dirB + name, content);
        pathsA.push_back(dirA + name);
        pathsB.push_back(dirB + name);
    }

    auto asTargets = [](const std::vector<std::string>& paths) {
        std::vector<FormatTarget> targets;
        for (const std::string& path : paths)
            targets.push_back(FormatTarget{ path, std::string() });
        return targets;
    };
    std::string outA, errA, outB, errB;
    int codeA = formatFiles(clangFormat, asTargets(pathsA), 1, Sink{ &outA, writeString }, Sink{ &errA, writeString });
    int codeB = formatFiles(clangFormat, asTargets(pathsB), 8, Sink{ &outB, writeString }, Sink{ &errB, writeString });
    CHECK(codeA == 0);
    CHECK(codeB == 0);
    CHECK(errA == "forge format: 8 changed, 4 unchanged, 0 errors\n");
    CHECK(errB == "forge format: 8 changed, 4 unchanged, 0 errors\n");

    std::string expected;
    for (int i = 0; i < fileCount; ++i)
        if (i % 3 != 0)
            expected += names[i] + "\n";

    // Strips dir's own path from text, so the two runs' distinct directories do not defeat the
    // comparison: only the relative names and their order matter here.
    auto stripDir = [](const std::string& text, const std::string& dir) {
        const std::string& prefix = dir;
        std::string result = text;
        std::size_t at;
        while ((at = result.find(prefix)) != std::string::npos)
            result.erase(at, prefix.size());
        return result;
    };
    CHECK(stripDir(outA, dirA) == expected);
    CHECK(stripDir(outB, dirB) == expected);

    for (const std::string& name : names) {
        auto contentA = readFile(dirA + name);
        auto contentB = readFile(dirB + name);
        CHECK(contentA.has_value() && contentB.has_value());
        if (contentA && contentB)
            CHECK(*contentA == *contentB);
    }

    removeAll(dirA);
    removeAll(dirB);
}

// 1 worker: a single thread walks paths strictly in order, so a mutant that stops after the first
// error (instead of continuing to the next index) reliably drops paths[2] from outText.
void oneInvalidUtf8FileGivesItsErrorWhileOthersStillFormat(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string goodA = dir + "good1.cpp";
    std::string bad = dir + "bad.cpp";
    std::string goodB = dir + "good2.cpp";
    writeFixture(goodA, misformattedCpp);
    writeFixture(bad, "int x = 1;\n" + byte(0x80) + "\n");
    writeFixture(goodB, misformattedCpp);

    std::vector<std::string> paths = { goodA, bad, goodB };
    std::vector<FormatTarget> targets;
    for (const std::string& path : paths)
        targets.push_back(FormatTarget{ path, std::string() });
    std::string outText, errText;
    int code = formatFiles(clangFormat, targets, 1, Sink{ &outText, writeString }, Sink{ &errText, writeString });

    CHECK(code == 1);
    CHECK(outText == paths[0] + "\n" + paths[2] + "\n");
    CHECK(errText.find("forge format: " + paths[1] + ": not valid UTF-8") != std::string::npos);
    CHECK(errText.ends_with("forge format: 2 changed, 0 unchanged, 1 errors\n"));

    removeAll(dir);
}
} // namespace

// --- forge claims ---

void claimsRecognizesConnectivesAndTheirDirections()
{
    struct Case {
        std::string_view text;
        std::string_view pattern;
        std::string_view antecedent;
        std::string_view consequent;
        bool negated;
        std::size_t directions;
    };
    const Case cases[] = {
        { "If P, Q.", "if", "P", "Q", false, 1 },
        { "If P, then Q.", "if", "P", "Q", false, 1 },
        { "Q if P.", "if", "P", "Q", false, 1 },
        { "Q, if P.", "if", "P", "Q", false, 1 },
        { "Q only if P.", "only if", "Q", "P", false, 1 },
        { "Q if and only if P.", "if and only if", "P", "Q", false, 2 },
        { "If and only if P, Q.", "if and only if", "P", "Q", false, 2 },
        { "Q unless P.", "unless", "P", "Q", true, 1 },
        { "Unless P, Q.", "unless", "P", "Q", true, 1 },
        { "IF P, Q.", "if", "P", "Q", false, 1 },
    };
    for (const Case& c : cases) {
        auto found = inspectClaims(c.text);
        CHECK(found.size() == 1);
        if (found.size() != 1)
            continue;
        CHECK(found[0].status == ClaimStatus::recognized);
        CHECK(found[0].pattern == c.pattern);
        CHECK(found[0].implications.size() == c.directions);
        if (found[0].implications.empty())
            continue;
        const auto& implication = found[0].implications[0];
        CHECK(implication.antecedent.text == c.antecedent);
        CHECK(implication.antecedent.negated == c.negated);
        CHECK(implication.consequent.text == c.consequent);
        CHECK(!implication.consequent.negated);
        if (found[0].implications.size() == 2) {
            CHECK(found[0].implications[1].antecedent.text == implication.consequent.text);
            CHECK(found[0].implications[1].consequent.text == implication.antecedent.text);
        }
    }
}

void claimsHandlesExplicitNegationWithoutInventingItsScope()
{
    struct Case {
        std::string_view sentence;
        std::string_view positive;
    };
    const Case cases[] = {
        { "The function does not modify the buffer unless validation succeeds.", "The function does modify the buffer" },
        { "The buffer isn't empty if validation succeeds.", "The buffer is empty" },
        { "The buffer cannot change if validation succeeds.", "The buffer can change" },
        { "The buffer can't change if validation succeeds.", "The buffer can change" },
        { "The buffer won't change if validation succeeds.", "The buffer will change" },
        { "The buffer hasn't changed if validation succeeds.", "The buffer has changed" },
    };
    for (const Case& c : cases) {
        auto found = inspectClaims(c.sentence);
        CHECK(found.size() == 1 && found[0].status == ClaimStatus::recognized);
        if (found.size() != 1 || found[0].implications.empty())
            continue;
        CHECK(found[0].implications[0].consequent.text == c.positive);
        CHECK(found[0].implications[0].consequent.negated);
    }
    auto negativeCondition = inspectClaims("If the buffer is not empty, the operation does not fail.");
    CHECK(negativeCondition.size() == 1 && negativeCondition[0].status == ClaimStatus::recognized);
    if (negativeCondition.size() == 1 && !negativeCondition[0].implications.empty()) {
        CHECK(negativeCondition[0].implications[0].antecedent.negated);
        CHECK(negativeCondition[0].implications[0].consequent.negated);
    }
}

void claimsImplicationsMatchTruthTables()
{
    for (std::string_view connective : { "if", "only if", "if and only if", "unless" })
        for (bool negativeP : { false, true })
            for (bool negativeQ : { false, true }) {
                std::string p = negativeP ? "P is not valid" : "P is valid";
                std::string q = negativeQ ? "Q is not valid" : "Q is valid";
                auto found = inspectClaims(q + " " + std::string(connective) + " " + p + ".");
                CHECK(found.size() == 1 && found[0].status == ClaimStatus::recognized);
                if (found.size() != 1 || found[0].implications.empty())
                    continue;
                for (bool pValue : { false, true })
                    for (bool qValue : { false, true }) {
                        auto value = [&](const ClaimProposition& proposition) {
                            bool base = proposition.text == "P is valid" ? pValue : qValue;
                            return base != proposition.negated;
                        };
                        bool actual = true;
                        for (const auto& implication : found[0].implications) {
                            bool a = value(implication.antecedent);
                            bool b = value(implication.consequent);
                            bool forward = !a || b;
                            bool contrapositive = b || !a;
                            CHECK(forward == contrapositive);
                            actual = actual && forward;
                        }
                        bool pClause = pValue != negativeP;
                        bool qClause = qValue != negativeQ;
                        bool expected = connective == "if" ? !pClause || qClause : connective == "only if" ? !qClause || pClause
                                                                               : connective == "unless"    ? pClause || qClause
                                                                                                           : pClause == qClause;
                        CHECK(actual == expected);
                    }
            }
}

void claimsReportsUnsupportedAndAmbiguousRatherThanGuessing()
{
    for (std::string_view text : {
             "If P Q.",
             "Q if P unless R.",
             "If P, Q if R.",
             "All entries are valid if P.",
             "Q if P and R.",
             "Q if P or R.",
             "Q if the buffer that is not empty returns.",
             "Q if P, R.",
             "If P, Q, R.",
             "Q if the buffer is not not empty.",
             "Q if the buffer never changes.",
             "Q if not empty.",
             "Q if the buffer must not change.",
             "Q if the buffer mustn't change.",
             "Q if the buffer isn't.",
             "Q if the buffer does not.",
             "Q if P then R.",
             "Q even if P.",
             "Q as if P.",
             "Q if P but R.",
             "Q if P else R.",
         }) {
        auto found = inspectClaims(text);
        CHECK(found.size() == 1);
        if (found.size() == 1) {
            CHECK(found[0].status == ClaimStatus::ambiguous);
            CHECK(!found[0].reason.empty() && found[0].implications.empty());
        }
    }
    for (std::string_view text : { "A plain sentence.", "Q if.", "If , Q.", "Only if P, Q.",
                                   "Q if (P).", "Q if P?", "Q if `P`.", "Q if \"P\".", "Q if 'the buffer is not empty'.",
                                   "Q if x == 0.", "Q if ...", "Q if P\x1A.", "Q if \xC3\xA9." }) {
        auto found = inspectClaims(text);
        CHECK(found.size() == 1);
        if (found.size() == 1) {
            CHECK(found[0].status == ClaimStatus::unsupported);
            CHECK(!found[0].reason.empty() && found[0].implications.empty());
        }
    }
    CHECK(inspectClaims("").empty());
    CHECK(inspectClaims(" \n\t ").empty());
}

void claimsPreservesSentenceAndCommentLocations()
{
    auto plain = inspectClaims("  If P,\n Q.\n\nQ only if P.\nOrdinary text");
    CHECK(plain.size() == 3);
    if (plain.size() == 3) {
        CHECK(plain[0].sentence == "If P, Q." && plain[0].line == 1 && plain[0].column == 3);
        CHECK(plain[1].line == 4 && plain[1].column == 1);
        CHECK(plain[2].status == ClaimStatus::unsupported && plain[2].line == 5);
    }
    std::string source = "const char* s = \"If P, Q.\";\n"
                         "const char* r = R\"(Q unless P.)\";\n"
                         "// If P,\n"
                         "// Q.\n"
                         "int value; // Q only if P.\n"
                         "/**\n"
                         " * Unless P,\n"
                         " * Q.\n"
                         " */\n"
                         "// If P,\n"
                         "int unrelated;\n"
                         "// Q.\n";
    auto comments = inspectCommentClaims(source);
    CHECK(comments.has_value());
    if (!comments)
        return;
    CHECK(comments->size() == 5);
    if (comments->size() == 5) {
        CHECK((*comments)[0].sentence == "If P, Q." && (*comments)[0].line == 3 && (*comments)[0].column == 4);
        CHECK((*comments)[1].sentence == "Q only if P." && (*comments)[1].line == 5 && (*comments)[1].column == 15);
        CHECK((*comments)[2].sentence == "Unless P, Q." && (*comments)[2].line == 7 && (*comments)[2].column == 4);
        CHECK((*comments)[3].status != ClaimStatus::recognized);
        CHECK((*comments)[4].status == ClaimStatus::unsupported && (*comments)[4].line == 12);
    }
    auto unicode = inspectCommentClaims("int \xC3\xA9; /* Q if P. */");
    CHECK(unicode && unicode->size() == 1 && (*unicode)[0].column == 11);
    auto unicodeSentence = inspectCommentClaims("/* \xC3\xA9. If P, Q. */");
    CHECK(unicodeSentence && unicodeSentence->size() == 2 && (*unicodeSentence)[1].column == 7);
    auto badComment = inspectCommentClaims("/* If P, Q.");
    CHECK(!badComment && badComment.error().find("unterminated") != std::string::npos);
}

void claimsCliReportsAnalysisAndInputErrors()
{
    Result text = runForge({ "claims", "--text", "Q only if P." });
    CHECK(text.code == 0);
    CHECK(text.out == "<text>:1:1: recognized: Q only if P.\n"
                      "  pattern: only if (conditional reading; clauses are opaque)\n"
                      "  implication: [Q] => [P]\n"
                      "  contrapositive: NOT [P] => NOT [Q]\n"
                      "  converse not implied by this conditional alone: [P] => [Q]\n"
                      "  inverse not implied by this conditional alone: NOT [Q] => NOT [P]\n");
    CHECK(text.err == "forge claims: 1 recognized, 0 ambiguous, 0 unsupported, 0 errors\n");
    Result unless = runForge({ "claims", "--text", "The function does not modify the buffer unless validation succeeds." });
    CHECK(unless.code == 0);
    CHECK(unless.out.find("implication: NOT [validation succeeds] => NOT [The function does modify the buffer]") != std::string::npos);
    Result iff = runForge({ "claims", "--text", "Q if and only if P." });
    CHECK(iff.code == 0 && iff.out.find("converse not implied") == std::string::npos);
    CHECK(iff.out.find("implication: [Q] => [P]") != std::string::npos);
    Result identical = runForge({ "claims", "--text", "Q if Q." });
    CHECK(identical.code == 0 && identical.out.find("converse not implied") == std::string::npos);
    CHECK(identical.out.find("identical propositions:") != std::string::npos);
    Result uncertain = runForge({ "claims", "--text", "If P Q.\n\nOrdinary text." });
    CHECK(uncertain.code == 0 && uncertain.out.find("ambiguous:") != std::string::npos);
    CHECK(uncertain.out.find("unsupported:") != std::string::npos);
    Result help = runForge({ "claims", "--help" });
    CHECK(help.code == 0 && help.err.empty() && help.out.find("--stdin") != std::string::npos);
    Result literalHelp = runForge({ "claims", "--text", "--help" });
    CHECK(literalHelp.code == 0 && literalHelp.out.find("unsupported: --help") != std::string::npos);
    for (const auto& args : std::vector<std::vector<std::string_view>>{
             { "claims" },
             { "claims", "--text" },
             { "claims", "--stdin", "x.cpp" },
             { "claims", "--text", "Q if P", "x.cpp" },
             { "claims", "notes.txt" },
             { "claims", "--unknown" },
             { "claims", "x.cpp", "--stdin" },
         }) {
        Result invalid = runForge(args);
        CHECK(invalid.code == 1 && invalid.out.empty() && !invalid.err.empty());
    }
    Result badEncoding = runForge({ "claims", "--text", "\xFF" });
    CHECK(badEncoding.code == 1 && badEncoding.out.empty() && badEncoding.err.find("UTF-8") != std::string::npos);
    std::string dir = makeTempDir();
    std::string path = dir + "claims.cpp";
    std::string original = "\xEF\xBB\xBF// If P,\r\n// Q.\r\n";
    writeFixture(path, original);
    Result file = runForge({ "claims", path });
    CHECK(file.code == 0 && file.out.find(path + ":1:4: recognized: If P, Q.") != std::string::npos);
    CHECK(readFile(path) == original);
    Result missing = runForge({ "claims", dir + "missing.cpp", path });
    CHECK(missing.code == 1 && missing.out == file.out && missing.err.find("1 errors") != std::string::npos);
    writeFixture(path, "/* If P, Q.");
    Result malformed = runForge({ "claims", path });
    CHECK(malformed.code == 1 && malformed.err.find("unterminated") != std::string::npos);
    removeAll(dir);
}

void claimsCliReadsActualStdin()
{
    std::string program = testExecutablePath();
    program.erase(program.find_last_of("/\\") + 1);
#ifdef _WIN32
    program += "forge.exe";
#else
    program += "forge";
#endif
    const std::vector<std::string> arguments{ "claims", "--stdin" };
    for (std::string_view input : { "Q only if P.\r\n", "", "\xFF", "Q if P.\x1A\n" }) {
        auto child = runProcess(program, arguments, input);
        CHECK(child.has_value());
        if (!child)
            continue;
        auto expected = runForge({ "claims", "--text", input });
        CHECK(child->exitCode == expected.code);
        auto canonical = [](std::string text) {
            for (auto pos = text.find("<stdin>"); pos != std::string::npos; pos = text.find("<stdin>"))
                text.replace(pos, 7, "<text>");
            return text;
        };
        CHECK(canonical(child->out) == expected.out);
        CHECK(canonical(child->err) == expected.err);
    }
}

void grammarStubExposesStructureAndAgreement()
{
    for (std::string_view text : { "The list of entries are empty.", "The lists of entries is empty.",
                                   "The buffer were not valid.", "These children was ready." }) {
        GrammarAnalysis analysis = inspectGrammarSentence(text);
        CHECK(analysis.status == ClaimStatus::recognized && analysis.parse.has_value());
        CHECK(analysis.reason.empty());
        CHECK(analysis.diagnostics.size() == 1);
        if (analysis.parse && analysis.diagnostics.size() == 1) {
            CHECK(analysis.parse->subject.number != analysis.parse->verbNumber);
            CHECK(analysis.diagnostics[0].rule == "subject-verb-number");
            CHECK(analysis.diagnostics[0].message.find("Possible") != std::string::npos);
        }
    }
    GrammarAnalysis list = inspectGrammarSentence("The list of entries are empty.");
    CHECK(list.parse && list.parse->subject.text == "list" && list.parse->subject.number == GrammarNumber::singular);
    CHECK(list.parse && list.parse->ofObject && list.parse->ofObject->text == "entries" &&
          list.parse->ofObject->number == GrammarNumber::plural);
    CHECK(list.parse && list.parse->finiteVerb == "are" && list.parse->predicate == "empty" && !list.parse->negated);
    for (std::string_view text : { "The list of entries is empty.", "The lists of the entry are not empty.",
                                   "This buffer is valid.", "That buffer was full.", "Those buffers were unchanged.",
                                   "Children are safe.", "The indices are ready.", "THE BUFFER IS NOT EMPTY.",
                                   " \tThe\nbuffer is empty. \n" }) {
        GrammarAnalysis analysis = inspectGrammarSentence(text);
        CHECK(analysis.status == ClaimStatus::recognized && analysis.parse.has_value());
        CHECK(analysis.diagnostics.empty());
    }
    GrammarAnalysis negative = inspectGrammarSentence("The buffer is not empty.");
    CHECK(negative.parse && negative.parse->negated && negative.parse->predicate == "empty");
    for (bool plural : { false, true })
        for (std::string_view verb : { "is", "are", "was", "were" })
            for (bool negated : { false, true }) {
                std::string text = plural ? "The lists of the entry " : "The list of entries ";
                text += verb;
                text += negated ? " not empty." : " empty.";
                GrammarAnalysis analysis = inspectGrammarSentence(text);
                bool pluralVerb = verb == "are" || verb == "were";
                CHECK(analysis.status == ClaimStatus::recognized && analysis.parse.has_value());
                CHECK(analysis.diagnostics.size() == (plural != pluralVerb ? 1u : 0u));
                CHECK(analysis.parse && analysis.parse->negated == negated);
            }
}

void grammarStubDoesNotGuessUnsupportedGrammar()
{
    for (std::string_view text : { "The data is valid.", "The fish are ready.", "These buffer is empty.",
                                   "The buffers and entries are empty.", "The buffer is empty if the list is valid.",
                                   "The buffer that is empty is valid.", "The list of entries of items is empty.",
                                   "The buffer is not not empty.", "Every buffer is empty.",
                                   "The buffer of entries is valid.", "The buffer is never empty." }) {
        GrammarAnalysis analysis = inspectGrammarSentence(text);
        CHECK(analysis.status == ClaimStatus::ambiguous);
        CHECK(!analysis.parse && analysis.diagnostics.empty() && !analysis.reason.empty());
    }
    for (std::string_view text : { "", "The widget is empty.", "The glass is empty.", "Buffer is empty.",
                                   "The buffer contains entries.", "The buffer is", "The buffer is not",
                                   "The buffer is very empty.", "The buffer is frobnicated.", "The buffer.",
                                   "The", "The list of", "The buffer isn't empty.", "Is the buffer empty?",
                                   "The buffer is empty!", "The buffer is empty. The list is valid.",
                                   "The \xC3\xA9 is empty.", "The buffer is `empty`.", "The buffer is empty\x1A." }) {
        GrammarAnalysis analysis = inspectGrammarSentence(text);
        CHECK(analysis.status == ClaimStatus::unsupported);
        CHECK(!analysis.parse && analysis.diagnostics.empty() && !analysis.reason.empty());
    }
}

void grammarStubCliReusesClaimInputsAndLocations()
{
    Result mismatch = runForge({ "claims", "--grammar", "--text", "The list of entries are empty." });
    CHECK(mismatch.code == 0);
    CHECK(mismatch.out == "<text>:1:1: grammar recognized: The list of entries are empty.\n"
                          "  subject head: list (singular)\n"
                          "  of-phrase head: entries (plural; not the subject)\n"
                          "  finite verb: are (plural)\n"
                          "  predicate adjective: empty\n"
                          "  negation: none\n"
                          "  finding [subject-verb-number]: Possible subject-verb disagreement: subject head 'list' is singular, but 'are' is plural.\n");
    CHECK(mismatch.err == "forge claims: 1 recognized, 0 ambiguous, 0 unsupported, 0 errors\n");
    Result clean = runForge({ "claims", "--grammar", "--text", "The buffer is not empty." });
    CHECK(clean.code == 0 && clean.out.find("negation: not (predicate scope)") != std::string::npos);
    CHECK(clean.out.find("no subject-verb number mismatch") != std::string::npos);
    Result mixed = runForge({ "claims", "--grammar", "--text",
                              "The buffer is empty.\nThe data is valid.\nThe widget is ready." });
    CHECK(mixed.code == 0 && mixed.err == "forge claims: 1 recognized, 1 ambiguous, 1 unsupported, 0 errors\n");
    CHECK(mixed.out.find("<text>:2:1: grammar ambiguous:") != std::string::npos);
    CHECK(mixed.out.find("<text>:3:1: grammar unsupported:") != std::string::npos);
    Result defaultMode = runForge({ "claims", "--text", "The buffer is empty." });
    CHECK(defaultMode.code == 0 && defaultMode.out.find("grammar recognized") == std::string::npos);
    CHECK(defaultMode.out.find("unsupported:") != std::string::npos);
    Result help = runForge({ "claims", "--grammar", "--help" });
    CHECK(help.code == 0 && help.err.empty() && help.out.find("--grammar") != std::string::npos);
    for (const auto& args : std::vector<std::vector<std::string_view>>{
             { "claims", "--grammar" },
             { "claims", "--grammar", "--text" },
             { "claims", "--grammar", "--stdin", "x.cpp" },
             { "claims", "--grammar", "--grammar" },
             { "claims", "--grammar", "notes.txt" },
         }) {
        Result invalid = runForge(args);
        CHECK(invalid.code == 1 && invalid.out.empty() && !invalid.err.empty());
    }
    std::string dir = makeTempDir();
    std::string path = dir + "grammar.cpp";
    std::string original = "\xEF\xBB\xBF"
                           "int value; // The list of entries\r\n"
                           "// are empty.\r\nconst char* text = \"The buffer are empty.\";\r\n";
    writeFixture(path, original);
    Result file = runForge({ "claims", "--grammar", path });
    CHECK(file.code == 0 && file.out.find(path + ":1:15: grammar recognized: The list of entries are empty.") != std::string::npos);
    CHECK(file.err == "forge claims: 1 recognized, 0 ambiguous, 0 unsupported, 0 errors\n");
    CHECK(readFile(path) == original);
    removeAll(dir);
    std::string program = testExecutablePath();
    program.erase(program.find_last_of("/\\") + 1);
#ifdef _WIN32
    program += "forge.exe";
#else
    program += "forge";
#endif
    const std::vector<std::string> arguments{ "claims", "--grammar", "--stdin" };
    auto child = runProcess(program, arguments, "The list of entries are empty.\r\n");
    CHECK(child.has_value());
    if (child) {
        CHECK(child->exitCode == 0 && child->err == mismatch.err);
        std::string expected = mismatch.out;
        expected.replace(0, 6, "<stdin>");
        CHECK(child->out == expected);
    }
}

int runClaimsTests()
{
    int before = checks;
    claimsRecognizesConnectivesAndTheirDirections();
    claimsHandlesExplicitNegationWithoutInventingItsScope();
    claimsImplicationsMatchTruthTables();
    claimsReportsUnsupportedAndAmbiguousRatherThanGuessing();
    claimsPreservesSentenceAndCommentLocations();
    claimsCliReportsAnalysisAndInputErrors();
    claimsCliReadsActualStdin();
    grammarStubExposesStructureAndAgreement();
    grammarStubDoesNotGuessUnsupportedGrammar();
    grammarStubCliReusesClaimInputsAndLocations();
    std::fprintf(stderr, "claims: %d checks, %d total failures\n", checks - before, failures);
    return failures ? 1 : 0;
}

// --- forge spell ---

// The words of words (space-separated) whose isKnownWord answer is not known, each followed by a
// space, and printed on stderr so a failing check says which. dictionary: the words. words: the
// cases. known: the answer expected for every case.
std::string spellDisagreements(const Dictionary& dictionary, std::string_view words, bool known)
{
    std::string wrong;
    for (std::size_t start = 0; start < words.size();) {
        std::size_t space = words.find(' ', start);
        std::size_t end = space == std::string_view::npos ? words.size() : space;
        std::string_view word = words.substr(start, end - start);
        if (!word.empty() && isKnownWord(dictionary, word) != known)
            wrong += std::string(word) + " ";
        start = end + 1;
    }
    if (!wrong.empty())
        std::fprintf(stderr, "expected %s: %s\n", known ? "known" : "unknown", wrong.c_str());
    return wrong;
}

// A SCOWL header ends at a line "---"; '#' lines, blank lines and CRs are skipped; words are
// lower-cased.
void spellWordListSkipsHeaderCommentsAndBlanks()
{
    WordSet set;
    addWordList("Custom wordlist header\nnotaword\n---\nAlpha\r\n\n# comment\n  beta  \n", set);
    CHECK(set.size() == 2 && set.contains("alpha") && set.contains("beta"));
}

// SCOWL's words and the forms it lists are known; misspellings it does not list are not (fixtures:
// english.txt, and misspellings from Wikipedia's list of common misspellings).
void spellListedWordsAndTheirListedFormsAreKnown(Dictionary& dictionary)
{
    dictionary.added.clear();
    CHECK(spellDisagreements(dictionary, "committed beginning visited matrices children doesn't function's widget's users' value", true).empty());
    CHECK(spellDisagreements(dictionary, "commited writed runned begining comming basicly arised churchs teh qauds", false).empty());
}

// A listed stem keeps exactly the forms the list gives it, even when forge's words or the code add
// it, so the rules never turn commit into commited.
void spellListedStemsGetNoRuleFormsEvenWhenAdded(Dictionary& dictionary)
{
    dictionary.added = { "commit", "write", "run", "begin", "basic", "arise", "church", "come" };
    CHECK(spellDisagreements(dictionary, "commited writed runned begining basicly arised churchs comming", false).empty());
}

// An added stem the list lacks gets each regular form, spelled by the rules for e, y, ie, ee, o, x,
// -ic, -le and doubling, and none of the misspelled alternatives (fixtures: made-up stems that
// english.txt does not list, so only the rules can know them).
void spellAddedStemsGetTheRegularForms(Dictionary& dictionary)
{
    dictionary.added = { "glorp", "zeb", "florpy", "snarfle", "blix", "frumpic", "kodel", "tofo", "glie", "splee" };
    CHECK(spellDisagreements(dictionary,
                             "glorps glorped glorping glorper glorpest glorply glorpers glorpings glorp's glorps' "
                             "zebs zebbed zebbing zebber florpies florpied florpying florpier florpiest florpily "
                             "snarfles snarfled snarfling snarfler snarfly blixes blixed blixing frumpically "
                             "kodelled kodeled tofos tofoes glying glied spleed spleeing",
                             true)
              .empty());
    CHECK(spellDisagreements(dictionary, "glorpped zebed zebing florpys florpyed snarfleing snarfleed blixs blixxed frumpicly glieing",
                             false)
              .empty());
}

// There is no prefix rule: a prefix on a listed word is known only when listed or added, which
// keeps Wikipedia's common misspellings recomend, untill, mispell, destory and devide unknown.
void spellPrefixedWordsNeedTheListOrTheAddedWords(Dictionary& dictionary)
{
    dictionary.added = { "retriangulate" };
    CHECK(spellDisagreements(dictionary, "retriangulate retriangulates unclamped", true).empty());
    CHECK(spellDisagreements(dictionary, "recomend untill mispell destory devide subgradient", false).empty());
}

// Unknown comment words come back with their line and code-point column; code and string literals
// are not checked.
void spellReportsCommentWordsWithLinesAndCodePointColumns(Dictionary& dictionary)
{
    dictionary.added.clear();
    std::string_view source = "int x = 0; // the commited value\n"
                              "/* first line\n"
                              " * \xC2\xA7 teh second */\n"
                              "const char* s = \"teh qauds\"; int tehh = 1;\n";
    SpellCounts counts;
    auto found = spellCheckSource(dictionary, source, counts);
    CHECK(found.has_value());
    if (!found)
        return;
    CHECK(found->size() == 2);
    if (found->size() != 2)
        return;
    CHECK((*found)[0].line == 1 && (*found)[0].column == 19 && (*found)[0].word == "commited");
    CHECK((*found)[1].line == 3 && (*found)[1].column == 6 && (*found)[1].word == "teh");
    CHECK(counts.checked == 7);
}

// Chunks holding code (digits, _ . / \ ` @ & and brackets inside, or a hyphen at either end) are
// skipped and counted, never reported.
void spellSkipsCodeChunks(Dictionary& dictionary)
{
    dictionary.added.clear();
    std::string_view source = "// see e.g. foo_bar(), x86, http://x.y/tehh, `tehh --build`, @param, \\brief, &ntilde; and v2.0 -ings tehh-\n";
    SpellCounts counts;
    auto found = spellCheckSource(dictionary, source, counts);
    CHECK(found.has_value() && found->empty());
    CHECK(counts.skipped == 12);
    CHECK(counts.checked == 2);
}

// Straight and curly apostrophes, possessives, hyphens, capitals, acronym plurals, the code's
// identifiers and camelCase parts.
void spellHandlesApostrophesHyphensCapitalsAndIdentifiers(Dictionary& dictionary)
{
    dictionary.added.clear();
    std::string_view source = "int frobnicateWidget = 0;\n"
                              "// The frobnicateWidget's value doesn\xE2\x80\x99t re-enter well-knwon GPUs; see\n"
                              "// WriteQuadsToFile, not WriteQaudsToFile. NOTE the 'tehh' users' calloc'd QQXs colmax\n"
                              "void* p = calloc(1, 1); int colMax = 0;\n";
    CHECK(addIdentifiers(source, dictionary.added).has_value());
    SpellCounts counts;
    auto found = spellCheckSource(dictionary, source, counts);
    CHECK(found.has_value());
    if (!found)
        return;
    std::string words;
    for (const Misspelling& m : *found)
        words += m.word + "@" + std::to_string(m.line) + " ";
    CHECK(words == "knwon@2 Qauds@3 tehh@3 QQXs@3 ");
    if (words != "knwon@2 Qauds@3 tehh@3 QQXs@3 ")
        std::fprintf(stderr, "found: %s\n", words.c_str());
}

// A comment word that is one part of an identifier, not the whole of it, is known through that part
// (fixture: from a real C++ source file, the comment words of one line and the declaration of
// another; "unmap" is in neither list, and "metricunmap" whole does not match it).
void spellKnowsAnIdentifierPartWrittenAlone(Dictionary& dictionary)
{
    dictionary.added.clear();
    std::string_view source = "/* points are metric w; unmap to recover raw v (metricUnmap's */\n"
                              "Vec2d metricUnmap(const MetricFrame& f, const Vec2d& w);\n";
    CHECK(addIdentifiers(source, dictionary.added).has_value());
    SpellCounts counts;
    auto found = spellCheckSource(dictionary, source, counts);
    CHECK(found.has_value() && found->empty());
}

// `forge spell <path>` writes each unknown word as path:line:column: word and exits 1; a file whose
// comment words are all known gives no output and exits 0.
void spellCommandReportsUnknownWordsAndPassesCleanFiles()
{
    std::string dir = makeTempDir();
    std::string bad = dir + "bad.cpp";
    std::string good = dir + "good.cpp";
    writeFixture(dir + "bad.cpp", "int glorpWidget = 0; // the glorpWidgets teh\n");
    writeFixture(dir + "good.cpp", "// the value, well-known\n");
    Result r = runForge({ "spell", bad });
    CHECK(r.code == 1);
    CHECK(r.out == bad + ":1:42: teh\n");
    CHECK(r.err.find("1 unknown, 0 errors") != std::string::npos);
    Result clean = runForge({ "spell", good });
    CHECK(clean.code == 0);
    CHECK(clean.out.empty());
    CHECK(clean.err.find("0 unknown, 0 errors") != std::string::npos);
    removeAll(dir);
}

// A target with a HEAD version gets only the unknown words on lines that differ from it.
void spellFilesReportsOnlyLinesThatDifferFromTheBase()
{
    std::string dir = makeTempDir();
    std::string path = dir + "edit.cpp";
    writeFixture(dir + "edit.cpp", "// old teh\n// new tehh\n");
    std::string out;
    std::string err;
    std::vector<FormatTarget> targets{ FormatTarget{ path, "// old teh\n// new\n" } };
    CHECK(spellFiles(targets, Sink{ &out, writeString }, Sink{ &err, writeString }) == 1);
    CHECK(out == path + ":2:8: tehh\n");
    removeAll(dir);
}

// Every target's identifiers are known in every target's comments, including a target checked
// before the file that defines them.
void spellFilesKnowsIdentifiersFromLaterFiles()
{
    std::string dir = makeTempDir();
    std::string first = dir + "first.cpp";
    std::string second = dir + "second.cpp";
    writeFixture(dir + "first.cpp", "// qzvxWidget holds the state\n");
    writeFixture(dir + "second.cpp", "int qzvxWidget = 0;\n");
    std::string out;
    std::string err;
    std::vector<FormatTarget> targets{ FormatTarget{ first, "" }, FormatTarget{ second, "" } };
    CHECK(spellFiles(targets, Sink{ &out, writeString }, Sink{ &err, writeString }) == 0);
    CHECK(out.empty());
    removeAll(dir);
}

// spell takes format's arguments: --help prints the help; --all with paths, or a path that is not C
// or C++, is a named error.
void spellArgumentsFollowFormats()
{
    Result help = runForge({ "spell", "--help" });
    CHECK(help.code == 0 && help.out.starts_with("usage: forge spell"));
    Result both = runForge({ "spell", "--all", "x.cpp" });
    CHECK(both.code == 1 && both.err.starts_with("forge spell: give --all or file paths, not both"));
    Result allAndChanged = runForge({ "spell", "--all", "--changed" });
    CHECK(allAndChanged.code == 1 && allAndChanged.err == "forge spell: give --all or --changed, not both\n");
    Result text = runForge({ "spell", "notes.txt" });
    CHECK(text.code == 1 && text.err.starts_with("forge spell: not a C or C++ file: notes.txt"));
}

// `forge spell --changed <path>...` checks only changed comment lines of the named files (plus
// untracked named files whole), ignoring untouched typos and unnamed dirty files while still
// loading identifiers from every named file.
void spellChangedWithPathsScopesChecksToModifiedLinesOfNamedFiles()
{
    std::string dir = makeTempDir();
    std::string namedPath = dir + "named.cpp";
    std::string cleanPath = dir + "clean.cpp";
    std::string namedUntrackedPath = dir + "namedUntracked.cpp";
    std::string otherDirtyPath = dir + "otherDirty.cpp";

    writeFixture(namedPath, "// old teh\nint x = 0;\n");
    writeFixture(cleanPath, "// preExistingTypo qzvx\nint glorpSpecialName = 0;\n");
    writeFixture(otherDirtyPath, "// ok\n");
    makeRepository(dir, { "named.cpp", "clean.cpp", "otherDirty.cpp" }, "initial", __LINE__);

    // Added line in named.cpp uses clean.cpp's identifier (valid) plus one new typo (tehh).
    writeFixture(namedPath, "// old teh\n// glorpSpecialName tehh\nint x = 0;\n");
    writeFixture(namedUntrackedPath, "// untracked wronng\n");
    writeFixture(otherDirtyPath, "// ok\n// unrelatedTypo\n");

    withCurrentDirectory(dir, [&] {
        Result r = runForge({ "spell", "--changed", "named.cpp", "clean.cpp" });
        CHECK(r.code == 1);
        CHECK(r.out == "named.cpp:2:21: tehh\n");

        Result cleanOnly = runForge({ "spell", "--changed", "clean.cpp" });
        CHECK(cleanOnly.code == 0);
        CHECK(cleanOnly.out.empty());

        Result withUntracked = runForge({ "spell", "--changed", "namedUntracked.cpp" });
        CHECK(withUntracked.code == 1);
        CHECK(withUntracked.out == "namedUntracked.cpp:1:14: wronng\n");
    });

    removeAll(dir);
}

// --- forge inspect: reading PE files (inspect design, "5. forge inspect"). ---

// forge inspect on each fixture directory prints exactly its committed expected JSON (design
// "Tests, written first"): the fixtures are finished, committed input, never edited to match code.
void inspectPeFixturesMatchTheirExpectedJson()
{
    std::string fixtures = fixturesDirectory();
    withCurrentDirectory(fixtures,
                         [&] {
                             struct Case {
                                 std::string dir;
                                 int count;
                             };
                             Case cases[] = { { "peX64", 3 }, { "peArm64", 3 }, { "peMsvc", 1 } };
                             for (const Case& c : cases) {
                                 Result r = runForge({ "inspect", c.dir });
                                 auto expected = readFile(c.dir + ".json");
                                 CHECK(expected.has_value());
                                 CHECK(r.code == 0);
                                 if (expected)
                                     CHECK(r.out == *expected);
                                 CHECK(r.err.ends_with("forge inspect: " + std::to_string(c.count) + " read, 0 skipped, 0 errors\n"));
                             }
                         });
}

// resolveNeeded finds a dependency only in the importer's own directory, ignoring case, and never
// resolves an API set even when a file of that name sits right beside it (design "Resolution",
// "Tests, written first").
void inspectResolvesADependencyOnlyBesideTheImporterIgnoringCase()
{
    std::string fixtures = fixturesDirectory();
    auto mainBytes = readFile(fixtures + "peX64/main.dll");
    auto depBytes = readFile(fixtures + "peX64/dep.dll");
    auto lazyBytes = readFile(fixtures + "peX64/lazy.dll");
    CHECK(mainBytes.has_value() && depBytes.has_value() && lazyBytes.has_value());
    if (!mainBytes || !depBytes || !lazyBytes)
        return;

    auto mainReport = readPe("a/main.dll", *mainBytes);
    auto depReport = readPe("a/DEP.DLL", *depBytes);
    auto lazyElsewhere = readPe("b/lazy.dll", *lazyBytes);
    auto apiSetFile = readPe("a/api-ms-win-core-fixture-l1-1-0.dll", *lazyBytes);
    CHECK(mainReport.has_value() && depReport.has_value() && lazyElsewhere.has_value() && apiSetFile.has_value());
    if (!mainReport || !depReport || !lazyElsewhere || !apiSetFile)
        return;

    std::vector<BinaryReport> reports{ *mainReport, *depReport, *lazyElsewhere, *apiSetFile };
    resolveNeeded(reports);
    const BinaryReport& resolvedMain = reports[0];
    CHECK(resolvedMain.needed.size() == 3);
    for (const NeededLibrary& lib : resolvedMain.needed) {
        if (lib.name == "dep.dll")
            CHECK(lib.resolved == "a/DEP.DLL");
        else if (lib.name == "lazy.dll")
            CHECK(!lib.resolved.has_value());
        else if (lib.apiSet)
            CHECK(!lib.resolved.has_value());
        else
            CHECK(false); // an unexpected needed entry
    }
}

// Every truncation of every PE fixture gives readPe either the full file's report or a named error,
// never a crash or a read past the buffer (design "Tests, written first"), proven with a
// GuardedBuffer so a read past the end would crash the tests instead of reading garbage.
void inspectEveryTruncationOfEachPeFixtureGivesTheFullReportOrANamedError()
{
    std::string fixtures = fixturesDirectory();
    std::vector<std::string> files = { fixtures + "peX64/dep.dll", fixtures + "peX64/lazy.dll", fixtures + "peX64/main.dll",
                                       fixtures + "peArm64/dep.dll", fixtures + "peArm64/lazy.dll", fixtures + "peArm64/main.dll",
                                       fixtures + "peMsvc/forwarded.dll" };
    for (const std::string& file : files) {
        auto contents = readFile(file);
        CHECK(contents.has_value());
        if (!contents)
            continue;
        auto full = readPe(file, *contents);
        CHECK(full.has_value());

        int errors = 0;
        for (std::size_t length = 0; length < contents->size(); ++length) {
            GuardedBuffer guarded(std::string_view(*contents).substr(0, length));
            auto result = readPe(file, guarded.bytes());
            if (result)
                CHECK(full.has_value() && *result == *full);
            else
                ++errors;
        }
        CHECK(errors != 0); // the check saw real failures, not just successes
    }
}

// Proves GuardedBuffer's guard page really is inaccessible: a child that reads one byte past it
// must not exit 0 (design "Tests, written first").
void guardedBufferCrashesOnAReadPastTheEnd()
{
    ProcessResult r = runSelfChild({ "--child", "guard" });
#if __has_feature(address_sanitizer)
    if (r.exitCode != 0 && r.err.find("AddressSanitizer:") != std::string::npos &&
        r.err.find("READ memory access") != std::string::npos)
        return;
#endif
#ifdef _WIN32
    CHECK(r.exitCode == static_cast<int>(0xC0000005));
#else
    CHECK(r.exitCode == 128 + SIGSEGV);
#endif
}

// The file offsets of a few PE fields inside bytes, computed independently of inspect.cpp so the
// mutation tests below can flip them without depending on forge's own parser. sectionTable,
// numberOfSections: so a test that needs a section's own fields (the last one, say) need not
// recompute them.
struct PeFieldOffsets {
    std::size_t machine;
    std::size_t optionalHeaderMagic;
    std::size_t firstDelayLoadAttributes;
    std::size_t exportDirectory;
    std::size_t importDirectory;
    std::size_t sectionTable;
    std::uint16_t numberOfSections;
};

std::uint16_t readLe16ForTest(std::string_view bytes, std::size_t offset)
{
    return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset]) |
                                      (static_cast<unsigned char>(bytes[offset + 1]) << 8));
}

std::uint32_t readLe32ForTest(std::string_view bytes, std::size_t offset)
{
    return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3])) << 24);
}

// As readLe32ForTest, 8 bytes: used by the ELF tests below, whose section-header fields are 64-bit.
std::uint64_t readLe64ForTest(std::string_view bytes, std::size_t offset)
{
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset + i])) << (8 * i);
    return value;
}

// The file offset rva maps to by the design's rule (inspect design, "5. forge inspect"), or 0 if no
// section covers it: a test-local reimplementation of resolveRva's section lookup, independent of
// inspect.cpp's own.
std::size_t rvaToFileOffsetForTest(std::string_view bytes, std::size_t sectionTable, std::uint16_t numberOfSections,
                                   std::uint32_t rva)
{
    for (std::uint16_t s = 0; s < numberOfSections; ++s) {
        std::size_t entry = sectionTable + 40 * s;
        std::uint32_t virtualSize = readLe32ForTest(bytes, entry + 8);
        std::uint32_t virtualAddress = readLe32ForTest(bytes, entry + 12);
        std::uint32_t sizeOfRawData = readLe32ForTest(bytes, entry + 16);
        std::uint32_t pointerToRawData = readLe32ForTest(bytes, entry + 20);
        std::uint32_t span = std::max(virtualSize, sizeOfRawData);
        if (rva >= virtualAddress && rva < virtualAddress + span)
            return pointerToRawData + (rva - virtualAddress);
    }
    return 0;
}

PeFieldOffsets locatePeFields(std::string_view bytes)
{
    std::uint32_t lfanew = readLe32ForTest(bytes, 0x3C);
    std::size_t coff = lfanew + 4;
    std::uint16_t numberOfSections = readLe16ForTest(bytes, coff + 2);
    std::uint16_t sizeOfOptionalHeader = readLe16ForTest(bytes, coff + 16);
    std::size_t optOffset = lfanew + 24;
    std::uint32_t numberOfRvaAndSizes = readLe32ForTest(bytes, optOffset + 108);
    CHECK(numberOfRvaAndSizes > 13);
    std::uint32_t exportRva = readLe32ForTest(bytes, optOffset + 112 + 8 * 0);
    std::uint32_t importRva = readLe32ForTest(bytes, optOffset + 112 + 8 * 1);
    std::uint32_t delayRva = readLe32ForTest(bytes, optOffset + 112 + 8 * 13);
    std::size_t sectionTable = optOffset + sizeOfOptionalHeader;

    std::size_t exportFileOffset = rvaToFileOffsetForTest(bytes, sectionTable, numberOfSections, exportRva);
    std::size_t importFileOffset = rvaToFileOffsetForTest(bytes, sectionTable, numberOfSections, importRva);
    std::size_t delayFileOffset = rvaToFileOffsetForTest(bytes, sectionTable, numberOfSections, delayRva);
    CHECK(exportFileOffset != 0);
    CHECK(importFileOffset != 0);
    CHECK(delayFileOffset != 0);
    return PeFieldOffsets{ coff, optOffset, delayFileOffset, exportFileOffset, importFileOffset, sectionTable, numberOfSections };
}

// Writes value as 4 little-endian bytes into bytes at offset, for the mutation tests below.
void setLe32ForTest(std::string& bytes, std::size_t offset, std::uint32_t value)
{
    for (std::size_t i = 0; i < 4; ++i)
        bytes[offset + i] = static_cast<char>((value >> (8 * i)) & 0xFF);
}

// readPe checks its own preconditions rather than trusting the caller (inspect design, "5. forge
// inspect"): text with no PE structure at all is rejected for missing the "MZ" magic, not
// misreported as some downstream field being wrong; main.dll's own bytes with the signature's first
// byte changed name the missing "PE\0\0" signature and the exact offset checked.
void readPeChecksItsOwnMagicAndSignature()
{
    auto notPe = readPe("x.dll", "just text\n");
    CHECK(!notPe.has_value());
    if (!notPe)
        CHECK(notPe.error() == "not a PE file: x.dll");

    auto empty = readPe("x.dll", "");
    CHECK(!empty.has_value());
    if (!empty)
        CHECK(empty.error() == "not a PE file: x.dll");

    auto original = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(original.has_value());
    if (!original)
        return;
    std::uint32_t lfanew = readLe32ForTest(*original, 0x3C);
    std::string mutated = *original;
    mutated[lfanew] = 'X'; // was 'P' of "PE\0\0"
    auto badSignature = readPe("x.dll", mutated);
    CHECK(!badSignature.has_value());
    if (!badSignature)
        CHECK(badSignature.error() == "PE signature not found at offset " + std::to_string(lfanew) + ": x.dll");
}

// Four named errors from main.dll's own bytes, each from one changed field (design "Tests, written
// first" 5): an unsupported PE32 optional header magic, an unsupported machine, a delay-load
// descriptor whose Attributes clears the "fields are RVAs" bit, and a name that is not valid UTF-8,
// its offset given exactly.
void inspectRejectsUnsupportedPeByName()
{
    auto original = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(original.has_value());
    if (!original)
        return;
    PeFieldOffsets offsets = locatePeFields(*original);

    {
        std::string mutated = *original;
        mutated[offsets.optionalHeaderMagic] = static_cast<char>(0x0B);
        mutated[offsets.optionalHeaderMagic + 1] = static_cast<char>(0x01);
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "PE32 (32-bit) not supported: x.dll");
    }
    {
        std::string mutated = *original;
        mutated[offsets.machine] = static_cast<char>(0x4C);
        mutated[offsets.machine + 1] = static_cast<char>(0x01);
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "PE machine 0x014c not supported: x.dll");
    }
    {
        std::string mutated = *original;
        mutated[offsets.firstDelayLoadAttributes] = 0;
        mutated[offsets.firstDelayLoadAttributes + 1] = 0;
        mutated[offsets.firstDelayLoadAttributes + 2] = 0;
        mutated[offsets.firstDelayLoadAttributes + 3] = 0;
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "delay-load descriptor with virtual addresses not supported: x.dll");
    }
    {
        std::string mutated = *original;
        std::size_t at = mutated.find("namedExport");
        CHECK(at != std::string::npos);
        mutated[at] = static_cast<char>(0xFF);
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "name at offset " + std::to_string(at) + " is not valid UTF-8: x.dll");
    }
}

// A crafted NumberOfFunctions or NumberOfNames of 0xFFFFFFFF must not allocate a table of that size
// before checking it fits in the file: a many-GB allocation attempt is itself a denial of service.
// resolveRva checks the whole table's extent (with a 64-bit length, so the multiplication cannot
// overflow first) before any vector is sized, so the usual "not in the file" error comes back
// naming the table, using the same AddressOfFunctions/AddressOfNames the file already had.
void inspectRejectsAnExportTableCountThatWouldOverAllocate()
{
    auto original = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(original.has_value());
    if (!original)
        return;
    PeFieldOffsets offsets = locatePeFields(*original);
    std::uint32_t addressOfFunctions = readLe32ForTest(*original, offsets.exportDirectory + 28);
    std::uint32_t addressOfNames = readLe32ForTest(*original, offsets.exportDirectory + 32);

    auto hexTrimmedForTest = [](std::uint32_t value) {
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "%x", value);
        return std::string(buffer);
    };

    {
        std::string mutated = *original;
        setLe32ForTest(mutated, offsets.exportDirectory + 20, 0xFFFFFFFFu); // NumberOfFunctions
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() ==
                  "export address table at RVA 0x" + hexTrimmedForTest(addressOfFunctions) + " is not in the file: x.dll");
    }
    {
        std::string mutated = *original;
        setLe32ForTest(mutated, offsets.exportDirectory + 24, 0xFFFFFFFFu); // NumberOfNames
        auto result = readPe("x.dll", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "export name table at RVA 0x" + hexTrimmedForTest(addressOfNames) + " is not in the file: x.dll");
    }
}

// The lookup-table entry read must be bounds-checked against the actual buffer, not just against
// resolveRva's SizeOfRawData check (which only asks whether the section still claims to hold the
// bytes, not whether the file actually does): the first import descriptor's OriginalFirstThunk is
// pointed at the last 8 bytes the last section's header still claims, and then those bytes are cut
// off the file. resolveRva passes (the section header did not change), so only readLe's own check
// against bytes.size() can catch it; run through a GuardedBuffer so a missing check reads the guard
// page and crashes instead of returning the named error.
void lookupTableEntryPastTheTruncatedFileIsANamedErrorNotACrash()
{
    auto original = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(original.has_value());
    if (!original)
        return;
    PeFieldOffsets offsets = locatePeFields(*original);
    CHECK(offsets.numberOfSections > 0);
    CHECK(original->size() > 8);

    std::size_t lastEntry = offsets.sectionTable + 40 * (offsets.numberOfSections - 1);
    std::uint32_t lastVirtualAddress = readLe32ForTest(*original, lastEntry + 12);
    std::uint32_t lastSizeOfRawData = readLe32ForTest(*original, lastEntry + 16);
    CHECK(lastSizeOfRawData >= 8);
    std::uint32_t lastEightRva = lastVirtualAddress + lastSizeOfRawData - 8;

    std::string mutated = original->substr(0, original->size() - 8);
    setLe32ForTest(mutated, offsets.importDirectory + 0, lastEightRva); // OriginalFirstThunk

    GuardedBuffer guarded(mutated);
    auto result = readPe("x.dll", guarded.bytes());
    CHECK(!result.has_value());
    if (!result) {
        CHECK(result.error().find("import lookup table") != std::string::npos);
        CHECK(result.error().find("past end of file") != std::string::npos);
    }
}

// --- forge inspect: reading ELF files (inspect design, "5. forge inspect"). ---

// forge inspect on each ELF fixture directory prints exactly its committed expected JSON (inspect
// design, "Tests, written first"): the fixtures are finished, committed input, never edited to
// match code. Pins the soname, the needed list, RUNPATH against RPATH, the weak, protected and
// versioned exports, the unversioned import, glibc's real version requirements, and PIE against
// ET_EXEC.
void inspectElfFixturesMatchTheirExpectedJson()
{
    std::string fixtures = fixturesDirectory();
    withCurrentDirectory(fixtures,
                         [&] {
                             struct Case {
                                 std::string dir;
                                 int count;
                             };
                             Case cases[] = { { "elfX64", 4 }, { "elfArm64", 4 }, { "elfGnu", 3 } };
                             for (const Case& c : cases) {
                                 Result r = runForge({ "inspect", c.dir });
                                 auto expected = readFile(c.dir + ".json");
                                 CHECK(expected.has_value());
                                 CHECK(r.code == 0);
                                 if (expected)
                                     CHECK(r.out == *expected);
                                 CHECK(r.err.ends_with("forge inspect: " + std::to_string(c.count) + " read, 0 skipped, 0 errors\n"));
                             }
                         });
}

// resolveNeeded's ELF branch prefers DT_RUNPATH over DT_RPATH and expands $ORIGIN to the importer's
// own directory (inspect design, "Output", "Tests, written first").
void elfResolvesThroughRunpathAndIgnoresRpathWhenBothArePresent()
{
    std::string fixtures = fixturesDirectory();
    auto fixtureBytes = readFile(fixtures + "elfX64/libfixture.so");
    auto depBytes = readFile(fixtures + "elfX64/libdep.so");
    CHECK(fixtureBytes.has_value() && depBytes.has_value());
    if (!fixtureBytes || !depBytes)
        return;

    auto fixtureReport = readElf("a/libfixture.so", *fixtureBytes);
    auto depReport = readElf("a/lib/libdep.so", *depBytes);
    CHECK(fixtureReport.has_value() && depReport.has_value());
    if (!fixtureReport || !depReport)
        return;

    std::vector<BinaryReport> reports{ *fixtureReport, *depReport };
    resolveNeeded(reports);
    CHECK(reports[0].needed.size() == 1);
    if (reports[0].needed.size() == 1)
        CHECK(reports[0].needed[0].resolved == "a/lib/libdep.so");

    // Written by hand: DT_RUNPATH set to a directory without the library, DT_RPATH set to the
    // directory that actually holds it. The loader ignores DT_RPATH whenever DT_RUNPATH exists, so
    // this must resolve to nothing (one of review's named mutants: "read DT_RPATH when DT_RUNPATH
    // exists").
    BinaryReport importer;
    importer.path = "b/importer.so";
    importer.format = "elf";
    importer.machine = "x86-64";
    importer.kind = "library";
    // Both are written with $ORIGIN so that either would resolve if it were used: with a plain
    // relative directory the rpath entry could never match, and the check would hold whichever list
    // the code searched.
    importer.runpath = { "$ORIGIN/empty" };
    importer.rpath = { "$ORIGIN/holds" };
    importer.needed = { NeededLibrary{ "target.so", false, false, std::nullopt } };

    BinaryReport target;
    target.path = "b/holds/target.so";
    target.format = "elf";
    target.machine = "x86-64";
    target.kind = "library";

    std::vector<BinaryReport> secondReports{ importer, target };
    resolveNeeded(secondReports);
    CHECK(!secondReports[0].needed[0].resolved.has_value());
}

// Every truncation of every ELF fixture gives readElf either the full file's report or a named
// error, never a crash or a read past the buffer (inspect design, "Tests, written first"), as
// inspectEveryTruncationOfEachPeFixtureGivesTheFullReportOrANamedError proves for PE, through a
// GuardedBuffer so a read past the end would crash the tests instead of reading garbage.
void inspectEveryTruncationOfEachElfFixtureGivesTheFullReportOrANamedError()
{
    std::string fixtures = fixturesDirectory();
    std::vector<std::string> files = { fixtures + "elfX64/executable",
                                       fixtures + "elfX64/libdep.so",
                                       fixtures + "elfX64/libfixture.so",
                                       fixtures + "elfX64/libfixtureRpath.so",
                                       fixtures + "elfArm64/executable",
                                       fixtures + "elfArm64/libdep.so",
                                       fixtures + "elfArm64/libfixture.so",
                                       fixtures + "elfArm64/libfixtureRpath.so",
                                       fixtures + "elfGnu/executable",
                                       fixtures + "elfGnu/libglibcFixture.so",
                                       fixtures + "elfGnu/noPieExecutable" };
    for (const std::string& file : files) {
        auto contents = readFile(file);
        CHECK(contents.has_value());
        if (!contents)
            continue;
        auto full = readElf(file, *contents);
        CHECK(full.has_value());

        int errors = 0;
        for (std::size_t length = 0; length < contents->size(); ++length) {
            GuardedBuffer guarded(std::string_view(*contents).substr(0, length));
            auto result = readElf(file, guarded.bytes());
            if (result)
                CHECK(full.has_value() && *result == *full);
            else
                ++errors;
        }
        CHECK(errors != 0); // the check saw real failures, not just successes
    }
}

// Four named errors from libfixture.so's own bytes, each from one changed field (inspect design,
// "Tests, written first"): an unsupported EI_CLASS, EI_DATA, e_machine and e_type, each named with
// the exact decimal value read.
void elfRejectsUnsupportedFilesByName()
{
    auto original = readFile(fixturesDirectory() + "elfX64/libfixture.so");
    CHECK(original.has_value());
    if (!original)
        return;

    {
        std::string mutated = *original;
        mutated[4] = static_cast<char>(1); // EI_CLASS: was 2 (ELFCLASS64)
        auto result = readElf("x.so", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "32-bit ELF not supported: x.so");
    }
    {
        std::string mutated = *original;
        mutated[5] = static_cast<char>(2); // EI_DATA: was 1 (ELFDATA2LSB)
        auto result = readElf("x.so", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "big-endian ELF not supported: x.so");
    }
    {
        std::string mutated = *original;
        mutated[18] = static_cast<char>(40); // e_machine: was 62 (EM_X86_64)
        mutated[19] = 0;
        auto result = readElf("x.so", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "ELF machine 40 not supported: x.so");
    }
    {
        std::string mutated = *original;
        mutated[16] = static_cast<char>(1); // e_type: was 3 (ET_DYN)
        mutated[17] = 0;
        auto result = readElf("x.so", mutated);
        CHECK(!result.has_value());
        if (!result)
            CHECK(result.error() == "ELF type 1 not supported: x.so");
    }
}

// The file offset of a dynamic symbol's st_other byte, found by walking the section headers
// independently of inspect.cpp's own ELF reader, as locatePeFields does for PE, so the mutation
// test below does not depend on forge's own parsing to find what it then mutates.
struct ElfSymbolLocation {
    std::size_t entry = 0;         // the symbol's own 24-byte table entry
    std::size_t index = 0;         // its index in the table
    std::size_t versionEntry = 0;  // its 2-byte .gnu.version entry, or 0 when the file has no such section
};

ElfSymbolLocation locateElfDynamicSymbol(std::string_view bytes, std::string_view symbolName)
{
    std::size_t shoff = static_cast<std::size_t>(readLe64ForTest(bytes, 40));
    std::uint16_t shentsize = readLe16ForTest(bytes, 58);
    std::uint16_t shnum = readLe16ForTest(bytes, 60);

    std::size_t dynsymOffset = 0;
    std::size_t dynsymSize = 0;
    std::size_t dynsymEntsize = 0;
    std::uint32_t dynsymLink = 0;
    std::size_t versymOffset = 0;
    for (std::uint16_t s = 0; s < shnum; ++s) {
        std::size_t entry = shoff + static_cast<std::size_t>(shentsize) * s;
        std::uint32_t type = readLe32ForTest(bytes, entry + 4);
        if (type == 11) // SHT_DYNSYM
        {
            dynsymOffset = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 24));
            dynsymSize = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 32));
            dynsymLink = readLe32ForTest(bytes, entry + 40);
            dynsymEntsize = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 56));
        } else if (type == 0x6FFFFFFF) // SHT_GNU_versym
        {
            versymOffset = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 24));
        }
    }
    CHECK(dynsymEntsize != 0);

    std::size_t stringsOffset = 0;
    if (dynsymLink < shnum) {
        std::size_t entry = shoff + static_cast<std::size_t>(shentsize) * dynsymLink;
        stringsOffset = static_cast<std::size_t>(readLe64ForTest(bytes, entry + 24));
    }

    std::size_t count = dynsymEntsize == 0 ? 0 : dynsymSize / dynsymEntsize;
    for (std::size_t i = 1; i < count; ++i) {
        std::size_t entry = dynsymOffset + dynsymEntsize * i;
        std::uint32_t nameOffset = readLe32ForTest(bytes, entry);
        std::size_t nameAt = stringsOffset + nameOffset;
        std::size_t end = nameAt;
        while (bytes[end] != '\0')
            ++end;
        if (bytes.substr(nameAt, end - nameAt) == symbolName)
            return ElfSymbolLocation{ entry, i, versymOffset == 0 ? 0 : versymOffset + 2 * i };
    }
    CHECK(false); // the symbol must be found: a test bug, not an expected outcome
    return ElfSymbolLocation{};
}

// No linker puts a hidden symbol in .dynsym, so this patches one in directly: setting namedExport's
// st_other to STV_HIDDEN removes it from exports while the other three (weak, protected and data)
// stay (inspect design, "Tests, written first"; one of review's named mutants: "report hidden
// symbols as exports").
void elfDoesNotExportAHiddenSymbol()
{
    auto original = readFile(fixturesDirectory() + "elfX64/libfixture.so");
    CHECK(original.has_value());
    if (!original)
        return;
    auto before = readElf("x.so", *original);
    CHECK(before.has_value());
    if (!before)
        return;
    CHECK(before->exports.size() == 4);

    std::string mutated = *original;
    ElfSymbolLocation named = locateElfDynamicSymbol(mutated, "namedExport");
    mutated[named.entry + 5] = static_cast<char>(2); // st_other: STV_HIDDEN

    auto after = readElf("x.so", mutated);
    CHECK(after.has_value());
    if (!after)
        return;
    CHECK(after->exports.size() == 3);
    for (const ExportedSymbol& symbol : after->exports)
        CHECK(symbol.name != "namedExport");
}

// A GNU_UNIQUE binding is exported like a global one. No linker used here emits that binding, and
// only a real libstdc++ carries them (106 in the glibc 2.31 copy this laptop measured), so this
// sets weakExport's binding to it and checks the symbol stays in exports.
void elfExportsAGnuUniqueSymbol()
{
    auto original = readFile(fixturesDirectory() + "elfX64/libfixture.so");
    CHECK(original.has_value());
    if (!original)
        return;

    std::string mutated = *original;
    ElfSymbolLocation weak = locateElfDynamicSymbol(mutated, "weakExport");
    unsigned char info = static_cast<unsigned char>(mutated[weak.entry + 4]);
    mutated[weak.entry + 4] = static_cast<char>((10u << 4) | (info & 0x0Fu)); // STB_GNU_UNIQUE, same type

    auto report = readElf("x.so", mutated);
    CHECK(report.has_value());
    if (!report)
        return;
    CHECK(report->exports.size() == 4);
    bool found = false;
    for (const ExportedSymbol& symbol : report->exports)
        if (symbol.name == "weakExport")
            found = true;
    CHECK(found);
}

// Bit 15 of a .gnu.version entry marks a non-default version; it is not part of the index. Every
// version name in these fixtures is defined once, so no fixture sets it: this does, and the export
// must keep its version instead of losing it to an index no version definition matches.
void elfIgnoresTheVersionSymbolsHiddenBit()
{
    auto original = readFile(fixturesDirectory() + "elfX64/libfixture.so");
    CHECK(original.has_value());
    if (!original)
        return;

    std::string mutated = *original;
    ElfSymbolLocation named = locateElfDynamicSymbol(mutated, "namedExport");
    CHECK(named.versionEntry != 0);
    unsigned char high = static_cast<unsigned char>(mutated[named.versionEntry + 1]);
    mutated[named.versionEntry + 1] = static_cast<char>(high | 0x80u);

    auto report = readElf("x.so", mutated);
    CHECK(report.has_value());
    if (!report)
        return;
    bool checked = false;
    for (const ExportedSymbol& symbol : report->exports)
        if (symbol.name == "namedExport") {
            CHECK(symbol.version == "FIXTURE_1.0");
            checked = true;
        }
    CHECK(checked);
}

// A statically linked executable (fixtures/elfStatic) has no SHT_DYNAMIC section: readElf gives an
// executable with none of the dynamic-only fields (inspect design, "Tests, written first").
void elfStaticBinaryHasNoDynamicSection()
{
    std::string path = fixturesDirectory() + "elfStatic/executable";
    auto bytes = readFile(path);
    CHECK(bytes.has_value());
    if (!bytes)
        return;
    auto report = readElf(path, *bytes);
    CHECK(report.has_value());
    if (!report)
        return;
    CHECK(report->kind == "executable");
    CHECK(report->needed.empty());
    CHECK(report->imports.empty());
    CHECK(report->exports.empty());
    CHECK(report->requiredVersions.empty());
}

#ifndef _WIN32
// On Linux forge links glibc dynamically, since libclang, which forge keys loads, cannot be loaded
// into a static binary (it crashed in clang_createIndex in CI), and everything else statically, so
// the binary needs only glibc's own libraries.
void testsBinaryNeedsOnlyGlibc()
{
    auto bytes = readFile(testExecutablePath());
    CHECK(bytes.has_value());
    if (!bytes)
        return;
    auto report = readElf(testExecutablePath(), *bytes);
    CHECK(report.has_value());
    if (!report)
        return;
    CHECK(!report->needed.empty());
    for (const NeededLibrary& library : report->needed) {
        const std::string& name = library.name;
        bool glibc = name.starts_with("libc.so") || name.starts_with("libm.so") || name.starts_with("ld-linux");
        if (!glibc)
            std::fprintf(stderr, "the tests binary needs %s, which is not part of glibc\n", name.c_str());
        CHECK(glibc);
    }
}
#else
// The libraries `report` names that Windows loads before the entry point runs, other than those
// that resolve to ntdll.dll, kernel32.dll or kernelbase.dll, which every process has mapped by then
// (and, in a `--san` build, the ASan runtime). An API set such as api-ms-win-core-synch-l1-2-0.dll,
// which the windows-2025 runner's STL imports and this laptop's does not, resolves to kernelbase:
// `GetModuleHandle` follows the API set schema, and gives null for a set hosted by a DLL that is not
// mapped (api-ms-win-core-com resolves to combase). build.sh delay-loads every other DLL forge links
// (README "Build", startup).
std::vector<std::string> eagerImportsBeyondKernel32(const BinaryReport& report)
{
    const std::array<HMODULE, 3> mapped = { GetModuleHandleW(L"ntdll.dll"), GetModuleHandleW(L"kernel32.dll"),
                                            GetModuleHandleW(L"kernelbase.dll") };
    std::vector<std::string> eager;
    for (const NeededLibrary& library : report.needed) {
        std::string lower = library.name;
        std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        HMODULE host = GetModuleHandleW(utf8ToUtf16(library.name).c_str());
        bool core = host && std::ranges::find(mapped, host) != mapped.end();
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
        core = core || lower.starts_with("clang_rt.asan");
#endif
#endif
        if (!library.delayLoad && !core)
            eager.push_back(library.name);
    }
    return eager;
}

// forge.exe and tests.exe load only kernel32 and ntdll at startup and delay-load at least one DLL
// (so the check read a real import table); main.dll, which loads dep.dll and an API set at startup,
// fails the same check.
void forgeLoadsOnlyKernel32AndNtdllAtStartup()
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    for (const std::string& path : { executable, forge }) {
        auto bytes = readFile(path);
        CHECK(bytes.has_value());
        if (!bytes)
            continue;
        auto report = readPe(path, *bytes);
        CHECK(report.has_value());
        if (!report)
            continue;
        for (const std::string& name : eagerImportsBeyondKernel32(*report))
            std::fprintf(stderr, "%s loads %s at startup; add it to build.sh's delayLoaded\n", path.c_str(), name.c_str());
        CHECK(eagerImportsBeyondKernel32(*report).empty());
        CHECK(std::ranges::count_if(report->needed, &NeededLibrary::delayLoad) >= 1);
    }
    auto mainBytes = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(mainBytes.has_value());
    if (!mainBytes)
        return;
    auto main = readPe("main.dll", *mainBytes);
    CHECK(main.has_value());
    if (main)
        CHECK((eagerImportsBeyondKernel32(*main) == std::vector<std::string>{ "dep.dll", "api-ms-win-core-fixture-l1-1-0.dll" }));

    // An API set hosted by kernelbase costs nothing at startup; one hosted by a DLL that is not
    // mapped (combase) does.
    BinaryReport apiSets;
    for (const char* name : { "api-ms-win-core-synch-l1-2-0.dll", "api-ms-win-core-com-l1-1-0.dll" }) {
        NeededLibrary library;
        library.name = name;
        library.apiSet = true;
        apiSets.needed.push_back(library);
    }
    CHECK((eagerImportsBeyondKernel32(apiSets) == std::vector<std::string>{ "api-ms-win-core-com-l1-1-0.dll" }));
}

// A delay-loaded DLL that does not load, or lacks a function forge calls, is a named error and exit
// code 1, not an unhandled exception (0xC06D007E, 0xC06D007F). Windows looks beside the executable
// first for a DLL that is not a KnownDLL, so a copy of forge.exe with a non-DLL file named after
// each of those it links still starts and prints its version: it loads none of them at startup.
void delayLoadFailureIsANamedError()
{
    const std::string executable = testExecutablePath();
    auto forgeBytes = readFile(executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe");
    auto depBytes = readFile(fixturesDirectory() + "peX64/dep.dll");
    CHECK(forgeBytes.has_value());
    CHECK(depBytes.has_value());
    if (!forgeBytes || !depBytes)
        return;
    const std::string dir = makeTempDir();
    const std::string forge = dir + "forge.exe";
    writeFixture(forge, *forgeBytes);
    for (const char* name : { "dbghelp.dll", "powrprof.dll", "cfgmgr32.dll", "iphlpapi.dll", "RstrtMgr.dll" })
        writeFixture(dir + name, "not a DLL\n");
    // Neither an eager import's load failure nor an unhandled exception may open a dialog that
    // would hang the build; the children inherit this mode.
    UINT previousMode = SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);

    auto version = runProcess(forge, std::vector<std::string>{ "--version" }, "");
    CHECK(version.has_value());
    if (version) {
        CHECK(version->exitCode == 0);
        CHECK(version->out.starts_with("forge "));
    }
    // forge locks also calls IPHLPAPI (for ports); leave only RstrtMgr's stand-in to fail.
    for (const char* name : { "dbghelp.dll", "powrprof.dll", "cfgmgr32.dll", "iphlpapi.dll" })
        CHECK(DeleteFileW(utf8ToUtf16(dir + name).c_str()));
    auto notLoaded = runProcess(forge, std::vector<std::string>{ "locks", forge }, "");
    CHECK(notLoaded.has_value());
    if (notLoaded) {
        CHECK(notLoaded->exitCode == 1);
        CHECK(notLoaded->err == "forge: cannot load RstrtMgr.DLL for RmStartSession: Windows error 193\n");
    }
    writeFixture(dir + "RstrtMgr.dll", *depBytes); // a real DLL, without RmStartSession
    auto noFunction = runProcess(forge, std::vector<std::string>{ "locks", forge }, "");
    CHECK(noFunction.has_value());
    if (noFunction) {
        CHECK(noFunction->exitCode == 1);
        CHECK(noFunction->err == "forge: RstrtMgr.DLL has no RmStartSession: Windows error 127\n");
    }
    SetErrorMode(previousMode);
    removeAll(dir);
    // An import by ordinal (forge imports WS2_32's #15) has no name to print.
    CHECK(delayLoadFailureMessage(false, "WS2_32.dll", nullptr, 15, 127) == "forge: WS2_32.dll has no #15: Windows error 127\n");
}
#endif

// `forge inspect` on a directory skips non-PE/ELF files and counts them, gives a file with the ELF
// magic but an unsupported EI_CLASS byte its own named error, and reports main.dll; on file
// arguments a non-PE/ELF name and a missing file are each their own named error (design "Command",
// "Tests, written first").
void inspectCommandSkipsReportsAndCountsErrors()
{
    auto mainBytes = readFile(fixturesDirectory() + "peX64/main.dll");
    CHECK(mainBytes.has_value());
    if (!mainBytes)
        return;
    std::string dir = makeTempDir();
    writeFixture(dir + "main.dll", *mainBytes);
    writeFixture(dir + "notes.txt", "just text\n");
    writeFixture(dir + "empty.dll", "");
    writeFixture(dir + "elf.so", std::string("\x7F", 1) + "ELFextra"); // real ELF magic, EI_CLASS byte 'e'

    std::string dirArgument = dir; // ends with the platform separator: exercises "not doubled"
    std::string reportDir = dirArgument;
#ifdef _WIN32
    reportDir = slashes(std::move(reportDir));
#endif
    if (!reportDir.empty() && reportDir.back() == '/')
        reportDir.pop_back();

    Result r = runForge({ "inspect", dirArgument });
    CHECK(r.code == 2);
    CHECK(r.out.find("\"path\":\"" + reportDir + "/main.dll\"") != std::string::npos);
    std::size_t pathCount = 0;
    for (std::size_t pos = r.out.find("\"path\":"); pos != std::string::npos; pos = r.out.find("\"path\":", pos + 1))
        ++pathCount;
    CHECK(pathCount == 1);
    CHECK(r.err.find("forge inspect: 32-bit ELF not supported: " + reportDir + "/elf.so\n") != std::string::npos);
    CHECK(r.err.ends_with("forge inspect: 1 read, 2 skipped, 1 errors\n"));

    std::string notesPath = dir + "notes.txt";
    std::string mainPath = dir + "main.dll";
    std::string missingPath = dir + "missing.dll";
    std::string reportNotes = reportDir + "/notes.txt";
    std::string reportMissing = reportDir + "/missing.dll";

    Result r2 = runForge({ "inspect", notesPath, mainPath, missingPath });
    CHECK(r2.code == 2);
    CHECK(r2.out.find("\"path\":\"" + reportDir + "/main.dll\"") != std::string::npos);
    CHECK(r2.err.find("forge inspect: not a PE or ELF file: " + reportNotes + "\n") != std::string::npos);
    CHECK(r2.err.find("forge inspect: cannot read " + reportMissing + ": ") != std::string::npos);
    CHECK(r2.err.ends_with("forge inspect: 1 read, 0 skipped, 2 errors\n"));

    removeAll(dir);
}

// A directory's files are sorted by their full report path, not by comparing each directory level's
// own name (design "Command": "sorted by report path, byte order"; "not sorting a directory's
// files" is a listed mutant). A subdirectory's own name always sorts before any sibling it prefixes
// ("sub" before "sub!.dll", since a name sorts before any name it is a byte-prefix of), so
// enumerating each level in its own order and only then descending would visit "sub" (so
// "sub/dep.dll", '/' is 0x2F) before "sub!.dll" ('!' is 0x21) -- the wrong order once "sub" becomes
// a path with more after it. On NTFS this is not just theoretical: FindFirstFile here already
// returns top-level entries in this per-level order, so a naive depth-first walk reproduces exactly
// this mistake unless the whole list is sorted by full path afterward.
void inspectSortsFilesByTheirFullReportPathNotPerDirectoryLevel()
{
    std::string fixtures = fixturesDirectory();
    auto depBytes = readFile(fixtures + "peX64/dep.dll");
    auto lazyBytes = readFile(fixtures + "peX64/lazy.dll");
    CHECK(depBytes.has_value() && lazyBytes.has_value());
    if (!depBytes || !lazyBytes)
        return;

    std::string dir = makeTempDir();
    makeDirectory(dir + "sub");
    writeFixture(dir + "sub/dep.dll", *depBytes);
    writeFixture(dir + "sub!.dll", *lazyBytes);

    Result r = runForge({ "inspect", dir });
    CHECK(r.code == 0);
    std::size_t bangAt = r.out.find("sub!.dll");
    std::size_t subDepAt = r.out.find("sub/dep.dll");
    CHECK(bangAt != std::string::npos && subDepAt != std::string::npos);
    CHECK(bangAt < subDepAt);

    removeAll(dir);
}

#ifndef _WIN32
// A file name found while walking a directory that is not valid UTF-8 (possible on POSIX, where a
// name is just bytes; a Windows file name comes from UTF-16 and is already well-formed) gets the
// same named error an invalid argument gets, rather than going into the JSON as raw bytes (design
// "Command").
void inspectRejectsAFileNameThatIsNotValidUtf8()
{
    std::string dir = makeTempDir();
    writeFixture(dir + "\xFF.dll", "");

    Result r = runForge({ "inspect", dir });
    CHECK(r.code == 2);
    CHECK(r.err.find("forge inspect: path is not valid UTF-8: ") != std::string::npos);
    CHECK(r.err.ends_with("forge inspect: 0 read, 0 skipped, 1 errors\n"));

    removeAll(dir);
}
#endif

// `forge inspect` reads PE and ELF files found in the same directory into one JSON document, sorted
// by report path with the rest of the walk (inspect design, "Tests, written first"): the two
// formats share the same walk, sort and JSON writer, so nothing here is format-specific.
void inspectReadsPeAndElfInOneRun()
{
    auto mainBytes = readFile(fixturesDirectory() + "peX64/main.dll");
    auto libdepBytes = readFile(fixturesDirectory() + "elfX64/libdep.so");
    CHECK(mainBytes.has_value() && libdepBytes.has_value());
    if (!mainBytes || !libdepBytes)
        return;

    std::string dir = makeTempDir();
    writeFixture(dir + "main.dll", *mainBytes);
    writeFixture(dir + "libdep.so", *libdepBytes);

    Result r = runForge({ "inspect", dir });
    CHECK(r.code == 0);
    std::size_t libdepAt = r.out.find("libdep.so");
    std::size_t mainAt = r.out.find("main.dll");
    CHECK(libdepAt != std::string::npos && mainAt != std::string::npos);
    CHECK(libdepAt < mainAt);
    CHECK(r.out.find("\"format\":\"elf\"") != std::string::npos);
    CHECK(r.out.find("\"format\":\"pe\"") != std::string::npos);
    CHECK(r.err.ends_with("forge inspect: 2 read, 0 skipped, 0 errors\n"));

    removeAll(dir);
}

// forge inspect --help prints the usage and exits 0; with no path, the named error and exit 2
// (design "Command", "Tests, written first").
void inspectHelpAndMissingPaths()
{
    Result help = runForge({ "inspect", "--help" });
    CHECK(help.code == 0);
    CHECK(help.err.empty());
    CHECK(help.out.starts_with("usage: forge"));

    Result missing = runForge({ "inspect" });
    CHECK(missing.code == 2);
    CHECK(missing.out.empty());
    CHECK(missing.err == "forge inspect: give at least one file or directory\n");
}

// inspectJson escapes '"', '\' and a control byte exactly, and writes the compact document for no
// reports (design "JSON", "Tests, written first").
void inspectJsonEscapesAndWritesAnEmptyList()
{
    CHECK(inspectJson(std::span<const BinaryReport>()) == "{\"files\":[]}\n");

    BinaryReport report;
    report.path = "p";
    report.format = "pe";
    report.machine = "x86-64";
    report.kind = "library";
    report.name = std::string("a\"b\\c") + '\x01' + "d";
    std::string json = inspectJson(std::span<const BinaryReport>(&report, 1));
    CHECK(json.find("\"name\":\"a\\\"b\\\\c\\u0001d\"") != std::string::npos);
}

// mapFile gives a written file's exact bytes, an empty view for an empty file, and a named error
// starting "cannot read " for a missing one (design "Plus", "Tests, written first").
void mapFileGivesTheBytesAndEmptyAndMissingFiles()
{
    std::string dir = makeTempDir();
    writeFixture(dir + "data.bin", "hello");
    auto mapped = mapFile(dir + "data.bin");
    CHECK(mapped.has_value());
    if (mapped)
        CHECK(mapped->bytes() == "hello");

    writeFixture(dir + "empty.bin", "");
    auto emptyMapped = mapFile(dir + "empty.bin");
    CHECK(emptyMapped.has_value());
    if (emptyMapped)
        CHECK(emptyMapped->bytes().empty());

    auto missing = mapFile(dir + "missing.bin");
    CHECK(!missing.has_value());
    if (!missing)
        CHECK(missing.error().starts_with("cannot read "));

    removeAll(dir);
}

// Every test, in order, shared by wmain (Windows) and main (POSIX) so the list of calls (and any
// future addition to it) exists once. Returns the process exit code: 1 if any check failed.
void retroAggregatesMultiHostCostsSkillsAndSubagents();
void retroCountsEachModelCallAndTokenOnce();
void retroToolsEmitsOneRecordPerCallWithCommandHeads();
void retroEpisodesExtractsClaimsFailuresCorrectionsAndClusters();

// `forge nudge` advises on a pending shell call that uses a tool forge replaces, and on an edit
// that defines a new function while the repository holds likely helpers; it says nothing otherwise
// and lists the repository only when an edit defines a function.
void nudgeAdvisesShellIncumbentsAndNewFunctionsOnly()
{
    int listed = 0;
    std::vector<IndexedFunction> repo;
    for (auto [file, first, name, comment] : std::initializer_list<std::tuple<const char*, int, const char*, const char*>>{
             { "toolkit/forge.cpp", 120, "parseUnsignedInt64", "Parses a decimal unsigned count." },
             { "toolkit/json.cpp", 40, "writeIndent", "Writes indentation." },
             { "toolkit/new.cpp", 7, "parseCount", "Parses a count." } }) {
        IndexedFunction fn;
        fn.file = file;
        fn.first = first;
        fn.last = first + 5;
        fn.lang = "cpp";
        fn.name = name;
        fn.signature = std::string("int ") + name + "(std::string_view text)";
        fn.comment = comment;
        repo.push_back(std::move(fn));
    }
    auto advice = [&](std::string_view hook) {
        auto parsed = parseJson(hook);
        CHECK(parsed.has_value());
        return parsed ? nudgeAdvice(*parsed, [&] {
            ++listed;
            return repo;
        })
                      : std::string();
    };

    std::string lines = advice(R"({"tool_name":"Bash","tool_input":{"command":"sed -n '1,5p' a.txt | head -3 | sed s/a/b/"}})");
    CHECK(lines.find("`sed`, `head` -> `forge lines`") != std::string::npos);
    CHECK(lines.find("forge lines", lines.find("forge lines") + 1) == std::string::npos);
    std::string search = advice(R"({"tool_name":"Bash","tool_input":{"command":"grep -rn foo src | sort | wc -l"}})");
    CHECK(search.find("`grep` -> `forge grep`") != std::string::npos);
    CHECK(search.find("`wc` -> `forge lines`") != std::string::npos);
    CHECK(search.find("forge sort") == std::string::npos);
    std::string power = advice(R"({"tool_name":"PowerShell","tool_input":{"command":"Get-Content a.txt | Select-String foo | ConvertFrom-Json"}})");
    CHECK(power.find("`Get-Content` -> `forge lines`") != std::string::npos);
    CHECK(power.find("`Select-String` -> `forge grep`") != std::string::npos);
    CHECK(power.find("`ConvertFrom-Json` -> `forge json`") != std::string::npos);
#ifdef _WIN32
    CHECK(advice(R"({"tool_name":"Bash","tool_input":{"command":"tasklist"}})").find("`tasklist` -> `forge ps`") != std::string::npos);
#else
    CHECK(advice(R"({"tool_name":"Bash","tool_input":{"command":"tasklist"}})").empty());
#endif
    for (std::string_view quiet : { R"({"tool_name":"Bash","tool_input":{"command":"git status && forge lines a.txt --head 3"}})",
                                    R"({"tool_name":"Bash","tool_input":{"command":"echo \"sed | head | grep\""}})",
                                    R"({"tool_name":"Read","tool_input":{"file_path":"a.cpp"}})", R"({"tool_name":"Bash"})", R"([])" })
        CHECK(advice(quiet).empty());
    CHECK(listed == 0);

    std::string added = advice(
        R"({"tool_name":"Edit","tool_input":{"file_path":"toolkit/new.cpp","old_string":"int keep(int a)\n{\n    return a;\n}\n",)"
        R"("new_string":"int keep(int a)\n{\n    return a + 1;\n}\n\n// Parses a count.\nint parseCount(std::string_view text)\n{\n    return 0;\n}\n"}})");
    CHECK(listed == 1);
    CHECK(added.find("new function `parseCount`") != std::string::npos);
    CHECK(added.find("toolkit/forge.cpp:120 parseUnsignedInt64") != std::string::npos);
    CHECK(added.find("writeIndent") == std::string::npos);
    CHECK(added.find("toolkit/new.cpp:7") == std::string::npos);
    CHECK(added.find("`keep`") == std::string::npos);
    CHECK(added.find("forge similar --find") != std::string::npos);

    std::string written = advice(
        R"({"tool_name":"Write","tool_input":{"file_path":"toolkit/absent/other.cpp","content":"int parseCount(std::string_view text)\n{\n    return 0;\n}\n"}})");
    CHECK(listed == 2);
    CHECK(written.find("toolkit/forge.cpp:120 parseUnsignedInt64") != std::string::npos);

    for (std::string_view quiet :
         { R"({"tool_name":"Edit","tool_input":{"file_path":"a.cpp","old_string":"int keep(int a)\n{\n    return a;\n}\n","new_string":"int keep(int a)\n{\n    return a + 1;\n}\n"}})",
           R"({"tool_name":"Edit","tool_input":{"file_path":"notes.md","old_string":"a","new_string":"int parseCount(std::string_view text)\n{\n    return 0;\n}\n"}})",
           R"({"tool_name":"Edit","tool_input":{"file_path":"a.cpp","old_string":"x","new_string":"int zebraQuux(int a)\n{\n    return a;\n}\n"}})" })
        CHECK(advice(quiet).empty());
    CHECK(listed == 3);
}

int runSeekTests()
{
    int before = checks;
    seekSnapshotsCarryFileIdsAndVolumeCheckpoints();
    seekChangesBringAnOldListingUpToDate();
    seekChangesMatchAFreshListingOverRandomHistories();
    seekOverlaysCarryCatchUpsBetweenQueries();
    seekSnapshotsRankNamesPathsAndFuzzySubsequences();
    seekSnapshotsRejectMalformedInputAndHaveStableParallelTopK();
    seekCommandHelpErrorsAndSnapshotQueries();
    retroAggregatesMultiHostCostsSkillsAndSubagents();
    retroCountsEachModelCallAndTokenOnce();
    retroToolsEmitsOneRecordPerCallWithCommandHeads();
    retroEpisodesExtractsClaimsFailuresCorrectionsAndClusters();
    nudgeAdvisesShellIncumbentsAndNewFunctionsOnly();
    std::fprintf(stderr, "seek: %d checks, %d total failures\n", checks - before, failures);
    return failures ? 1 : 0;
}

int benchmarkSeek()
{
    for (unsigned count : { 1000u, 10000u, 100000u }) {
        std::vector<std::string> paths;
        paths.reserve(count);
        for (unsigned i = 0; i < count; ++i)
            paths.push_back("C:\\projects\\project" + std::to_string(i / 100) +
                            "\\src\\frameGraph" + std::to_string(i) + ".cpp");
        auto snapshot = seekIndexOnC(paths, 1);
        CHECK(snapshot.has_value());
        if (!snapshot) return 1;
        for (std::string_view query : { "frgcpp", "not-present-xyz" }) {
            auto reference = searchSeekIndex(*snapshot, query, 20, 1);
            CHECK(reference.has_value());
            if (!reference) return 1;
            std::array<double, 4> minimum;
            minimum.fill(std::numeric_limits<double>::max());
            for (unsigned repeat = 0; repeat < 5; ++repeat)
                for (unsigned index = 0; index < 4; ++index) {
                    unsigned threads = 1u << index;
                    auto start = std::chrono::steady_clock::now();
                    auto result = searchSeekIndex(*snapshot, query, 20, threads);
                    double elapsed = std::chrono::duration<double, std::milli>(
                                         std::chrono::steady_clock::now() - start)
                                         .count();
                    CHECK(result && *result == *reference);
                    minimum[index] = std::min(minimum[index], elapsed);
                }
            std::fprintf(stdout, "seek benchmark: %u names, %zu bytes, query=%.*s; best of 5 interleaved runs:",
                         count, snapshot->size(), static_cast<int>(query.size()), query.data());
            for (unsigned index = 0; index < 4; ++index)
                std::fprintf(stdout, " %ut=%.3fms", 1u << index, minimum[index]);
            std::fputc('\n', stdout);
        }
    }
    return failures ? 1 : 0;
}

void retroAggregatesMultiHostCostsSkillsAndSubagents()
{
    auto qJson = [](std::string_view s) {
        std::string out = "\"";
        for (char c : s) {
            if (c == '\\') out += "\\\\";
            else if (c == '"') out += "\\\"";
            else out.push_back(c);
        }
        out += "\"";
        return out;
    };
    auto git = [](const std::string& repo, std::vector<std::string> args) {
        std::vector<std::string> full = { "-C", repo };
        full.insert(full.end(), args.begin(), args.end());
        return runProcess("git", full, "");
    };
    auto writeBin = [](const std::string& p, std::string_view content) {
        std::ofstream f(p, std::ios::binary);
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
    };

    std::string tmp = makeTempDir();
    std::string repoDir = tmp + "MyProj";
    std::filesystem::create_directories(repoDir);
    CHECK(git(repoDir, { "init", "-q" }).has_value());
    CHECK(git(repoDir, { "config", "user.email", "t@t" }).has_value());
    CHECK(git(repoDir, { "config", "user.name", "Tester" }).has_value());
    writeBin(repoDir + "/core.cpp", "int main() { return 0; }\n");
    CHECK(git(repoDir, { "add", "-A" }).has_value());
    CHECK(git(repoDir, { "commit", "-q", "-m", "feat: init core" }).has_value());

    // 1. Claude Code fixture with streamed requestId deduplication + subagent sidechain
    std::string encoded;
    for (unsigned char c : repoDir)
        encoded.push_back(((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? static_cast<char>(c) : '-');
    std::string claudeRoot = tmp + "claude";
    std::string claudeProj = claudeRoot + "/" + encoded;
    std::filesystem::create_directories(claudeProj + "/sess-cc1/subagents");
    {
        std::string ccMain;
        ccMain += "{\"type\":\"user\",\"sessionId\":\"sess-cc1\",\"cwd\":" + qJson(repoDir) +
                  ",\"gitBranch\":\"main\",\"timestamp\":\"2026-10-15T10:00:00.000Z\",\"message\":{\"role\":\"user\",\"content\":\"go\"}}\n";
        ccMain += "{\"type\":\"assistant\",\"sessionId\":\"sess-cc1\",\"requestId\":\"r1\",\"apiBlockIndex\":0,\"timestamp\":\"2026-10-15T10:00:05.000Z\","
                  "\"message\":{\"role\":\"assistant\",\"model\":\"claude-opus-5\",\"usage\":{\"input_tokens\":50,\"output_tokens\":200,\"cache_read_input_tokens\":1000,\"cache_creation_input_tokens\":300},"
                  "\"content\":[{\"type\":\"thinking\",\"thinking\":\"plan\"}]}}\n";
        ccMain += "{\"type\":\"assistant\",\"sessionId\":\"sess-cc1\",\"requestId\":\"r1\",\"apiBlockIndex\":1,\"timestamp\":\"2026-10-15T10:00:10.000Z\","
                  "\"message\":{\"role\":\"assistant\",\"model\":\"claude-opus-5\",\"usage\":{\"input_tokens\":50,\"output_tokens\":200,\"cache_read_input_tokens\":1000,\"cache_creation_input_tokens\":300},"
                  "\"content\":[{\"type\":\"tool_use\",\"id\":\"tu1\",\"name\":\"Skill\",\"input\":{\"skill\":\"forge:retro\"}}]}}\n";
        ccMain += "{\"type\":\"user\",\"sessionId\":\"sess-cc1\",\"uuid\":\"result1\",\"timestamp\":\"2026-10-15T10:00:12.000Z\","
                  "\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"tu1\",\"content\":\"Launching skill: forge:retro\"}]}}\n";
        const std::string prefix = "Base directory for this skill: /test/retro";
        ccMain += "{\"type\":\"user\",\"sessionId\":\"sess-cc1\",\"parentUuid\":\"result1\",\"sourceToolUseID\":\"tu1\",\"isMeta\":true,"
                  "\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":" +
                  qJson(prefix + std::string(400 - prefix.size(), 'S')) + "}]}}\n";
        ccMain += "{\"type\":\"user\",\"sessionId\":\"sess-cc1\",\"parentUuid\":\"other-result\",\"isMeta\":true,"
                  "\"message\":{\"role\":\"user\",\"content\":" +
                  qJson(prefix + std::string(800, 'X')) + "}}\n";
        writeBin(claudeProj + "/sess-cc1.jsonl", ccMain);
    }
    writeBin(claudeProj + "/sess-cc1/subagents/agent-sub1.meta.json",
             "{\"agentType\":\"Explore\",\"spawnDepth\":1,\"model\":\"sonnet\"}\n");
    writeBin(claudeProj + "/sess-cc1/subagents/agent-sub1.jsonl",
             "{\"type\":\"assistant\",\"sessionId\":\"sess-cc1\",\"requestId\":\"sr1\",\"timestamp\":\"2026-10-15T10:00:15.000Z\","
             "\"message\":{\"role\":\"assistant\",\"model\":\"claude-sonnet-5\",\"usage\":{\"input_tokens\":20,\"output_tokens\":80,\"cache_read_input_tokens\":500,\"cache_creation_input_tokens\":0},"
             "\"content\":[{\"type\":\"tool_use\",\"id\":\"st1\",\"name\":\"Grep\",\"input\":{}}]}}\n");

    // Claude Code session with an idle gap, a slash-command prompt, and cumulative cost-state lines
    // (duplicated, as measured on this machine). Wall clock 2 h 0 min 50 s, active 30 s + 20 s.
    {
        auto line = [&](std::string_view type, std::string_view ts, std::string_view message) {
            return "{\"type\":\"" + std::string(type) + "\",\"sessionId\":\"costcc01\",\"cwd\":" + qJson(repoDir) +
                   ",\"timestamp\":\"" + std::string(ts) + "\"," + std::string(message) + "}\n";
        };
        auto reply = [&](std::string_view ts, std::string_view requestId) {
            return line("assistant", ts,
                        "\"requestId\":\"" + std::string(requestId) + "\",\"message\":{\"role\":\"assistant\",\"model\":\"claude-opus-5\","
                                                                      "\"usage\":{\"input_tokens\":1,\"output_tokens\":1},\"content\":[{\"type\":\"text\",\"text\":\"ok\"}]}");
        };
        auto cost = [](std::string_view usd, std::string_view unknown) {
            return "{\"type\":\"cost-state\",\"sessionId\":\"costcc01\",\"totalCostUSD\":" + std::string(usd) +
                   ",\"modelUsage\":{\"claude-opus-5\":{\"costUSD\":" + std::string(usd) + "}},\"hasUnknownModelCost\":" +
                   std::string(unknown) + "}\n";
        };
        std::string cc;
        cc += line("user", "2026-10-15T09:00:00.000Z", "\"message\":{\"role\":\"user\",\"content\":\"first\"}");
        cc += reply("2026-10-15T09:00:30.000Z", "c1");
        // Written after the reply but stamped earlier (lines are not guaranteed time-ordered); the
        // span must keep its latest end, so active stays 40 s rather than 30 s.
        cc += line("user", "2026-10-15T09:00:20.000Z",
                   "\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"t0\",\"content\":\"x\"}]}");
        cc += cost("2.0508", "false") + cost("2.0508", "false");
        cc += line("user", "2026-10-15T11:00:30.000Z",
                   "\"message\":{\"role\":\"user\",\"content\":\"<command-name>/retro</command-name>\"}");
        cc += reply("2026-10-15T11:00:40.000Z", "c2");
        // A later streamed line of the same request with no content: only the merged turn carries
        // its timestamp, so the span ends at 11:00:50 (active 30 s + 20 s).
        cc += line("assistant", "2026-10-15T11:00:50.000Z",
                   "\"requestId\":\"c2\",\"message\":{\"role\":\"assistant\",\"model\":\"claude-opus-5\","
                   "\"usage\":{\"input_tokens\":1,\"output_tokens\":1},\"content\":[]}");
        cc += cost("15.7737", "false") + cost("15.7737", "true");
        writeBin(claudeProj + "/costcc01.jsonl", cc);
    }

    // 2. Copilot CLI / Agent Host fixture
    std::string copRoot = tmp + "copilot";
    std::filesystem::create_directories(copRoot + "/session-state/cop-12345678");
    {
        std::string copEv;
        copEv += "{\"type\":\"session.start\",\"timestamp\":\"2026-10-15T11:00:00.000Z\",\"data\":{\"sessionId\":\"cop-12345678\",\"githubMcpToolConfig\":{},\"context\":{\"cwd\":" + qJson(repoDir) + "}}}\n";
        copEv += "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-10-15T11:00:01.000Z\",\"data\":{\"name\":\"deploy-extension\",\"contentLength\":1200}}\n";
        copEv += "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T11:00:02.000Z\",\"data\":{\"apiCallId\":\"a6398\",\"model\":\"gpt-6.1-sol\",\"reasoningOpaque\":\"ok\"}}\n";
        copEv += "{\"type\":\"session.shutdown\",\"timestamp\":\"2026-10-15T11:01:00.000Z\",\"data\":{\"totalPremiumRequests\":2,\"totalNanoAiu\":500000000,\"tokenDetails\":{\"input\":{\"tokenCount\":100},\"cache_read\":{\"tokenCount\":4000},\"cache_write\":{\"tokenCount\":200},\"output\":{\"tokenCount\":300}}}}\n";
        writeBin(copRoot + "/session-state/cop-12345678/events.jsonl", copEv);
    }
    auto copSession = [&](std::string_view id, std::string_view events) {
        std::filesystem::create_directories(copRoot + "/session-state/" + std::string(id));
        std::string text = "{\"type\":\"session.start\",\"timestamp\":\"2026-10-15T12:00:00.000Z\",\"data\":{\"sessionId\":\"" +
                           std::string(id) + "\",\"context\":{\"cwd\":" + qJson(repoDir) + "}}}\n";
        writeBin(copRoot + "/session-state/" + std::string(id) + "/events.jsonl", text + std::string(events));
    };
    // Closed five days late (measured shape of Copilot session a034f209): 64 s of work ending at
    // the turn_end plus 10 s after a second prompt, wall clock 7200 min. Main and one subagent
    // carry per-agent nano-AIU, the subagent's over two models so it must be summed; the shutdown,
    // checkpoint and hook are not work.
    copSession("cop-aaaa0001",
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"name\":\"deploy-extension\",\"contentLength\":100}}\n"
               "{\"type\":\"session.usage_record\",\"timestamp\":\"2026-10-15T12:00:10.000Z\",\"data\":{\"usage\":{\"model\":\"m1\",\"inputTokens\":1000,"
               "\"outputTokens\":50,\"cacheReadTokens\":200,\"cacheWriteTokens\":100,\"cost\":1}}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:20.000Z\",\"data\":{\"apiCallId\":\"a6417\",\"model\":\"m1\"}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T12:00:30.000Z\",\"data\":{}}\n"
               "{\"type\":\"subagent.started\",\"timestamp\":\"2026-10-15T12:00:40.000Z\",\"agentId\":\"subag01\",\"data\":{\"agentType\":\"Planner\"}}\n"
               "{\"type\":\"subagent.completed\",\"timestamp\":\"2026-10-15T12:01:00.000Z\",\"agentId\":\"subag01\",\"data\":{\"totalToolCalls\":4}}\n"
               "{\"type\":\"session.usage_checkpoint\",\"timestamp\":\"2026-10-15T12:01:01.000Z\",\"data\":{\"totalNanoAiu\":2000000000,\"totalPremiumRequests\":1}}\n"
               "{\"type\":\"assistant.turn_end\",\"timestamp\":\"2026-10-15T12:01:05.000Z\",\"data\":{}}\n"
               "{\"type\":\"hook.end\",\"timestamp\":\"2026-10-17T12:00:00.000Z\",\"data\":{}}\n"
               // A second prompt two days later must open a new span, not extend the first.
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-17T12:00:00.000Z\",\"data\":{\"content\":\"more\"}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-17T12:00:10.000Z\",\"data\":{}}\n"
               "{\"type\":\"session.shutdown\",\"timestamp\":\"2026-10-20T12:00:00.000Z\",\"data\":{\"totalPremiumRequests\":1,\"totalNanoAiu\":5000000000,"
               "\"agentMetrics\":{\"main\":{\"modelMetrics\":{\"m1\":{\"totalNanoAiu\":3000000000.0,"
               "\"tokenDetails\":{\"input\":{\"tokenCount\":100},\"cache_read\":{\"tokenCount\":800},\"cache_write\":{\"tokenCount\":0},\"output\":{\"tokenCount\":300}}}}},"
               "\"subag01\":{\"modelMetrics\":{\"m0\":{\"totalNanoAiu\":500000000.0},\"m2\":{\"requests\":{\"count\":3},\"totalNanoAiu\":1500000000.0,"
               "\"tokenDetails\":{\"input\":{\"tokenCount\":400},\"cache_read\":{\"tokenCount\":100},\"cache_write\":{\"tokenCount\":0},\"output\":{\"tokenCount\":60}}}}}}}}\n");
    // Never closed: no shutdown, no usage_record; only a cumulative checkpoint. Tokens are unknown,
    // not zero.
    copSession("cop-open0001",
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"name\":\"create-extension\",\"contentLength\":400}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:05.000Z\",\"data\":{\"apiCallId\":\"a6437\",\"model\":\"m1\"}}\n"
               "{\"type\":\"session.usage_checkpoint\",\"timestamp\":\"2026-10-15T12:00:06.000Z\",\"data\":{\"totalNanoAiu\":2000000000,\"totalPremiumRequests\":1}}\n");
    copSession("cop-open0002",
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"apiCallId\":\"a6441\",\"model\":\"m1\"}}\n");
    // Per-request usage_record without a shutdown is recorded usage, not a gap.
    copSession("cop-recs0001",
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"skill.invoked\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"name\":\"deploy-extension\",\"contentLength\":50}}\n"
               "{\"type\":\"session.usage_record\",\"timestamp\":\"2026-10-15T12:00:03.000Z\",\"data\":{\"usage\":{\"model\":\"m1\",\"inputTokens\":500,\"outputTokens\":20}}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:04.000Z\",\"data\":{\"apiCallId\":\"a6447\",\"model\":\"m1\"}}\n");

    // 3. VS Code Chat fixture
    std::string vscRoot = tmp + "vscode";
    std::filesystem::create_directories(vscRoot + "/ws1/chatSessions");
    {
        std::string uri = (repoDir.starts_with("/") ? "file://" : "file:///") + repoDir;
        uri = slashes(std::move(uri));
        writeBin(vscRoot + "/ws1/workspace.json", "{\"folder\":" + qJson(uri) + "}\n");
        std::string vscChat;
        vscChat += "{\"kind\":0,\"v\":{\"sessionId\":\"vsc-87654321\",\"creationDate\":1792065600000,\"requests\":[]}}\n";
        vscChat += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"responseTimestamp\":1792065660000,\"modelId\":\"gpt-6.1-sol\"}]}\n";
        vscChat += "{\"kind\":1,\"k\":[\"requests\",0,\"promptTokens\"],\"v\":5000}\n";
        vscChat += "{\"kind\":1,\"k\":[\"requests\",0,\"completionTokens\"],\"v\":250}\n";
        vscChat += "{\"kind\":1,\"k\":[\"requests\",0,\"copilotCredits\"],\"v\":1.5}\n";
        vscChat += "{\"kind\":1,\"k\":[\"requests\",0,\"result\"],\"v\":{\"metadata\":{\"resolvedModel\":\"gpt-6.1-sol\",\"toolCallRounds\":[{\"thinking\":[\"ok\"],\"toolCalls\":[{\"id\":\"tc1\",\"name\":\"runSubagent\",\"arguments\":\"{\\\"agentName\\\":\\\"Explore\\\"}\"}]}]}}}\n";
        // Two more requests that have no result: 90 s of agent time after a 9 min idle gap, and one
        // with no timestamp that only reports elapsedMs (30 s). Active = 60 + 90 + 30 s; wall =
        // 11.5 min.
        vscChat += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r1\",\"timestamp\":1792066200000,\"responseTimestamp\":1792066290000}]}\n";
        vscChat += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r2\",\"elapsedMs\":30000}]}\n";
        writeBin(vscRoot + "/ws1/chatSessions/vsc-87654321.jsonl", vscChat);
    }

    Result r = runForge({ "retro", "--project", repoDir, "--since", "2026-01-01", "--until", "2026-12-31",
                          "--claude-projects-dir", claudeRoot, "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot,
                          "--stdout" });
    CHECK(r.code == 0);
    auto shows = [](const Result& result, std::string_view text) { return result.out.find(text) != std::string::npos; };
    CHECK(shows(r, "**Commits:** 1  **Sessions:** 8"));

    // Sessions: tokens are main + subagent, input and output; active time excludes idle gaps and
    // bookkeeping events; an unrecorded session says so instead of showing zero.
    CHECK(shows(r, "| session | turns | tokens | active | wall clock |"));
    CHECK(shows(r, "| costcc01 | 2 | 4 | 50 s | 120 min |"));
    CHECK(shows(r, "| sess-cc1 | 1 | 2150 | 12 s | 12 s |"));
    CHECK(shows(r, "| cop-1234 | 1 | 4600 | n/a | 1 min |"));
    CHECK(shows(r, "| cop-aaaa | 1 | 1760 | 1 min | 7200 min |"));
    CHECK(shows(r, "| cop-open | 1 | not recorded | 4 s | 6 s |"));
    CHECK(shows(r, "| cop-open | 1 | not recorded | 1 s | 2 s |"));
    CHECK(shows(r, "| cop-recs | 1 | 520 | 3 s | 4 s |"));
    CHECK(shows(r, "| vsc-8765 | 1 | 5250 | 3 min | 11 min |"));

    // Cost table: USD is the last cumulative cost-state (not the first, not a sum), flagged when
    // the model was unknown; a Claude Code session with none says not recorded; other hosts have no
    // USD. nano-AIU is shown beside tokens, not only when they are absent.
    CHECK(shows(r, "| credits / req | USD |\n|---|---|---|---|---|---|---|---|---|"));
    CHECK(shows(r, "| costcc01 | claude-code | 2 (0) | 2 | 0 | 0 (0) | 0 | \xe2\x80\x94 | $15.77 (incl. unknown-model cost) |"));
    CHECK(shows(r, "| sess-cc1 | claude-code | 1350 (1000) | 200 | 1 | 520 (500) | 80 | \xe2\x80\x94 | not recorded |"));
    CHECK(shows(r, "| cop-1234 | vscode-agent | 4300 (4000) | 300 | 0 | 0 (0) | 0 | 2 prem req, 0.5B nAIU | \xe2\x80\x94 |"));
    CHECK(shows(r, "| cop-aaaa | copilot-cli | 900 (800) | 300 | 1 | 500 (100) | 60 | 1 prem req, 5.0B nAIU | \xe2\x80\x94 |"));
    CHECK(shows(r, "| cop-open | copilot-cli | not recorded | not recorded | 0 | 0 (0) | 0 | 1 prem req, 2.0B nAIU | \xe2\x80\x94 |"));
    CHECK(shows(r, "| vsc-8765 | vscode-chat | 5000 (0) | 250 | 1 | 0 (0) | 0 | 1.50 credits | \xe2\x80\x94 |"));

    // Each unrecorded value is listed once per session with its reason.
    const std::string copilotGap =
        "Copilot wrote no session.shutdown or session.usage_record events for this session "
        "(typically one that was never closed); only nano-AIU checkpoints exist";
    CHECK(shows(r, "Not recorded:\n\n- "));
    CHECK(shows(r, "- cop-open: " + copilotGap + "\n- cop-open: " + copilotGap + "\n"));
    CHECK(shows(r, "- sess-cc1: Claude Code wrote no cost-state line to this transcript; its cost total is unknown\n"));
    CHECK(!shows(r, "- costcc01:"));
    CHECK(!shows(r, "- cop-1234:"));
    CHECK(!shows(r, "- cop-recs:"));

    // Skills: one of three deploy-extension calls (the shutdown-only session) has no span tokens.
    CHECK(shows(r, "## Skills & workflow cost"));
    CHECK(shows(r, "| deploy-extension | 3 | 1200 chars (~300 tok) | 3 | 0 | 1 | 1500 / 70 (1 of 3 calls not recorded) | 1 prem req, 2.0B nAIU |"));
    CHECK(shows(r, "| create-extension | 1 | 400 chars (~100 tok) | 1 | 0 | 0 | not recorded | 1 prem req, 2.0B nAIU |"));
    CHECK(shows(r, "| forge:retro | 1 | 400 chars (~100 tok) |"));

    // Subagents: per-agent nano-AIU from the shutdown's agentMetrics, em dash when none.
    CHECK(shows(r, "## Subagents across the window"));
    CHECK(shows(r, "| subagent type | runs | turns | tool calls | input (cached) | output | nAIU |"));
    CHECK(shows(r, "| Planner | 1 | 3 | 4 | 500 (100) | 60 | 2.0B nAIU |"));
    CHECK(shows(r, "| Explore | 2 | 2 | 1 | 520 (500) | 80 | \xe2\x80\x94 |"));

    // Signals: a session left open for hours is not long (costcc01 wall clock is over the 2 h
    // threshold, its active time is 40 s); with the threshold under 40 s the active-time title
    // appears.
    CHECK(!shows(r, "min active"));
    CHECK(shows(r, "(tokens not recorded for 2 sessions, 2 turns)"));
    Result rl = runForge({ "retro", "--project", repoDir, "--since", "2026-01-01", "--until", "2026-12-31",
                           "--claude-projects-dir", claudeRoot, "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot,
                           "--threshold", "long_session_ms=30000", "--stdout" });
    CHECK(rl.code == 0);
    CHECK(shows(rl, "session costcc01: 2 turns, 0 min active"));
    CHECK(shows(rl, "session cop-aaaa: 1 turns, 1 min active"));
    CHECK(!shows(rl, "session cop-open"));
    CHECK(!shows(rl, "session sess-cc1"));

    // Also test --watch-once + --json
    std::string liveOut = tmp + "live.json";
    Result rw = runForge({ "retro", "--project", repoDir, "--since", "2026-01-01", "--until", "2026-12-31",
                           "--claude-projects-dir", claudeRoot, "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot,
                           "--watch-once", "--live-path", liveOut, "--json" });
    CHECK(rw.code == 0);
    CHECK(shows(rw, "\"sessionCount\":8"));
    CHECK(shows(rw, "\"activeMs\":50000"));
    CHECK(shows(rw, "\"activeMs\":74000"));
    CHECK(shows(rw, "\"costUsd\":15.7737"));
    CHECK(shows(rw, "\"costUsd\":null"));
    CHECK(shows(rw, "\"usageGap\":null"));
    CHECK(shows(rw, "\"usageGap\":" + std::string("\"") + copilotGap + "\""));
    CHECK(shows(rw, "\"usageGap\":\"Copilot wrote no per-request session.usage_record events, so tokens cannot be attributed to this skill's span\""));
    CHECK(shows(rw, "\"agentType\":\"Planner\""));
    CHECK(shows(rw, "\"outputTokens\":60,\"nanoAiu\":2000000000}"));
    auto liveBytes = readFile(liveOut);
    CHECK(liveBytes.has_value());
    if (liveBytes)
        CHECK(*liveBytes == rw.out);

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// forge retro counts each model call and token once. Fixture shapes are the measured ones (names,
// paths and text replaced): a Copilot CLI / Agent Host session that wrote several assistant.message
// events per model call (same apiCallId), one harness message with none, a session.shutdown, then a
// session.resume whose usage records and checkpoints follow it in the same events.jsonl; and a VS
// Code chat log whose kind 2 entries carry i (truncate the array to i, then append), as VS Code
// writes when a finished request replaces its in-progress copy.
void retroCountsEachModelCallAndTokenOnce()
{
    auto quote = [](std::string_view s) {
        JsonWriter w;
        w.string(s);
        return w.text();
    };
    std::string tmp = makeTempDir();
    std::string repoDir = tmp + "OnceProj";
    std::filesystem::create_directories(repoDir);
    auto git = [&](std::vector<std::string> args) {
        args.insert(args.begin(), { "-C", repoDir });
        return runProcess("git", args, "");
    };
    CHECK(git({ "init", "-q" }).has_value());
    CHECK(git({ "config", "user.email", "t@t" }).has_value());
    CHECK(git({ "config", "user.name", "Tester" }).has_value());
    writeFixture(repoDir + "/a.cpp", "int a;\n");
    CHECK(git({ "add", "-A" }).has_value());
    CHECK(git({ "commit", "-q", "-m", "init" }).has_value());

    std::string copDir = tmp + "copilot/session-state/cop-resume01";
    std::filesystem::create_directories(copDir);
    auto ev = [](std::string_view type, std::string_view ts, std::string_view data, std::string_view agentId = "") {
        return "{\"type\":\"" + std::string(type) + "\",\"data\":" + std::string(data) +
               (agentId.empty() ? std::string() : ",\"agentId\":\"" + std::string(agentId) + "\"") +
               ",\"timestamp\":\"2026-10-15T" + std::string(ts) + "Z\"}\n";
    };
    auto message = [&](std::string_view ts, std::string_view api, std::string_view agentId = "") {
        return ev("assistant.message", ts, "{\"messageId\":\"m\",\"apiCallId\":\"" + std::string(api) + "\",\"model\":\"m1\",\"content\":\"\",\"toolRequests\":[]}", agentId);
    };
    auto record = [&](std::string_view ts, std::string_view api, std::string_view tokens, std::string_view agentId = "") {
        return ev("session.usage_record", ts, "{\"usage\":{\"model\":\"m1\",\"apiCallId\":\"" + std::string(api) + "\"," + std::string(tokens) + "}}", agentId);
    };
    std::string cop;
    cop += ev("session.start", "12:00:00.000", "{\"sessionId\":\"cop-resume01\",\"context\":{\"cwd\":" + quote(repoDir) + "}}");
    cop += ev("user.message", "12:00:01.000", "{\"content\":\"go\"}");
    cop += message("12:00:02.000", "api-1") + message("12:00:02.010", "api-1");
    cop += record("12:00:02.020", "api-1", "\"inputTokens\":1000,\"outputTokens\":100,\"cacheReadTokens\":600,\"cost\":1");
    cop += ev("assistant.message", "12:00:03.000", "{\"messageId\":\"h\",\"content\":\"\",\"toolRequests\":[]}");
    cop += ev("session.usage_checkpoint", "12:00:04.000", "{\"totalNanoAiu\":1000000000,\"totalPremiumRequests\":1}");
    cop += ev("session.shutdown", "12:00:05.000",
              "{\"totalPremiumRequests\":1,\"totalNanoAiu\":1000000000,\"agentMetrics\":{\"main\":{\"modelMetrics\":{\"m1\":"
              "{\"requests\":{\"count\":1},\"usage\":{\"inputTokens\":1000,\"outputTokens\":100,\"cacheReadTokens\":600}}}}}}");
    cop += ev("session.resume", "12:10:00.000", "{\"eventCount\":8}");
    cop += ev("user.message", "12:10:01.000", "{\"content\":\"more\"}");
    cop += message("12:10:02.000", "api-2") + message("12:10:02.010", "api-2");
    cop += record("12:10:02.020", "api-2", "\"inputTokens\":2000,\"outputTokens\":200,\"cacheReadTokens\":1500,\"cost\":1");
    cop += ev("subagent.started", "12:10:03.000", "{\"toolCallId\":\"t9\",\"agentName\":\"general-purpose\"}", "sub-1");
    cop += message("12:10:04.000", "api-3", "sub-1");
    cop += record("12:10:04.010", "api-3", "\"inputTokens\":300,\"outputTokens\":30,\"cacheReadTokens\":100,\"cost\":0", "sub-1");
    cop += ev("subagent.completed", "12:10:05.000", "{\"toolCallId\":\"t9\",\"totalTokens\":330,\"totalToolCalls\":0}", "sub-1");
    cop += ev("session.usage_checkpoint", "12:10:06.000", "{\"totalNanoAiu\":4000000000,\"totalPremiumRequests\":2}");
    writeFixture(copDir + "/events.jsonl", cop);

    std::string vscDir = tmp + "vscode/ws1";
    std::filesystem::create_directories(vscDir + "/chatSessions");
    writeFixture(vscDir + "/workspace.json", "{\"folder\":" + quote(slashes((repoDir.starts_with("/") ? "file://" : "file:///") + repoDir)) + "}\n");
    auto part = [](std::string_view id, std::string_view tool, std::string_view extra = "") {
        return "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"" + std::string(id) + "\",\"toolId\":\"" + std::string(tool) + "\"" + std::string(extra) + "}";
    };
    auto rounds = [](std::string_view id, std::string_view name) {
        return "{\"metadata\":{\"toolCallRounds\":[{\"toolCalls\":[{\"id\":\"" + std::string(id) + "\",\"name\":\"" + std::string(name) + "\",\"arguments\":\"{}\"}]}]}}";
    };
    std::string vsc;
    vsc += "{\"kind\":0,\"v\":{\"sessionId\":\"vsc-splice01\",\"creationDate\":1792065600000,\"requests\":[]}}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"response\":[" + part("call_a", "copilot_readFile") + "]}]}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"responseTimestamp\":1792065610000,"
           "\"promptTokens\":1000,\"completionTokens\":100,\"copilotCredits\":1,\"result\":" +
           rounds("call_a__vscode-1", "read_file") + ",\"response\":[" + part("call_a", "copilot_readFile", ",\"isComplete\":true") + "]}],\"i\":0}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r1\",\"timestamp\":1792065620000,\"response\":[]}]}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\",1,\"response\"],\"v\":[" + part("call_b", "run_in_terminal") + "]}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\",1,\"response\"],\"v\":[" + part("call_b", "run_in_terminal", ",\"isComplete\":true") + "," +
           part("call_c", "copilot_findFiles", ",\"subAgentInvocationId\":\"s1\"") + "],\"i\":0}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",1,\"promptTokens\"],\"v\":2000}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",1,\"completionTokens\"],\"v\":200}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",1,\"copilotCredits\"],\"v\":9}\n";
    vsc += "{\"kind\":3,\"k\":[\"requests\",1,\"copilotCredits\"]}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",1,\"result\"],\"v\":" + rounds("call_b__vscode-2", "run_in_terminal") + "}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r2\",\"timestamp\":1792065700000,\"responseTimestamp\":1792065710000,\"response\":[]}]}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",2,\"promptTokens\"],\"v\":3000}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",2,\"completionTokens\"],\"v\":300}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",2,\"copilotCredits\"],\"v\":2}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",2,\"result\"],\"v\":{\"metadata\":{}}}\n";
    writeFixture(vscDir + "/chatSessions/vsc-splice01.jsonl", vsc);

    Result r = runForge({ "retro", "--project", repoDir, "--since", "2026-01-01", "--until", "2026-12-31", "--json",
                          "--claude-projects-dir", tmp + "claude", "--copilot-dir", tmp + "copilot",
                          "--vscode-storage-dir", tmp + "vscode" });
    CHECK(r.code == 0);
    auto report = parseJson(r.out);
    CHECK(report.has_value());
    auto session = [&](std::string_view id) -> const JsonValue* {
        if (const JsonValue* list = report ? report->get("sessions") : nullptr)
            for (const auto& s : list->arrVal)
                if (s.get("sessionId") && s.get("sessionId")->strOr() == id)
                    return &s;
        return nullptr;
    };
    auto field = [](const JsonValue* s, std::string_view key) { return s && s->get(key) ? s->get(key)->doubleOr(-1) : -1.0; };

    // Copilot: three model calls (api-1, api-2, api-3), not six messages; tokens are the shutdown's
    // totals plus the records after it, the subagent's from its own record (not again from
    // subagent.completed); premium requests and nano-AIU from the checkpoint after the shutdown.
    const JsonValue* c = session("cop-resume01");
    CHECK(c != nullptr);
    CHECK(field(c, "turns") == 3);
    CHECK(field(c, "inputTokens") == 3000);
    CHECK(field(c, "cacheReadTokens") == 2100);
    CHECK(field(c, "outputTokens") == 330);
    CHECK(field(c, "subagentInputTokens") == 300);
    CHECK(field(c, "subagentOutputTokens") == 30);
    CHECK(field(c, "premiumRequests") == 2);
    CHECK(field(c, "nanoAiu") == 4000000000.0);

    // VS Code: three requests, each counted once with its own tokens; the deleted credits are gone.
    const JsonValue* v = session("vsc-splice01");
    CHECK(v != nullptr);
    CHECK(field(v, "turns") == 3);
    CHECK(field(v, "inputTokens") == 6000);
    CHECK(field(v, "outputTokens") == 600);
    CHECK(field(v, "copilotCredits") == 3);

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// forge retro --tools: one JSONL record per tool call from each host's transcript shape (measured
// on this machine's Claude Code, Copilot CLI and VS Code Chat files), with command heads for shell
// tools.
void retroToolsEmitsOneRecordPerCallWithCommandHeads()
{
    auto quote = [](std::string_view s) {
        JsonWriter w;
        w.string(s);
        return w.text();
    };
    std::string tmp = makeTempDir();
    std::string repoDir = tmp + "ToolProj";
    std::filesystem::create_directories(repoDir);

    // Claude Code: Bash and PowerShell tool_use blocks, their tool_result blocks (is_error, "Exit
    // code N"), a non-shell tool, an out-of-window call, invalid UTF-8, and a subagent transcript.
    std::string encoded;
    for (unsigned char c : repoDir)
        encoded.push_back(((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? static_cast<char>(c) : '-');
    std::string claudeRoot = tmp + "claude";
    std::string claudeSession = claudeRoot + "/" + encoded + "/tools-cc1";
    std::filesystem::create_directories(claudeSession + "/subagents");
    auto ccLine = [&](std::string_view role, std::string_view ts, std::string_view content) {
        return "{\"type\":\"" + std::string(role) + "\",\"sessionId\":\"tools-cc1\",\"cwd\":" + quote(repoDir) +
               ",\"timestamp\":\"" + std::string(ts) + "\",\"message\":{\"role\":\"" + std::string(role) +
               "\",\"content\":" + std::string(content) + "}}\n";
    };
    auto use = [&](std::string_view id, std::string_view name, std::string_view input) {
        return "[{\"type\":\"tool_use\",\"id\":\"" + std::string(id) + "\",\"name\":\"" + std::string(name) +
               "\",\"input\":" + std::string(input) + "}]";
    };
    auto shell = [&](std::string_view command) { return "{\"command\":" + quote(command) + ",\"description\":\"d\"}"; };
    auto result = [&](std::string_view id, bool isError, std::string_view text) {
        return "[{\"tool_use_id\":\"" + std::string(id) + "\",\"type\":\"tool_result\",\"content\":" + quote(text) +
               ",\"is_error\":" + (isError ? "true" : "false") + "}]";
    };
    std::string cc;
    cc += ccLine("user", "2026-10-15T09:59:00.000Z", "\"go\"");
    cc += ccLine("assistant", "2026-10-15T09:59:30.000Z", use("t0", "Bash", shell("early")));
    cc += ccLine("assistant", "2026-10-15T10:00:01.000Z", use("t1", "Bash", shell("cd a && git status | head -5")));
    cc += ccLine("user", "2026-10-15T10:00:02.000Z", result("t1", true, "Exit code 2\nfatal"));
    cc += ccLine("assistant", "2026-10-15T10:00:03.000Z", use("t2", "Bash", shell("FOO=1 make")));
    cc += ccLine("user", "2026-10-15T10:00:04.000Z", result("t2", false, "ok"));
    cc += ccLine("assistant", "2026-10-15T10:00:05.000Z", use("t3", "Bash", shell("grep \"a|b\" x.txt | wc -l")));
    cc += ccLine("assistant", "2026-10-15T10:00:06.000Z",
                 use("t4", "Bash", shell("cat > s.py <<'EOF'\nrm -rf x | y\nEOF\npython -I s.py 2>&1; sudo env A=1 ls -la")));
    cc += ccLine("assistant", "2026-10-15T10:00:07.000Z", use("p1", "PowerShell", shell("Get-Content x | Select-Object -First 5")));
    cc += ccLine("assistant", "2026-10-15T10:00:08.000Z",
                 use("p2", "PowerShell", shell("$env:X = 'a|b'; Set-Location 'C:\\w'; & \"C:\\Program Files\\Git\\bin\\bash.exe\" build.sh")));
    const std::string psKeywords = "if($LASTEXITCODE -ne 0){ exit 1 }; $h = @{Old='x';New='y'}; if (-not (Test-Path x)) { exit 2 }";
    cc += ccLine("assistant", "2026-10-15T10:00:08.500Z", use("p3", "PowerShell", shell(psKeywords)));
    cc += ccLine("assistant", "2026-10-15T10:00:09.000Z", use("r1", "Read", "{\"file_path\":\"a.cpp\"}"));
    // A raw 0xFF byte and an unpaired surrogate escape: the record must still be valid UTF-8.
    cc += ccLine("assistant", "2026-10-15T10:00:10.000Z",
                 "[{\"type\":\"tool_use\",\"id\":\"t9\",\"name\":\"Bash\",\"input\":{\"command\":\"echo \xff\\ud800 done\"}}]");
    writeFixture(claudeSession + ".jsonl", cc);
    writeFixture(claudeSession + "/subagents/agent-s1.meta.json", "{\"agentType\":\"Explore\"}\n");
    writeFixture(claudeSession + "/subagents/agent-s1.jsonl",
                 "{\"type\":\"assistant\",\"isSidechain\":true,\"sessionId\":\"tools-cc1\",\"timestamp\":\"2026-10-15T10:00:11.000Z\","
                 "\"message\":{\"role\":\"assistant\",\"content\":" +
                     use("s1", "Bash", shell("ls -la")) + "}}\n");

    // Copilot CLI: execution_start / execution_complete pairs by toolCallId; success stays true for
    // a non-zero shellExecution.exitCode (measured), a subagent's calls carry a top-level agentId.
    std::string copRoot = tmp + "copilot";
    auto copSession = [&](std::string_view id, std::string_view cwd, std::string_view events) {
        std::filesystem::create_directories(copRoot + "/session-state/" + std::string(id));
        writeFixture(copRoot + "/session-state/" + std::string(id) + "/events.jsonl",
                     "{\"type\":\"session.start\",\"timestamp\":\"2026-10-15T12:00:00.000Z\",\"data\":{\"sessionId\":\"" +
                         std::string(id) + "\",\"context\":{\"cwd\":" + quote(cwd) + "}}}\n" + std::string(events));
    };
    copSession("cop-tools1", repoDir,
               "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T12:00:01.000Z\",\"data\":{\"content\":\"go\"}}\n"
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"toolCallId\":\"p1\",\"toolName\":\"powershell\","
               "\"arguments\":{\"command\":\"git log | Select-Object -First 3\",\"description\":\"d\"},\"turnId\":\"0\"}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T12:00:03.000Z\",\"data\":{\"toolCallId\":\"p1\",\"success\":true,"
               "\"result\":{\"content\":\"x\"},\"shellExecution\":{\"exitCode\":1}}}\n"
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T12:00:04.000Z\",\"data\":{\"toolCallId\":\"p2\",\"toolName\":\"view\",\"arguments\":{\"path\":\"a.cpp\"}}}\n"
               "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T12:00:05.000Z\",\"data\":{\"toolCallId\":\"p2\",\"success\":false,"
               "\"error\":{\"code\":\"failure\",\"message\":\"m\"}}}\n"
               "{\"type\":\"tool.execution_start\",\"agentId\":\"sub1\",\"timestamp\":\"2026-10-15T12:00:06.000Z\",\"data\":{\"toolCallId\":\"p3\","
               "\"toolName\":\"powershell\",\"arguments\":{\"command\":\"Get-ChildItem\"}}}\n"
               "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T12:00:07.000Z\",\"data\":{\"model\":\"m1\"}}\n");
    copSession("cop-elsewhere", tmp + "Elsewhere",
               "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T12:00:02.000Z\",\"data\":{\"toolCallId\":\"q1\",\"toolName\":\"view\",\"arguments\":{}}}\n");

    // VS Code Chat: result.metadata.toolCallRounds ids are the response parts' toolCallId plus
    // "__vscode-<n>"; terminal exit codes and subagent calls exist only in the response parts.
    std::string vscRoot = tmp + "vscode";
    std::filesystem::create_directories(vscRoot + "/ws1/chatSessions");
    {
        std::string uri = slashes((repoDir.starts_with("/") ? "file://" : "file:///") + repoDir);
        writeFixture(vscRoot + "/ws1/workspace.json", "{\"folder\":" + quote(uri) + "}\n");
        std::string chat;
        chat += "{\"kind\":0,\"v\":{\"sessionId\":\"vsc-tools1\",\"creationDate\":1792065600000,\"requests\":[]}}\n";
        chat += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"modelId\":\"m\"}]}\n";
        chat += "{\"kind\":2,\"k\":[\"requests\",0,\"response\"],\"v\":[{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"call_A\","
                "\"toolId\":\"run_in_terminal\",\"toolSpecificData\":{\"kind\":\"terminal\",\"language\":\"pwsh\",\"commandLine\":{\"original\":" +
                quote("npm test; Get-Content log | Select-Object -Last 2") +
                "},\"terminalCommandState\":{\"exitCode\":1}}},"
                "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"toolu_S\",\"toolId\":\"copilot_listDirectory\",\"subAgentInvocationId\":\"call_X\"}]}\n";
        chat += "{\"kind\":1,\"k\":[\"requests\",0,\"result\"],\"v\":{\"metadata\":{\"toolCallRounds\":[{\"toolCalls\":["
                "{\"id\":\"call_A__vscode-1\",\"name\":\"run_in_terminal\",\"arguments\":" +
                quote("{\"command\":\"npm test\"}") + "},"
                                                      "{\"id\":\"call_B__vscode-2\",\"name\":\"read_file\",\"arguments\":" +
                quote("{\"filePath\":\"a.cpp\"}") + "}]}]}}}\n";
        writeFixture(vscRoot + "/ws1/chatSessions/vsc-tools1.jsonl", chat);
    }

    std::vector<std::string_view> base = { "retro", "--tools", "--project", repoDir, "--since", "2026-10-15T10:00:00",
                                           "--until", "2026-12-31", "--claude-projects-dir", claudeRoot,
                                           "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot };
    auto withArgs = [&](std::initializer_list<std::string_view> extra) {
        std::vector<std::string_view> args = base;
        args.insert(args.end(), extra.begin(), extra.end());
        return runForge(args);
    };
    auto records = [](const Result& r) {
        std::vector<JsonValue> out;
        for (std::string_view line : splitLines(r.out)) {
            CHECK(validateUtf8(line).has_value());
            auto parsed = parseJson(line);
            CHECK(parsed && parsed->isObject());
            if (parsed)
                out.push_back(std::move(*parsed));
        }
        return out;
    };
    auto find = [](const std::vector<JsonValue>& rs, std::string_view key, std::string_view value) -> const JsonValue* {
        for (const auto& r : rs)
            if (auto* v = r.get(key); v && v->isString() && v->strVal == value)
                return &r;
        return nullptr;
    };
    auto heads = [](const JsonValue* r) {
        std::vector<std::string> out;
        if (auto* h = r ? r->get("heads") : nullptr; h && h->isArray())
            for (const auto& e : h->arrVal)
                out.push_back(e.strVal);
        return out;
    };
    auto targets = [](const JsonValue* r) {
        std::vector<std::string> out;
        if (auto* t = r ? r->get("targets") : nullptr; t && t->isArray())
            for (const auto& e : t->arrVal)
                out.push_back(e.strVal);
        return out;
    };
    using Heads = std::vector<std::string>;

    Result r = withArgs({});
    CHECK(r.code == 0);
    auto rs = records(r);
    // 9 Claude main (t0 is before --since) + 1 subagent + 3 Copilot (cop-elsewhere is another
    // project) + 3 VS Code.
    CHECK(rs.size() == 16);

    // Claude: heads drop cd, assignments, sudo/env and here-document bodies; quoted pipes do not
    // split; targets resolve script/subcommand runners (git status, build.sh, s.py).
    const JsonValue* t1 = find(rs, "command", "cd a && git status | head -5");
    CHECK(t1 != nullptr);
    if (t1) {
        CHECK(t1->get("host")->strVal == "claude");
        CHECK(t1->get("sessionId")->strVal == "tools-cc1");
        CHECK(t1->get("timestamp")->strVal == "2026-10-15T10:00:01.000Z");
        CHECK(t1->get("project")->strVal == "ToolProj");
        CHECK(t1->get("projectPath")->strVal == repoDir);
        CHECK(t1->get("tool")->strVal == "Bash");
        CHECK(!t1->get("isSubagent")->boolOr(true));
        CHECK(t1->get("isShell")->boolOr(false));
        CHECK(t1->get("head")->strVal == "git");
        CHECK(t1->get("target")->strVal == "git status");
        CHECK(t1->get("failStreak")->intOr() == 1);
        CHECK(t1->get("exitCode")->intOr() == 2);
        CHECK(t1->get("error")->boolOr(false));
    }
    CHECK(heads(t1) == Heads({ "git", "head" }));
    CHECK(targets(t1) == Heads({ "git status", "head" }));
    const JsonValue* t2 = find(rs, "command", "FOO=1 make");
    CHECK(heads(t2) == Heads({ "make" }));
    CHECK(t2 && t2->get("target")->strVal == "make" && t2->get("failStreak")->intOr() == 0 &&
          t2->get("exitCode")->isNull() && !t2->get("error")->boolOr(true));
    const JsonValue* t3 = find(rs, "command", "grep \"a|b\" x.txt | wc -l");
    CHECK(heads(t3) == Heads({ "grep", "wc" }));
    CHECK(t3 && t3->get("error")->isNull());
    const JsonValue* t4 = find(rs, "command", "cat > s.py <<'EOF'\nrm -rf x | y\nEOF\npython -I s.py 2>&1; sudo env A=1 ls -la");
    CHECK(heads(t4) == Heads({ "cat", "python", "ls" }));
    CHECK(targets(t4) == Heads({ "cat", "s.py", "ls" }));
    CHECK(heads(find(rs, "command", "Get-Content x | Select-Object -First 5")) == Heads({ "Get-Content", "Select-Object" }));
    const JsonValue* p2 = find(rs, "command", "$env:X = 'a|b'; Set-Location 'C:\\w'; & \"C:\\Program Files\\Git\\bin\\bash.exe\" build.sh");
    CHECK(heads(p2) == Heads({ "bash" }));
    CHECK(p2 && p2->get("target")->strVal == "build.sh");
    // Glued keywords, hash-table literal ; and -operators: these produced if($LASTEXITCODE, Old and
    // -not heads on this machine's transcripts before the rules covered them.
    CHECK(heads(find(rs, "command", psKeywords)) == Heads({ "Test-Path" }));
    const JsonValue* read = find(rs, "tool", "Read");
    CHECK(read && !read->get("isShell")->boolOr(true) && read->get("command")->isNull() && read->get("head")->isNull() &&
          read->get("heads")->isNull() && read->get("target")->isNull() && read->get("targets")->isNull() &&
          read->get("failStreak")->isNull());
    CHECK(find(rs, "command", "early") == nullptr);
    const JsonValue* bad = nullptr;
    for (const auto& rec : rs)
        if (auto* c = rec.get("command"); c && c->isString() && c->strVal.starts_with("echo "))
            bad = &rec;
    CHECK(bad && bad->get("command")->strVal.find("\xEF\xBF\xBD") != std::string::npos && heads(bad) == Heads({ "echo" }));
    const JsonValue* sub = find(rs, "command", "ls -la");
    CHECK(sub && sub->get("isSubagent")->boolOr(false) && sub->get("sessionId")->strVal == "tools-cc1");

    // Copilot: exit code from shellExecution, error from success, subagent from agentId.
    const JsonValue* p1 = find(rs, "command", "git log | Select-Object -First 3");
    CHECK(p1 && p1->get("host")->strVal == "copilot" && p1->get("tool")->strVal == "powershell" &&
          p1->get("exitCode")->intOr() == 1 && !p1->get("error")->boolOr(true) && !p1->get("isSubagent")->boolOr(true));
    CHECK(heads(p1) == Heads({ "git", "Select-Object" }));
    const JsonValue* view = find(rs, "tool", "view");
    CHECK(view && view->get("error")->boolOr(false) && view->get("sessionId")->strVal == "cop-tools1");
    const JsonValue* p3 = find(rs, "command", "Get-ChildItem");
    CHECK(p3 && p3->get("isSubagent")->boolOr(false));

    // VS Code: the response part supplies the run command and exit code; a call only in
    // toolCallRounds and a subagent call only in the response parts both appear.
    const JsonValue* term = find(rs, "tool", "run_in_terminal");
    CHECK(term && term->get("host")->strVal == "vscode" && term->get("exitCode")->intOr() == 1 &&
          term->get("timestamp")->strVal == "2026-10-15T12:00:00.000Z" && term->get("project")->strVal == "ToolProj");
    CHECK(heads(term) == Heads({ "npm", "Get-Content", "Select-Object" }));
    CHECK(find(rs, "tool", "read_file") != nullptr);
    const JsonValue* listDir = find(rs, "tool", "copilot_listDirectory");
    CHECK(listDir && listDir->get("isSubagent")->boolOr(false));

    // --all-projects adds the other project's session; --no-commands keeps heads, drops text.
    CHECK(records(withArgs({ "--all-projects" })).size() == 17);
    Result quiet = withArgs({ "--no-commands" });
    CHECK(quiet.code == 0 && quiet.out.find("cd a &&") == std::string::npos);
    auto quietRs = records(quiet);
    CHECK(quietRs.size() == 16);
    bool anyCommand = false;
    for (const auto& rec : quietRs)
        anyCommand = anyCommand || !rec.get("command")->isNull();
    CHECK(!anyCommand);
    CHECK(find(quietRs, "head", "npm") != nullptr);
    CHECK(find(quietRs, "target", "git status") != nullptr);

    // --summary: calls by host and tool, then heads over every pipeline segment.
    Result summary = withArgs({ "--summary" });
    CHECK(summary.code == 0);
    auto hasRow = [&](std::vector<std::string_view> cells) {
        for (std::string_view line : splitLines(summary.out)) {
            std::vector<std::string_view> words;
            for (std::size_t i = 0; i < line.size();) {
                std::size_t j = line.find(' ', i);
                if (j == std::string_view::npos)
                    j = line.size();
                if (j > i)
                    words.push_back(line.substr(i, j - i));
                i = j + 1;
            }
            if (words == cells)
                return true;
        }
        return false;
    };
    CHECK(hasRow({ "claude", "Bash", "6" }));
    CHECK(hasRow({ "claude", "PowerShell", "3" }));
    CHECK(hasRow({ "copilot", "powershell", "2" }));
    CHECK(hasRow({ "vscode", "run_in_terminal", "1" }));
    CHECK(hasRow({ "Select-Object", "3" }));
    CHECK(hasRow({ "git", "2" }));
    CHECK(hasRow({ "build.sh", "1", "0", "0" }));
    CHECK(hasRow({ "git", "status", "1", "1", "1" }));

    // Relative --since; flags that only apply to --tools/--episodes, and report flags, are named
    // errors.
    CHECK(records(runForge({ "retro", "--tools", "--all-projects", "--since", "10000d", "--claude-projects-dir", claudeRoot,
                             "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot }))
              .size() == 18);
    CHECK(records(runForge({ "retro", "--tools", "--all-projects", "--since", "1d", "--claude-projects-dir", claudeRoot,
                             "--copilot-dir", copRoot, "--vscode-storage-dir", vscRoot }))
              .empty());
    Result orphan = runForge({ "retro", "--summary" });
    CHECK(orphan.code == 2 && orphan.err == "forge retro: --summary, --no-commands and --all-projects need --tools or --episodes\n");
    Result mixed = runForge({ "retro", "--tools", "--json" });
    CHECK(mixed.code == 2 && mixed.err == "forge retro: --tools writes JSONL to stdout; --json, --stdout, --watch, --threshold and --live-path do not apply\n");
    Result both = runForge({ "retro", "--tools", "--episodes" });
    CHECK(both.code == 2 && both.err == "forge retro: --tools and --episodes cannot be combined\n");
    Result epMixed = runForge({ "retro", "--episodes", "--json" });
    CHECK(epMixed.code == 2 && epMixed.err == "forge retro: --episodes writes JSONL to stdout; --json, --stdout, --watch, --threshold and --live-path do not apply\n");

    // A transcript last written before --since is not read (no event in it can be newer), even
    // though these fixtures' timestamps lie inside the window; written again, it is read.
    std::error_code ec;
    auto setWritten = [&](std::filesystem::file_time_type when) {
        for (const std::string& root : { claudeRoot, copRoot, vscRoot })
            for (const auto& entry : std::filesystem::recursive_directory_iterator(pathFromUtf8(root), ec))
                if (entry.is_regular_file())
                    std::filesystem::last_write_time(entry.path(), when, ec);
    };
    const std::size_t windowed = records(withArgs({})).size();
    CHECK(windowed > 0);
    setWritten(std::chrono::clock_cast<std::chrono::file_clock>(
        std::chrono::sys_days{ std::chrono::year{ 2026 } / 10 / 1 }));
    CHECK(records(withArgs({})).empty());
    setWritten(std::filesystem::file_time_type::clock::now());
    CHECK(records(withArgs({})).size() == windowed);

    std::filesystem::remove_all(tmp, ec);
}

// forge retro --episodes: compact failures (with streak & recovery), user corrections, and claims
// (verified/refuted/unverified) across Claude Code, Copilot CLI, and VS Code Chat, plus
// cross-session hypothesis/friction clustering under --summary.
void retroEpisodesExtractsClaimsFailuresCorrectionsAndClusters()
{
    auto quote = [](std::string_view s) {
        JsonWriter w;
        w.string(s);
        return w.text();
    };
    std::string tmp = makeTempDir();
    std::string repoDir = tmp + "EpProj";
    std::filesystem::create_directories(repoDir);

    // Claude Code: two failures of build.sh with an intervening Edit (streak 1 -> 2 -> recovered),
    // a refuted causal claim before failure, a verified claim after passing build, and a user
    // correction.
    std::string encoded;
    for (unsigned char c : repoDir)
        encoded.push_back(((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? static_cast<char>(c) : '-');
    std::string claudeRoot = tmp + "claude";
    std::string claudeProj = claudeRoot + "/" + encoded;
    std::filesystem::create_directories(claudeProj);
    auto ccLine = [&](std::string_view role, std::string_view ts, std::string_view content) {
        return "{\"type\":\"" + std::string(role) + "\",\"sessionId\":\"ep-cc1\",\"cwd\":" + quote(repoDir) +
               ",\"timestamp\":\"" + std::string(ts) + "\",\"message\":{\"role\":\"" + std::string(role) +
               "\",\"content\":" + std::string(content) + "}}\n";
    };
    auto ccUse = [&](std::string_view id, std::string_view name, std::string_view input) {
        return "{\"type\":\"tool_use\",\"id\":\"" + std::string(id) + "\",\"name\":\"" + std::string(name) +
               "\",\"input\":" + std::string(input) + "}";
    };
    auto ccRes = [&](std::string_view id, bool isError, std::string_view text) {
        return "[{\"tool_use_id\":\"" + std::string(id) + "\",\"type\":\"tool_result\",\"content\":" + quote(text) +
               ",\"is_error\":" + (isError ? "true" : "false") + "}]";
    };
    std::string cc;
    cc += ccLine("user", "2026-10-15T10:00:00.000Z", "\"fix retro build\"");
    cc += ccLine("assistant", "2026-10-15T10:00:01.000Z",
                 "[{\"type\":\"text\",\"text\":\"The linker fails because retro.cpp lacks the Windows socket library.\"}," +
                     ccUse("c1", "Edit", "{\"file_path\":\"toolkit/retro.cpp\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:02.000Z", ccRes("c1", false, "ok"));
    cc += ccLine("assistant", "2026-10-15T10:00:03.000Z",
                 "[" + ccUse("c2", "Bash", "{\"command\":\"bash toolkit/build.sh --seek\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:04.000Z", ccRes("c2", true, "Exit code 1\nundefined symbol ws2_32"));
    cc += ccLine("assistant", "2026-10-15T10:00:05.000Z",
                 "[{\"type\":\"text\",\"text\":\"Trying again after updating the header.\"}," +
                     ccUse("c3", "Edit", "{\"file_path\":\"toolkit/retro.cpp\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:06.000Z", ccRes("c3", false, "ok"));
    cc += ccLine("assistant", "2026-10-15T10:00:07.000Z",
                 "[" + ccUse("c4", "Bash", "{\"command\":\"bash toolkit/build.sh --seek\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:08.000Z", ccRes("c4", true, "Exit code 1\nundefined symbol ws2_32"));
    cc += ccLine("assistant", "2026-10-15T10:00:08.500Z",
                 "[{\"type\":\"text\",\"text\":\"Inspecting files because the log looks odd.\"}," +
                     ccUse("c4b", "Bash", "{\"command\":\"ls -la\"}") + "]");
    cc += ccLine("user", "2026-10-15T10:00:08.600Z",
                 "[{\"tool_use_id\":\"c4b\",\"type\":\"tool_result\",\"content\":\"ok\"}]"); // omitted is_error = success, non-check command does NOT verify claim
    cc += ccLine("user", "2026-10-15T10:00:08.700Z", "\"I thought we actually had that already, go ahead.\""); // mid-clause "actually" is not a correction
    cc += ccLine("assistant", "2026-10-15T10:00:09.000Z",
                 "[{\"type\":\"text\",\"text\":\"I'll check the build because it failed earlier.\"}," +
                     ccUse("c5", "Bash", "{\"command\":\"bash --norc -- toolkit/build.sh --seek\"}") + "]"); // "I'll ..." future intent is not a factual claim
    cc += ccLine("user", "2026-10-15T10:00:10.000Z",
                 "[{\"tool_use_id\":\"c5\",\"type\":\"tool_result\",\"content\":\"ok\"}]"); // omitted is_error resets failStreak and recovers build.sh
    cc += ccLine("assistant", "2026-10-15T10:00:11.000Z",
                 "[{\"type\":\"text\",\"text\":\"All tests pass unless ASAN is enabled.\"}," +
                     ccUse("c6", "Bash", "{\"command\":\"(git )\"}") + "]"); // edge case: ')' after subcmd runner
    cc += ccLine("user", "2026-10-15T10:00:11.500Z", ccRes("c6", false, "ok"));
    cc += ccLine("user", "2026-10-15T10:00:12.000Z", "\"No, don't disable ASAN; keep sanitizers active.\"");
    cc += ccLine("assistant", "2026-10-15T10:00:13.000Z",
                 "[" + ccUse("c7", "Edit", "{\"file_path\":\"toolkit/retro.cpp\"}") +
                     ",{\"type\":\"text\",\"text\":\"This works only if clang-cl links ws2_32 directly.\"}]");
    writeFixture(claudeProj + "/ep-cc1.jsonl", cc);

    // Copilot CLI: hits the same build.sh + retro.cpp + socket hypothesis in a separate session so
    // --episodes --summary clusters them across sessions.
    std::string copRoot = tmp + "copilot";
    std::filesystem::create_directories(copRoot + "/session-state/ep-cop1");
    std::string cop;
    cop += "{\"type\":\"session.start\",\"timestamp\":\"2026-10-15T11:00:00.000Z\",\"data\":{\"sessionId\":\"ep-cop1\",\"context\":{\"cwd\":" + quote(repoDir) + "}}}\n";
    cop += "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T11:00:01.000Z\",\"data\":{\"content\":\"\"}}\n"; // synthetic memory event, ignored
    cop += "{\"type\":\"user.message\",\"timestamp\":\"2026-10-15T11:00:02.000Z\",\"data\":{\"content\":\"build retro\"}}\n";
    cop += "{\"type\":\"assistant.message\",\"timestamp\":\"2026-10-15T11:00:03.000Z\",\"data\":{\"content\":\"The linker fails because retro.cpp misses the Windows socket library.\"}}\n";
    cop += "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T11:00:04.000Z\",\"data\":{\"toolCallId\":\"e1\",\"toolName\":\"edit\",\"arguments\":{\"path\":\"toolkit/retro.cpp\"}}}\n";
    cop += "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T11:00:05.000Z\",\"data\":{\"toolCallId\":\"e1\",\"success\":true}}\n";
    cop += "{\"type\":\"tool.execution_start\",\"timestamp\":\"2026-10-15T11:00:06.000Z\",\"data\":{\"toolCallId\":\"e2\",\"toolName\":\"powershell\",\"arguments\":{\"command\":\"bash toolkit/build.sh --seek\"}}}\n";
    cop += "{\"type\":\"tool.execution_complete\",\"timestamp\":\"2026-10-15T11:00:07.000Z\",\"data\":{\"toolCallId\":\"e2\",\"success\":false,\"shellExecution\":{\"exitCode\":1},\"result\":{\"content\":\"building forge.exe\\ncustomMarker: bad flag\\nundefined symbol ws2_32\\n<shellId: 2 completed with exit code 1>\"}}}\n";
    writeFixture(copRoot + "/session-state/ep-cop1/events.jsonl", cop);

    // VS Code Chat: markdown response claim + terminal failure.
    std::string vscRoot = tmp + "vscode";
    std::filesystem::create_directories(vscRoot + "/ws1/chatSessions");
    std::string uri = slashes((repoDir.starts_with("/") ? "file://" : "file:///") + repoDir);
    writeFixture(vscRoot + "/ws1/workspace.json", "{\"folder\":" + quote(uri) + "}\n");
    std::string vsc;
    vsc += "{\"kind\":0,\"v\":{\"sessionId\":\"ep-vsc1\",\"creationDate\":1792065600000,\"requests\":[]}}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\"],\"v\":[{\"requestId\":\"r0\",\"timestamp\":1792065600000,\"responseTimestamp\":1792065610000,\"message\":{\"text\":\"check build\"}}]}\n";
    vsc += "{\"kind\":2,\"k\":[\"requests\",0,\"response\"],\"v\":[{\"value\":\"Root cause is a stale object file.\"},"
           "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"v1\",\"toolId\":\"run_in_terminal\",\"toolSpecificData\":{\"kind\":\"terminal\",\"language\":\"bash\",\"commandLine\":{\"original\":\"bash toolkit/build.sh\"}}}]}\n";
    // Incremental update repeating the pre-tool markdown alongside the finished exit code must not
    // emit the pre-tool claim a second time after the tool call.
    vsc += "{\"kind\":2,\"k\":[\"requests\",0,\"response\"],\"v\":[{\"value\":\"Root cause is a stale object file.\"},"
           "{\"kind\":\"toolInvocationSerialized\",\"toolCallId\":\"v1\",\"toolId\":\"run_in_terminal\",\"toolSpecificData\":{\"kind\":\"terminal\",\"language\":\"bash\",\"commandLine\":{\"original\":\"bash toolkit/build.sh\"},\"terminalCommandState\":{\"exitCode\":2}}}]}\n";
    vsc += "{\"kind\":1,\"k\":[\"requests\",0,\"result\"],\"v\":{\"metadata\":{\"toolCallRounds\":[{\"toolCalls\":[{\"id\":\"v1__vscode-1\",\"name\":\"run_in_terminal\",\"arguments\":\"{\\\"command\\\":\\\"bash toolkit/build.sh\\\"}\"}]}]}}}\n";
    writeFixture(vscRoot + "/ws1/chatSessions/ep-vsc1.jsonl", vsc);

    auto runEp = [&](std::initializer_list<std::string_view> extra) {
        std::vector<std::string_view> args = { "retro", "--episodes", "--project", repoDir,
                                               "--since", "2026-10-15T00:00:00", "--until", "2026-12-31",
                                               "--claude-projects-dir", claudeRoot, "--copilot-dir", copRoot,
                                               "--vscode-storage-dir", vscRoot };
        args.insert(args.end(), extra.begin(), extra.end());
        return runForge(args);
    };

    Result epRes = runEp({});
    CHECK(epRes.code == 0);
    std::vector<JsonValue> eps;
    for (std::string_view line : splitLines(epRes.out)) {
        CHECK(validateUtf8(line).has_value());
        auto parsed = parseJson(line);
        CHECK(parsed && parsed->isObject());
        if (parsed)
            eps.push_back(std::move(*parsed));
    }

    int ccFail1 = 0, ccFail2 = 0, ccCorrections = 0, ccVerified = 0, ccRefuted = 0, ccUnverified = 0;
    int copFails = 0, vscFails = 0, vscClaims = 0;
    for (const auto& e : eps) {
        std::string host = e.get("host")->strVal;
        std::string kind = e.get("kind")->strVal;
        std::string status = e.get("status")->isString() ? e.get("status")->strVal : "";
        if (host == "claude" && kind == "fail") {
            CHECK(e.get("target")->strVal == "build.sh");
            CHECK(status == "recovered");
            if (e.get("streak")->intOr() == 1) {
                ++ccFail1;
                CHECK(e.get("hypothesis")->strVal.find("socket library") != std::string::npos);
                CHECK(e.get("evidence")->strVal.find("ws2_32") != std::string::npos);
            } else if (e.get("streak")->intOr() == 2) {
                ++ccFail2;
            }
        } else if (host == "claude" && kind == "correction") {
            ++ccCorrections;
            CHECK(e.get("text")->strVal.find("don't disable ASAN") != std::string::npos);
            CHECK(e.get("hypothesis")->strVal.find("ASAN") != std::string::npos);
        } else if (host == "claude" && kind == "claim") {
            if (status == "verified") ++ccVerified;
            else if (status == "refuted") ++ccRefuted;
            else if (status == "unverified") ++ccUnverified;
        } else if (host == "copilot" && kind == "fail") {
            ++copFails;
            CHECK(e.get("target")->strVal == "build.sh");
            CHECK(status == "unrecovered");
            CHECK(e.get("streak")->intOr() == 1);
            // Default evidence skips leading progress banner & trailing shellId footer to surface
            // the error marker line.
            CHECK(e.get("evidence")->strVal.starts_with("undefined symbol ws2_32"));
            CHECK(e.get("evidence")->strVal.find("building forge.exe") == std::string::npos);
            CHECK(e.get("evidence")->strVal.find("<shellId:") == std::string::npos);
        } else if (host == "vscode" && kind == "fail") {
            ++vscFails;
            CHECK(e.get("target")->strVal == "build.sh");
            CHECK(e.get("exitCode")->intOr() == 2);
        } else if (host == "vscode" && kind == "claim") {
            ++vscClaims;
        }
    }
    CHECK(ccFail1 == 1 && ccFail2 == 1);
    CHECK(ccCorrections == 1);
    CHECK(ccVerified == 1 && ccRefuted == 1 && ccUnverified == 2); // ls-la claim + post-edit claim stay unverified
    CHECK(copFails == 1);
    CHECK(vscFails == 1 && vscClaims == 1);

    // --no-commands drops raw command text while keeping target and text/hypothesis.
    Result quiet = runEp({ "--no-commands" });
    CHECK(quiet.code == 0 && quiet.out.find("bash toolkit/build.sh") == std::string::npos);
    CHECK(quiet.out.find("\"target\":\"build.sh\"") != std::string::npos);

    // --episodes --summary clusters the repeated build.sh + retro.cpp + socket hypothesis across
    // Claude and Copilot sessions and reports failing targets.
    Result sum = runEp({ "--summary" });
    CHECK(sum.code == 0);
    CHECK(sum.out.find("4 failures (2 recovered, 2 unrecovered), 1 user corrections, 6 claims (1 verified, 3 refuted, 2 unverified)") != std::string::npos);
    CHECK(sum.out.find("build.sh") != std::string::npos);
    CHECK(sum.out.find("sessions,") != std::string::npos);
    CHECK(sum.out.find("hint: candidate for") != std::string::npos);

    // --evidence-match prioritizes user patterns (case-insensitive) and --evidence-chars caps
    // length; without --episodes they fail with exit 2.
    Result customEv = runEp({ "--evidence-match", "custommarker", "--evidence-chars", "28" });
    CHECK(customEv.code == 0);
    bool sawCustom = false;
    for (std::string_view line : splitLines(customEv.out)) {
        auto parsed = parseJson(line);
        if (parsed && parsed->get("host")->strVal == "copilot" && parsed->get("kind")->strVal == "fail") {
            std::string ev = parsed->get("evidence")->strVal;
            sawCustom = ev.starts_with("customMarker: bad flag") && ev.size() <= 28;
        }
    }
    CHECK(sawCustom);
    Result orphanEv = runForge({ "retro", "--evidence-chars", "220" });
    CHECK(orphanEv.code == 2 && orphanEv.err == "forge retro: --evidence-match and --evidence-chars need --episodes\n");

    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
}

// --- forge similar: compile database, IR command line, canonical tokens (similar design, "Input",
// "Canonical form"). ---

void compileCommandsAreReadFromTheArgumentsForm()
{
    auto commands = parseCompileCommands(
        R"([{"directory": "/b", "file": "a.cpp", "arguments": ["clang++", "-c", "a.cpp"]},)"
        R"( {"directory": "C:/b", "file": "d.cpp", "arguments": ["cl.exe", "/c", "d.cpp"], "output": "d.obj"}])");
    CHECK(commands.has_value());
    if (!commands)
        return;
    CHECK(commands->size() == 2);
    if (commands->size() != 2)
        return;
    CHECK((*commands)[0].directory == "/b");
    CHECK((*commands)[0].file == "a.cpp");
    CHECK((*commands)[0].arguments == std::vector<std::string>({ "clang++", "-c", "a.cpp" }));
    CHECK((*commands)[1].directory == "C:/b");
    CHECK((*commands)[1].arguments == std::vector<std::string>({ "cl.exe", "/c", "d.cpp" }));
}

void compileCommandsRejectWhatTheyCannotRead()
{
    auto shellForm = parseCompileCommands(
        R"([{"directory": "/b", "file": "a.cpp", "command": "clang++ -std=c++23 \"-DFOO=a b\" -c a.cpp"}])");
    CHECK(shellForm.has_value());
    if (shellForm && shellForm->size() == 1)
        CHECK((*shellForm)[0].arguments == std::vector<std::string>({ "clang++", "-std=c++23", "-DFOO=a b", "-c", "a.cpp" }));
    auto emptyCmd = parseCompileCommands(R"([{"directory": "/b", "file": "a.cpp", "command": "   "}])");
    CHECK(!emptyCmd.has_value());
    if (!emptyCmd) {
        CHECK(emptyCmd.error().find("\"command\"") != std::string::npos);
        CHECK(emptyCmd.error().find("a.cpp") != std::string::npos);
    }
    auto noCmdOrArgs = parseCompileCommands(R"([{"directory": "/b", "file": "a.cpp"}])");
    CHECK(!noCmdOrArgs.has_value());
    auto noFile = parseCompileCommands(R"([{"directory": "/b", "arguments": ["clang++"]}])");
    CHECK(!noFile.has_value());
    if (!noFile)
        CHECK(noFile.error().find("\"file\"") != std::string::npos);
    auto notArray = parseCompileCommands(R"({"directory": "/b"})");
    CHECK(!notArray.has_value());
    if (!notArray)
        CHECK(notArray.error().find("array") != std::string::npos);
    auto notJson = parseCompileCommands("[{");
    CHECK(!notJson.has_value());
    if (!notJson)
        CHECK(notJson.error().find("JSON") != std::string::npos);
}

using Strings = std::vector<std::string>;

void irArgumentsForAClStyleCompiler()
{
    CompileCommand command{ "C:/b", "a.cpp", { "C:/x/CL.EXE", "/nologo", "/DFORGE_TESTS", "/Fobuild/x.obj", "/Febuild/y.exe", "/c", "a.cpp" } };
    Strings expected = { "/nologo", "/DFORGE_TESTS", "a.cpp", "/O2", "/clang:-fno-vectorize", "/clang:-fno-slp-vectorize", "/clang:-fno-unroll-loops", "/clang:-S", "/clang:-emit-llvm",
                         "/clang:-gline-tables-only", "/clang:-MD", "/clang:-MFdep.d", "/Foir.ll" };
    CHECK(irArguments(command, true, "ir.ll", "dep.d") == expected);
    expected.insert(expected.end() - 1, "/clang:-fno-inline");
    CHECK(irArguments(command, false, "ir.ll", "dep.d") == expected);
}

void irArgumentsForAGccStyleCompiler()
{
    CompileCommand command{ "/b", "a.cpp", { "/usr/bin/clang++", "-std=c++23", "-DX", "-c", "-o", "a.o", "-ob.o", "a.cpp" } };
    Strings expected = { "-std=c++23", "-DX", "a.cpp", "-O2", "-fno-vectorize", "-fno-slp-vectorize", "-fno-unroll-loops", "-S", "-emit-llvm", "-gline-tables-only", "-MD", "-MF", "dep.d", "-o", "ir.ll" };
    CHECK(irArguments(command, true, "ir.ll", "dep.d") == expected);
    expected.insert(expected.end() - 2, "-fno-inline");
    CHECK(irArguments(command, false, "ir.ll", "dep.d") == expected);
}

void irArgumentsDecideTheStyleFromTheCompilerName()
{
    for (const char* compiler : { "C:/x/CL.EXE", "clang-cl.exe", "C:\\LLVM\\bin\\clang-cl", "cl" })
        CHECK(irArguments(CompileCommand{ "", "a.cpp", { compiler, "a.cpp" } }, true, "ir.ll", "dep.d").back() == "/Foir.ll");
    for (const char* compiler : { "/usr/bin/clang++", "g++", "clang" })
        CHECK(irArguments(CompileCommand{ "", "a.cpp", { compiler, "a.cpp" } }, true, "ir.ll", "dep.d").back() == "ir.ll");
}

// Metadata every hand-written unit below shares. !1 is the unit itself, !2 a header, !3 a file of
// the same name in another directory; !10 and !11 are the unit's own functions, !12 and !13
// functions of the header and of the other directory, !14 a header function that gets inlined, !15
// an own function that gets inlined, !16 a lexical block of !10. The locations !30..!33 inline !14
// into !10 at lines 7 and 9, and !40/!41 inline !15 into !10 at line 7.
const char* const irMetadata = R"IR(
!1 = !DIFile(filename: "unit.cpp", directory: "C:\\proj")
!2 = !DIFile(filename: "lib.h", directory: "C:\\proj")
!3 = !DIFile(filename: "unit.cpp", directory: "C:\\other")
!10 = distinct !DISubprogram(name: "f", scope: !1, file: !1, line: 3)
!11 = distinct !DISubprogram(name: "g", scope: !1, file: !1, line: 13)
!12 = distinct !DISubprogram(name: "inHeader", scope: !2, file: !2, line: 5)
!13 = distinct !DISubprogram(name: "elsewhere", scope: !3, file: !3, line: 5)
!14 = distinct !DISubprogram(name: "find", scope: !2, file: !2, line: 100)
!15 = distinct !DISubprogram(name: "helper", scope: !1, file: !1, line: 2)
!16 = distinct !DILexicalBlock(scope: !10, file: !1, line: 3)
!20 = !DILocation(line: 4, scope: !10)
!21 = !DILocation(line: 5, scope: !10)
!22 = !DILocation(line: 14, scope: !11)
!23 = !DILocation(line: 15, scope: !11)
!24 = !DILocation(line: 6, scope: !12)
!25 = !DILocation(line: 6, scope: !13)
!26 = !DILocation(line: 6, scope: !16)
!30 = !DILocation(line: 7, scope: !10)
!31 = !DILocation(line: 100, scope: !14, inlinedAt: !30)
!32 = !DILocation(line: 9, scope: !10)
!33 = !DILocation(line: 101, scope: !14, inlinedAt: !32)
!40 = !DILocation(line: 3, scope: !15, inlinedAt: !30)
!41 = !DILocation(line: 4, scope: !15, inlinedAt: !30)
)IR";

// The unit's functions in canonical form; the unit is C:/proj/unit.cpp and body is the IR before
// irMetadata.
std::vector<IrFunction> readUnit(std::string_view body)
{
    auto functions = readIrFunctions(std::string(body) + irMetadata, "C:/proj/unit.cpp");
    CHECK(functions.has_value());
    if (!functions) {
        std::fprintf(stderr, "readIrFunctions: %s\n", functions.error().c_str());
        return {};
    }
    return std::move(*functions);
}

std::vector<std::string> tokenTexts(const IrFunction& function)
{
    std::vector<std::string> texts;
    for (const IrToken& token : function.tokens)
        texts.push_back(token.text);
    return texts;
}

std::vector<int> tokenLines(const IrFunction& function)
{
    std::vector<int> lines;
    for (const IrToken& token : function.tokens)
        lines.push_back(token.line);
    return lines;
}

// f and g are one computation: g lays its blocks out in the other order, numbers its values
// otherwise and compares against another constant. h and k are the same for a switch.
void blockOrderValueNumbersAndConstantsDoNotChangeTokens()
{
    auto functions = readUnit(R"IR(
define i32 @f(i32 %0) !dbg !10 {
  %2 = icmp slt i32 %0, 5, !dbg !20
  br i1 %2, label %3, label %4, !dbg !20

3:                                                ; preds = %1
  %5 = mul i32 %0, 3, !dbg !20
  ret i32 %5, !dbg !20

4:                                                ; preds = %1
  ret i32 0, !dbg !20
}

define i32 @g(i32 %0) !dbg !11 {
  %7 = icmp slt i32 %0, 700, !dbg !22
  br i1 %7, label %9, label %12, !dbg !22

12:                                               ; preds = %1
  ret i32 0, !dbg !22

9:                                                ; preds = %1
  %10 = mul i32 %0, 31, !dbg !22
  ret i32 %10, !dbg !22
}

define i32 @h(i32 %0) !dbg !10 {
  switch i32 %0, label %3 [
    i32 1, label %2
    i32 2, label %4
  ], !dbg !20

2:
  %5 = mul i32 %0, 3, !dbg !20
  ret i32 %5, !dbg !20

3:
  ret i32 0, !dbg !20

4:
  %6 = add i32 %0, 1, !dbg !20
  ret i32 %6, !dbg !20
}

define i32 @k(i32 %0) !dbg !10 {
  switch i32 %0, label %9 [
    i32 1, label %11
    i32 2, label %13
  ], !dbg !20

13:
  %6 = add i32 %0, 1, !dbg !20
  ret i32 %6, !dbg !20

9:
  ret i32 0, !dbg !20

11:
  %5 = mul i32 %0, 3, !dbg !20
  ret i32 %5, !dbg !20
}
)IR");
    CHECK(functions.size() == 4);
    if (functions.size() != 4)
        return;
    CHECK(functions[0].name == "f");
    CHECK(tokenTexts(functions[0]) == Strings({ "%v = icmp slt i32 %v, N", "br i1 %v, label %v, label %v", "%v = mul i32 %v, N", "ret i32 %v", "ret i32 N" }));
    CHECK(tokenTexts(functions[0]) == tokenTexts(functions[1]));
    CHECK(tokenTexts(functions[2]) == tokenTexts(functions[3]));
    CHECK(tokenTexts(functions[2]).size() == 6);
}

void aReversedComparisonIsADifferentToken()
{
    auto functions = readUnit(R"IR(
define i1 @f(i32 %0) !dbg !10 {
  %2 = icmp slt i32 %0, 5, !dbg !20
  ret i1 %2, !dbg !20
}

define i1 @g(i32 %0) !dbg !11 {
  %2 = icmp sgt i32 %0, 5, !dbg !22
  ret i1 %2, !dbg !22
}
)IR");
    CHECK(functions.size() == 2);
    if (functions.size() == 2)
        CHECK(tokenTexts(functions[0]) != tokenTexts(functions[1]));
}

void lifetimeMarkersAreNotTokens()
{
    auto functions = readUnit(R"IR(
define void @f(ptr %0) !dbg !10 {
  call void @llvm.lifetime.start.p0(i64 8, ptr %0), !dbg !20
  %2 = load i32, ptr %0, align 4, !dbg !20
  invoke void @llvm.lifetime.end.p0(i64 8, ptr %0) to label %3 unwind label %4, !dbg !20

3:
  ret void, !dbg !20

4:
  ret void
}
)IR");
    CHECK(functions.size() == 1);
    if (functions.size() == 1)
        CHECK(tokenTexts(functions[0]) == Strings({ "%v = load i32, ptr %v, align N", "ret void" }));
}

// Code reached only by unwinding (the destructors a cleanup pad runs) is the compiler's, not the
// unit's computation: the walk does not follow unwind edges, and what it does not reach is not
// read.
void codeReachedOnlyByUnwindingIsNotRead()
{
    auto functions = readUnit(R"IR(
define void @f(ptr %0) !dbg !10 {
  invoke void @g(ptr %0) to label %2 unwind label %3, !dbg !20

2:
  %4 = load i32, ptr %0, align 4, !dbg !20
  ret void, !dbg !20

3:
  %5 = cleanuppad within none [], !dbg !20
  call void @h(ptr %0) [ "funclet"(token %5) ], !dbg !20
  cleanupret from %5 unwind to caller, !dbg !20
}
)IR");
    CHECK(functions.size() == 1);
    if (functions.size() == 1)
        CHECK(tokenTexts(functions[0]) == Strings({ "call g", "%v = load i32, ptr %v, align N", "ret void" }));
}

void aDirectCallKeepsItsLinkageNameAndAnIndirectOneDoesNot()
{
    auto functions = readUnit(R"IR(
define void @f(ptr %0) !dbg !10 {
  %2 = tail call i64 @"?trim@@YA_KXZ"(ptr noundef %0, i64 3), !dbg !20
  call void %0(ptr @global), !dbg !20
  %3 = invoke noundef i32 @_ZN3foo3barEv(ptr %0) to label %4 unwind label %5, !dbg !20

4:
  ret void, !dbg !20

5:
  ret void
}
)IR");
    CHECK(functions.size() == 1);
    if (functions.size() == 1)
        CHECK(tokenTexts(functions[0]) == Strings({ "call ?trim@@YA_KXZ", "call indirect", "call _ZN3foo3barEv", "ret void" }));
}

void onlyTheUnitsOwnFunctionsAreRead()
{
    auto functions = readUnit(R"IR(
define void @inHeader() !dbg !12 {
  ret void, !dbg !24
}

define void @elsewhere() !dbg !13 {
  ret void, !dbg !25
}

define void @noDebugInfo() {
  ret void
}

define void @f() !dbg !10 {
  ret void, !dbg !26
}
)IR");
    CHECK(functions.size() == 1);
    if (functions.size() == 1)
        CHECK(functions[0].name == "f");
}

void aWindowsPathMatchesWhateverItsCaseAndSeparators()
{
    std::string ir = std::string("define void @f() !dbg !10 {\n  ret void\n}\n") + irMetadata;
    auto slashes = readIrFunctions(ir, "C:\\proj\\unit.cpp");
    CHECK(slashes.has_value() && slashes->size() == 1);
#ifdef _WIN32
    auto lowered = readIrFunctions(ir, "c:/PROJ/Unit.cpp");
    CHECK(lowered.has_value() && lowered->size() == 1);
#endif
}

// Inlining (design "Canonical form" rule 5): f calls find (a header's) at lines 7 and 9 and inlines
// helper (this file's) at line 7.
void foreignInlinedCodeIsOneTokenPerCallSiteAndOwnInlinedCodeStaysExpanded()
{
    auto functions = readUnit(R"IR(
define i32 @f(ptr %0) !dbg !10 {
  %2 = load i32, ptr %0, align 4, !dbg !30
  %3 = add i32 %2, 1, !dbg !31
  %4 = mul i32 %3, 3, !dbg !31
  %5 = add i32 %4, 1, !dbg !33
  %6 = sub i32 %5, 2, !dbg !32
  %7 = xor i32 %6, %2, !dbg !40
  %8 = shl i32 %7, 1, !dbg !41
  ret i32 %8, !dbg !32
}
)IR");
    CHECK(functions.size() == 1);
    if (functions.size() != 1)
        return;
    CHECK(tokenTexts(functions[0]) ==
          Strings({ "%v = load i32, ptr %v, align N", "inl find", "inl find", "%v = sub i32 %v, N", "%v = xor i32 %v, %v", "%v = shl i32 %v, N", "ret i32 %v" }));
    CHECK(tokenLines(functions[0]) == std::vector<int>({ 7, 7, 9, 9, 3, 4, 9 }));
}

void malformedIrIsANamedError()
{
    auto expectError = [](std::string_view ir, std::string_view unitPath, std::string_view needle) {
        auto functions = readIrFunctions(ir, unitPath);
        CHECK(!functions.has_value());
        if (!functions)
            CHECK(functions.error().find(needle) != std::string::npos);
        else
            std::fprintf(stderr, "no error for %.*s\n", static_cast<int>(needle.size()), needle.data());
    };
    std::string unterminated = std::string("define void @f() !dbg !10 {\n  ret void, !dbg !20\n") + irMetadata;
    expectError(unterminated, "C:/proj/unit.cpp", "unterminated");
    std::string badInstruction = std::string("define void @f() !dbg !10 {\n  ret void, !dbg !99\n}\n") + irMetadata;
    expectError(badInstruction, "C:/proj/unit.cpp", "!99");
    std::string badFunction = std::string("define void @f() !dbg !98 {\n  ret void\n}\n") + irMetadata;
    expectError(badFunction, "C:/proj/unit.cpp", "!98");
    std::string notAFunction = std::string("define void @f() !dbg !20 {\n  ret void\n}\n") + irMetadata;
    expectError(notAFunction, "C:/proj/unit.cpp", "DISubprogram");
    std::string fine = std::string("define void @f() !dbg !10 {\n  ret void\n}\n") + irMetadata;
    expectError(fine, "C:/proj/nowhere.cpp", "nowhere.cpp");
}

// The same function with every identifier renamed compiles to the same tokens; another algorithm
// does not (design "Canonical form"), through the real pinned clang and its cache.
void aRenamedFunctionHasTheSameTokensAndTheCacheFollowsItsFiles()
{
    std::string dir = makeTempDir();
    auto write = [&](const std::string& name, std::string_view text) {
        std::ofstream(dir + name, std::ios::binary) << text;
    };
    write("helper.h", "#define LIMIT 10\n");
    write("a.cpp", R"(#include "helper.h"
int scan(const int* items, int count)
{
    int total = 0;
    for (int index = 0; index < count; ++index) {
        if (items[index] > LIMIT)
            total += items[index] * 3;
        else
            total -= 1;
    }
    return total;
}

int walk(const int* values, int size)
{
    int sum = 0;
    for (int position = 0; position < size; ++position) {
        if (values[position] > LIMIT)
            sum += values[position] * 3;
        else
            sum -= 1;
    }
    return sum;
}

int hashAll(const int* items, int count)
{
    int state = 1;
    for (int index = 0; index < count; ++index)
        state = state * 31 + items[index];
    return state;
}
)");
    write("bad.cpp", "int broken( { return 0; }\n");
#ifdef _WIN32
    Strings flags = { "clang-cl.exe", "/nologo", "/clang:-std=c++23", "/O2", "/MT", "/EHsc", "/Z7", "/c" };
#else
    Strings flags = { "clang++", "-std=c++23", "-O2", "-c" };
#endif
    auto commandFor = [&](const std::string& file) {
        CompileCommand command{ dir, file, flags };
        command.arguments.push_back(file);
        return command;
    };
    CompileCommand command = commandFor("a.cpp");
    auto clang = findPinnedClang(command);
    CHECK(clang.has_value());
    if (!clang) {
        std::fprintf(stderr, "findPinnedClang: %s\n", clang.error().c_str());
        return;
    }
    auto first = compileUnitIr(*clang, command, true, dir);
    CHECK(first.has_value());
    if (!first) {
        std::fprintf(stderr, "compileUnitIr: %s\n", first.error().c_str());
        return;
    }
    CHECK(!first->fromCache);
    auto functions = readIrFunctions(first->ir, dir + "a.cpp");
    CHECK(functions.has_value());
    if (!functions) {
        std::fprintf(stderr, "readIrFunctions: %s\n", functions.error().c_str());
        return;
    }
    const IrFunction* scan = nullptr;
    const IrFunction* walk = nullptr;
    const IrFunction* hashAll = nullptr;
    for (const IrFunction& function : *functions) {
        if (function.name.find("scan") != std::string::npos)
            scan = &function;
        else if (function.name.find("walk") != std::string::npos)
            walk = &function;
        else if (function.name.find("hashAll") != std::string::npos)
            hashAll = &function;
    }
    CHECK(functions->size() == 3);
    CHECK(scan && walk && hashAll);
    if (scan && walk && hashAll) {
        CHECK(!scan->tokens.empty());
        CHECK(tokenTexts(*scan) == tokenTexts(*walk));
        CHECK(tokenTexts(*scan) != tokenTexts(*hashAll));
    }

    auto second = compileUnitIr(*clang, command, true, dir);
    CHECK(second.has_value() && second->fromCache);
    CHECK(second.has_value() && second->ir == first->ir);
    write("helper.h", "#define LIMIT 11\n");
    auto third = compileUnitIr(*clang, command, true, dir);
    CHECK(third.has_value() && !third->fromCache);
    auto fourth = compileUnitIr(*clang, command, true, dir);
    CHECK(fourth.has_value() && fourth->fromCache);
    auto notInlined = compileUnitIr(*clang, command, false, dir);
    CHECK(notInlined.has_value() && !notInlined->fromCache);

    auto bad = compileUnitIr(*clang, commandFor("bad.cpp"), true, dir);
    CHECK(!bad.has_value());
    if (!bad)
        CHECK(bad.error().find("error") != std::string::npos && bad.error().find("bad.cpp") != std::string::npos);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// A header that appears in an earlier include directory and shadows the one the unit read is a miss
// (keys design, "The cache": similar's key gains the include-directory listing). No file the
// previous compile read changed, so only the listing can tell.
void aHeaderThatShadowsAnIncludedOneIsACacheMissForSimilar()
{
    std::string dir = makeTempDir();
    std::filesystem::create_directories(dir + "first");
    std::filesystem::create_directories(dir + "second");
    std::ofstream(dir + "second/mode.h", std::ios::binary) << "#define LIMIT 10\n";
    std::ofstream(dir + "a.cpp", std::ios::binary) << "#include <mode.h>\nint limit() { return LIMIT; }\n";
#ifdef _WIN32
    Strings flags = { "clang-cl.exe", "/nologo", "/clang:-std=c++23", "/I" + dir + "first", "/I" + dir + "second", "/c" };
#else
    Strings flags = { "clang++", "-std=c++23", "-I" + dir + "first", "-I" + dir + "second", "-c" };
#endif
    CompileCommand command{ dir, "a.cpp", flags };
    command.arguments.push_back("a.cpp");
    auto clang = findPinnedClang(command);
    CHECK(clang.has_value());
    if (!clang)
        return;
    auto first = compileUnitIr(*clang, command, true, dir);
    CHECK(first.has_value() && !first->fromCache);
    auto second = compileUnitIr(*clang, command, true, dir);
    CHECK(second.has_value() && second->fromCache);
    std::ofstream(dir + "first/mode.h", std::ios::binary) << "#define LIMIT 11\n";
    auto shadowed = compileUnitIr(*clang, command, true, dir);
    CHECK(shadowed.has_value() && !shadowed->fromCache);
    CHECK(shadowed.has_value() && first.has_value() && shadowed->ir != first->ir);
    // A quoted include is looked up beside the including file first: a header placed there shadows
    // one found through an include directory although no listed directory changed.
    std::filesystem::create_directories(dir + "sub");
    std::ofstream(dir + "sub/use.h", std::ios::binary) << "#include \"mode.h\"\n";
    std::ofstream(dir + "b.cpp", std::ios::binary) << "#include \"sub/use.h\"\nint limit() { return LIMIT; }\n";
    command.file = "b.cpp";
    command.arguments.back() = "b.cpp";
    auto quoted = compileUnitIr(*clang, command, true, dir);
    CHECK(quoted.has_value() && !quoted->fromCache);
    std::ofstream(dir + "sub/mode.h", std::ios::binary) << "#define LIMIT 12\n";
    auto beside = compileUnitIr(*clang, command, true, dir);
    CHECK(beside.has_value() && !beside->fromCache);
    CHECK(beside.has_value() && quoted.has_value() && beside->ir != quoted->ir);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// --- forge similar: matching, groups and the command (similar design, "Matching", "Commands"). ---

// The left-maximal repeats of at least minLength tokens, found by looking at every substring: the
// reference leftMaximalRepeats must equal. The start and the end of the sequence count as a token
// no element equals.
std::vector<TokenRepeat> bruteForceRepeats(const std::vector<int>& sequence, std::size_t minLength)
{
    constexpr int outside = std::numeric_limits<int>::min();
    std::vector<TokenRepeat> found;
    for (std::size_t length = minLength; length < sequence.size(); ++length) {
        std::map<std::vector<int>, std::vector<std::size_t>> occurrences;
        for (std::size_t at = 0; at + length <= sequence.size(); ++at)
            occurrences[std::vector<int>(sequence.begin() + static_cast<std::ptrdiff_t>(at),
                                         sequence.begin() + static_cast<std::ptrdiff_t>(at + length))]
                .push_back(at);
        for (const auto& [text, positions] : occurrences) {
            if (positions.size() < 2)
                continue;
            std::set<int> before, after;
            for (std::size_t at : positions) {
                before.insert(at == 0 ? outside : sequence[at - 1]);
                after.insert(at + length == sequence.size() ? outside : sequence[at + length]);
            }
            if (before.size() >= 2 && after.size() >= 2)
                found.push_back(TokenRepeat{ length, positions });
        }
    }
    std::sort(found.begin(), found.end(), [](const TokenRepeat& a, const TokenRepeat& b) {
        return std::tie(a.length, a.positions) < std::tie(b.length, b.positions);
    });
    return found;
}

bool sameRepeats(const std::vector<TokenRepeat>& a, const std::vector<TokenRepeat>& b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].length != b[i].length || a[i].positions != b[i].positions)
            return false;
    return true;
}

// A fixed sequence first, so a failure of the random ones has a readable cousin: "1 2 3 4" twice is
// a repeat only where the tokens before it differ.
void repeatsOfAKnownSequenceAreTheLeftMaximalOnes()
{
    CHECK(sameRepeats(leftMaximalRepeats(std::vector<int>{ 1, 2, 3, 4, 9, 1, 2, 3, 4, 8 }, 4),
                      { TokenRepeat{ 4, { 0, 5 } } }));
    // The same four tokens, each time after a 7: the repeat is the five tokens, not the four.
    CHECK(sameRepeats(leftMaximalRepeats(std::vector<int>{ 7, 1, 2, 3, 4, 9, 7, 1, 2, 3, 4, 8 }, 4),
                      { TokenRepeat{ 5, { 0, 6 } } }));
    CHECK(leftMaximalRepeats(std::vector<int>{ 1, 2, 3, 9, 1, 2, 3, 8 }, 4).empty());
    CHECK(leftMaximalRepeats(std::vector<int>{}, 4).empty());
    CHECK(leftMaximalRepeats(std::vector<int>{ 5 }, 1).empty());
}

void repeatsMatchABruteForceReferenceOnRandomSequences()
{
    std::size_t compared = 0;
    for (unsigned seed = 1; seed <= 8; ++seed) {
        std::mt19937 random(seed);
        for (int round = 0; round < 40; ++round) {
            // A small alphabet makes repeats common; a negative value, unique to its place, plays
            // the separator between functions.
            int alphabet = 2 + static_cast<int>(random() % 3);
            std::size_t length = 8 + random() % 53;
            std::vector<int> sequence;
            int gaps = 0;
            for (std::size_t i = 0; i < length; ++i)
                sequence.push_back(random() % 8 == 0 ? -(++gaps) : static_cast<int>(random() % static_cast<unsigned>(alphabet)));
            for (std::size_t minLength : { std::size_t(2), similarMinTokens }) {
                auto expected = bruteForceRepeats(sequence, minLength);
                CHECK(sameRepeats(leftMaximalRepeats(sequence, minLength), expected));
                compared += expected.size();
            }
        }
    }
    // The comparison saw repeats: a reference with nothing to find would pass anything.
    CHECK(compared > 500);
}

// One function of tokens given as words, one per token, on consecutive lines from firstLine, or on
// the given lines.
IrFunction makeFunction(std::string_view words, std::vector<int> lines)
{
    IrFunction function{ "f", {} };
    std::size_t index = 0;
    for (std::size_t start = 0; start < words.size();) {
        std::size_t end = words.find(' ', start);
        if (end == std::string_view::npos)
            end = words.size();
        function.tokens.push_back(IrToken{ std::string(words.substr(start, end - start)), lines.at(index++) });
        start = end + 1;
    }
    return function;
}

IrFunction makeFunction(std::string_view words, int firstLine)
{
    std::vector<int> lines;
    for (std::size_t i = 0; i <= words.size(); ++i)
        lines.push_back(firstLine + static_cast<int>(i));
    return makeFunction(words, lines);
}

SimilarUnit makeUnit(std::string file, std::vector<IrFunction> functions)
{
    return SimilarUnit{ std::move(file), std::move(functions) };
}

// A token weighs -log2 of its share of its pass's tokens (design "Matching"), and a group's bits
// are the sum over its tokens.
void aGroupsBitsAreTheInformationOfItsTokens()
{
    // 12 tokens; A to D occur twice each, the other four once.
    std::vector<SimilarUnit> units = { makeUnit("a.cpp", { makeFunction("A B C D", 1) }),
                                       makeUnit("b.cpp", { makeFunction("A B C D", 11), makeFunction("u v w x", 21) }) };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 1);
    if (groups.size() != 1)
        return;
    CHECK(groups[0].tokens == 4);
    CHECK(std::fabs(groups[0].bits - 4 * -std::log2(2.0 / 12.0)) < 1e-9);
}

// A token that appears once outweighs one that appears often: of two groups of four tokens, the one
// whose tokens are rarer has more bits and comes first.
void aRareTokenOutweighsACommonOne()
{
    std::vector<SimilarUnit> units = {
        makeUnit("a.cpp", { makeFunction("p q r s", 1) }),
        makeUnit("b.cpp", { makeFunction("p q r s", 11) }),
        makeUnit("c.cpp", { makeFunction("m n o t", 21) }),
        makeUnit("d.cpp", { makeFunction("m n o t", 31) }),
        // m six more times, each time between two tokens that occur once.
        makeUnit("e.cpp", { makeFunction("m e1 m e2 m e3 m e4 m e5 m e6 m", 41) }),
    };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 2);
    if (groups.size() != 2)
        return;
    CHECK(groups[0].occurrences[0].file == "a.cpp");
    CHECK(groups[0].bits > groups[1].bits);
}

void aOneLineLoweringDoesNotOutrankDistributedEvidence()
{
    std::vector<SimilarUnit> units = {
        makeUnit("expressionA.cpp", { makeFunction("a b c d e f", { 1, 1, 1, 1, 1, 1 }) }),
        makeUnit("expressionB.cpp", { makeFunction("a b c d e f", { 11, 11, 11, 11, 11, 11 }) }),
        makeUnit("blockA.cpp", { makeFunction("p q r s", 21) }),
        makeUnit("blockB.cpp", { makeFunction("p q r s", 31) }),
    };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 2);
    if (groups.size() == 2) {
        CHECK(groups[0].occurrences[0].file == "blockA.cpp");
        CHECK(groups[1].occurrences[0].file == "expressionA.cpp" && groups[1].bits > 0);
    }
}

// A token with no source line (a phi, an alloca, a library call whose location the optimiser
// dropped) says nothing about which source is repeated, so it adds no bits; a group's bits are the
// least any of its occurrences carries. 8 tokens, each twice: each weighs -log2(2/8) = 2 bits, and
// the second occurrence has a line only on its first token.
void tokensWithoutALineAddNoBits()
{
    std::vector<SimilarUnit> units = { makeUnit("a.cpp", { makeFunction("A B C D", { 1, 2, 3, 4 }) }),
                                       makeUnit("b.cpp", { makeFunction("A B C D", { 11, 0, 0, 0 }) }) };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 1);
    if (groups.size() == 1)
        CHECK(std::fabs(groups[0].bits - 2.0) < 1e-9);
}

// Two occurrences in one file whose line sets share a line are one place compiled twice (a template
// instantiated twice, an own-file function inlined at two call sites), so they are one occurrence:
// sharing line 3, the pair is no group; on disjoint lines of the same file it is one.
void occurrencesSharingALineAreOnePlace()
{
    std::vector<SimilarUnit> sharing = { makeUnit("a.cpp", { makeFunction("A B C D", { 1, 2, 3, 4 }),
                                                             makeFunction("A B C D", { 3, 5, 6, 7 }) }) };
    CHECK(findSimilarGroups(sharing, sharing).empty());
    // The third shares line 10 with the first and line 6 with the second, so all three are one.
    std::vector<SimilarUnit> bridged = { makeUnit("a.cpp", { makeFunction("A B C D", { 1, 2, 3, 10 }), makeFunction("A B C D", { 5, 6, 7, 8 }),
                                                             makeFunction("A B C D", { 6, 10, 11, 12 }) }) };
    CHECK(findSimilarGroups(bridged, bridged).empty());
    std::vector<SimilarUnit> apart = { makeUnit("a.cpp", { makeFunction("A B C D", { 1, 2, 3, 4 }),
                                                           makeFunction("A B C D", { 11, 12, 13, 14 }) }) };
    auto groups = findSimilarGroups(apart, apart);
    CHECK(groups.size() == 1);
    if (groups.size() == 1)
        CHECK(groups[0].occurrences.size() == 2);
}

// A repeat never crosses the gap between two functions (design "Matching": a sentinel unique to
// each gap): the end of one function and the start of the next equal a third function's six tokens,
// but only three tokens of them are on each side.
void aRepeatDoesNotCrossFromOneFunctionToTheNext()
{
    std::vector<SimilarUnit> units = {
        makeUnit("a.cpp", { makeFunction("p q r s t a b c", 1), makeFunction("d e f u v w x y", 11) }),
        makeUnit("b.cpp", { makeFunction("a b c d e f g", 21) }),
    };
    CHECK(findSimilarGroups(units, units).empty());
}

// K = 4 tokens is a group, 3 is not; a repeat that extends left is one group, not one per suffix.
void aGroupNeedsAtLeastFourTokensAndIsReportedOnce()
{
    std::vector<SimilarUnit> four = { makeUnit("a.cpp", { makeFunction("w x y z", 1) }),
                                      makeUnit("b.cpp", { makeFunction("w x y z", 11) }) };
    auto groups = findSimilarGroups(four, four);
    CHECK(groups.size() == 1);
    if (groups.size() == 1)
        CHECK(groups[0].tokens == 4);
    std::vector<SimilarUnit> three = { makeUnit("a.cpp", { makeFunction("w x y", 1) }),
                                       makeUnit("b.cpp", { makeFunction("w x y", 11) }) };
    CHECK(findSimilarGroups(three, three).empty());

    // Seven tokens in two functions: the one repeat, not its six shorter suffixes of at least four.
    std::vector<SimilarUnit> seven = { makeUnit("a.cpp", { makeFunction("a b c d e f g", 1) }),
                                       makeUnit("b.cpp", { makeFunction("a b c d e f g", 11) }) };
    groups = findSimilarGroups(seven, seven);
    CHECK(groups.size() == 1);
    if (groups.size() != 1)
        return;
    CHECK(groups[0].tokens == 7);
    CHECK(groups[0].occurrences.size() == 2);
    if (groups[0].occurrences.size() == 2) {
        CHECK(groups[0].occurrences[0].file == "a.cpp" && groups[0].occurrences[0].first == 1 && groups[0].occurrences[0].last == 7);
        CHECK(groups[0].occurrences[1].file == "b.cpp" && groups[0].occurrences[1].first == 11 && groups[0].occurrences[1].last == 17);
    }
}

// Two places that carry the same file and the same lines are one occurrence (a template or an
// inlined function instantiated twice), so they are no group by themselves.
void occurrencesWithTheSameFileAndLinesAreOne()
{
    std::vector<SimilarUnit> same = { makeUnit("a.cpp", { makeFunction("k l m n", 10), makeFunction("k l m n", 10) }) };
    CHECK(findSimilarGroups(same, same).empty());

    std::vector<SimilarUnit> third = { makeUnit("a.cpp", { makeFunction("k l m n", 10), makeFunction("k l m n", 10) }),
                                       makeUnit("b.cpp", { makeFunction("k l m n", 20) }) };
    auto groups = findSimilarGroups(third, third);
    CHECK(groups.size() == 1);
    if (groups.size() == 1)
        CHECK(groups[0].occurrences.size() == 2);
}

// An occurrence is the non-zero lines of its tokens; one with none is dropped.
void anOccurrenceIsTheNonZeroLinesOfItsTokens()
{
    std::vector<SimilarUnit> none = { makeUnit("a.cpp", { makeFunction("a b c d", { 0, 0, 0, 0 }) }),
                                      makeUnit("b.cpp", { makeFunction("a b c d", { 0, 0, 0, 0 }) }) };
    CHECK(findSimilarGroups(none, none).empty());

    std::vector<SimilarUnit> some = { makeUnit("a.cpp", { makeFunction("a b c d", { 0, 6, 5, 0 }) }),
                                      makeUnit("b.cpp", { makeFunction("a b c d", { 0, 15, 16, 0 }) }) };
    auto groups = findSimilarGroups(some, some);
    CHECK(groups.size() == 1);
    if (groups.size() != 1 || groups[0].occurrences.size() != 2)
        return;
    CHECK(groups[0].occurrences[0].first == 5 && groups[0].occurrences[0].last == 6);
    CHECK(groups[0].occurrences[0].lines == std::vector<int>({ 5, 6 }));
    CHECK(groups[0].occurrences[1].first == 15 && groups[0].occurrences[1].last == 16);

    // One occurrence with no lines leaves one with lines: not a group.
    std::vector<SimilarUnit> one = { makeUnit("a.cpp", { makeFunction("a b c d", { 0, 0, 0, 0 }) }),
                                     makeUnit("b.cpp", { makeFunction("a b c d", { 0, 15, 16, 0 }) }) };
    CHECK(findSimilarGroups(one, one).empty());
}

// The same region found by both passes is one group; with different bits in the two corpora the
// higher is kept, whichever pass has it.
void aRegionFoundByBothPassesIsOneGroupWithTheHigherBits()
{
    std::vector<SimilarUnit> small = { makeUnit("a.cpp", { makeFunction("p q r s", 1) }),
                                       makeUnit("b.cpp", { makeFunction("p q r s", 11) }) };
    auto once = findSimilarGroups(small, small);
    CHECK(once.size() == 1);

    // Eight more tokens in the corpus make each of the four rarer: 16 tokens, not 8.
    std::vector<SimilarUnit> large = small;
    large.push_back(makeUnit("c.cpp", { makeFunction("f1 f2 f3 f4 f5 f6 f7 f8", 21) }));
    for (auto groupsOf : { findSimilarGroups(small, large), findSimilarGroups(large, small) }) {
        CHECK(groupsOf.size() == 1);
        if (groupsOf.size() == 1)
            CHECK(std::fabs(groupsOf[0].bits - 4 * -std::log2(2.0 / 16.0)) < 1e-9);
    }
}

SimilarOccurrence occurrenceAt(std::string file, std::vector<int> lines)
{
    int first = lines.front();
    int last = lines.back();
    return SimilarOccurrence{ std::move(file), first, last, std::move(lines) };
}

// A query range is covered by the occurrences with one of their lines in it, not by those whose
// first to last span reaches it (design "Commands").
void coverageIsByTheLineSetNotTheSpan()
{
    std::vector<SimilarGroup> groups = {
        SimilarGroup{ 10.0, 4, { occurrenceAt("a.cpp", { 10, 20 }), occurrenceAt("b.cpp", { 5, 6 }) } },
        SimilarGroup{ 30.0, 6, { occurrenceAt("a.cpp", { 14, 15 }), occurrenceAt("c.cpp", { 1, 2 }) } },
    };
    // Lines 12 to 13 lie inside 10..20 but hold none of its lines, and none of the second group's.
    CHECK(coveringGroups(groups, "a.cpp", 12, 13).empty());
    auto atTwenty = coveringGroups(groups, "a.cpp", 20, 20);
    CHECK(atTwenty.size() == 1);
    if (atTwenty.size() == 1) {
        CHECK(atTwenty[0].bits == 10.0 && atTwenty[0].tokens == 4);
        CHECK(atTwenty[0].others.size() == 1 && atTwenty[0].others[0].file == "b.cpp");
        CHECK(atTwenty[0].here.size() == 1 && atTwenty[0].here[0].file == "a.cpp" && atTwenty[0].here[0].first == 10);
    }
    // Lines 10 to 15 hold line 10 of the first group and lines 14 and 15 of the second.
    auto wide = coveringGroups(groups, "a.cpp", 10, 15);
    CHECK(wide.size() == 2);
    if (wide.size() == 2) {
        // Best first, whatever order the groups came in.
        CHECK(wide[0].bits == 30.0 && wide[1].bits == 10.0);
        CHECK(wide[0].others.size() == 1 && wide[0].others[0].file == "c.cpp");
        CHECK(wide[0].here.size() == 1 && wide[0].here[0].file == "a.cpp" && wide[0].here[0].first == 14);
    }
    CHECK(coveringGroups(groups, "z.cpp", 1, 100).empty());
    // Every occurrence of a group lies in the range: no other place to name, so no match.
    std::vector<SimilarGroup> within = { SimilarGroup{ 5.0, 4, { occurrenceAt("a.cpp", { 3, 4 }), occurrenceAt("a.cpp", { 6, 7 }) } } };
    CHECK(coveringGroups(within, "a.cpp", 1, 10).empty());
    auto one = coveringGroups(within, "a.cpp", 4, 4);
    CHECK(one.size() == 1);
    // A range holding two occurrences of a group lists both as here, in the order of occurrences.
    std::vector<SimilarGroup> twice = { SimilarGroup{ 5.0, 4, { occurrenceAt("a.cpp", { 3, 4 }), occurrenceAt("a.cpp", { 6, 7 }), occurrenceAt("b.cpp", { 1, 2 }) } } };
    auto both = coveringGroups(twice, "a.cpp", 1, 10);
    CHECK(both.size() == 1);
    if (both.size() == 1) {
        CHECK(both[0].here.size() == 2 && both[0].here[0].first == 3 && both[0].here[1].first == 6);
        CHECK(both[0].others.size() == 1 && both[0].others[0].file == "b.cpp");
    }
    auto elsewhere = coveringGroups(groups, "b.cpp", 6, 9);
    CHECK(elsewhere.size() == 1);
    if (elsewhere.size() == 1)
        CHECK(elsewhere[0].others.size() == 1 && elsewhere[0].others[0].file == "a.cpp" && elsewhere[0].others[0].first == 10);
}

// A group all of whose occurrences lie inside occurrences of a group with more bits is that group's
// own part, not a finding of its own (design "Commands", --all).
void aNestedGroupIsDroppedFromTheAudit()
{
    auto span = [](std::string file, int first, int last) {
        std::vector<int> lines;
        for (int line = first; line <= last; ++line)
            lines.push_back(line);
        return occurrenceAt(std::move(file), std::move(lines));
    };
    std::vector<SimilarGroup> groups = {
        SimilarGroup{ 20.0, 4, { span("a.cpp", 12, 20), span("b.cpp", 105, 110) } },  // inside the big one
        SimilarGroup{ 50.0, 9, { span("a.cpp", 10, 30), span("b.cpp", 100, 120) } },  // the big one
        SimilarGroup{ 20.0, 4, { span("a.cpp", 12, 20), span("c.cpp", 1, 5) } },     // c.cpp is outside it
        SimilarGroup{ 50.0, 9, { span("a.cpp", 12, 14), span("b.cpp", 101, 103) } },  // inside, equal bits
        SimilarGroup{ 10.0, 4, { span("a.cpp", 12, 14), span("a.cpp", 16, 18) } },    // both in one occurrence
    };
    auto kept = dropNestedGroups(groups);
    CHECK(kept.size() == 3);
    if (kept.size() != 3)
        return;
    CHECK(kept[0].bits == 50.0 && kept[1].bits == 50.0 && kept[2].bits == 20.0);
    CHECK(kept[2].occurrences[1].file == "c.cpp");
}

// --- The labelled fixtures in toolkit/fixtures/similar/, through the real pinned clang. ---

// A function or class in a fixture file: the lines from the one holding its signature to the first
// closing brace in the first column.
struct Region {
    std::string file;
    int first;
    int last;
};

Region regionOf(const std::string& directory, const std::string& file, std::string_view signature)
{
    auto text = readFile(directory + file);
    CHECK(text.has_value());
    Region region{ file, 0, 0 };
    if (!text)
        return region;
    int line = 0;
    for (std::size_t start = 0; start < text->size();) {
        std::size_t end = text->find('\n', start);
        if (end == std::string::npos)
            end = text->size();
        std::string_view row = std::string_view(*text).substr(start, end - start);
        ++line;
        if (region.first == 0 && row.find(signature) != std::string_view::npos)
            region.first = line;
        else if (region.first != 0 && row.starts_with('}')) {
            region.last = line;
            break;
        }
        start = end + 1;
    }
    CHECK(region.first != 0 && region.last != 0);
    return region;
}

// A repository of the fixtures with a compile database at its root, committed, in a temp directory.
struct SimilarRepo {
    std::string dir;
    std::string root;
};

SimilarRepo makeSimilarRepo()
{
    SimilarRepo repo;
    repo.dir = makeTempDir();
    std::string source = fixturesDirectory() + "similar/";
    for (const std::string& name : filesInDir(source)) {
        auto bytes = readFile(source + name);
        CHECK(bytes.has_value());
        if (bytes)
            writeFixture(repo.dir + name, *bytes);
    }
    writeFixture(repo.dir + ".gitignore", "build/\ncompile_commands.json\n");
    makeRepository(repo.dir, { "-A" }, "fixtures", __LINE__);
    repo.root = std::string(trim(runGit(repo.dir, { "rev-parse", "--show-toplevel" }, __LINE__)));
    return repo;
}

// Writes compile_commands.json at the repository root with one entry per .cpp file in it (and
// extra, for a unit written after the first run), compiled the way build.sh compiles forge.
void writeSimilarDatabase(const SimilarRepo& repo, const std::vector<std::string>& extra)
{
    std::vector<std::string> files = extra;
    for (const std::string& name : filesInDir(repo.dir))
        if (name.ends_with(".cpp") && std::find(files.begin(), files.end(), name) == files.end())
            files.push_back(name);
    std::sort(files.begin(), files.end());
#ifdef _WIN32
    std::string flags = R"("clang-cl.exe", "/nologo", "/clang:-std=c++23", "/O2", "/MT", "/EHsc", "/Z7", "/c")";
#else
    std::string flags = R"("clang++", "-std=c++23", "-O2", "-c")";
#endif
    std::string json = "[";
    for (std::size_t i = 0; i < files.size(); ++i)
        json += std::string(i == 0 ? "" : ",") + "\n  {\"directory\": \"" + repo.root + "\", \"file\": \"" + files[i] +
                "\", \"arguments\": [" + flags + ", \"" + files[i] + "\"]}";
    json += "\n]\n";
    writeFixture(repo.root + "/compile_commands.json", json);
}

// A JSON document from a command's stdout, or null after a failed check.
JsonValue parseOutput(const Result& result)
{
    auto value = parseJson(result.out);
    CHECK(value.has_value());
    return value ? std::move(*value) : JsonValue();
}

struct FoundOccurrence {
    std::string file;
    int first;
    int last;
};

std::vector<FoundOccurrence> occurrencesOf(const JsonValue& group)
{
    std::vector<FoundOccurrence> found;
    const JsonValue* list = group.get("occurrences");
    CHECK(list != nullptr && list->isArray());
    if (list == nullptr)
        return found;
    for (const JsonValue& occurrence : list->arrVal)
        found.push_back(FoundOccurrence{ occurrence.get("file")->strVal, static_cast<int>(occurrence.get("first")->intOr()),
                                         static_cast<int>(occurrence.get("last")->intOr()) });
    return found;
}

bool touches(const FoundOccurrence& occurrence, const Region& region)
{
    return occurrence.file == region.file && occurrence.first <= region.last && occurrence.last >= region.first;
}

bool touchesAny(const JsonValue& group, const Region& region)
{
    for (const FoundOccurrence& occurrence : occurrencesOf(group))
        if (touches(occurrence, region))
            return true;
    return false;
}

// Whether one group of `--all` has an occurrence in each region.
bool anyGroupHoldsBoth(const JsonValue& all, const Region& a, const Region& b)
{
    const JsonValue* groups = all.get("groups");
    if (groups == nullptr || !groups->isArray())
        return false;
    for (const JsonValue& group : groups->arrVal)
        if (touchesAny(group, a) && touchesAny(group, b))
            return true;
    return false;
}

// `forge similar` on one region, in the current directory: the matches of its one range.
std::vector<JsonValue> queryMatches(const Region& region, int line)
{
    std::string range = region.file + ":" + std::to_string(region.first) + "-" + std::to_string(region.last);
    Result run = runForge({ "similar", range });
    check(run.code == 0, "similar query exits 0", __FILE__, line);
    JsonValue document = parseOutput(run);
    const JsonValue* ranges = document.get("ranges");
    if (ranges == nullptr || !ranges->isArray() || ranges->arrVal.size() != 1) {
        check(false, "the query has one range", __FILE__, line);
        return {};
    }
    const JsonValue& entry = ranges->arrVal[0];
    check(entry.get("file") != nullptr && entry.get("file")->strVal == region.file, "range file", __FILE__, line);
    check(entry.get("first") != nullptr && entry.get("first")->intVal == region.first, "range first", __FILE__, line);
    check(entry.get("last") != nullptr && entry.get("last")->intVal == region.last, "range last", __FILE__, line);
    const JsonValue* matches = entry.get("matches");
    check(matches != nullptr && matches->isArray(), "range matches", __FILE__, line);
    // Each match names where in the range it is ("here") before the places elsewhere.
    for (const JsonValue& match : matches != nullptr ? matches->arrVal : std::vector<JsonValue>()) {
        const JsonValue* here = match.get("here");
        check(here != nullptr && here->isArray() && !here->arrVal.empty(), "a match has here occurrences", __FILE__, line);
    }
    check(run.out.find("\"tokens\":") != std::string::npos && run.out.find("\"here\":[", run.out.find("\"tokens\":")) <
                                                                  run.out.find("\"occurrences\":[", run.out.find("\"tokens\":")),
          "here comes before occurrences", __FILE__, line);
    return matches != nullptr ? matches->arrVal : std::vector<JsonValue>();
}

// Whether the match touches any of regions.
bool touchesAnyOf(const JsonValue& match, const std::vector<Region>& regions)
{
    return std::any_of(regions.begin(), regions.end(), [&](const Region& region) { return touchesAny(match, region); });
}

// The query on a member of a family (code that does the same work, written apart) has another
// member in its top match; and no control stands above the first match that has a given other
// member (design "Tests, written first").
void expectFamilyFound(const std::vector<Region>& family, const std::vector<Region>& controls, int line)
{
    for (std::size_t from = 0; from < family.size(); ++from) {
        std::vector<JsonValue> matches = queryMatches(family[from], line);
        std::vector<Region> others;
        for (std::size_t other = 0; other < family.size(); ++other)
            if (other != from)
                others.push_back(family[other]);
        const bool topIsPartner = !matches.empty() && touchesAnyOf(matches[0], others);
        if (!topIsPartner) {
            std::fprintf(stderr, "similar ranking for %s:%d-%d:\n", family[from].file.c_str(), family[from].first, family[from].last);
            for (std::size_t rank = 0; rank < std::min<std::size_t>(matches.size(), 3); ++rank) {
                std::fprintf(stderr, "  #%zu (%.1f bits):", rank + 1, matches[rank].get("bits")->numVal);
                for (const auto& match : occurrencesOf(matches[rank]))
                    std::fprintf(stderr, " %s:%d-%d", match.file.c_str(), match.first, match.last);
                std::fputc('\n', stderr);
            }
        }
        check(topIsPartner, "another member is in the top match", __FILE__, line);
        for (const Region& partner : others) {
            std::size_t found = 0;
            while (found < matches.size() && !touchesAny(matches[found], partner))
                ++found;
            check(found < matches.size(), "the partner has a match", __FILE__, line);
            for (std::size_t above = 0; above < found; ++above)
                check(!touchesAnyOf(matches[above], controls), "no control above the partner", __FILE__, line);
        }
    }
}

void thePinnedClangFindsTheLabelledPairsAndRanksNoControlAboveThem()
{
    SimilarRepo repo = makeSimilarRepo();
    writeSimilarDatabase(repo, {});

    // The line-split loops come in two styles that compile to different code (a ternary with
    // substr(pos, n), and find followed by remove_prefix), each style written in both files.
    std::vector<std::vector<Region>> families = {
        { regionOf(repo.dir, "lineSplitA.cpp", "countCommentLines("), regionOf(repo.dir, "lineSplitB.cpp", "sumWordLengths(") },
        { regionOf(repo.dir, "lineSplitA.cpp", "longestLine("), regionOf(repo.dir, "lineSplitB.cpp", "firstMarkedLine(") },
        { regionOf(repo.dir, "handleMemory.cpp", "struct Handle"), regionOf(repo.dir, "handleSeek.cpp", "class Handle") },
        { regionOf(repo.dir, "jsonlListings.cpp", "countSubagentFiles("), regionOf(repo.dir, "jsonlListings.cpp", "lastSessionFile(") },
        { regionOf(repo.dir, "scoreText.cpp", "scoreText("), regionOf(repo.dir, "scoreRenamed.cpp", "rankName("),
          regionOf(repo.dir, "scoreEdited.cpp", "matchPath(") },
    };
    std::vector<Region> controls = { regionOf(repo.dir, "controlRunText.cpp", "runText("),
                                     regionOf(repo.dir, "controlChecksum.cpp", "checksumBytes(") };

    withCurrentDirectory(repo.dir, [&] {
        Result all = runForge({ "similar", "--all" });
        CHECK(all.code == 0);
        CHECK(all.err.find("forge similar:") != std::string::npos);
        JsonValue document = parseOutput(all);
        for (const std::vector<Region>& family : families)
            for (std::size_t a = 0; a < family.size(); ++a)
                for (std::size_t b = a + 1; b < family.size(); ++b)
                    CHECK(anyGroupHoldsBoth(document, family[a], family[b]));
        for (const std::vector<Region>& family : families)
            expectFamilyFound(family, controls, __LINE__);

        const auto* groups = document.get("groups");
        CHECK(groups && !groups->arrVal.empty());
        if (!groups || groups->arrVal.empty())
            return;
        std::vector<const JsonValue*> crossFile;
        for (const JsonValue& group : groups->arrVal) {
            auto occurrences = occurrencesOf(group);
            if (!occurrences.empty() && std::any_of(occurrences.begin(), occurrences.end(), [&](const FoundOccurrence& occurrence) {
                    return occurrence.file != occurrences.front().file;
                }))
                crossFile.push_back(&group);
        }
        CHECK(crossFile.size() > 1 && crossFile.size() < groups->arrVal.size());
        if (crossFile.size() < 2)
            return;
        Result bounded = runForge({ "similar", "--all", "--cross-file", "--top", "1" });
        CHECK(bounded.code == 0 && bounded.err.find("clone index hit") != std::string::npos);
        JsonValue limited = parseOutput(bounded);
        CHECK(limited.get("total") && limited.get("total")->intOr() == static_cast<std::int64_t>(crossFile.size()));
        CHECK(limited.get("returned") && limited.get("returned")->intOr() == 1);
        CHECK(limited.get("truncated") && limited.get("truncated")->boolVal);
        const auto* kept = limited.get("groups");
        CHECK(kept && kept->arrVal.size() == 1);
        if (kept && kept->arrVal.size() == 1) {
            const JsonValue& first = kept->arrVal.front();
            CHECK(first.get("bits")->numVal == crossFile.front()->get("bits")->numVal);
            auto occurrences = occurrencesOf(first);
            CHECK(!occurrences.empty() && std::any_of(occurrences.begin(), occurrences.end(), [&](const FoundOccurrence& occurrence) {
                return occurrence.file != occurrences.front().file;
            }));
        }
        Result text = runForge({ "similar", "--all", "--cross-file", "--top=1", "--text" });
        CHECK(text.code == 0 && std::count(text.out.begin(), text.out.end(), '\n') == 2);
        CHECK(text.out.find(" bits, ") != std::string::npos && text.out.find(" <> ") != std::string::npos);
        CHECK(text.out.ends_with("Showing 1 of " + std::to_string(crossFile.size()) + " groups (truncated)\n"));

        Result scored = runForge({ "similar", "--all", "--min-bits=1000000000.5" });
        CHECK(scored.code == 0 && scored.out == "{\"groups\":[],\"total\":0,\"returned\":0,\"truncated\":false}\n");
    });
    removeAll(repo.dir);
}

// The document build writes, or "throws: <message>" when the writer rejects a call. build: gets the
// writer.
template <typename Build>
std::string written(Build build)
{
    JsonWriter writer;
    try {
        build(writer);
        return writer.text();
    } catch (const std::logic_error& error) {
        return std::string("throws: ") + error.what();
    }
}

void jsonNumbersAreParsedExactlyAndWithinTheirRanges()
{
    for (const auto& [text, expected] : std::vector<std::pair<std::string_view, std::int64_t>>{
             { "0", 0 }, { "-0", 0 }, { "9007199254740993", 9007199254740993LL }, { "9223372036854775807", INT64_MAX }, { "-9223372036854775808", INT64_MIN }, { "1.75", 1 }, { "-1.75", -1 }, { "12e2", 1200 }, { "12E-2", 0 }, { "-9223372036854775808.0", INT64_MIN }, { "9223372036854774784.0", 9223372036854774784LL } }) {
        auto value = parseJson(text);
        CHECK(value && value->isNumber() && value->intVal == expected && value->intOr(7) == expected);
    }
    for (std::string_view text : { "9223372036854775808", "-9223372036854775809", "18446744073709551615",
                                   "9223372036854775808.0", "-9223372036854777856.0", "1e20", "-1e20",
                                   "1.7976931348623157e308" }) {
        auto value = parseJson(text);
        CHECK(value && value->isNumber() && std::isfinite(value->numVal));
        CHECK(value && !value->intVal && value->intOr(7) == 7);
    }
    auto maximum = parseJson("1.7976931348623157e308");
    CHECK(maximum && maximum->doubleOr() == std::numeric_limits<double>::max());
    auto minimum = parseJson("4.9406564584124654e-324");
    CHECK(minimum && minimum->doubleOr() == std::numeric_limits<double>::denorm_min() && minimum->intVal == 0);
    for (std::string_view text : { "-0", "-0.0", "-0e0" }) {
        auto zero = parseJson(text);
        CHECK(zero && zero->intVal == 0 && std::signbit(zero->numVal));
    }
    auto nested = parseJson(" \t[1.25, {\"n\": -2e+3}]\r\n");
    CHECK(nested && nested->arrVal[0].doubleOr() == 1.25 && nested->arrVal[1].get("n")->intOr() == -2000);
    CHECK(JsonValue().intOr(7) == 7);
}

void jsonNumbersRejectMalformedSyntaxAndDoubleRangeErrors()
{
    for (std::string_view text : { "-", "+1", "01", "-01", "00", "1.", "-.1", ".1", "1e", "1E+",
                                   "1e-", "1.e2", "0x10", "1,5", "1 2", "1junk", "1e309", "-1e309",
                                   "1e-9999", "-1e-9999", "[01]", "[1.]", "{\"n\":1e}", "true garbage" })
        CHECK(!parseJson(text));
    CHECK(parseJson("1 \t\r\n").has_value());
}

void jsonNumberConversionsIgnoreTheNumericLocale()
{
    std::string original = std::setlocale(LC_NUMERIC, nullptr);
    bool changed = false;
    for (const char* locale : { "French_France.1252", "fr_FR.UTF-8", "de_DE.UTF-8" }) {
        if (std::setlocale(LC_NUMERIC, locale) && std::localeconv()->decimal_point[0] == ',') {
            changed = true;
            break;
        }
    }
    if (!changed)
        std::fprintf(stderr, "JSON locale test: no comma-decimal locale installed; testing current locale\n");
    auto value = parseJson("1234.5");
    CHECK(value && value->doubleOr() == 1234.5);
    CHECK(!parseJson("1234,5"));
    CHECK(written([](JsonWriter& w) { w.number(1234.5, 2); }) == "1234.50");
    CHECK(written([](JsonWriter& w) { w.integer(UINT64_MAX); }) == "18446744073709551615");
    CHECK(std::setlocale(LC_NUMERIC, original.c_str()) != nullptr);
}

void jsonFixedNumbersKeepTheirPrintfFormatting()
{
    auto compare = [](double value, int precision) {
        int size = std::snprintf(nullptr, 0, "%.*f", precision, value);
        CHECK(size >= 0);
        if (size < 0)
            return;
        std::string expected(static_cast<std::size_t>(size) + 1, '\0');
        std::snprintf(expected.data(), expected.size(), "%.*f", precision, value);
        expected.resize(static_cast<std::size_t>(size));
        CHECK(written([&](JsonWriter& w) { w.number(value, precision); }) == expected);
    };
    for (double value : { 0.0, -0.0, 0.125, -0.125, 1.5, 2.5, -2.5, 1e20, 1e-20,
                          std::numeric_limits<double>::max(), -std::numeric_limits<double>::max(),
                          std::numeric_limits<double>::min(), std::numeric_limits<double>::denorm_min() })
        for (int precision : { -1, 0, 1, 2, 6, 17, 600 })
            compare(value, precision);
    std::mt19937 random(8259);
    std::uniform_real_distribution<double> mantissa(-1.0, 1.0);
    std::uniform_int_distribution<int> exponent(-1074, 1023);
    for (int i = 0; i < 1000; ++i)
        compare(std::ldexp(mantissa(random), exponent(random)), i % 19);
    CHECK(written([](JsonWriter& w) { w.integer(INT32_MIN); }) == "-2147483648");
    CHECK(written([](JsonWriter& w) { w.integer(UINT32_MAX); }) == "4294967295");
    CHECK(written([](JsonWriter& w) { w.integer(static_cast<signed char>(-128)); }) == "-128");
}

void jsonWriterEscapesAStringTheWayRfc8259Does()
{
    // The short forms for the five control characters that have one, \u00xx for the other 27, and
    // each one checked against a literal, then against the parser, which is a second
    // implementation.
    CHECK(written([](JsonWriter& w) { w.string(std::string_view("\0", 1)); }) == "\"\\u0000\"");
    CHECK(written([](JsonWriter& w) { w.string("\x1f"); }) == "\"\\u001f\"");
    CHECK(written([](JsonWriter& w) { w.string("\b\f\n\r\t"); }) == "\"\\b\\f\\n\\r\\t\"");
    CHECK(written([](JsonWriter& w) { w.string("\x0b\x1b"); }) == "\"\\u000b\\u001b\"");
    for (int c = 0; c < 0x20; ++c) {
        std::string text(1, static_cast<char>(c));
        std::string json = written([&](JsonWriter& w) { w.string(text); });
        auto parsed = parseJson(json);
        CHECK(parsed && parsed->isString() && parsed->strVal == text);
        bool rawControl = false;
        for (unsigned char byte : json)
            rawControl = rawControl || byte < 0x20;
        CHECK(!rawControl);
    }
    // Quote and backslash escaped; '/', DEL, valid UTF-8 (2, 3 and 4 bytes) and invalid bytes as
    // is.
    CHECK(written([](JsonWriter& w) { w.string("a\"b\\c"); }) == "\"a\\\"b\\\\c\"");
    CHECK(written([](JsonWriter& w) { w.string("a/b\x7f"); }) == "\"a/b\x7f\"");
    CHECK(written([](JsonWriter& w) { w.string("\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80"); }) == "\"\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80\"");
    CHECK(written([](JsonWriter& w) { w.string("\xff\xc3"); }) == "\"\xff\xc3\"");
    CHECK(written([](JsonWriter& w) { w.beginObject().key("k\"\n").integer(1).endObject(); }) == "{\"k\\\"\\n\":1}");
}

void jsonWriterSeparatesAndNestsWithoutWhitespace()
{
    CHECK(written([](JsonWriter& w) { w.beginObject().endObject(); }) == "{}");
    CHECK(written([](JsonWriter& w) { w.beginArray().endArray(); }) == "[]");
    CHECK(written([](JsonWriter& w) { w.beginArray().integer(1).endArray(); }) == "[1]");
    CHECK(written([](JsonWriter& w) { w.beginArray().integer(1).string("x").null().endArray(); }) == "[1,\"x\",null]");
    CHECK(written([](JsonWriter& w) { w.beginObject().key("a").integer(1).key("b").boolean(true).endObject(); }) == "{\"a\":1,\"b\":true}");
    CHECK(written([](JsonWriter& w) {
              w.beginObject()
                  .key("a")
                  .beginArray()
                  .beginObject()
                  .endObject()
                  .beginArray()
                  .endArray()
                  .integer(2)
                  .endArray()
                  .key("b")
                  .beginObject()
                  .key("c")
                  .beginArray()
                  .endArray()
                  .key("d")
                  .boolean(false)
                  .endObject()
                  .key("e")
                  .null()
                  .endObject();
          }) == "{\"a\":[{},[],2],\"b\":{\"c\":[],\"d\":false},\"e\":null}");
    CHECK(written([](JsonWriter& w) { w.boolean(false); }) == "false");
    CHECK(written([](JsonWriter& w) { w.null(); }) == "null");
}

void jsonWriterWritesNumbersInTheFormTheCallerChooses()
{
    CHECK(written([](JsonWriter& w) { w.integer(INT64_MIN); }) == "-9223372036854775808");
    CHECK(written([](JsonWriter& w) { w.integer(0); }) == "0");
    CHECK(written([](JsonWriter& w) { w.integer(UINT64_MAX); }) == "18446744073709551615");
    CHECK(written([](JsonWriter& w) { w.integer(-7); }) == "-7");
    CHECK(written([](JsonWriter& w) { w.integer(static_cast<unsigned char>(200)); }) == "200");
    CHECK(written([](JsonWriter& w) { w.integer(std::size_t{ 5 }); }) == "5");
    CHECK(written([](JsonWriter& w) { w.number(1.5, 1); }) == "1.5");
    CHECK(written([](JsonWriter& w) { w.number(2, 4); }) == "2.0000");
    CHECK(written([](JsonWriter& w) { w.number(0.123456789, 6); }) == "0.123457");
    CHECK(written([](JsonWriter& w) { w.number(-12.346, 2); }) == "-12.35");
    CHECK(written([](JsonWriter& w) { w.number(7.9, 0); }) == "8");
    CHECK(written([](JsonWriter& w) { w.number(1e20, 1); }) == "100000000000000000000.0");
}

void jsonWriterRejectsMisuseByName()
{
    CHECK(written([](JsonWriter& w) { w.beginObject().integer(1); }) == "throws: JsonWriter: a value in an object needs a key first");
    CHECK(written([](JsonWriter& w) { w.beginObject().beginArray(); }) == "throws: JsonWriter: a value in an object needs a key first");
    CHECK(written([](JsonWriter& w) { w.beginArray().key("a"); }) == "throws: JsonWriter: a key belongs in an object");
    CHECK(written([](JsonWriter& w) { w.key("a"); }) == "throws: JsonWriter: a key belongs in an object");
    CHECK(written([](JsonWriter& w) { w.beginObject().key("a").key("b"); }) == "throws: JsonWriter: a key is followed by its value");
    CHECK(written([](JsonWriter& w) { w.beginObject().key("a").endObject(); }) == "throws: JsonWriter: a key is followed by its value");
    CHECK(written([](JsonWriter& w) { w.beginObject().endArray(); }) == "throws: JsonWriter: the end does not match what is open");
    CHECK(written([](JsonWriter& w) { w.beginArray().endObject(); }) == "throws: JsonWriter: the end does not match what is open");
    CHECK(written([](JsonWriter& w) { w.endObject(); }) == "throws: JsonWriter: the end does not match what is open");
    CHECK(written([](JsonWriter& w) { w.endArray(); }) == "throws: JsonWriter: the end does not match what is open");
    CHECK(written([](JsonWriter& w) { w.integer(1).integer(2); }) == "throws: JsonWriter: the document already has its value");
    CHECK(written([](JsonWriter& w) { w.beginArray().endArray().beginArray(); }) == "throws: JsonWriter: the document already has its value");
    CHECK(written([](JsonWriter& w) { w.beginObject().endObject().key("a"); }) == "throws: JsonWriter: a key belongs in an object");
    CHECK(written([](JsonWriter& w) { w.number(std::numeric_limits<double>::infinity(), 1); }) == "throws: JsonWriter: a number must be finite");
    CHECK(written([](JsonWriter& w) { w.number(std::nan(""), 1); }) == "throws: JsonWriter: a number must be finite");
    CHECK(written([](JsonWriter& w) { (void)w; }) == "throws: JsonWriter: the document is not finished");
    CHECK(written([](JsonWriter& w) { w.beginArray().integer(1); }) == "throws: JsonWriter: the document is not finished");
    CHECK(written([](JsonWriter& w) { w.beginObject().key("a"); }) == "throws: JsonWriter: the document is not finished");
}

void similarArgumentsAreCheckedAndNamed()
{
    Result noArguments = runForge({ "similar" });
    CHECK(noArguments.code == 2 && noArguments.err.find("forge similar:") != std::string::npos);
    Result badSyntax = runForge({ "similar", "a.cpp:one-two" });
    CHECK(badSyntax.code == 2 && badSyntax.err.find("a.cpp:one-two") != std::string::npos);
    Result noRange = runForge({ "similar", "a.cpp" });
    CHECK(noRange.code == 2 && noRange.err.find("a.cpp") != std::string::npos);
    Result backwards = runForge({ "similar", "a.cpp:9-3" });
    CHECK(backwards.code == 2 && backwards.err.find("a.cpp:9-3") != std::string::npos);
    Result zero = runForge({ "similar", "a.cpp:0-3" });
    CHECK(zero.code == 2 && zero.err.find("a.cpp:0-3") != std::string::npos);
    Result unknownFlag = runForge({ "similar", "--bogus" });
    CHECK(unknownFlag.code == 2 && unknownFlag.err.find("--bogus") != std::string::npos);
    Result mixed = runForge({ "similar", "--all", "a.cpp:1-2" });
    CHECK(mixed.code == 2 && mixed.err.find("forge similar:") != std::string::npos);
    Result both = runForge({ "similar", "--all", "--changed" });
    CHECK(both.code == 2);
    CHECK(noArguments.out.empty() && badSyntax.out.empty() && backwards.out.empty() && unknownFlag.out.empty());
    for (std::string_view flag : { "--top", "--min-bits" }) {
        Result missing = runForge({ "similar", "--all", flag });
        CHECK(missing.code == 2 && missing.out.empty() && missing.err.find(flag) != std::string::npos);
        Result negative = runForge({ "similar", "--all", flag, "-1" });
        CHECK(negative.code == 2 && negative.err.find(flag) != std::string::npos);
    }
    CHECK(runForge({ "similar", "--all", "--top", "18446744073709551616" }).code == 2);
    CHECK(runForge({ "similar", "--all", "--min-bits", "nan" }).code == 2);
    CHECK(runForge({ "similar", "--find", "helper", "--cross-file" }).code == 2);
    CHECK(runForge({ "similar", "--like", "a.cpp:1-2", "--text" }).code == 2);

    Result help = runForge({ "similar", "--help" });
    CHECK(help.code == 0 && help.out.starts_with("usage: forge similar") && help.err.empty());
    CHECK(runForge({ "--help" }).out.find("similar") != std::string::npos);
}

void similarNeedsACompileDatabaseAtTheRepositoryRoot()
{
    std::string dir = makeTempDir();
    writeFixture(dir + "a.cpp", "int a() { return 1; }\n");
    runGit(dir, { "-c", "core.autocrlf=false", "init", "-q" }, __LINE__);
    withCurrentDirectory(dir, [&] {
        Result noDatabase = runForge({ "similar", "--all" });
        CHECK(noDatabase.code == 2);
        CHECK(noDatabase.err.find("compile_commands.json") != std::string::npos);
        CHECK(noDatabase.out.empty());

        // Single out-of-source build/*/compile_commands.json is auto-discovered; multiple
        // candidates fail loudly until --compile-commands disambiguates.
        JsonWriter db;
        db.beginArray()
            .beginObject()
            .key("directory")
            .string(dir)
            .key("file")
            .string(dir + "a.cpp")
            .key("arguments")
            .beginArray()
            .string("clang++")
            .string("-c")
            .string("a.cpp")
            .endArray()
            .endObject()
            .endArray();
        std::filesystem::create_directories(pathFromUtf8(dir + "build/release"));
        writeFixture(dir + "build/release/compile_commands.json", db.text() + "\n");
        Result singleBuild = runForge({ "traps", "--all" });
        CHECK(singleBuild.code == 0);

        std::filesystem::create_directories(pathFromUtf8(dir + "build/debug"));
        writeFixture(dir + "build/debug/compile_commands.json", db.text() + "\n");
        Result ambiguous = runForge({ "traps", "--all" });
        CHECK(ambiguous.code == 2);
        CHECK(ambiguous.err.find("multiple compile_commands.json") != std::string::npos);
        CHECK(ambiguous.err.find("--compile-commands") != std::string::npos);

        Result explicitFile = runForge({ "traps", "--all", "--compile-commands", "build/release/compile_commands.json" });
        CHECK(explicitFile.code == 0);
        Result explicitDir = runForge({ "odr", "--all", "--compile-commands=build/release" });
        CHECK(explicitDir.code == 0);
        Result missingExplicit = runForge({ "traps", "--all", "--compile-commands", "build/missing.json" });
        CHECK(missingExplicit.code == 2);
        CHECK(missingExplicit.err.find("missing.json") != std::string::npos);
    });
    removeAll(dir);
}

// The explicit file is checked against the database before anything is compiled, `--changed` skips
// a changed header with a note, a changed line is queried and not its whole file, and a unit that
// does not compile is named while the rest are still matched (design "Commands").
void similarChangedExplicitFilesAndBrokenUnits()
{
    SimilarRepo repo = makeSimilarRepo();
    writeSimilarDatabase(repo, {});

    withCurrentDirectory(repo.dir, [&] {
        Result notAUnit = runForge({ "similar", "trim.h:1-2" });
        CHECK(notAUnit.code == 2);
        CHECK(notAUnit.err.find("trim.h") != std::string::npos);
        CHECK(notAUnit.out.empty());

        Result clean = runForge({ "similar", "--changed" });
        CHECK(clean.code == 0);
        CHECK(clean.out.find("\"ranges\":[]") != std::string::npos);
        Result empty = runForge({ "similar", "--changed", "--top", "0", "--text" });
        CHECK(empty.code == 0 && empty.out == "Showing 0 of 0 matches\n");

        // One line of countCommentLines changes (an initial value, an integer constant, which the
        // tokens leave out), and a new header no unit includes appears.
        auto text = readFile(repo.dir + "lineSplitA.cpp");
        CHECK(text.has_value());
        if (!text)
            return;
        std::string edited = *text;
        std::string_view original = "std::size_t count = 0;";
        std::size_t at = edited.find(original);
        CHECK(at != std::string::npos);
        edited.replace(at, original.size(), "std::size_t count = 1;");
        int editedLine = 1 + static_cast<int>(std::count(edited.begin(), edited.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
        writeFixture(repo.dir + "lineSplitA.cpp", edited);
        writeFixture(repo.dir + "extra.h", "#pragma once\n");

        Result changed = runForge({ "similar", "--changed" });
        CHECK(changed.code == 0);
        CHECK(changed.err.find("extra.h") != std::string::npos);
        JsonValue document = parseOutput(changed);
        const JsonValue* ranges = document.get("ranges");
        CHECK(ranges != nullptr && ranges->isArray() && ranges->arrVal.size() == 1);
        if (ranges != nullptr && ranges->isArray() && ranges->arrVal.size() == 1) {
            const JsonValue& entry = ranges->arrVal[0];
            CHECK(entry.get("file")->strVal == "lineSplitA.cpp");
            CHECK(entry.get("first")->intVal == editedLine && entry.get("last")->intVal == editedLine);
            const JsonValue* matches = entry.get("matches");
            CHECK(matches != nullptr && matches->isArray() && !matches->arrVal.empty());
            if (matches) {
                Result counted = runForge({ "similar", "--changed", "--top", "0" });
                JsonValue counts = parseOutput(counted);
                CHECK(counted.code == 0 && counts.get("returned") && counts.get("returned")->intOr() == 0);
                CHECK(counts.get("total") && counts.get("total")->intOr() == static_cast<std::int64_t>(matches->arrVal.size()));
                CHECK(counts.get("truncated") && counts.get("truncated")->boolVal);

                std::string query = "lineSplitA.cpp:" + std::to_string(editedLine) + "-" + std::to_string(editedLine);
                Result limited = runForge({ "similar", query, query, "--top", "1" });
                JsonValue selection = parseOutput(limited);
                const auto* selectedRanges = selection.get("ranges");
                CHECK(limited.code == 0 && selectedRanges && selectedRanges->arrVal.size() == 2);
                CHECK(selection.get("total") && selection.get("total")->intOr() == static_cast<std::int64_t>(2 * matches->arrVal.size()));
                if (selectedRanges && selectedRanges->arrVal.size() == 2) {
                    CHECK(selectedRanges->arrVal[0].get("matches")->arrVal.size() == 1);
                    CHECK(selectedRanges->arrVal[1].get("matches")->arrVal.empty());
                }
            }
        }

        writeFixture(repo.dir + "bad.cpp", "int broken( { return 0; }\n");
        writeSimilarDatabase(repo, { "bad.cpp" });
        Result broken = runForge({ "similar", "--all" });
        CHECK(broken.code == 2);
        CHECK(broken.err.find("bad.cpp") != std::string::npos);
        CHECK(broken.out.starts_with("{\"groups\":[{"));
    });
    removeAll(repo.dir);
}

void similarExplainAlignsSourceAndIrForOnlyTheSelectedUnits()
{
    SimilarRepo repo = makeSimilarRepo();
    writeFixture(repo.dir + "explain left.cpp",
                 "extern \"C\" int leftCall(int);\n"
                 "int sampleLeft(int x)\n"
                 "{\n"
                 "    x ^= x >> 2;\n"
                 "    x += 3;\n"
                 "    short y = static_cast<short>(x);\n"
                 "    x = leftCall(y);\n"
                 "    x ^= x >> 1;\n"
                 "    return x;\n"
                 "}\n");
    writeFixture(repo.dir + "explain right.cpp",
                 "extern \"C\" int rightCall(int);\r\n"
                 "int sampleRight(int x)\r\n"
                 "{\r\n"
                 "    x ^= x >> 2;\r\n"
                 "    // only in the right copy\r\n"
                 "    x += 9;\r\n"
                 "    int y = static_cast<int>(x);\r\n"
                 "    x = rightCall(y);\r\n"
                 "    x ^= x >> 1;\r\n"
                 "    return x;\r\n"
                 "}");
    writeFixture(repo.dir + "explain broken.cpp", "int broken( { return 0; }\n");
    writeSimilarDatabase(repo, {});

    withCurrentDirectory(repo.dir, [&] {
        const std::string left = repo.root + "/explain left.cpp:4-10";
        const std::string_view right = "explain right.cpp:4-11";
        Result result = runForge({ "similar", "--explain", left, right });
        CHECK(result.code == 0 && result.err.empty());
        if (result.code != 0)
            return;
        JsonValue report = parseOutput(result);
        const JsonValue* source = report.get("source");
        const JsonValue* ir = report.get("ir");
        const JsonValue* candidates = report.get("candidates");
        const JsonValue* estimates = report.get("estimates");
        CHECK(source && source->isArray() && ir && ir->isArray() && candidates && candidates->isArray() && estimates);
        if (!source || !ir || !candidates || !estimates)
            return;
        auto hasRightRow = [](const JsonValue& rows, std::string_view kind, int line, std::string_view text) {
            return std::ranges::any_of(rows.arrVal, [&](const JsonValue& row) {
                const auto* side = row.get("right");
                const auto* number = side ? side->get("line") : nullptr;
                const auto* contents = side ? side->get("text") : nullptr;
                return row.get("kind") && row.get("kind")->strVal == kind && number && number->intVal == line &&
                       contents && contents->strVal == text;
            });
        };
        CHECK(hasRightRow(*source, "rightOnly", 5, "    // only in the right copy"));
        CHECK(hasRightRow(*source, "changed", 6, "    x += 9;"));
        CHECK(hasRightRow(*source, "same", 10, "    return x;"));
        auto hasCandidate = [&](std::string_view basis, std::string_view kind, std::string_view a, std::string_view b) {
            return std::ranges::any_of(candidates->arrVal, [&](const JsonValue& candidate) {
                auto is = [&](std::string_view key, std::string_view text) {
                    const auto* property = candidate.get(key);
                    return property && property->strVal == text;
                };
                return is("basis", basis) && is("kind", kind) && is("left", a) && is("right", b);
            });
        };
        CHECK(hasCandidate("source", "literal", "3", "9"));
        CHECK(hasCandidate("source", "type", "short", "int"));
        CHECK(hasRightRow(*ir, "changed", 8, "call rightCall"));
        CHECK(hasCandidate("ir", "callee", "leftCall", "rightCall"));
        CHECK(estimates->get("duplicateSourceLines") && estimates->get("duplicateSourceLines")->intVal == 3);
        CHECK(estimates->get("duplicateIrTokens") && estimates->get("duplicateIrTokens")->intVal > 0);

        Result warm = runForge({ "similar", "--explain", left, right });
        CHECK(warm.code == 0 && warm.out == result.out);
        Result overlap = runForge({ "similar", "--explain", left, "explain left.cpp:4-10" });
        CHECK(overlap.code == 0 && overlap.out.find("\"duplicateSourceLines\":null,\"duplicateIrTokens\":null,\"duplicateIrBits\":null") != std::string::npos);
        Result noIr = runForge({ "similar", "--explain", "explain right.cpp:5-5", "explain right.cpp:5-5" });
        CHECK(noIr.code == 0 && noIr.out.find("\"ir\":[]") != std::string::npos && noIr.out.find("no line-attributed canonical IR") != std::string::npos);
        Result outOfRange = runForge({ "similar", "--explain", left, "explain right.cpp:4-12" });
        CHECK(outOfRange.code == 2 && outOfRange.out.empty() && outOfRange.err.find("explain right.cpp") != std::string::npos);
        Result broken = runForge({ "similar", "--explain", left, "explain broken.cpp:1-1" });
        CHECK(broken.code == 2 && broken.out.empty() && broken.err.find("explain broken.cpp") != std::string::npos);
    });
    removeAll(repo.dir);
}

void similarBaseOnlyMatchesBranchCodeAgainstExistingCode()
{
    SimilarRepo repo = makeSimilarRepo();
    runGit(repo.dir, { "config", "core.autocrlf", "false" }, __LINE__);
    const std::string ancestor(trim(runGit(repo.dir, { "rev-parse", "HEAD" }, __LINE__)));
    runGit(repo.dir, { "checkout", "-qb", "upstream" }, __LINE__);
    runGit(repo.dir, { "rm", "-q", "lineSplitA.cpp" }, __LINE__);
    commitFiles(repo.dir, { "-A" }, "upstream removed the original", __LINE__);
    const std::string upstream(trim(runGit(repo.dir, { "rev-parse", "HEAD" }, __LINE__)));
    runGit(repo.dir, { "checkout", "-qb", "topic", ancestor }, __LINE__);
    auto source = readFile(repo.dir + "lineSplitA.cpp");
    CHECK(source.has_value());
    if (!source) {
        removeAll(repo.dir);
        return;
    }
    writeFixture(repo.dir + "new clone.cpp", "// New copy one\n" + *source);
    writeFixture(repo.dir + "another clone.cpp", "// New copy two\n" + *source);
    runGit(repo.dir, { "mv", "lineSplitA.cpp", "existing clone.cpp" }, __LINE__);
    commitFiles(repo.dir, { "-A" }, "add two copies and rename the original", __LINE__);
    writeSimilarDatabase(repo, {});
    const std::string head(trim(runGit(repo.dir, { "rev-parse", "HEAD" }, __LINE__)));

    withCurrentDirectory(repo.dir, [&] {
        Result result = runForge({ "similar", "--base", "upstream" });
        CHECK(result.code == 0);
        if (result.code != 0)
            return;
        JsonValue json = parseOutput(result);
        const auto* baseId = json.get("base");
        const auto* headId = json.get("head");
        const auto* ancestorId = json.get("mergeBase");
        CHECK(baseId && baseId->strVal == upstream);
        CHECK(headId && headId->strVal == head);
        CHECK(ancestorId && ancestorId->strVal == ancestor);
        const auto* groups = json.get("groups");
        CHECK(groups && groups->isArray() && !groups->arrVal.empty());
        bool found = false;
        if (groups) {
            for (const JsonValue& group : groups->arrVal) {
                const auto* here = group.get("here");
                CHECK(here && here->isArray() && !here->arrVal.empty());
                if (!here)
                    continue;
                bool newClone = false;
                for (const auto& occurrence : here->arrVal) {
                    const std::string& file = occurrence.get("file")->strVal;
                    CHECK(file == "new clone.cpp" || file == "another clone.cpp");
                    newClone |= file == "new clone.cpp";
                }
                for (const FoundOccurrence& occurrence : occurrencesOf(group)) {
                    CHECK(occurrence.file != "new clone.cpp" && occurrence.file != "another clone.cpp");
                    found |= newClone && occurrence.file == "existing clone.cpp";
                }
            }
        }
        CHECK(found);

        Result limited = runForge({ "similar", "--base", "upstream", "--cross-file", "--top", "1" });
        JsonValue triage = parseOutput(limited);
        CHECK(limited.code == 0 && triage.get("mergeBase") && triage.get("mergeBase")->strVal == ancestor);
        CHECK(triage.get("returned") && triage.get("returned")->intOr() == 1);
        const auto* kept = triage.get("groups");
        CHECK(kept && kept->arrVal.size() == 1 && !kept->arrVal[0].get("here")->arrVal.empty());

        Result warm = runForge({ "similar", "--base", "upstream" });
        CHECK(warm.code == 0 && warm.out == result.out);
        CHECK(warm.err.find("clone index hit") != std::string::npos);
        writeFixture(repo.dir + "build/similar/groups.index", "interrupted cache write");
        Result recovered = runForge({ "similar", "--base", "upstream" });
        CHECK(recovered.code == 0 && recovered.out == result.out);
        CHECK(recovered.err.find("clone index hit") == std::string::npos);

        Result noChanges = runForge({ "similar", "--base", "HEAD" });
        CHECK(noChanges.code == 0 && noChanges.out.find("\"groups\":[]") != std::string::npos);
        CHECK(noChanges.err.find("IR compiles") == std::string::npos);
        Result invalid = runForge({ "similar", "--base", "missing-ref" });
        CHECK(invalid.code == 2 && invalid.out.empty() && invalid.err.find("missing-ref") != std::string::npos);
        Result mixed = runForge({ "similar", "--base", "upstream", "--all" });
        CHECK(mixed.code == 2 && mixed.out.empty());

        runGit(repo.dir, { "update-index", "--assume-unchanged", "--", "new clone.cpp" }, __LINE__);
        Result hidden = runForge({ "similar", "--base", "upstream" });
        CHECK(hidden.code == 2 && hidden.out.empty() && hidden.err.find("assume-unchanged") != std::string::npos);
        runGit(repo.dir, { "update-index", "--no-assume-unchanged", "--", "new clone.cpp" }, __LINE__);

        writeFixture(repo.dir + "new clone.cpp", "// dirty\n" + *source);
        Result dirty = runForge({ "similar", "--base", "upstream" });
        CHECK(dirty.code == 2 && dirty.out.empty() && dirty.err.find("clean") != std::string::npos);

        writeFixture(repo.dir + "new clone.cpp", "int newCode() { return 7; }\n");
        writeFixture(repo.dir + "another clone.cpp", "int otherCode() { return 12; }\n");
        commitFiles(repo.dir, { "-A" }, "replace the clones with unrelated code", __LINE__);
        Result updated = runForge({ "similar", "--base", "upstream" });
        CHECK(updated.code == 0 && updated.out.find("\"groups\":[]") != std::string::npos);
        CHECK(updated.err.find("clone index hit") == std::string::npos);

        std::string edited = *source;
        const std::string original = "std::size_t count = 0;";
        std::size_t at = edited.find(original);
        CHECK(at != std::string::npos);
        if (at == std::string::npos)
            return;
        edited.replace(at, original.size(), "std::size_t count = 1;");
        int line = 1 + static_cast<int>(std::count(source->begin(), source->begin() + static_cast<std::ptrdiff_t>(at), '\n'));
        writeFixture(repo.dir + "existing clone.cpp", edited);
        commitFiles(repo.dir, { "-A" }, "change one line of the renamed clone", __LINE__);
        Result modified = runForge({ "similar", "--base", "upstream" });
        CHECK(modified.code == 0);
        if (modified.code != 0)
            return;
        auto modifiedJson = parseOutput(modified);
        const auto* modifiedGroups = modifiedJson.get("groups");
        CHECK(modifiedGroups && !modifiedGroups->arrVal.empty());
        if (modifiedGroups)
            for (const auto& group : modifiedGroups->arrVal)
                for (const auto& foundHere : group.get("here")->arrVal) {
                    CHECK(foundHere.get("file")->strVal == "existing clone.cpp");
                    CHECK(foundHere.get("first")->intVal <= line && foundHere.get("last")->intVal >= line);
                }
    });
    removeAll(repo.dir);
}

void floatAndHexConstantsAreNormalizedInCanonicalTokens()
{
    auto functions = readUnit(R"IR(
define double @f(double %0) !dbg !10 {
  %2 = fmul double %0, 1.500000e+00, !dbg !20
  %3 = fadd double %2, 0x3FF8000000000000, !dbg !20
  ret double %3, !dbg !20
}

define double @g(double %0) !dbg !11 {
  %2 = fmul double %0, -3.250000e+02, !dbg !22
  %3 = fadd double %2, 0x4000000000000000, !dbg !22
  ret double %3, !dbg !22
}
)IR");
    CHECK(functions.size() == 2);
    if (functions.size() == 2) {
        CHECK(tokenTexts(functions[0]) == tokenTexts(functions[1]));
        CHECK(tokenTexts(functions[0])[0] == "%v = fmul double %v, N");
        CHECK(tokenTexts(functions[0])[1] == "%v = fadd double %v, N");
    }
}

void irBpeCompressesFrequentIdiomsAndLeavesRareClonesIntact()
{
    // Build a corpus with an idiom (10, 11) repeated 12 times across functions plus a rare 2-copy
    // 6-token clone (20..25). IR-BPE (minFreq = 8) must merge (10, 11) and leave (20..25)
    // untouched.
    std::vector<int> corpus;
    int sep = 0;
    for (int f = 0; f < 12; ++f) {
        corpus.push_back(-(++sep));
        for (int k = 0; k < 4; ++k) {
            corpus.push_back(10);
            corpus.push_back(11);
        }
        corpus.push_back(30 + f);
    }
    for (int c = 0; c < 2; ++c) {
        corpus.push_back(-(++sep));
        for (int t = 20; t <= 25; ++t)
            corpus.push_back(t);
    }
    corpus.push_back(-(++sep));

    IrBpeModel m1 = trainIrBpe(corpus, 45, 8, 64);
    IrBpeModel m2 = trainIrBpe(corpus, 45, 8, 64);
    CHECK(!m1.merges.empty());
    CHECK(m1.merges == m2.merges); // deterministic
    CHECK((m1.merges[0] == std::pair<int, int>(10, 11)));

    std::vector<int> idiomSlice = { 10, 11, 10, 11, 10, 11, 10, 11 };
    std::vector<int> idiomLines = { 1, 1, 2, 2, 3, 3, 4, 4 };
    auto compressedIdiom = applyIrBpe(m1, idiomSlice, idiomLines);
    CHECK(compressedIdiom.size() <= 2); // 8 tokens of ubiquitous boilerplate collapsed to <=2 idiom tokens

    std::vector<int> rareSlice = { 20, 21, 22, 23, 24, 25 };
    std::vector<int> rareLines = { 10, 11, 12, 13, 14, 15 };
    auto compressedRare = applyIrBpe(m1, rareSlice, rareLines);
    CHECK(compressedRare.size() == 6); // 2-copy clone completely untouched
}

void dominantLineClusterPreventsGiantInlinedBoundingBoxes()
{
    // Simulate a repeat with 5 tokens at lines 10-14 and 1 stray caller line at 700 (gap > 50).
    std::vector<SimilarUnit> units = {
        makeUnit("a.cpp", { makeFunction("p q r s t u", { 10, 11, 12, 13, 14, 700 }) }),
        makeUnit("b.cpp", { makeFunction("p q r s t u", { 20, 21, 22, 23, 24, 900 }) }),
    };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 1);
    if (groups.size() == 1 && groups[0].occurrences.size() == 2) {
        CHECK(groups[0].occurrences[0].first == 10 && groups[0].occurrences[0].last == 14);
        CHECK(groups[0].occurrences[1].first == 20 && groups[0].occurrences[1].last == 24);
    }
}

void dropNestedGroupsCollapsesOffByOneJitterOverlaps()
{
    auto span = [](std::string file, int first, int last) {
        std::vector<int> lines;
        for (int line = first; line <= last; ++line)
            lines.push_back(line);
        return occurrenceAt(std::move(file), std::move(lines));
    };
    std::vector<SimilarGroup> groups = {
        SimilarGroup{ 300.0, 40, { span("a.cpp", 10, 20), span("b.cpp", 100, 110) } },
        SimilarGroup{ 280.0, 38, { span("a.cpp", 10, 21), span("b.cpp", 100, 111) } }, // off-by-1 jitter
        SimilarGroup{ 200.0, 30, { span("a.cpp", 40, 50), span("b.cpp", 200, 210) } }, // disjoint
    };
    auto kept = dropNestedGroups(groups);
    CHECK(kept.size() == 2);
    if (kept.size() == 2) {
        CHECK(kept[0].bits == 300.0);
        CHECK(kept[1].bits == 200.0);
    }
}

void relativeIncludeDirectoryAndBinaryTokenCacheWork()
{
    std::string dir = makeTempDir();
    std::string sub = dir + "sub/";
    std::filesystem::create_directories(pathFromUtf8(sub + "inc"));
    writeFixture(sub + "inc/cfg.h", "#define SCALE 7\n");
    writeFixture(sub + "u.cpp", R"(#include "cfg.h"
int compute(int x) { return x * SCALE + 3; }
)");
#ifdef _WIN32
    Strings flags = { "clang-cl.exe", "/nologo", "/clang:-std=c++23", "/Iinc", "/c", "u.cpp" };
#else
    Strings flags = { "clang++", "-std=c++23", "-Iinc", "-c", "u.cpp" };
#endif
    CompileCommand command{ sub, "u.cpp", flags };
    auto clang = findPinnedClang(command);
    CHECK(clang.has_value());
    if (!clang) {
        removeAll(dir);
        return;
    }
    // Run from a different working directory than command.directory: relative -Iinc must still
    // resolve.
    auto first = compileUnitTokens(*clang, command, true, dir, sub + "u.cpp");
    CHECK(first.has_value() && !first->fromCache && !first->functions.empty());
    // Binary .tok cache must exist and the huge intermediate .ll must be removed.
    bool sawTok = false;
    bool sawLl = false;
    for (const std::string& name : filesInDir(dir + "build/similar/")) {
        if (name.ends_with(".tok"))
            sawTok = true;
        if (name.ends_with(".ll"))
            sawLl = true;
    }
    CHECK(sawTok && !sawLl);

    auto second = compileUnitTokens(*clang, command, true, dir, sub + "u.cpp");
    CHECK(second.has_value() && second->fromCache);
    if (first && second && !first->functions.empty() && !second->functions.empty())
        CHECK(tokenTexts(first->functions[0]) == tokenTexts(second->functions[0]));

    // Updating the relatively-included header invalidates the .tok cache.
    writeFixture(sub + "inc/cfg.h", "#define SCALE 9\n");
    auto third = compileUnitTokens(*clang, command, true, dir, sub + "u.cpp");
    CHECK(third.has_value() && !third->fromCache);
    removeAll(dir);
}

void proactiveIntentSearchExtractsPolyglotFunctionsAndRanksByBm25()
{
    std::string cppHeader = R"(// Escapes Windows command line arguments per MSVC argv rules.
inline std::wstring quoteWinCommandArg(std::wstring_view arg)
{
    return escapeBackslashes(arg);
}
)";
    std::string jsFile = R"(// Formats elapsed milliseconds as human readable duration.
export function formatDurationMs(ms) {
    return renderFixed(ms / 1000.0);
}
)";
    std::string pyFile = R"(def parse_unsigned_int(text):
    """Parse a base-10 unsigned integer from ASCII digits."""
    return int(strip_digits(text))
)";
    auto cppFns = extractFileFunctions("include/win.hpp", cppHeader);
    auto jsFns = extractFileFunctions("ui/time.ts", jsFile);
    auto pyFns = extractFileFunctions("scripts/num.py", pyFile);
    CHECK(cppFns.size() == 1 && cppFns[0].name == "quoteWinCommandArg" && cppFns[0].lang == "cpp");
    CHECK(!cppFns.empty() && cppFns[0].comment.find("MSVC argv") != std::string::npos);
    CHECK(!cppFns.empty() && !cppFns[0].calls.empty() && cppFns[0].calls[0] == "escapeBackslashes");
    CHECK(jsFns.size() == 1 && jsFns[0].name == "formatDurationMs" && jsFns[0].lang == "js");
    CHECK(pyFns.size() == 1 && pyFns[0].name == "parse_unsigned_int" && pyFns[0].lang == "py");
    CHECK(!pyFns.empty() && pyFns[0].comment.find("base-10 unsigned integer") != std::string::npos);

    std::vector<IndexedFunction> all;
    all.insert(all.end(), cppFns.begin(), cppFns.end());
    all.insert(all.end(), jsFns.begin(), jsFns.end());
    all.insert(all.end(), pyFns.begin(), pyFns.end());

    auto hitWin = searchFunctionsByIntent(all, "escape windows command line argv", 5);
    CHECK(!hitWin.empty() && hitWin[0].fn.name == "quoteWinCommandArg");
    auto hitPy = searchFunctionsByIntent(all, "parse unsigned integer ascii", 5);
    CHECK(!hitPy.empty() && hitPy[0].fn.name == "parse_unsigned_int");

    // End-to-end CLI `--find` without compile_commands.json
    std::string dir = makeTempDir();
    std::filesystem::create_directories(pathFromUtf8(dir + "include"));
    writeFixture(dir + "include/win.hpp", cppHeader);
    writeFixture(dir + "num.py", pyFile);
    withCurrentDirectory(dir, [&] {
        Result found = runForge({ "similar", "--find", "escape windows argv", "--limit", "3" });
        CHECK(found.code == 0);
        JsonValue doc = parseOutput(found);
        const JsonValue* results = doc.get("results");
        CHECK(results != nullptr && results->isArray() && !results->arrVal.empty());
        if (results && !results->arrVal.empty())
            CHECK(results->arrVal[0].get("name")->strVal == "quoteWinCommandArg");

        Result pyOnly = runForge({ "similar", "--find", "unsigned integer", "--lang", "py" });
        CHECK(pyOnly.code == 0);
        JsonValue pyDoc = parseOutput(pyOnly);
        const JsonValue* pyRes = pyDoc.get("results");
        CHECK(pyRes != nullptr && pyRes->isArray() && pyRes->arrVal.size() == 1);
        if (pyRes && !pyRes->arrVal.empty())
            CHECK(pyRes->arrVal[0].get("lang")->strVal == "py");

        Result badLang = runForge({ "similar", "--find", "x", "--lang", "rust" });
        CHECK(badLang.code == 2);

        std::filesystem::create_directories(pathFromUtf8("nested/vendor"));
        writeFixture("nested/vendor/dep.hpp", cppHeader);
        writeFixture("include/generated.hpp", cppHeader);
        Result unfiltered = runForge({ "similar", "--find", "escape windows argv" });
        JsonValue unfilteredDoc = parseOutput(unfiltered);
        const auto* indexedAll = unfilteredDoc.get("indexedFiles");
        CHECK(unfiltered.code == 0 && indexedAll && indexedAll->intOr() == 4);

        Result excluded = runForge({ "similar", "--exclude", "vendor/", "--find", "escape windows argv",
                                     "--exclude=include/gen*.hpp", "--lang", "cpp" });
        CHECK(excluded.code == 0);
        JsonValue filtered = parseOutput(excluded);
        const auto* indexed = filtered.get("indexedFiles");
        CHECK(indexed && indexed->intOr() == 1);
        const auto* remaining = filtered.get("results");
        CHECK(remaining && remaining->isArray() && remaining->arrVal.size() == 1);
        if (remaining && remaining->arrVal.size() == 1) {
            const auto* file = remaining->arrVal[0].get("file");
            CHECK(file && file->strOr() == "include/win.hpp");
        }

        CHECK(runForge({ "similar", "--find", "x", "--exclude", "--lang", "cpp" }).code == 2);
        CHECK(runForge({ "similar", "--all", "--exclude", "vendor/" }).code == 2);
    });
    removeAll(dir);
}

void likeModeRanksEditedAndReorderedFunctionsByIrShingles()
{
    // Two functions sharing most IR 4-shingles (with an inserted block in the middle) vs an
    // unrelated control function.
    std::vector<SimilarUnit> units = {
        makeUnit("a.cpp", { IrFunction{ "orig", { { "t1", 10 }, { "t2", 11 }, { "t3", 12 }, { "t4", 13 }, { "t5", 14 }, { "t6", 15 }, { "t7", 16 }, { "t8", 17 } } } }),
        makeUnit("b.cpp", { IrFunction{ "edited", { { "t1", 30 }, { "t2", 31 }, { "t3", 32 }, { "t4", 33 }, { "extra", 34 }, { "t5", 35 }, { "t6", 36 }, { "t7", 37 }, { "t8", 38 } } },
                            IrFunction{ "other", { { "z1", 50 }, { "z2", 51 }, { "z3", 52 }, { "z4", 53 }, { "z5", 54 }, { "z6", 55 }, { "z7", 56 }, { "z8", 57 } } } }),
    };
    auto hits = findLikeFunctions(units, "a.cpp", 10, 17, 5);
    CHECK(hits.size() == 1);
    if (!hits.empty()) {
        CHECK(hits[0].file == "b.cpp" && hits[0].function == "edited");
        CHECK(hits[0].similarity > 0.15 && hits[0].sharedShingles == 2);
    }

    // End-to-end `--like` on the real scoreText / scoreRenamed / scoreEdited fixtures
    SimilarRepo repo = makeSimilarRepo();
    writeSimilarDatabase(repo, {});
    Region scoreReg = regionOf(repo.dir, "scoreText.cpp", "scoreText(");
    withCurrentDirectory(repo.dir, [&] {
        std::string arg = scoreReg.file + ":" + std::to_string(scoreReg.first) + "-" + std::to_string(scoreReg.last);
        Result likeRun = runForge({ "similar", "--like", arg, "--limit", "5" });
        CHECK(likeRun.code == 0);
        JsonValue doc = parseOutput(likeRun);
        const JsonValue* ranges = doc.get("ranges");
        CHECK(ranges && ranges->isArray() && ranges->arrVal.size() == 1);
        if (ranges && ranges->arrVal.size() == 1) {
            const JsonValue* sim = ranges->arrVal[0].get("similar");
            CHECK(sim && sim->isArray() && !sim->arrVal.empty());
            if (sim && !sim->arrVal.empty()) {
                std::string topFile = sim->arrVal[0].get("match")->get("file")->strVal;
                CHECK(topFile == "scoreRenamed.cpp" || topFile == "scoreEdited.cpp");
            }
        }
    });
    removeAll(repo.dir);
}

void dropNestedGroupsMidpointBucketMatchesNaiveOracle()
{
    auto naiveDrop = [](std::vector<SimilarGroup> groups) {
        std::sort(groups.begin(), groups.end(), [](const SimilarGroup& a, const SimilarGroup& b) {
            if (a.bits != b.bits)
                return a.bits > b.bits;
            if (a.tokens != b.tokens)
                return a.tokens > b.tokens;
            const auto& ao = a.occurrences.front();
            const auto& bo = b.occurrences.front();
            return std::tie(ao.file, ao.first, ao.last) < std::tie(bo.file, bo.first, bo.last);
        });
        auto holds = [](const SimilarOccurrence& big, const SimilarOccurrence& small) {
            if (big.file != small.file)
                return false;
            if (big.first <= small.first && small.last <= big.last)
                return true;
            int overlapStart = std::max(big.first, small.first);
            int overlapEnd = std::min(big.last, small.last);
            if (overlapEnd < overlapStart)
                return false;
            return (overlapEnd - overlapStart + 1) * 2 >= (small.last - small.first + 1);
        };
        std::vector<SimilarGroup> kept;
        for (SimilarGroup& g : groups) {
            bool nested = false;
            for (const SimilarGroup& k : kept) {
                if (k.bits <= g.bits)
                    continue;
                bool allHeld = std::all_of(g.occurrences.begin(), g.occurrences.end(), [&](const SimilarOccurrence& o) {
                    return std::any_of(k.occurrences.begin(), k.occurrences.end(),
                                       [&](const SimilarOccurrence& big) { return holds(big, o); });
                });
                if (allHeld) {
                    nested = true;
                    break;
                }
            }
            if (!nested)
                kept.push_back(std::move(g));
        }
        return kept;
    };

    std::mt19937 rng(424242);
    const std::vector<std::string> files = { "a.cpp", "b.cpp", "c.cpp" };
    std::vector<SimilarGroup> input;
    input.reserve(260);
    // Include boundary-crossing even/odd spans around bucket edges (63/64/65) and wide >1200-line
    // spans.
    input.push_back(SimilarGroup{ 500.0, 40, { { "a.cpp", 1, 1500, {} }, { "b.cpp", 10, 1400, {} } } });
    input.push_back(SimilarGroup{ 300.0, 20, { { "a.cpp", 60, 67, {} }, { "b.cpp", 120, 127, {} } } });
    input.push_back(SimilarGroup{ 250.0, 18, { { "a.cpp", 64, 67, {} }, { "b.cpp", 124, 127, {} } } });
    input.push_back(SimilarGroup{ 240.0, 18, { { "a.cpp", 62, 65, {} }, { "b.cpp", 122, 125, {} } } });
    for (int i = 0; i < 256; ++i) {
        double bits = 10.0 + static_cast<double>(rng() % 400);
        int tokens = 4 + static_cast<int>(rng() % 50);
        int occCount = 2 + static_cast<int>(rng() % 3);
        SimilarGroup g{ bits, tokens, {} };
        for (int o = 0; o < occCount; ++o) {
            const std::string& f = files[rng() % files.size()];
            int start = 1 + static_cast<int>(rng() % 220);
            int span = (i % 29 == 0) ? (1100 + static_cast<int>(rng() % 300)) : (static_cast<int>(rng() % 24));
            g.occurrences.push_back(SimilarOccurrence{ f, start, start + span, {} });
        }
        input.push_back(std::move(g));
    }

    auto expected = naiveDrop(input);
    auto actual = dropNestedGroups(input);
    CHECK(actual.size() == expected.size());
    std::size_t n = std::min(actual.size(), expected.size());
    for (std::size_t i = 0; i < n; ++i) {
        CHECK(actual[i].bits == expected[i].bits && actual[i].tokens == expected[i].tokens &&
              actual[i].occurrences.size() == expected[i].occurrences.size());
        for (std::size_t j = 0; j < std::min(actual[i].occurrences.size(), expected[i].occurrences.size()); ++j) {
            CHECK(actual[i].occurrences[j].file == expected[i].occurrences[j].file &&
                  actual[i].occurrences[j].first == expected[i].occurrences[j].first &&
                  actual[i].occurrences[j].last == expected[i].occurrences[j].last);
        }
    }
}

void persistentManifestAndShingleIndexHitRecoverAndInvalidate()
{
    SimilarRepo repo = makeSimilarRepo();
    std::filesystem::create_directories(repo.dir + "incFirst");
    std::filesystem::create_directories(repo.dir + "incSecond");
    writeFixture(repo.dir + "incSecond/tune.h", "#define TUNE_VAL 10\n");
    writeFixture(repo.dir + "incUse.cpp",
                 "#include <tune.h>\nint tunedA(int x) { int s = 0; for (int i = 0; i < x; ++i) s += (i * TUNE_VAL) ^ (s >> 1); return s; }\n"
                 "int tunedB(int y) { int t = 0; for (int j = 0; j < y; ++j) t += (j * TUNE_VAL) ^ (t >> 1); return t; }\n");
    std::vector<std::string> files;
    for (const std::string& name : filesInDir(repo.dir))
        if (name.ends_with(".cpp"))
            files.push_back(name);
    std::sort(files.begin(), files.end());
#ifdef _WIN32
    std::string flags = R"("clang-cl.exe", "/nologo", "/clang:-std=c++23", "/O2", "/MT", "/EHsc", "/Z7", "/IincFirst", "/IincSecond", "/c")";
#else
    std::string flags = R"("clang++", "-std=c++23", "-O2", "-IincFirst", "-IincSecond", "-c")";
#endif
    std::string db = "[";
    for (std::size_t i = 0; i < files.size(); ++i)
        db += std::string(i == 0 ? "" : ",") + "\n  {\"directory\": \"" + repo.root + "\", \"file\": \"" + files[i] +
              "\", \"arguments\": [" + flags + ", \"" + files[i] + "\"]}";
    db += "\n]\n";
    writeFixture(repo.root + "/compile_commands.json", db);

    Region scoreReg = regionOf(repo.dir, "scoreText.cpp", "scoreText(");
    std::string likeArg = scoreReg.file + ":" + std::to_string(scoreReg.first) + "-" + std::to_string(scoreReg.last);

    withCurrentDirectory(repo.dir, [&] {
        // 1. Cold --all populates manifest.bin and two-section groups.index; warm --all hits manifest + allSection.
        Result allCold = runForge({ "similar", "--all" });
        CHECK(allCold.code == 0);
        CHECK(std::filesystem::exists(repo.dir + "build/similar/manifest.bin"));
        Result allWarm = runForge({ "similar", "--all" });
        CHECK(allWarm.code == 0 && allWarm.out == allCold.out);
        CHECK(allWarm.err.find("clone index hit") != std::string::npos);

        // 2. Corrupted groups.index recovers cleanly even while manifest.bin is valid.
        writeFixture(repo.dir + "build/similar/groups.index", "truncated");
        Result allRecovered = runForge({ "similar", "--all" });
        CHECK(allRecovered.code == 0 && allRecovered.out == allCold.out);
        CHECK(allRecovered.err.find("clone index hit") == std::string::npos);

        // 3. Cold --like populates shingles.index; warm --like hits manifest + shingles.index with identical JSON.
        Result likeCold = runForge({ "similar", "--like", likeArg, "--limit", "5" });
        CHECK(likeCold.code == 0);
        CHECK(std::filesystem::exists(repo.dir + "build/similar/shingles.index"));
        Result likeWarm = runForge({ "similar", "--like", likeArg, "--limit", "5" });
        CHECK(likeWarm.code == 0 && likeWarm.out == likeCold.out);
        CHECK(likeWarm.err.find("shingle index hit") != std::string::npos);

        // 4. Corrupted shingles.index recovers cleanly with identical JSON.
        writeFixture(repo.dir + "build/similar/shingles.index", "corrupt shingles");
        Result likeRecovered = runForge({ "similar", "--like", likeArg, "--limit", "5" });
        CHECK(likeRecovered.code == 0 && likeRecovered.out == likeCold.out);
        CHECK(likeRecovered.err.find("shingle index hit") == std::string::npos);

        // Steps 5 and 6 read the summary's cache count, not "clone index hit": the canonical tokens
        // leave out integer constants, so a TUNE_VAL edit recompiles to the same tokens and the
        // token-keyed group index rightly hits again. A stale manifest would answer N of N.
        const std::string jobs = std::to_string(files.size() * 2);
        const std::string allFromCache = ": " + jobs + " of " + jobs + " compiles came from the cache";

        // 5. Dropping a shadowing header in incFirst invalidates manifest.bin even without touching any .cpp.
        writeFixture(repo.dir + "incFirst/tune.h", "#define TUNE_VAL 99\n");
        Result afterShadow = runForge({ "similar", "--all" });
        CHECK(afterShadow.code == 0 && afterShadow.out == allCold.out);
        CHECK(afterShadow.err.find(allFromCache) == std::string::npos);

        // 6. A same-length overwrite of a header right after a run recompiles exactly the unit that
        // includes it (its two passes).
        Result warmBeforeEdit = runForge({ "similar", "--all" });
        CHECK(warmBeforeEdit.code == 0 && warmBeforeEdit.err.find(allFromCache) != std::string::npos);
        writeFixture(repo.dir + "incFirst/tune.h", "#define TUNE_VAL 77\n");
        Result afterRapidEdit = runForge({ "similar", "--all" });
        CHECK(afterRapidEdit.code == 0 && afterRapidEdit.out == allCold.out);
        CHECK(afterRapidEdit.err.find(": " + std::to_string(files.size() * 2 - 2) + " of " + jobs +
                                      " compiles came from the cache") != std::string::npos);
    });
    removeAll(repo.dir);
}

int runSimilarTests()
{
    int before = checks;
    int beforeFailed = failures;
    aGroupsBitsAreTheInformationOfItsTokens();
    aRareTokenOutweighsACommonOne();
    aOneLineLoweringDoesNotOutrankDistributedEvidence();
    aRepeatDoesNotCrossFromOneFunctionToTheNext();
    occurrencesSharingALineAreOnePlace();
    tokensWithoutALineAddNoBits();
    aGroupNeedsAtLeastFourTokensAndIsReportedOnce();
    occurrencesWithTheSameFileAndLinesAreOne();
    anOccurrenceIsTheNonZeroLinesOfItsTokens();
    aRegionFoundByBothPassesIsOneGroupWithTheHigherBits();
    coverageIsByTheLineSetNotTheSpan();
    aNestedGroupIsDroppedFromTheAudit();
    similarArgumentsAreCheckedAndNamed();
    similarNeedsACompileDatabaseAtTheRepositoryRoot();
    thePinnedClangFindsTheLabelledPairsAndRanksNoControlAboveThem();
    similarChangedExplicitFilesAndBrokenUnits();
    similarExplainAlignsSourceAndIrForOnlyTheSelectedUnits();
    similarBaseOnlyMatchesBranchCodeAgainstExistingCode();
    floatAndHexConstantsAreNormalizedInCanonicalTokens();
    irBpeCompressesFrequentIdiomsAndLeavesRareClonesIntact();
    dominantLineClusterPreventsGiantInlinedBoundingBoxes();
    dropNestedGroupsCollapsesOffByOneJitterOverlaps();
    dropNestedGroupsMidpointBucketMatchesNaiveOracle();
    relativeIncludeDirectoryAndBinaryTokenCacheWork();
    proactiveIntentSearchExtractsPolyglotFunctionsAndRanksByBm25();
    likeModeRanksEditedAndReorderedFunctionsByIrShingles();
    persistentManifestAndShingleIndexHitRecoverAndInvalidate();
    std::fprintf(stderr, "similar: %d checks, %d failures\n", checks - before, failures - beforeFailed);
    return failures == beforeFailed ? 0 : 1;
}

// --- forge keys: schema references, key paths, libclang and parsing a unit (keys design, "The
// contract", "Command"). Fixtures are in toolkit/fixtures/keys/. ---

std::shared_ptr<const JsonValue> keysDocument(std::string_view text)
{
    auto parsed = parseJson(text);
    CHECK(parsed.has_value());
    return std::make_shared<const JsonValue>(parsed ? std::move(*parsed) : JsonValue());
}

// The key set pointer reaches in the schema text, or an empty one after a failed check.
KeySet keysOf(std::string_view schema, std::string_view pointer)
{
    auto set = keySetFromDocument(keysDocument(schema), KeysReference{ "s.json", std::string(pointer) });
    CHECK(set.has_value());
    return set ? std::move(*set) : KeySet();
}

// The named error pointer gives in the schema text, or "" after a failed check that it is one.
std::string keysError(std::string_view schema, std::string_view pointer)
{
    auto set = keySetFromDocument(keysDocument(schema), KeysReference{ "s.json", std::string(pointer) });
    CHECK(!set.has_value());
    return set ? std::string() : set.error();
}

bool verdictIs(const KeyVerdict& verdict, KeyVerdict::Kind kind, std::string_view detail)
{
    return verdict.kind == kind && verdict.detail == detail;
}

#define CHECK_KEY(set, key, kind, detail) CHECK(verdictIs(checkKey(set, key), KeyVerdict::Kind::kind, detail))

void keysAnnotationIsParsedOrIgnored()
{
    auto reference = parseKeysAnnotation("forge.keys:solver.json#/properties");
    CHECK(reference.has_value() && reference->has_value());
    if (reference && *reference) {
        CHECK((*reference)->kind == KeysAnnotation::Kind::keys);
        CHECK((*reference)->reference.file == "solver.json");
        CHECK((*reference)->reference.pointer == "/properties");
    }
    auto other = parseKeysAnnotation("other.tool:solver.json#/properties");
    CHECK(other.has_value() && !other->has_value());
    auto empty = parseKeysAnnotation("");
    CHECK(empty.has_value() && !empty->has_value());
    auto noHash = parseKeysAnnotation("forge.keys:solver.json");
    CHECK(!noHash && noHash.error() == "annotation \"forge.keys:solver.json\" has no '#' between the file and the pointer");
    auto noPointer = parseKeysAnnotation("forge.keys:solver.json#");
    CHECK(!noPointer && noPointer.error() == "annotation \"forge.keys:solver.json#\" has an empty pointer");
    auto noFile = parseKeysAnnotation("forge.keys:#/properties");
    CHECK(!noFile && noFile.error() == "annotation \"forge.keys:#/properties\" has an empty file");
    // The object rule takes the reference as `forge.keys:` does, with the same errors; parameterOf
    // takes the number of an argument.
    auto object = parseKeysAnnotation("forge.keys.object:objects.json#/properties");
    CHECK(object.has_value() && object->has_value());
    if (object && *object) {
        CHECK((*object)->kind == KeysAnnotation::Kind::object);
        CHECK((*object)->reference.file == "objects.json");
        CHECK((*object)->reference.pointer == "/properties");
    }
    auto objectNoHash = parseKeysAnnotation("forge.keys.object:objects.json");
    CHECK(!objectNoHash && objectNoHash.error() == "annotation \"forge.keys.object:objects.json\" has no '#' between the file and the pointer");
    auto parameterOf = parseKeysAnnotation("forge.keys.parameterOf:12");
    CHECK(parameterOf.has_value() && parameterOf->has_value());
    if (parameterOf && *parameterOf) {
        CHECK((*parameterOf)->kind == KeysAnnotation::Kind::parameterOf);
        CHECK((*parameterOf)->index == 12);
    }
    for (const char* text : { "forge.keys.parameterOf:", "forge.keys.parameterOf:x", "forge.keys.parameterOf:-1", "forge.keys.parameterOf:1 " }) {
        auto notNumber = parseKeysAnnotation(text);
        CHECK(!notNumber && notNumber.error() == "annotation \"" + std::string(text) + "\" has an index that is not a number");
    }
    auto tooLarge = parseKeysAnnotation("forge.keys.parameterOf:1000000000");
    CHECK(!tooLarge && tooLarge.error() == "annotation \"forge.keys.parameterOf:1000000000\" has an index too large to name a parameter");
    auto largest = parseKeysAnnotation("forge.keys.parameterOf:999999999");
    CHECK(largest.has_value() && largest->has_value() && (*largest)->index == 999999999);
    // A class's key set takes a reference as `forge.keys:` does; a class key takes nothing.
    auto classSet = parseKeysAnnotation("forge.keys.class:solver.json#/properties");
    CHECK(classSet.has_value() && classSet->has_value());
    if (classSet && *classSet) {
        CHECK((*classSet)->kind == KeysAnnotation::Kind::classSet);
        CHECK((*classSet)->reference.file == "solver.json");
        CHECK((*classSet)->reference.pointer == "/properties");
    }
    auto classSetNoHash = parseKeysAnnotation("forge.keys.class:solver.json");
    CHECK(!classSetNoHash && classSetNoHash.error() == "annotation \"forge.keys.class:solver.json\" has no '#' between the file and the pointer");
    auto classKey = parseKeysAnnotation("forge.keys.classKey");
    CHECK(classKey.has_value() && classKey->has_value() && (*classKey)->kind == KeysAnnotation::Kind::classKey);
    for (const char* text : { "forge.keys.classKey:solver.json#/properties", "forge.keys.classKeys" }) {
        auto trailing = parseKeysAnnotation(text);
        CHECK(!trailing && trailing.error() == "annotation \"" + std::string(text) + "\" has text after forge.keys.classKey");
    }
}

void jsonPointerDecodesEscapesInTheOrderOfRfc6901()
{
    auto document = keysDocument(R"({"a/b":1,"c~d":2,"~1":3,"e":[10,20],"f":{"":4}})");
    auto valueAt = [&](std::string_view pointer) -> std::int64_t {
        auto reached = resolveJsonPointer(*document, pointer);
        CHECK(reached.has_value());
        return reached ? (*reached)->intOr(-1) : -1;
    };
    CHECK(valueAt("/a~1b") == 1);
    CHECK(valueAt("/c~0d") == 2);
    // "~01" is the two characters "~1": decoding "~0" before "~1" would give "/".
    CHECK(valueAt("/~01") == 3);
    CHECK(valueAt("/e/0") == 10);
    CHECK(valueAt("/e/1") == 20);
    CHECK(valueAt("/f/") == 4);
    auto whole = resolveJsonPointer(*document, "");
    CHECK(whole.has_value() && *whole == document.get());

    auto error = [&](std::string_view pointer) {
        auto reached = resolveJsonPointer(*document, pointer);
        CHECK(!reached.has_value());
        return reached ? std::string() : reached.error();
    };
    CHECK(error("/zz") == "pointer \"/zz\" reaches nothing at \"zz\"");
    CHECK(error("/e/2") == "pointer \"/e/2\" reaches nothing at \"2\"");
    CHECK(error("/e/01") == "pointer \"/e/01\" reaches nothing at \"01\"");
    CHECK(error("/e/x") == "pointer \"/e/x\" reaches nothing at \"x\"");
    CHECK(error("e") == "pointer \"e\" does not start with '/'");
    CHECK(error("/a~2") == "pointer \"/a~2\" has a '~' not followed by 0 or 1");
    CHECK(error("/a~") == "pointer \"/a~\" has a '~' not followed by 0 or 1");
}

void jsonPointerFollowsLocalRefsAndNamesCyclesAndOtherFiles()
{
    auto document = keysDocument(R"({
        "$defs": {"leaf": {"v": 7}, "alias": {"$ref": "#/$defs/leaf"}},
        "atTarget": {"$ref": "#/$defs/alias"},
        "midPointer": {"$ref": "#/$defs/leaf"},
        "inArray": [{"$ref": "#/$defs/leaf"}],
        "cycleA": {"$ref": "#/cycleB"}, "cycleB": {"$ref": "#/cycleA"},
        "self": {"$ref": "#/self"},
        "elsewhere": {"$ref": "other.json#/y"},
        "dangling": {"$ref": "#/nope"}})");
    auto valueAt = [&](std::string_view pointer) -> std::int64_t {
        auto reached = resolveJsonPointer(*document, pointer);
        CHECK(reached.has_value());
        const JsonValue* v = reached ? (*reached)->get("v") : nullptr;
        return v != nullptr ? v->intOr(-1) : -1;
    };
    CHECK(valueAt("/atTarget") == 7);
    CHECK(valueAt("/midPointer") == 7);
    CHECK(valueAt("/inArray/0") == 7);
    // A $ref met before the last token is followed and the pointer goes on through what it reaches.
    auto through = resolveJsonPointer(*document, "/midPointer/v");
    CHECK(through.has_value() && (*through)->intVal == 7);
    auto errorAt = [&](std::string_view pointer) {
        auto reached = resolveJsonPointer(*document, pointer);
        CHECK(!reached.has_value());
        return reached ? std::string() : reached.error();
    };
    CHECK(errorAt("/cycleA") == "$ref cycle through \"#/cycleB\"");
    CHECK(errorAt("/self") == "$ref cycle through \"#/self\"");
    CHECK(errorAt("/elsewhere") == "$ref to another file (\"other.json#/y\")");
    CHECK(errorAt("/dangling") == "pointer \"/nope\" reaches nothing at \"nope\"");
}

void aKeySetIsAPropertiesObjectOrAnArrayOfStrings()
{
    KeySet paths = keysOf(R"({"properties": {"a": {}, "b": true}})", "/properties");
    CHECK(paths.paths && paths.properties != nullptr && paths.values.empty());
    KeySet values = keysOf(R"({"e": ["cg", "gmres"]})", "/e");
    CHECK(!values.paths && values.properties == nullptr);
    CHECK((values.values == Strings{ "cg", "gmres" }));
    CHECK(keysOf(R"({"e": []})", "/e").values.empty());
    // A local $ref at the target reaches what it points at.
    CHECK(keysOf(R"({"$defs": {"names": ["x"]}, "e": {"$ref": "#/$defs/names"}})", "/e").values.size() == 1);

    CHECK(keysError(R"({"properties": {}})", "/nope") == "s.json#/nope: pointer \"/nope\" reaches nothing at \"nope\"");
    CHECK(keysError(R"({"t": "x"})", "/t") == "s.json#/t: reaches a string, neither a properties object nor an array of strings");
    CHECK(keysError(R"({"t": 3})", "/t") == "s.json#/t: reaches a number, neither a properties object nor an array of strings");
    CHECK(keysError(R"({"t": null})", "/t") == "s.json#/t: reaches null, neither a properties object nor an array of strings");
    CHECK(keysError(R"({"s": {"type": "object", "properties": {}}})", "/s") ==
          "s.json#/s: reaches an object that is not a properties object (member \"type\" is a string, not a schema)");
    CHECK(keysError(R"({"e": ["a", 1]})", "/e") == "s.json#/e: element 1 is a number, not a string");
    CHECK(keysError(R"({"x": {"$ref": "other.json#/y"}})", "/x") == "s.json#/x: $ref to another file (\"other.json#/y\")");
    CHECK(keysError(R"({"properties": {"a": {"$ref": "#/properties/a"}}})", "/properties") ==
          "s.json#/properties: $ref cycle through \"#/properties/a\"");
}

void aPropertyNameWithADotIsRejectedWhereverItIsReached()
{
    CHECK(keysError(R"({"properties": {"a.b": {}}})", "/properties") ==
          "s.json#/properties: property name \"a.b\" contains '.', which a key path cannot reach (at /properties)");
    CHECK(keysError(R"({"properties": {"a": {"properties": {"b.c": {}}}}})", "/properties") ==
          "s.json#/properties: property name \"b.c\" contains '.', which a key path cannot reach (at /properties/a/properties)");
    CHECK(keysError(R"({"$defs": {"d": {"properties": {"x.y": {}}}}, "properties": {"a": {"$ref": "#/$defs/d"}}})", "/properties") ==
          "s.json#/properties: property name \"x.y\" contains '.', which a key path cannot reach (at /$defs/d/properties)");
    // Dots in schema keywords and in enum values are not property names.
    KeySet fine = keysOf(R"({"properties": {"a": {"enum": ["x.y"], "description": "v1.2", "properties": {"b": {}}}}})", "/properties");
    CHECK_KEY(fine, "a.b", valid, "");
    // A recursive schema reaches itself again and is not a cycle.
    KeySet recursive = keysOf(R"({"$defs": {"n": {"properties": {"child": {"$ref": "#/$defs/n"}, "v": {}}}},
                                 "properties": {"root": {"$ref": "#/$defs/n"}}})",
                              "/properties");
    CHECK_KEY(recursive, "root.child.child.v", valid, "");
    // A property behind a reference to another file cannot be walked, and is not an error to load.
    KeySet foreign = keysOf(R"({"properties": {"a": {"$ref": "other.json#/x"}}})", "/properties");
    CHECK_KEY(foreign, "a", valid, "");
}

void aKeyIsAPathThroughNestedProperties()
{
    KeySet set = keysOf(R"({
        "$defs": {"tolerance": {"properties": {"absolute": {}, "relative": {}}}},
        "properties": {
            "solver": {"properties": {
                "method": {"enum": ["cg", "gmres"]},
                "linear": {"properties": {"tol": {"type": "number"}, "maxIterations": {}}},
                "tol": {"$ref": "#/$defs/tolerance"}}},
            "mesh": {"type": "object", "additionalProperties": true, "properties": {"cells": {}}},
            "leaf": {"type": "number"}}})",
                        "/properties");
    CHECK_KEY(set, "solver.linear.tol", valid, "");
    CHECK_KEY(set, "solver.linear.maxIterations", valid, "");
    CHECK_KEY(set, "solver", valid, "");
    CHECK_KEY(set, "solver.linear", valid, "");
    CHECK_KEY(set, "leaf", valid, "");
    CHECK_KEY(set, "slover", notValid, "slover");
    CHECK_KEY(set, "solver.lnear.tol", notValid, "lnear");
    CHECK_KEY(set, "solver.linear.tool", notValid, "tool");
    CHECK_KEY(set, "solver.linear.tol.extra", notValid, "extra");
    CHECK_KEY(set, "leaf.extra", notValid, "extra");
    CHECK_KEY(set, "solver.method.cg", notValid, "cg");
    CHECK_KEY(set, "solver.", notValid, "");
    // Through a local $ref at a level of the walk.
    CHECK_KEY(set, "solver.tol.absolute", valid, "");
    CHECK_KEY(set, "solver.tol.abs", notValid, "abs");
    // additionalProperties: true does not admit a name the schema does not declare.
    CHECK_KEY(set, "mesh.cells", valid, "");
    CHECK_KEY(set, "mesh.extra", notValid, "extra");
}

void aWalkReachingAConstructItCannotEvaluateIsUncheckedAndNamesIt()
{
    for (const char* construct : { "allOf", "anyOf", "oneOf", "not", "patternProperties", "if", "then", "else", "dependentSchemas", "items" }) {
        KeySet set = keysOf(std::string(R"({"properties": {"a": {")") + construct + R"(": [], "properties": {"b": {}}}}})", "/properties");
        CHECK_KEY(set, "a.b", unchecked, construct);
        CHECK_KEY(set, "a", valid, "");
    }
    KeySet foreign = keysOf(R"({"properties": {"a": {"$ref": "other.json#/x"}}})", "/properties");
    CHECK_KEY(foreign, "a.b", unchecked, "$ref to another file");
    // A construct in a branch no key walks through leaves the other keys checked.
    KeySet others = keysOf(R"({"properties": {"ok": {"properties": {"x": {}}},
                                              "other": {"allOf": [{}], "properties": {"y": {}}}}})",
                           "/properties");
    CHECK_KEY(others, "ok.x", valid, "");
    CHECK_KEY(others, "ok.z", notValid, "z");
    CHECK_KEY(others, "other", valid, "");
    CHECK_KEY(others, "other.y", unchecked, "allOf");
}

void anEnumValueIsMatchedWholeAndNeverSplit()
{
    KeySet set = keysOf(R"({"e": ["cg", "bicgstab.fast"]})", "/e");
    CHECK_KEY(set, "cg", valid, "");
    CHECK_KEY(set, "bicgstab.fast", valid, "");
    CHECK_KEY(set, "bicgstab", notValid, "bicgstab");
    CHECK_KEY(set, "bicgstab.fast.x", notValid, "bicgstab.fast.x");
    CHECK_KEY(set, "fast", notValid, "fast");
}

void keySetsLoadFromFilesBesideTheDeclaration()
{
    std::string directory = fixturesDirectory() + "keys";
    auto solver = loadKeySet(KeysReference{ "solver.json", "/properties" }, directory);
    CHECK(solver.has_value());
    if (solver) {
        CHECK_KEY(*solver, "solver.tol.absolute", valid, "");
        CHECK_KEY(*solver, "solver.tol.absolut", notValid, "absolut");
        CHECK_KEY(*solver, "mesh.cells", valid, "");
    }
    auto method = loadKeySet(KeysReference{ "solver.json", "/properties/solver/properties/method/enum" }, directory);
    CHECK(method.has_value());
    if (method) {
        CHECK_KEY(*method, "bicgstab.fast", valid, "");
        CHECK_KEY(*method, "bicgstab", notValid, "bicgstab");
    }

    // lerna.json is SchemaStore's published schema for lerna, unchanged (schemastoreLicense.txt).
    auto lerna = loadKeySet(KeysReference{ "lerna.json", "/properties" }, directory);
    CHECK(lerna.has_value());
    if (lerna) {
        CHECK_KEY(*lerna, "npmClient", valid, "");
        CHECK_KEY(*lerna, "command.publish.message", valid, "");
        CHECK_KEY(*lerna, "command.publish", valid, "");
        CHECK_KEY(*lerna, "command.publish.mesage", notValid, "mesage");
        CHECK_KEY(*lerna, "command.nope", notValid, "nope");
        CHECK_KEY(*lerna, "npmClientArg", notValid, "npmClientArg");
        CHECK_KEY(*lerna, "workspaces.first", unchecked, "items");
        CHECK_KEY(*lerna, "command.publish.ignoreChanges.x", unchecked, "anyOf");
    }

    auto missing = loadKeySet(KeysReference{ "absent.json", "/properties" }, directory);
    CHECK(!missing && missing.error().starts_with("cannot read ") && missing.error().find("absent.json") != std::string::npos);
    std::string temp = makeTempDir();
    writeFixture(temp + "bad.json", "{ not json");
    auto bad = loadKeySet(KeysReference{ "bad.json", "/properties" }, temp);
    CHECK(!bad && bad.error() == temp + "bad.json is not valid JSON");
    removeAll(temp);
}

void libclangIsFoundInThePinnedLlvmAndItsVersionChecked()
{
#ifdef _WIN32
    CHECK(libClangPath("C:\\Users\\x\\AppData\\Local") ==
          "C:\\Users\\x\\AppData\\Local\\toolchains\\llvm-" + std::string(clangFormatVersion) + "\\bin\\libclang.dll");
#else
    CHECK(libClangPath("/home/x/.cache") ==
          "/home/x/.cache/toolchains/llvm-" + std::string(clangFormatVersion) + "/lib/libclang.so." + std::string(clangFormatVersion));
#endif
    CHECK(libClangPath("").empty());

    CHECK(checkLibClangVersion("clang version 23.1.1 (https://github.com/llvm/llvm-project abc)", "23.1.1").has_value());
    auto older = checkLibClangVersion("clang version 22.1.0 (x)", "23.1.1");
    CHECK(!older && older.error() == "libclang reports \"clang version 22.1.0 (x)\", not LLVM 23.1.1");
    auto garbage = checkLibClangVersion("not a version", "23.1.1");
    CHECK(!garbage && garbage.error() == "libclang reports \"not a version\", not LLVM 23.1.1");
}

// The pinned LLVM's libclang, loaded once for the tests that parse; null after a failed check.
const LibClang* pinnedLibClang()
{
    static LibClangHandle library = [] {
        auto loaded = loadLibClang(libClangPath(toolchainCacheRoot()), clangFormatVersion);
        CHECK(loaded.has_value());
        if (!loaded)
            std::fprintf(stderr, "%s\n", loaded.error().c_str());
        return loaded ? std::move(*loaded) : LibClangHandle();
    }();
    return library.get();
}

void libclangLoadsFromTheCacheAndNamesWhatIsWrong()
{
    std::string path = libClangPath(toolchainCacheRoot());
    auto loaded = loadLibClang(path, clangFormatVersion);
    CHECK(loaded.has_value());
    if (loaded) {
        CHECK(libClangVersion(**loaded).find(clangFormatVersion) != std::string::npos);
        CHECK(checkLibClangVersion(libClangVersion(**loaded), clangFormatVersion).has_value());
    }
    // loadLibClang checks the version it was asked for.
    auto wrong = loadLibClang(path, "1.2.3");
    CHECK(!wrong && wrong.error().starts_with(path + ": libclang reports \"") && wrong.error().ends_with("\", not LLVM 1.2.3"));

    std::string temp = makeTempDir();
    auto missing = loadLibClang(temp + "libclang.dll", clangFormatVersion);
    CHECK(!missing && missing.error().starts_with("cannot load libclang from " + temp + "libclang.dll (") &&
          missing.error().ends_with("); bash toolkit/fetchLlvm.sh puts LLVM " + std::string(clangFormatVersion) + " in the toolchain cache"));
    removeAll(temp);

    // A real library that is not libclang: the first function forge needs is the one named.
#ifdef _WIN32
    const char* system = "kernel32.dll";
#else
    const char* system = "libm.so.6";
#endif
    auto notClang = loadLibClang(system, clangFormatVersion);
    CHECK(!notClang && notClang.error() == std::string(system) + " lacks the function clang_getClangVersion, so it is not libclang");
}

void libclangArgumentsDropTheCompilerAndTheSourceAndAddForgesOwn()
{
    CompileCommand gcc{ "/d", "a.c", { "clang", "-Iinc", "-c", "a.c", "-DX" } };
    CHECK((libClangArguments(gcc) == Strings{ "-Iinc", "-c", "-DX", "-DFORGE_KEYS", "-working-directory", "/d" }));
    CompileCommand cl{ "/d", "a.cpp", { "C:\\llvm\\bin\\Clang-CL.EXE", "/c", "/Iinc", "a.cpp" } };
    CHECK((libClangArguments(cl) ==
           Strings{ "--driver-mode=cl", "/c", "/Iinc", "-DFORGE_KEYS", "/clang:-working-directory=/d" }));
    // The source path is recognised however the database spells it, and another file is kept.
    CompileCommand absolute{ "/d", "a.c", { "clang", "/d/a.c", "b.c" } };
    CHECK((libClangArguments(absolute) == Strings{ "b.c", "-DFORGE_KEYS", "-working-directory", "/d" }));
    CompileCommand fileAbsolute{ "/d", "/d/a.c", { "clang", "a.c" } };
    CHECK((libClangArguments(fileAbsolute) == Strings{ "-DFORGE_KEYS", "-working-directory", "/d" }));
    // A build that makes warnings errors must not do so here: the flags libclang adds itself draw
    // warnings in cl mode (forge's own database has /WX).
    CompileCommand strict{ "/d", "a.c", { "clang", "-Werror", "-Werror=unused", "-Wall", "-c", "a.c" } };
    CHECK((libClangArguments(strict) == Strings{ "-Wall", "-c", "-DFORGE_KEYS", "-working-directory", "/d" }));
    CompileCommand strictCl{ "/d", "a.cpp", { "clang-cl.exe", "/WX", "/W4", "/clang:-Werror", "/c", "a.cpp" } };
    CHECK((libClangArguments(strictCl) == Strings{ "--driver-mode=cl", "/W4", "/c", "-DFORGE_KEYS", "/clang:-working-directory=/d" }));
    CompileCommand depOut{ "/d", "a.c", { "clang", "-Iinc", "-MD", "-MF", "obj/a.o.d", "-c", "a.c", "-o", "obj/a.o" } };
    CHECK((libClangArguments(depOut) == Strings{ "-Iinc", "-c", "-DFORGE_KEYS", "-working-directory", "/d" }));
#ifdef _WIN32
    // Windows paths ignore case, so a database spelling the file in another case still names the
    // unit.
    CompileCommand otherCase{ "C:/D", "a.c", { "clang", "c:/d/A.C" } };
    CHECK((libClangArguments(otherCase) == Strings{ "-DFORGE_KEYS", "-working-directory", "C:/D" }));
#endif
}

// A unit of toolkit/fixtures/keys/, compiled as a database in that directory would.
CompileCommand keysUnit(std::string file, std::vector<std::string> arguments, std::string compiler = "clang")
{
    arguments.insert(arguments.begin(), std::move(compiler));
    arguments.push_back(file);
    return CompileCommand{ fixturesDirectory() + "keys", std::move(file), std::move(arguments) };
}

void aCleanUnitParsesAndFailuresAreNamedWithTheirLocation()
{
    const LibClang* library = pinnedLibClang();
    if (library == nullptr)
        return;
    // Standard headers resolve (libclang finds clang's resource directory beside the library), and
    // FORGE_KEYS is defined: both units #error without it.
    CHECK(parseUnit(*library, keysUnit("clean.c", { "-c" })).has_value());
    CHECK(parseUnit(*library, keysUnit("clean.cpp", { "-std=c++20", "-c" })).has_value());

    std::string syntax = fixturesDirectory() + "keys/syntax.c";
    auto broken = parseUnit(*library, keysUnit("syntax.c", { "-c" }));
    CHECK(!broken && broken.error().starts_with(syntax + ":3:") && broken.error().find(": error: ") != std::string::npos);

    auto missing = parseUnit(*library, keysUnit("absent.c", { "-c" }));
    CHECK(!missing && missing.error() == fixturesDirectory() + "keys/absent.c: libclang could not parse the unit (error code 1)");
}

void relativePathsResolveAgainstTheDatabaseDirectoryAndClStyleIsRecognised()
{
    const LibClang* library = pinnedLibClang();
    if (library == nullptr)
        return;
    // -Iinclude is relative to the database's directory, not to the tests' working directory.
    CHECK(parseUnit(*library, keysUnit("relative.c", { "-Iinclude", "-c" })).has_value());
    auto without = parseUnit(*library, keysUnit("relative.c", { "-c" }));
    CHECK(!without && without.error().find("relativeHeader.h") != std::string::npos);

    // /D and /I are cl flags only in cl mode, which the compiler's name decides.
    CHECK(parseUnit(*library, keysUnit("clStyle.cpp", { "/c", "/Iinclude", "/DCL_DEFINE", "/std:c++20" }, "C:\\llvm\\bin\\clang-cl.exe")).has_value());
    // /WX does not turn the warnings libclang draws itself into errors (2026-10-27, Windows: it
    // did, for every unit of forge's own database).
    CHECK(parseUnit(*library, keysUnit("clStyle.cpp", { "/c", "/WX", "/Iinclude", "/DCL_DEFINE", "/std:c++20" }, "C:\\llvm\\bin\\clang-cl.exe")).has_value());
}

// Checks a unit of toolkit/fixtures/keys/ and renders what checkUnit found as forge keys prints it
// (formatKeysFinding, paths relative to the fixtures) and a line of counts. cpp: the unit is C++20,
// not C. A unit that does not parse renders its error.
std::string keysReport(const std::string& file, bool cpp)
{
    static KeysSchemaCache cache;
    auto parsed = parseUnit(*pinnedLibClang(), keysUnit(file, cpp ? std::vector<std::string>{ "-std=c++20", "-c" } : std::vector<std::string>{ "-c" }));
    if (!parsed)
        return "parse failed: " + parsed.error() + "\n";
    KeysUnitResult result = checkUnit(**parsed, cache);
    std::string report;
    for (const KeysFinding& finding : result.findings)
        report += formatKeysFinding(finding, fixturesDirectory() + "keys");
    return report + "annotated " + std::to_string(result.annotatedParameters.size()) + ", calls checked " + std::to_string(result.callsChecked.size()) + "\n";
}

// Checks that a report is the expected one, printing both when it is not.
void checkReport(const std::string& actual, const std::string& expected, int line)
{
    if (actual != expected)
        std::fprintf(stderr, "--- actual\n%s--- expected\n%s---\n", actual.c_str(), expected.c_str());
    check(actual == expected, "keys report", __FILE__, line);
}

#define CHECK_REPORT(actual, expected) checkReport(actual, expected, __LINE__)

void aCallTableRowIsCheckedAgainstItsSetInCAndInCpp()
{
    if (pinnedLibClang() == nullptr)
        return;
    // The rows are one header compiled both ways, so the two reports are the same.
    const char* rows = R"keys(callTableRows.h:17:23: error: "solvr.tol" is not in solver.json#/properties (segment "solvr")
callTableRows.h:20:23: error: "solvr.tol" is not in solver.json#/properties (segment "solvr")
callTableRows.h:5:17: note: the key is written here
callTableRows.h:21:5: error: "solvr.method" is not in solver.json#/properties (segment "solvr")
callTableRows.h:6:43: note: the key is written here
callTableRows.h:23:23: error: "solver.metod" is not in solver.json#/properties (segment "metod")
callTableRows.h:25:23: unchecked: not a constant
callTableRows.h:26:23: unchecked: not a constant
annotated 1, calls checked 9
)keys";
    CHECK_REPORT(keysReport("callTable.c", false), rows);
    CHECK_REPORT(keysReport("callTable.cpp", true), rows);
    // Two classes with a method of one name, one reached through a reference, and an unannotated
    // overload.
    CHECK_REPORT(keysReport("methods.cpp", true), R"keys(methods.cpp:15:16: error: "cells" is not in solver.json#/properties/solver/properties
methods.cpp:17:15: error: "tol" is not in solver.json#/properties/mesh/properties
methods.cpp:20:15: error: "cells" is not in solver.json#/properties/solver/properties
annotated 2, calls checked 6
)keys");
}

void aKeyIsFoldedThroughConstantsConditionalsAndStringObjects()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("fold.c", false), R"keys(fold.c:25:16: unchecked: not a constant
fold.c:26:16: unchecked: not a constant
fold.c:28:16: error: "typo" is not in sets.json#/mode
fold.c:29:16: error: "typo" is not in sets.json#/mode
fold.c:30:16: error: "typo1" is not in sets.json#/mode
fold.c:30:16: error: "typo2" is not in sets.json#/mode
fold.c:31:16: unchecked: not a constant
fold.c:33:16: error: "typo" is not in sets.json#/mode
fold.c:35:16: unchecked: not a constant
fold.c:36:16: unchecked: not a constant
fold.c:37:16: error: "typo" is not in sets.json#/mode
fold.c:38:16: unchecked: not a constant (not a narrow string literal)
fold.c:39:16: error: "typo" is not in sets.json#/mode
fold.c:40:16: error: "fa" is not in sets.json#/mode
fold.c:41:16: unchecked: not a constant
fold.c:42:16: unchecked: not a constant
fold.c:43:16: unchecked: not a constant
fold.c:49:20: error: "typo" is not in sets.json#/mode
fold.c:50:20: unchecked: not a constant
annotated 1, calls checked 15
)keys");
    CHECK_REPORT(keysReport("fold.cpp", true), R"keys(fold.cpp:21:16: error: "typo" is not in sets.json#/mode
fold.cpp:22:16: error: "typo" is not in sets.json#/mode
fold.cpp:25:16: error: "typo" is not in sets.json#/mode
fold.cpp:27:16: error: "typo" is not in sets.json#/mode
fold.cpp:28:16: error: "typo" is not in sets.json#/mode
fold.cpp:29:16: unchecked: not a constant
fold.cpp:30:16: unchecked: not a constant
fold.cpp:31:16: unchecked: not a constant
fold.cpp:32:16: unchecked: not a constant
fold.cpp:33:16: error: "typo" is not in sets.json#/mode
fold.cpp:35:16: unchecked: not a constant
fold.cpp:36:16: unchecked: not a constant
fold.cpp:37:14: error: "typo" is not in sets.json#/mode
fold.cpp:39:14: error: "typo" is not in sets.json#/mode
fold.cpp:40:14: unchecked: not a constant
fold.cpp:45:24: unchecked: not a constant
fold.cpp:47:20: error: "typo" is not in sets.json#/mode
annotated 3, calls checked 15
)keys");
}

void aCallBeforeItsDeclarationAndEveryAnnotationOnAParameterAreSeen()
{
    if (pinnedLibClang() == nullptr)
        return;
    // early and late are annotated after the first calls; another tool's annotation sits before or
    // after forge's; a later redeclaration without the annotation keeps it.
    CHECK_REPORT(keysReport("declOrder.c", false), R"keys(declOrder.c:14:14: error: "typo" is not in sets.json#/mode
declOrder.c:15:13: error: "typo" is not in sets.json#/mode
declOrder.c:16:11: error: "typo" is not in sets.json#/mode
declOrder.c:17:16: error: "typo" is not in sets.json#/mode
declOrder.c:18:19: error: "typo" is not in sets.json#/mode
declOrder.c:31:14: error: "typo" is not in sets.json#/mode
declOrder.c:32:13: error: "typo" is not in sets.json#/mode
annotated 5, calls checked 8
)keys");
}

void conflictingReferencesAndParametersThatAreNotStringsAreErrors()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("conflict.c", false),
                 R"keys(conflict.c:6:24: error: parameter 2 of twice has two different forge.keys references, sets.json#/a and sets.json#/b
conflict.c:7:46: error: parameter 1 of sameParameter has two different forge.keys references, sets.json#/a and sets.json#/b
conflict.c:10:17: error: forge.keys on a parameter of type "int", which is not a narrow string (const char*, char*, std::string or std::string_view)
conflict.c:11:11: error: forge.keys on a parameter of type "const wchar_t *", which is not a narrow string (const char*, char*, std::string or std::string_view)
conflict.c:12:15: error: forge.keys on a parameter of type "const char **", which is not a narrow string (const char*, char*, std::string or std::string_view)
conflict.c:13:16: error: annotation "forge.keys:sets.json" has no '#' between the file and the pointer
conflict.c:14:17: error: sets.json#/a/0: reaches a string, neither a properties object nor an array of strings
conflict.c:21:14: error: "typo" is not in sets.json#/a
annotated 4, calls checked 1
)keys");
    // Along an override chain, and the types the contract accepts beside the ones it does not.
    CHECK_REPORT(keysReport("invalid.cpp", true),
                 R"keys(invalid.cpp:11:16: error: parameter 1 of clash has two different forge.keys references, sets.json#/a and sets.json#/b
invalid.cpp:17:17: error: forge.keys on a parameter of type "const std::wstring &", which is not a narrow string (const char*, char*, std::string or std::string_view)
invalid.cpp:18:11: error: forge.keys on a parameter of type "const std::vector<std::string> &", which is not a narrow string (const char*, char*, std::string or std::string_view)
annotated 5, calls checked 0
)keys");
    // The read error is the platform's, so only its place and the file are checked.
    std::string missing = keysReport("missing.c", false);
    CHECK(missing.starts_with("missing.c:3:18: error: cannot read ") && missing.find("absent.json") != std::string::npos &&
          missing.ends_with("annotated 1, calls checked 0\n"));
}

void aReferenceThatIsNotCalledLosesItsRule()
{
    if (pinnedLibClang() == nullptr)
        return;
    // A stored pointer and an address taken lose the rule; libclang does not resolve a callee in
    // parentheses, so `(setMode)(...)` is reported as lost too, never passed silently.
    CHECK_REPORT(keysReport("ruleLost.c", false),
                 R"keys(ruleLost.c:3:36: unchecked: rule lost: setMode has forge.keys but is used here other than as the callee of a call
ruleLost.c:7:40: unchecked: rule lost: setMode has forge.keys but is used here other than as the callee of a call
ruleLost.c:9:16: error: "typo" is not in sets.json#/mode
ruleLost.c:10:6: unchecked: rule lost: setMode has forge.keys but is used here other than as the callee of a call
annotated 1, calls checked 1
)keys");
    // std::bind and a member pointer lose the rule; make_unique and emplace_back are the stated
    // limit.
    CHECK_REPORT(keysReport("bind.cpp", true),
                 R"keys(bind.cpp:14:34: unchecked: rule lost: set has forge.keys but is used here other than as the callee of a call
bind.cpp:15:46: unchecked: rule lost: set has forge.keys but is used here other than as the callee of a call
bind.cpp:20:11: error: "typo" is not in sets.json#/a
annotated 2, calls checked 1
)keys");
}

void aSchemaPathIsRelativeToTheDeclarationAndNotToTheMacro()
{
    if (pinnedLibClang() == nullptr)
        return;
    // MODE_KEY is defined in macros/, beside a sets.json that holds only "decoy".
    CHECK_REPORT(keysReport("macroDir.c", false), R"keys(macroDir.c:8:18: error: "decoy" is not in sets.json#/mode
annotated 1, calls checked 2
)keys");
}

void anOperatorCallsObjectIsNotAnArgument()
{
    if (pinnedLibClang() == nullptr)
        return;
    // Two parameters with different sets, so an argument checked against the next parameter's set
    // fails both ways; a variadic method with one argument too many is not an operator.
    CHECK_REPORT(keysReport("operators.cpp", true), R"keys(operators.cpp:15:7: error: "typoA" is not in sets.json#/a
operators.cpp:16:14: error: "typoB" is not in sets.json#/b
operators.cpp:18:7: error: "inB" is not in sets.json#/a
operators.cpp:19:19: error: "typoB" is not in sets.json#/b
operators.cpp:21:9: error: "inA" is not in sets.json#/plus
operators.cpp:23:17: error: "typo" is not in sets.json#/b
annotated 7, calls checked 10
)keys");
}

void anOverrideAndItsBaseShareTheirRule()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("overrides.cpp", true), R"keys(overrides.cpp:21:16: error: "typo" is not in sets.json#/base
overrides.cpp:23:23: error: "typo" is not in sets.json#/derived
overrides.cpp:25:23: error: "typo" is not in sets.json#/derived
annotated 2, calls checked 5
)keys");
}

void aDefaultArgumentIsCheckedOnceAtItsDeclaration()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("defaults.cpp", true), R"keys(defaults.cpp:4:76: error: "typoDefault" is not in sets.json#/mode
defaults.cpp:8:59: error: "typo" is not in sets.json#/mode
defaults.cpp:9:37: error: "typoSplit" is not in sets.json#/mode
defaults.cpp:15:22: error: "explicit" is not in sets.json#/mode
annotated 4, calls checked 1
)keys");
}

void callsInTemplatesAreCheckedOrReportedUnresolved()
{
    if (pinnedLibClang() == nullptr)
        return;
    // Constructors, static methods and templates with plain arguments resolve; a call with a
    // dependent argument is known by its name only.
    CHECK_REPORT(keysReport("templates.cpp", true), R"keys(templates.cpp:19:18: error: "typo" is not in sets.json#/ctor
templates.cpp:21:28: error: "typo2" is not in sets.json#/ctor
templates.cpp:23:14: error: "typo" is not in sets.json#/a
templates.cpp:25:11: error: "typo" is not in sets.json#/a
templates.cpp:28:13: error: "typo" is not in sets.json#/b
templates.cpp:29:16: error: "typo" is not in sets.json#/b
templates.cpp:36:5: unchecked: call to member cannot be resolved here and a function of that name has forge.keys; its keys are not checked
templates.cpp:37:5: unchecked: call to place cannot be resolved here and a function of that name has forge.keys; its keys are not checked
templates.cpp:39:5: unchecked: call to put cannot be resolved here and a function of that name has forge.keys; its keys are not checked
templates.cpp:40:14: error: "typoPlain" is not in sets.json#/a
templates.cpp:46:14: error: "typoNever" is not in sets.json#/a
annotated 5, calls checked 12
)keys");
}

void aUnitWithoutAnnotatedParametersHasNoFindings()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("clean.c", false), "annotated 0, calls checked 0\n");
    CHECK_REPORT(keysReport("clean.cpp", true), "annotated 0, calls checked 0\n");
}

void anObjectKeyNamesAnObjectAndAHandleTakesTheParametersOfItsObject()
{
    if (pinnedLibClang() == nullptr)
        return;
    // The rows are one header compiled both ways; C++ adds the references, a static local and a
    // handle built from a call.
    const char* rows = R"keys(handlesRows.h:17:18: unchecked: "solver.far" in objects.json#/properties: its schema cannot be read: $ref to another file ("other.json#/far")
handlesRows.h:18:18: error: "solver.tolerance" is not an object in objects.json#/properties
handlesRows.h:19:18: error: "solver.nothing" is not in objects.json#/properties (segment "nothing")
handlesRows.h:20:18: error: "logLevel" is not an object in objects.json#/properties
handlesRows.h:21:18: error: "solver.flag" is not an object in objects.json#/properties
handlesRows.h:22:18: unchecked: "solver.mixed" in objects.json#/properties: its type is an array holding "object" and another type
handlesRows.h:29:22: error: "tolerance" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:30:22: error: "logLevel" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:31:22: error: "solver" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:32:22: error: "basis" is not a parameter of solver.gmres in objects.json#/properties (it is an object)
handlesRows.h:33:22: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:34:22: error: "basis.size" is not a parameter of solver.gmres in objects.json#/properties (a parameter is one name, not a path)
handlesRows.h:36:39: error: "restart" is not a parameter of solver in objects.json#/properties
handlesRows.h:38:44: error: "anything" is not a parameter of solver.free in objects.json#/properties
handlesRows.h:39:44: unchecked: "size" in solver.wide of objects.json#/properties: the walk reaches allOf
handlesRows.h:41:36: error: "restart" is not a parameter of mesh in objects.json#/properties
handlesRows.h:42:36: error: "cells" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:43:22: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:48:15: unchecked: handle is a function parameter
handlesRows.h:49:15: unchecked: handle is a global or static variable
handlesRows.h:50:15: unchecked: handle is a member
handlesRows.h:51:15: unchecked: handle comes from a call to plainCreate, which has no object rule
handlesRows.h:52:15: unchecked: handle is not a call or a local variable
handlesRows.h:55:15: unchecked: handle is written in the function
handlesRows.h:60:15: unchecked: handle's address is taken
handlesRows.h:62:34: unchecked: not a constant
handlesRows.h:63:15: unchecked: handle created from a key that is not a constant
handlesRows.h:65:34: error: "solver.nothing" is not in objects.json#/properties (segment "nothing")
handlesRows.h:66:15: unchecked: handle created from an invalid key
handlesRows.h:68:36: unchecked: "solver.mixed" in objects.json#/properties: its type is an array holding "object" and another type
handlesRows.h:69:15: unchecked: handle created from a key that cannot be checked
handlesRows.h:72:15: unchecked: handle variable has no initializer
handlesRows.h:75:22: unchecked: not a constant
handlesRows.h:76:15: unchecked: handle is a function parameter
handlesRows.h:80:22: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:86:11: unchecked: handle is written in the function
handlesRows.h:91:11: unchecked: handle is written in the function
handlesRows.h:95:11: unchecked: handle is written in the function
handlesRows.h:99:11: unchecked: handle is written in the function
handlesRows.h:103:18: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:104:19: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handlesRows.h:111:18: error: "solver.method" is not an object in solver.json#/properties
handlesRows.h:114:34: error: "maxIterations" is not a parameter of solver.tol in solver.json#/properties
handlesRows.h:116:34: error: "absolute" is not a parameter of solver.linear in solver.json#/properties
handlesRows.h:119:17: error: "version" is not an object in lerna.json#/properties
handlesRows.h:122:23: error: "mesage" is not a parameter of command.publish in lerna.json#/properties
)keys";
    CHECK_REPORT(keysReport("handles.c", false), std::string(rows) + "annotated 8, calls checked 59\n");
    CHECK_REPORT(keysReport("handles.cpp", true), std::string(R"keys(handles.cpp:9:78: unchecked: default key of a forge.keys.parameterOf parameter: no handle to check it against
handles.cpp:15:15: unchecked: handle is bound to a non-const reference
handles.cpp:19:31: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handles.cpp:23:15: unchecked: handle is bound to a non-const reference
handles.cpp:27:15: unchecked: handle is bound to a non-const reference
handles.cpp:30:15: unchecked: handle is a global or static variable
handles.cpp:33:24: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
handles.cpp:36:37: unchecked: not a constant
handles.cpp:37:15: unchecked: handle created from a key that is not a constant
)keys") + rows + "annotated 9, calls checked 67\n");
}

void anAnnotationOnObjectsAndHandlesThatCannotWorkIsAnErrorAtTheAnnotation()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("objectErrors.c", false), R"keys(objectErrors.c:3:30: error: forge.keys.parameterOf:2 is past the 2 parameters of indexPast
objectErrors.c:4:32: error: forge.keys.parameterOf:1 names the parameter it annotates
objectErrors.c:5:30: error: annotation "forge.keys.parameterOf:x" has an index that is not a number
objectErrors.c:6:34: error: annotation "forge.keys.parameterOf:-1" has an index that is not a number
objectErrors.c:7:31: error: annotation "forge.keys.parameterOf:" has an index that is not a number
objectErrors.c:8:36: error: forge.keys on a parameter of type "int", which is not a narrow string (const char*, char*, std::string or std::string_view)
objectErrors.c:9:17: error: forge.keys.object on objectVoid, which returns void, so there is no handle
objectErrors.c:10:79: error: objectTwice has two forge.keys.object parameters, 1 and 2
objectErrors.c:11:18: error: sets.json#/mode: reaches an array of strings, not a properties object, which forge.keys.object needs
objectErrors.c:12:20: error: annotation "forge.keys.object:objects.json" has no '#' between the file and the pointer
objectErrors.c:13:24: error: forge.keys on a parameter of type "int", which is not a narrow string (const char*, char*, std::string or std::string_view)
objectErrors.c:14:62: error: parameter 1 of objectAndKeys has two different forge.keys references, object objects.json#/properties and objects.json#/properties
objectErrors.c:20:22: error: parameter 1 of objectConflict has two different forge.keys references, object objects.json#/properties and object solver.json#/properties
objectErrors.c:24:45: error: parameter 3 of setConflict has two different forge.keys references, parameterOf 0 and parameterOf 1
objectErrors.c:29:22: error: "logLevel" is not an object in objects.json#/properties
objectErrors.c:30:31: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
annotated 8, calls checked 3
)keys");
}

void anObjectRuleAndAHandleRuleFollowOverridesOperatorsAndMethods()
{
    if (pinnedLibClang() == nullptr)
        return;
    CHECK_REPORT(keysReport("objectMethods.cpp", true), R"keys(objectMethods.cpp:14:35: error: both has two forge.keys.object parameters, 1 and 2
objectMethods.cpp:27:24: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
objectMethods.cpp:28:22: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
objectMethods.cpp:29:39: error: "logLevel" is not an object in objects.json#/properties
objectMethods.cpp:32:28: error: "restart" is not a parameter of solver in objects.json#/properties
objectMethods.cpp:36:16: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
objectMethods.cpp:37:8: error: "logLevel" is not an object in objects.json#/properties
objectMethods.cpp:39:15: error: "restrat" is not a parameter of solver.gmres in objects.json#/properties
annotated 8, calls checked 14
)keys");
}

void aClassKeyIsCheckedAgainstTheKeySetOfTheObjectsStaticClass()
{
    if (pinnedLibClang() == nullptr)
        return;
    // The class is the object's as written (through `.`, `->`, parentheses and an operator call's
    // argument 0), or the enclosing method's for an implicit this (in a lambda too) and a member's
    // initialiser's class; its own set wins, else each path through its bases stops at the first
    // annotated class, and one set reached twice is one set. An instantiation's bases are its own
    // (Mixin<MeshTag>); a template's dependent base is not known.
    CHECK_REPORT(keysReport("classKeys.cpp", true), R"keys(classKeys.cpp:8:50: unchecked: default key of a forge.keys.classKey parameter: no object to check it against
classKeys.cpp:9:27: unchecked: Configurable has no forge.keys.class key set, nor has any of its bases
classKeys.cpp:16:28: error: "method" is not in solver.json#/properties/mesh/properties
classKeys.cpp:31:25: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:35:25: unchecked: base B of Mixin cannot be resolved, so its key set is unknown
classKeys.cpp:41:9: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:42:15: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:43:31: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:51:16: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:53:15: error: "method" is not in solver.json#/properties/mesh/properties
classKeys.cpp:54:15: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:56:14: error: "method" is not in sets.json#/mode
classKeys.cpp:57:14: unchecked: Both has 2 key sets: solver.json#/properties/solver/properties from SolverTag, solver.json#/properties/mesh/properties from MeshTag
classKeys.cpp:58:14: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:59:14: unchecked: Configurable has no forge.keys.class key set, nor has any of its bases
classKeys.cpp:60:20: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:61:16: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:62:12: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:64:16: error: "cells" is not in solver.json#/properties/solver/properties
classKeys.cpp:65:15: error: "method" is not in solver.json#/properties/mesh/properties
annotated 4, calls checked 19
)keys");
}

void aClassKeyOrKeySetThatCannotWorkIsAnErrorAtTheAnnotation()
{
    if (pinnedLibClang() == nullptr)
        return;
    // A class key needs an object: a free function, a constructor and a static method have none. A
    // class whose set is in error, or which has two, leaves its calls unchecked. An annotation on a
    // forward declaration reaches the definition and is reported once.
    CHECK_REPORT(keysReport("classKeyErrors.cpp", true), R"keys(classKeyErrors.cpp:3:19: error: forge.keys.classKey on a parameter of freeFunction, which is not a non-static method, so there is no object to take a key set from
classKeyErrors.cpp:5:12: error: forge.keys.classKey on a parameter of Errors, which is not a non-static method, so there is no object to take a key set from
classKeyErrors.cpp:6:23: error: forge.keys.classKey on a parameter of fixed, which is not a non-static method, so there is no object to take a key set from
classKeyErrors.cpp:7:20: error: forge.keys.class on a parameter of misplaced: it belongs on a class
classKeyErrors.cpp:8:31: error: parameter 1 of both has two different forge.keys references, classKey and sets.json#/mode
classKeyErrors.cpp:11:8: error: forge.keys on the class OnClass: it belongs on a parameter
classKeyErrors.cpp:12:41: error: class Twice has two different forge.keys.class references, sets.json#/mode and sets.json#/a
classKeyErrors.cpp:13:8: error: sets.json#/nothing: pointer "/nothing" reaches nothing at "nothing"
classKeyErrors.cpp:15:8: error: sets.json#/nothing: pointer "/nothing" reaches nothing at "nothing"
classKeyErrors.cpp:20:15: unchecked: Twice has 2 key sets: sets.json#/mode from Twice, sets.json#/a from Twice
classKeyErrors.cpp:21:16: unchecked: the forge.keys.class annotation of Broken is in error
classKeyErrors.cpp:23:18: unchecked: the forge.keys.class annotation of Declared is in error
annotated 2, calls checked 1
)keys");
}

// A temporary git repository for `forge keys`: the fixtures named in copied, the files in written
// (name, text), and a compile_commands.json with absolute paths listing units in order.
struct KeysRepo {
    std::string dir;
    std::string root;
};

// repo's compile_commands.json, one entry per unit in order: absolute paths, the flags given for
// the unit after the compiler, then -c and the unit.
void writeKeysDatabase(const KeysRepo& repo, const std::vector<std::pair<std::string, std::vector<std::string>>>& units)
{
    JsonWriter json;
    json.beginArray();
    for (const auto& [unit, flags] : units) {
        std::string path = repo.root + "/" + unit;
        json.beginObject().key("directory").string(repo.root).key("file").string(path).key("arguments").beginArray().string("clang");
        if (unit.ends_with(".cpp"))
            json.string("-std=c++20");
        for (const std::string& flag : flags)
            json.string(flag);
        json.string("-c").string(path).endArray().endObject();
    }
    json.endArray();
    writeFixture(repo.root + "/compile_commands.json", json.text() + "\n");
}

KeysRepo makeKeysRepo(const std::vector<std::string>& copied, const std::vector<std::pair<std::string, std::string>>& written, const std::vector<std::string>& units)
{
    KeysRepo repo;
    repo.dir = makeTempDir();
    for (const std::string& name : copied) {
        auto bytes = readFile(fixturesDirectory() + "keys/" + name);
        CHECK(bytes.has_value());
        if (bytes)
            writeFixture(repo.dir + name, *bytes);
    }
    for (const auto& [name, text] : written) {
        std::filesystem::create_directories(std::filesystem::path(repo.dir + name).parent_path());
        writeFixture(repo.dir + name, text);
    }
    runGit(repo.dir, { "-c", "core.autocrlf=false", "init", "-q" }, __LINE__);
    repo.root = std::string(trim(runGit(repo.dir, { "rev-parse", "--show-toplevel" }, __LINE__)));
    std::vector<std::pair<std::string, std::vector<std::string>>> flagged;
    for (const std::string& unit : units)
        flagged.push_back({ unit, {} });
    writeKeysDatabase(repo, flagged);
    return repo;
}

// `forge keys args...` run in repo's folder.
Result runKeys(const KeysRepo& repo, std::vector<std::string_view> args)
{
    args.insert(args.begin(), "keys");
    Result result;
    withCurrentDirectory(repo.dir, [&] { result = runForge(args); });
    return result;
}

// The stderr summary line (keys design, "Command") for the counts. cached: the units taken from the
// cache.
std::string keysSummary(int units, int annotated, int calls, int notInSet, int unchecked, int errors, int cached = 0)
{
    return "forge keys: " + std::to_string(units) + " units (" + std::to_string(cached) + " from the cache), " + std::to_string(annotated) + " annotated parameters, " + std::to_string(calls) +
           " calls checked, " + std::to_string(notInSet) + " keys not in their set, " + std::to_string(unchecked) + " unchecked, " +
           std::to_string(errors) + " errors\n";
}

// The first lines of every unit: forgeKey.h's macro and a setMode whose key is one of sets.json's
// "mode" strings.
const std::string keysPrelude = "#include \"forgeKey.h\"\n\nvoid setMode(int unused, FORGE_KEY(\"sets.json#/mode\") const char* mode);\n\n";

const std::vector<std::string> keysSupport = { "forgeKey.h", "sets.json" };

void aTypoIsPrintedWithItsLocationAndFailsTheRun()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fast\");\n    setMode(0, \"fsat\");\n}\n" } }, { "typo.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out == "typo.c:8:16: error: \"fsat\" is not in sets.json#/mode\n");
    CHECK(r.err == "forge keys: 1 of 1: typo.c\n" + keysSummary(1, 1, 2, 1, 0, 0));
    removeAll(repo.dir);
}

void aCleanUnitPrintsNothingAndPasses()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "ok.c", keysPrelude + "void ok(void)\n{\n    setMode(0, \"fast\");\n}\n" } }, { "ok.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 0);
    CHECK(r.out.empty());
    CHECK(r.err.ends_with(keysSummary(1, 1, 1, 0, 0, 0)));
    removeAll(repo.dir);
}

void anUncheckedPlaceIsPrintedAndDoesNotFailTheRun()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "unchecked.c", keysPrelude + "void unchecked(const char* runtime)\n{\n    setMode(0, runtime);\n}\n" } }, { "unchecked.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 0);
    CHECK(r.out == "unchecked.c:7:16: unchecked: not a constant\n");
    CHECK(r.err.ends_with(keysSummary(1, 1, 0, 0, 1, 0)));
    removeAll(repo.dir);
}

void aKeyWrittenInAMacroBodyGetsANoteAtItsSpelling()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "macro.c", keysPrelude + "#define SLOW_MODE() setMode(0, \"slwo\")\n\nvoid macro(void)\n{\n    SLOW_MODE();\n}\n" } }, { "macro.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out == "macro.c:9:5: error: \"slwo\" is not in sets.json#/mode\nmacro.c:5:32: note: the key is written here\n");
    removeAll(repo.dir);
}

void aCallInAHeaderIsReportedOncePerRun()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "common.h", keysPrelude + "static inline void shared(void)\n{\n    setMode(0, \"slwo\");\n}\n" },
                                   { "unitA.c", "#include \"common.h\"\n" },
                                   { "unitB.c", "#include \"common.h\"\n" } },
                                 { "unitA.c", "unitB.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out == "common.h:7:16: error: \"slwo\" is not in sets.json#/mode\n");
    // The header's parameter and call are one each, not one per unit including it (keys design,
    // "Command"); a run from the cache says the same.
    CHECK(r.err.ends_with(keysSummary(2, 1, 1, 1, 0, 0)));
    Result again = runKeys(repo, {});
    CHECK(again.code == 1);
    CHECK(again.out == r.out);
    CHECK(again.err.ends_with(keysSummary(2, 1, 1, 1, 0, 0, 2)));
    removeAll(repo.dir);
}

void anUnparsableUnitIsAnErrorAndTheRestAreStillChecked()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "bad.c", "int broken = ;\n" }, { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fast\");\n    setMode(0, \"fsat\");\n}\n" } },
                                 { "bad.c", "typo.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out == "typo.c:8:16: error: \"fsat\" is not in sets.json#/mode\n");
    CHECK(r.err.find("\nbad.c:1:14: error: expected expression\n") != std::string::npos);
    CHECK(r.err.ends_with(keysSummary(2, 1, 2, 1, 0, 1)));
    removeAll(repo.dir);
}

void aSchemaErrorAtAnAnnotationGoesToStderr()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "schema.c", "#include \"forgeKey.h\"\n\nvoid setThing(FORGE_KEY(\"sets.json#/nope\") const char* key);\n" } }, { "schema.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err.find("\nschema.c:3:15: error: sets.json#/nope: pointer \"/nope\" reaches nothing at \"nope\"\n") != std::string::npos);
    CHECK(r.err.ends_with(keysSummary(1, 1, 0, 0, 0, 1)));
    removeAll(repo.dir);
}

void aRunWithoutAnyAnnotatedParameterIsAnError()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo({ "clean.c" }, {}, { "clean.c" });
    Result r = runKeys(repo, {});
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err.find("forge keys: no parameter carries forge.keys: is the codebase's macro defined when FORGE_KEYS is?\n") != std::string::npos);
    CHECK(r.err.ends_with(keysSummary(1, 0, 0, 0, 0, 1)));
    removeAll(repo.dir);
}

void pathsNameTheUnitsToCheckAndAnUnknownPathIsAnError()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fsat\");\n}\n" },
                                   { "unchecked.c", keysPrelude + "void unchecked(const char* runtime)\n{\n    setMode(0, runtime);\n}\n" } },
                                 { "typo.c", "unchecked.c" });
    Result one = runKeys(repo, { "unchecked.c" });
    CHECK(one.code == 0);
    CHECK(one.out == "unchecked.c:7:16: unchecked: not a constant\n");
    CHECK(one.err.ends_with(keysSummary(1, 1, 0, 0, 1, 0)));
    Result both = runKeys(repo, { "typo.c", "unchecked.c" });
    CHECK(both.code == 1);
    CHECK(both.out == "typo.c:7:16: error: \"fsat\" is not in sets.json#/mode\nunchecked.c:7:16: unchecked: not a constant\n");
    Result absent = runKeys(repo, { "absent.c" });
    CHECK(absent.code == 1);
    CHECK(absent.out.empty());
    CHECK(absent.err == "forge keys: absent.c: not a unit in compile_commands.json\n");
    removeAll(repo.dir);
}

void aMissingLibclangIsTheRunsError()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport, { { "ok.c", keysPrelude + "void ok(void)\n{\n    setMode(0, \"fast\");\n}\n" } }, { "ok.c" });
    // Points the toolchain cache at an empty folder for the one run.
    std::string empty = makeTempDir();
#ifdef _WIN32
    const char* variable = "LOCALAPPDATA";
#else
    const char* variable = "XDG_CACHE_HOME";
#endif
    std::optional<std::string> saved = getEnvVar(variable);
#ifdef _WIN32
    _putenv_s(variable, empty.c_str());
#else
    setenv(variable, empty.c_str(), 1);
#endif
    Result r = runKeys(repo, {});
#ifdef _WIN32
    _putenv_s(variable, saved ? saved->c_str() : "");
#else
    if (saved)
        setenv(variable, saved->c_str(), 1);
    else
        unsetenv(variable);
#endif
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err.starts_with("forge keys: cannot load libclang from " + empty));
    CHECK(r.err.find("fetchLlvm.sh") != std::string::npos);
    CHECK(r.err.find(" units (") == std::string::npos);
    removeAll(empty);
    removeAll(repo.dir);
}

// err with the number of units from the cache removed from its summary, so that a run with a cache
// and a run without compare.
std::string withoutCacheCount(std::string err)
{
    std::size_t open = err.find(" units (");
    std::size_t close = err.find(" from the cache)", open);
    if (open != std::string::npos && close != std::string::npos)
        err.erase(open + 8, close - open - 8);
    return err;
}

// Runs forge keys on repo as a user's next run goes, then once more with build/keys deleted, and
// checks that the first took exactly cached of units from the cache and printed and counted what
// the second did (keys design, "Tests, written first"). Leaves the cache as the second run made it.
void checkAgainstAFreshRun(const KeysRepo& repo, int units, int cached, int line)
{
    Result warm = runKeys(repo, {});
    removeAll(repo.root + "/build/keys/");
    Result fresh = runKeys(repo, {});
    if (warm.out != fresh.out || withoutCacheCount(warm.err) != withoutCacheCount(fresh.err))
        std::fprintf(stderr, "--- from the cache\n%s%s--- fresh\n%s%s---\n", warm.out.c_str(), warm.err.c_str(), fresh.out.c_str(), fresh.err.c_str());
    check(warm.code == fresh.code && warm.out == fresh.out && withoutCacheCount(warm.err) == withoutCacheCount(fresh.err), "a cached run equals a fresh one",
          __FILE__, line);
    std::string expected = " " + std::to_string(units) + " units (" + std::to_string(cached) + " from the cache), ";
    check(warm.err.find(expected) != std::string::npos, "the units taken from the cache", __FILE__, line);
    if (warm.err.find(expected) == std::string::npos)
        std::fprintf(stderr, "wanted%s in:\n%s", expected.c_str(), warm.err.c_str());
    check(fresh.err.find(" units (0 from the cache), ") != std::string::npos, "a fresh run takes nothing from the cache", __FILE__, line);
}

#define CHECK_AGAINST_FRESH(repo, units, cached) checkAgainstAFreshRun(repo, units, cached, __LINE__)

void aSecondRunWithNothingChangedTakesEveryUnitFromTheCache()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fsat\");\n}\n" },
                                   { "unchecked.c", keysPrelude + "void unchecked(const char* runtime)\n{\n    setMode(0, runtime);\n}\n" },
                                   { "ok.c", keysPrelude + "void ok(void)\n{\n    setMode(0, \"fast\");\n}\n" } },
                                 { "typo.c", "unchecked.c", "ok.c" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 1);
    CHECK(first.out == "typo.c:7:16: error: \"fsat\" is not in sets.json#/mode\nunchecked.c:7:16: unchecked: not a constant\n");
    CHECK(first.err.ends_with(keysSummary(3, 1, 2, 1, 1, 0, 0)));
    Result second = runKeys(repo, {});
    CHECK(second.code == 1);
    CHECK(second.out == first.out);
    CHECK(second.err.ends_with(keysSummary(3, 1, 2, 1, 1, 0, 3)));
    removeAll(repo.dir);
}

void aChangedHeaderRechecksOnlyTheUnitsThatIncludeIt()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string own = keysPrelude + "void own(void)\n{\n    setMode(0, \"slow\");\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "common.h", keysPrelude + "static inline void shared(void)\n{\n    setMode(0, \"fast\");\n}\n" },
                                   { "a.c", "#include \"common.h\"\n" },
                                   { "b.c", "#include \"common.h\"\n" },
                                   { "c.c", own } },
                                 { "a.c", "b.c", "c.c" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/common.h", keysPrelude + "static inline void shared(void)\n{\n    setMode(0, \"slwo\");\n}\n");
    CHECK_AGAINST_FRESH(repo, 3, 1);
    Result changed = runKeys(repo, {});
    CHECK(changed.out == "common.h:7:16: error: \"slwo\" is not in sets.json#/mode\n");
    // The unit's own file is one of the files its key covers.
    writeFixture(repo.root + "/c.c", keysPrelude + "void own(void)\n{\n    setMode(0, \"slwo\");\n}\n");
    CHECK_AGAINST_FRESH(repo, 3, 2);
    removeAll(repo.dir);
}

void aChangedSchemaRechecksOnlyTheUnitsThatReachedIt()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string call = "void f(void)\n{\n    setMode(0, \"slow\");\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "other.json", R"({"mode": ["fast", "slow"]})" },
                                   { "a.c", keysPrelude + call },
                                   { "b.c", "#include \"forgeKey.h\"\n\nvoid setMode(int unused, FORGE_KEY(\"other.json#/mode\") const char* mode);\n\n" + call },
                                   { "c.c", keysPrelude + call } },
                                 { "a.c", "b.c", "c.c" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/other.json", R"({"mode": ["fast"]})");
    CHECK_AGAINST_FRESH(repo, 3, 2);
    Result changed = runKeys(repo, {});
    CHECK(changed.out == "b.c:7:16: error: \"slow\" is not in other.json#/mode\n");
    // A schema file two units reach is in the key of both, though a run reads it once.
    writeFixture(repo.root + "/sets.json", R"({"mode": ["fast"]})");
    CHECK_AGAINST_FRESH(repo, 3, 1);
    Result both = runKeys(repo, {});
    CHECK(both.out == "a.c:7:16: error: \"slow\" is not in sets.json#/mode\nb.c:7:16: error: \"slow\" is not in other.json#/mode\nc.c:7:16: error: \"slow\" is not in sets.json#/mode\n");
    removeAll(repo.dir);
}

void aChangedClassKeySetRechecksTheUnitsThatDeclareTheClass()
{
    if (pinnedLibClang() == nullptr)
        return;
    auto unit = [](const std::string& schema) {
        return "#include \"forgeKey.h\"\n\nstruct Configurable {\n    void set(FORGE_CLASS_KEY const char* key);\n};\nstruct FORGE_KEY_SET(\"" + schema +
               "#/mode\") Solver : Configurable {};\n\nvoid f(Solver& solver)\n{\n    solver.set(\"slow\");\n}\n";
    };
    KeysRepo repo = makeKeysRepo(keysSupport, { { "class.json", R"({"mode": ["fast", "slow"]})" }, { "a.cpp", unit("class.json") }, { "b.cpp", unit("sets.json") } },
                                 { "a.cpp", "b.cpp" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/class.json", R"({"mode": ["fast"]})");
    CHECK_AGAINST_FRESH(repo, 2, 1);
    Result changed = runKeys(repo, {});
    CHECK(changed.out == "a.cpp:10:16: error: \"slow\" is not in class.json#/mode\n");
    removeAll(repo.dir);
}

void aSchemaFileThatWasMissingAndNowExistsRechecksItsUnit()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "a.c", keysPrelude + "void f(void)\n{\n    setMode(0, \"slow\");\n}\n" },
                                   { "b.c",
                                     "#include \"forgeKey.h\"\n\nvoid setMode(int unused, FORGE_KEY(\"later.json#/mode\") const char* mode);\n\nvoid f(void)\n{\n    setMode(0, \"slow\");\n}\n" } },
                                 { "a.c", "b.c" });
    Result first = runKeys(repo, {});
    CHECK(first.code == 1);
    CHECK(first.err.find("b.c:3:") != std::string::npos && first.err.find("later.json") != std::string::npos);
    writeFixture(repo.root + "/later.json", R"({"mode": ["fast"]})");
    CHECK_AGAINST_FRESH(repo, 2, 1);
    Result now = runKeys(repo, {});
    CHECK(now.out == "b.c:7:16: error: \"slow\" is not in later.json#/mode\n");
    removeAll(repo.dir);
}

void aChangedCompileCommandRechecksOnlyItsUnit()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string unit = keysPrelude + "void f(void)\n{\n    setMode(0, KEY);\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport, { { "a.c", unit }, { "b.c", unit } }, { "a.c", "b.c" });
    writeKeysDatabase(repo, { { "a.c", { "-DKEY=\"fast\"" } }, { "b.c", { "-DKEY=\"fast\"" } } });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeKeysDatabase(repo, { { "a.c", { "-DKEY=\"fsat\"" } }, { "b.c", { "-DKEY=\"fast\"" } } });
    CHECK_AGAINST_FRESH(repo, 2, 1);
    Result changed = runKeys(repo, {});
    CHECK(changed.out.starts_with("a.c:7:16: error: \"fsat\" is not in sets.json#/mode\n"));
    removeAll(repo.dir);
}

void aShadowingHeaderInAnEarlierIncludeDirectoryRechecksTheUnitsThatNameIt()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string unit = "#include \"forgeKey.h\"\n#include <mode.h>\n\nvoid setMode(int unused, FORGE_KEY(\"sets.json#/mode\") const char* mode);\n\nvoid f(void)\n{\n    setMode(0, KEY);\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "inc1/unrelated.h", "\n" }, { "inc2/mode.h", "#define KEY \"fast\"\n" }, { "a.c", unit }, { "a2.c", unit }, { "b.c", unit } },
                                 { "a.c", "a2.c", "b.c" });
    // a.c names the directories joined to their option, a2.c as the next argument and through
    // another option; b.c names only the later one, so a header placed in the earlier one cannot
    // shadow for it.
    writeKeysDatabase(repo, { { "a.c", { "-Iinc1", "-Iinc2" } }, { "a2.c", { "-I", "inc1", "-isystem", "inc2" } }, { "b.c", { "-Iinc2" } } });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/inc1/mode.h", "#define KEY \"fsat\"\n");
    CHECK_AGAINST_FRESH(repo, 3, 1);
    Result shadowed = runKeys(repo, {});
    CHECK(shadowed.out.starts_with("a.c:"));
    CHECK(shadowed.out.find("a2.c:") != std::string::npos);
    CHECK(shadowed.out.find("b.c:") == std::string::npos);
    CHECK(shadowed.out.find("\"fsat\" is not in sets.json#/mode") != std::string::npos);
    removeAll(repo.dir);
}

// A quoted include is looked up beside the including file before any include directory, so a header
// placed there shadows the one found through -I although the command names no new directory.
void aHeaderBesideTheIncludingFileThatShadowsAQuotedIncludeRechecksTheUnit()
{
    if (pinnedLibClang() == nullptr)
        return;
    std::string unit = "#include \"forgeKey.h\"\n#include \"sub/use.h\"\n\nvoid setMode(int unused, FORGE_KEY(\"sets.json#/mode\") const char* mode);\n\nvoid f(void)\n{\n    setMode(0, KEY);\n}\n";
    KeysRepo repo = makeKeysRepo(keysSupport, { { "inc/mode.h", "#define KEY \"fast\"\n" }, { "sub/use.h", "#include \"mode.h\"\n" }, { "a.c", unit }, { "b.c", unit } },
                                 { "a.c", "b.c" });
    writeKeysDatabase(repo, { { "a.c", { "-Iinc" } }, { "b.c", { "-Iinc" } } });
    Result first = runKeys(repo, {});
    CHECK(first.code == 0 && first.out.empty());
    writeFixture(repo.root + "/sub/mode.h", "#define KEY \"fsat\"\n");
    CHECK_AGAINST_FRESH(repo, 2, 0);
    Result shadowed = runKeys(repo, {});
    CHECK(shadowed.out.starts_with("a.c:8:16: error: \"fsat\" is not in sets.json#/mode\n"));
    CHECK(shadowed.out.find("b.c:8:16: error: \"fsat\" is not in sets.json#/mode\n") != std::string::npos);
    removeAll(repo.dir);
}

std::string includeDirectoriesHash(const CompileCommand& command, std::string_view relativeTo)
{
    Hasher hasher;
    hashIncludeDirectories(hasher, command, relativeTo);
    return hasher.hex();
}

void everyIncludeDirectoryOptionTheDesignListsKeysTheDirectorysFileNames()
{
    std::string dir = makeTempDir();
    std::filesystem::create_directories(dir + "d");
    using Flags = std::vector<std::string>;
    const std::vector<Flags> forms = { { "-Id" }, { "-I", "d" }, { "-isystemd" }, { "-isystem", "d" }, { "-iquoted" }, { "-iquote", "d" }, { "-idirafterd" }, { "-idirafter", "d" }, { "/Id" }, { "/I", "d" }, { "/imsvcd" }, { "/imsvc", "d" }, { "/external:Id" }, { "/external:I", "d" }, { "-external:Id" }, { "-external:I", "d" } };
    int added = 0;
    for (const Flags& flags : forms) {
        CompileCommand command{ dir, "a.c", { "clang" } };
        command.arguments.insert(command.arguments.end(), flags.begin(), flags.end());
        command.arguments.insert(command.arguments.end(), { "-c", "a.c" });
        std::string before = includeDirectoriesHash(command, dir);
        writeFixture(dir + "d/h" + std::to_string(++added) + ".h", "\n");
        if (includeDirectoriesHash(command, dir) == before)
            std::fprintf(stderr, "the include directory option %s is not read\n", flags.front().c_str());
        CHECK(includeDirectoriesHash(command, dir) != before);
    }
    // A flag that is not an include directory option does not name the directory, and a relative
    // one is taken relative to the directory given.
    CompileCommand other{ dir, "a.c", { "clang", "-DX=d", "-c", "a.c" } };
    std::string before = includeDirectoriesHash(other, dir);
    writeFixture(dir + "d/another.h", "\n");
    CHECK(includeDirectoriesHash(other, dir) == before);
    CompileCommand relative{ dir, "a.c", { "clang", "-Id", "-c", "a.c" } };
    before = includeDirectoriesHash(relative, dir + "elsewhere");
    writeFixture(dir + "d/yetAnother.h", "\n");
    CHECK(includeDirectoriesHash(relative, dir + "elsewhere") == before);
    CHECK(includeDirectoriesHash(relative, dir) != before);
    removeAll(dir);
}

void aUnitKeyFollowsEveryInputItIsMadeOf()
{
    std::string dir = makeTempDir();
    std::filesystem::create_directories(dir + "inc");
    writeFixture(dir + "header.h", "one\n");
    writeFixture(dir + "schema.json", "{}");
    // Relative to dir, which is not forge's working directory here.
    CompileCommand command{ dir, "a.c", { "clang", "-Iinc", "-c", "a.c" } };
    std::vector<std::string> inclusions = { dir + "header.h" };
    std::set<std::string> schemas = { dir + "schema.json" };
    std::string base = unitKey("clang version 23.1.1", command, inclusions, schemas);
    CHECK(base == unitKey("clang version 23.1.1", command, inclusions, schemas));
    CHECK(base != unitKey("clang version 23.1.2", command, inclusions, schemas));
    CompileCommand otherArguments = command;
    otherArguments.arguments.push_back("-DX");
    CHECK(base != unitKey("clang version 23.1.1", otherArguments, inclusions, schemas));
    CHECK(base != unitKey("clang version 23.1.1", command, {}, schemas));
    CHECK(base != unitKey("clang version 23.1.1", command, inclusions, {}));
    // The end of one list does not run into the start of the next.
    CHECK(unitKey("v", command, { dir + "header.h" }, {}) != unitKey("v", command, {}, { dir + "header.h" }));
    writeFixture(dir + "header.h", "two\n");
    CHECK(base != unitKey("clang version 23.1.1", command, inclusions, schemas));
    writeFixture(dir + "header.h", "one\n");
    CHECK(base == unitKey("clang version 23.1.1", command, inclusions, schemas));
    writeFixture(dir + "schema.json", "{ }");
    CHECK(base != unitKey("clang version 23.1.1", command, inclusions, schemas));
    writeFixture(dir + "schema.json", "{}");
    std::set<std::string> missing = { dir + "later.json" };
    std::string absent = unitKey("clang version 23.1.1", command, inclusions, missing);
    writeFixture(dir + "later.json", "{}");
    CHECK(absent != unitKey("clang version 23.1.1", command, inclusions, missing));
    std::string listed = unitKey("clang version 23.1.1", command, inclusions, schemas);
    writeFixture(dir + "inc/shadow.h", "\n");
    CHECK(listed != unitKey("clang version 23.1.1", command, inclusions, schemas));
    // Beside a file read, only a name that could shadow an include counts: one equal, case aside,
    // to a component of a path read; a build output there does not.
    std::filesystem::create_directories(dir + "sub");
    writeFixture(dir + "sub/use.h", "\n");
    std::vector<std::string> nested = { dir + "header.h", dir + "sub/use.h" };
    std::string beside = unitKey("v", command, nested, {});
    writeFixture(dir + "sub/use.o", "\n");
    CHECK(beside == unitKey("v", command, nested, {}));
    writeFixture(dir + "sub/HEADER.h", "\n");
    CHECK(beside != unitKey("v", command, nested, {}));
    removeAll(dir);
}

void aSlotThatDoesNotParseOrLacksAFieldIsRecomputedAndNotTrusted()
{
    if (pinnedLibClang() == nullptr)
        return;
    KeysRepo repo = makeKeysRepo(keysSupport,
                                 { { "typo.c", keysPrelude + "void typo(void)\n{\n    setMode(0, \"fsat\");\n}\n" },
                                   { "ok.c", keysPrelude + "void ok(void)\n{\n    setMode(0, \"fast\");\n}\n" } },
                                 { "typo.c", "ok.c" });
    Result first = runKeys(repo, {});
    CHECK(first.out == "typo.c:7:16: error: \"fsat\" is not in sets.json#/mode\n");
    std::string slots = repo.root + "/build/keys/";
    CHECK(filesInDir(slots).size() == 2);
    auto corrupt = [&](auto transform) {
        for (const std::string& name : filesInDir(slots)) {
            auto text = readFile(slots + name);
            CHECK(text.has_value());
            if (text)
                writeFixture(slots + name, transform(*text));
        }
    };
    corrupt([](const std::string&) { return std::string("not json"); });
    CHECK_AGAINST_FRESH(repo, 2, 0);
    corrupt([](const std::string& text) { return text.substr(0, text.size() / 2); });
    CHECK_AGAINST_FRESH(repo, 2, 0);
    // Valid JSON with every field but one: the findings are not there to be trusted.
    corrupt([](std::string text) {
        std::size_t at = text.find("\"findings\"");
        if (at != std::string::npos)
            text.replace(at, 10, "\"findingz\"");
        return text;
    });
    CHECK_AGAINST_FRESH(repo, 2, 0);
    removeAll(repo.dir);
}

void keysHelpIsUsageOnStdoutAndAnUnknownOptionIsNamed()
{
    Result help = runForge({ "keys", "--help" });
    CHECK(help.code == 0 && help.out.starts_with("usage: forge keys") && help.err.empty());
    CHECK(runForge({ "keys", "-h" }).out == help.out);
    CHECK(runForge({ "--help" }).out.find("  keys ") != std::string::npos);
    Result unknown = runForge({ "keys", "--bogus" });
    CHECK(unknown.code == 1 && unknown.out.empty() && unknown.err == "forge keys: unknown option --bogus\n");
}

// The forge keys tests, for `--keys` and the full run.
int runKeysTests()
{
    int before = checks;
    int beforeFailed = failures;
    keysAnnotationIsParsedOrIgnored();
    jsonPointerDecodesEscapesInTheOrderOfRfc6901();
    jsonPointerFollowsLocalRefsAndNamesCyclesAndOtherFiles();
    aKeySetIsAPropertiesObjectOrAnArrayOfStrings();
    aPropertyNameWithADotIsRejectedWhereverItIsReached();
    aKeyIsAPathThroughNestedProperties();
    aWalkReachingAConstructItCannotEvaluateIsUncheckedAndNamesIt();
    anEnumValueIsMatchedWholeAndNeverSplit();
    keySetsLoadFromFilesBesideTheDeclaration();
    libclangIsFoundInThePinnedLlvmAndItsVersionChecked();
    libclangLoadsFromTheCacheAndNamesWhatIsWrong();
    libclangArgumentsDropTheCompilerAndTheSourceAndAddForgesOwn();
    aCleanUnitParsesAndFailuresAreNamedWithTheirLocation();
    relativePathsResolveAgainstTheDatabaseDirectoryAndClStyleIsRecognised();
    aCallTableRowIsCheckedAgainstItsSetInCAndInCpp();
    aKeyIsFoldedThroughConstantsConditionalsAndStringObjects();
    aCallBeforeItsDeclarationAndEveryAnnotationOnAParameterAreSeen();
    conflictingReferencesAndParametersThatAreNotStringsAreErrors();
    aReferenceThatIsNotCalledLosesItsRule();
    aSchemaPathIsRelativeToTheDeclarationAndNotToTheMacro();
    anOperatorCallsObjectIsNotAnArgument();
    anOverrideAndItsBaseShareTheirRule();
    aDefaultArgumentIsCheckedOnceAtItsDeclaration();
    callsInTemplatesAreCheckedOrReportedUnresolved();
    aUnitWithoutAnnotatedParametersHasNoFindings();
    anObjectKeyNamesAnObjectAndAHandleTakesTheParametersOfItsObject();
    anAnnotationOnObjectsAndHandlesThatCannotWorkIsAnErrorAtTheAnnotation();
    anObjectRuleAndAHandleRuleFollowOverridesOperatorsAndMethods();
    aClassKeyIsCheckedAgainstTheKeySetOfTheObjectsStaticClass();
    aClassKeyOrKeySetThatCannotWorkIsAnErrorAtTheAnnotation();
    aTypoIsPrintedWithItsLocationAndFailsTheRun();
    aCleanUnitPrintsNothingAndPasses();
    anUncheckedPlaceIsPrintedAndDoesNotFailTheRun();
    aKeyWrittenInAMacroBodyGetsANoteAtItsSpelling();
    aCallInAHeaderIsReportedOncePerRun();
    anUnparsableUnitIsAnErrorAndTheRestAreStillChecked();
    aSchemaErrorAtAnAnnotationGoesToStderr();
    aRunWithoutAnyAnnotatedParameterIsAnError();
    pathsNameTheUnitsToCheckAndAnUnknownPathIsAnError();
    aSecondRunWithNothingChangedTakesEveryUnitFromTheCache();
    aChangedHeaderRechecksOnlyTheUnitsThatIncludeIt();
    aChangedSchemaRechecksOnlyTheUnitsThatReachedIt();
    aChangedClassKeySetRechecksTheUnitsThatDeclareTheClass();
    aSchemaFileThatWasMissingAndNowExistsRechecksItsUnit();
    aChangedCompileCommandRechecksOnlyItsUnit();
    aShadowingHeaderInAnEarlierIncludeDirectoryRechecksTheUnitsThatNameIt();
    aHeaderBesideTheIncludingFileThatShadowsAQuotedIncludeRechecksTheUnit();
    everyIncludeDirectoryOptionTheDesignListsKeysTheDirectorysFileNames();
    aUnitKeyFollowsEveryInputItIsMadeOf();
    aSlotThatDoesNotParseOrLacksAFieldIsRecomputedAndNotTrusted();
    aMissingLibclangIsTheRunsError();
    keysHelpIsUsageOnStdoutAndAnUnknownOptionIsNamed();
    std::fprintf(stderr, "keys: %d checks, %d failures\n", checks - before, failures - beforeFailed);
    return failures == beforeFailed ? 0 : 1;
}

std::string boundsFunction(std::string_view body, std::string_view type = "double",
                           std::string_view parameters = "double %a, double %b")
{
    return "define " + std::string(type) + " @test(" + std::string(parameters) + ") {\nentry:\n" +
           std::string(body) + "\n}\n";
}

void boundsArithmeticMatchesHandDerivedBudgets(const std::string& clang)
{
    constexpr double u = 0x1p-53;
    for (std::string_view opcode : { "fadd", "fsub", "fmul" }) {
        auto report = boundIr(clang, boundsFunction("%v = " + std::string(opcode) + " double %a, %b\nret double %v"),
                              "test", std::vector<double>{ 2, 3 });
        CHECK(report.has_value());
        if (!report)
            continue;
        double scale = opcode == "fmul" ? 6 : 5;
        CHECK(report->result.magnitude >= scale);
        CHECK(report->result.magnitude < scale * (1 + 1e-12));
        CHECK(report->result.absoluteError >= scale * u);
        CHECK(report->result.absoluteError < scale * u * (1 + 1e-12));
        CHECK(report->roundingOperations == 1);
        CHECK(report->steps.size() == 1 && report->steps[0].irLine > 0);
    }
    auto cancellation = boundIr(clang, boundsFunction("%v = fsub double %a, %a\nret double %v"),
                                "test", std::vector<double>{ 1, 1 });
    CHECK(cancellation && cancellation->result.magnitude == 0 && cancellation->result.absoluteError == 0);
    auto shared = boundIr(clang, boundsFunction("%p = fmul double %a, %b\n%v = fsub double %p, %p\nret double %v"),
                          "test", std::vector<double>{ 1, 1 });
    CHECK(shared && shared->result.magnitude == 0 && shared->result.absoluteError == 0);
    auto negated = boundIr(clang, boundsFunction("%v = fneg double %a\nret double %v"),
                           "test", std::vector<double>{ 2, 3 });
    CHECK(negated && negated->result.magnitude == 2 && negated->result.absoluteError == 0 &&
          negated->roundingOperations == 0);
    auto zero = boundIr(clang, boundsFunction("%v = fmul double %a, 0.0\nret double %v"),
                        "test", std::vector<double>{ 1, 1 });
    CHECK(zero && zero->result.magnitude == 0 && zero->result.absoluteError == 0);
    auto constant = boundIr(clang, boundsFunction("ret double 0x3FF8000000000000", "double", ""),
                            "test", std::vector<double>{});
    CHECK(constant && constant->result.magnitude == 1.5 && constant->result.absoluteError == 0);

    auto addition = boundIr(clang, boundsFunction("%v = fadd double %a, %b\nret double %v"),
                            "test", std::vector<double>{ 0x1p53, 1 });
    volatile double large = 0x1p53, one = 1;
    CHECK(large + one == large); // Exact real sum is 2^53 + 1: observed absolute error is 1.
    CHECK(addition && addition->result.absoluteError >= 1 && addition->result.absoluteError < 1.01);

    auto sequential = boundIr(clang, boundsFunction("%s0 = fadd double %a, %b\n%s1 = fadd double %s0, %c\n%v = fadd double %s1, %d\nret double %v", "double", "double %a, double %b, double %c, double %d"), "test", std::vector<double>(4, 1));
    auto pairwise = boundIr(clang, boundsFunction("%s0 = fadd double %a, %b\n%s1 = fadd double %c, %d\n%v = fadd double %s0, %s1\nret double %v", "double", "double %a, double %b, double %c, double %d"), "test", std::vector<double>(4, 1));
    CHECK(sequential && sequential->result.absoluteError >= 9 * u &&
          sequential->result.absoluteError < 9 * u * (1 + 1e-12));
    CHECK(pairwise && pairwise->result.absoluteError >= 8 * u &&
          pairwise->result.absoluteError < 8 * u * (1 + 1e-12));
    CHECK(sequential && pairwise && pairwise->result.absoluteError < sequential->result.absoluteError);
}

void boundsDotCrossAndMatvecMatchKnownAnswers(const std::string& clang)
{
    constexpr double u = 0x1p-53;
    auto dotIr = readFile(fixturesDirectory() + "bounds/dot3.ll");
    CHECK(dotIr.has_value());
    if (!dotIr)
        return;
    auto dot = boundIr(clang, *dotIr, "dot3", std::vector<double>(6, 1));
    CHECK(dot.has_value());
    if (dot) {
        // Three product errors plus sums of magnitudes 2 and 3: first-order total 8u.
        CHECK(dot->result.absoluteError >= 8 * u);
        CHECK(dot->result.absoluteError < 8 * u * (1 + 1e-12));
        CHECK(dot->result.absoluteError < 3 * (3 * u / (1 - 3 * u)) * (1 + 1e-12));
        CHECK(dot->roundingOperations == 5);
    }
    std::string cross = boundsFunction(
        "%p = fmul double %a, %d\n%q = fmul double %b, %c\n%v = fsub double %p, %q\nret double %v",
        "double", "double %a, double %b, double %c, double %d");
    auto crossReport = boundIr(clang, cross, "test", std::vector<double>(4, 1));
    CHECK(crossReport && crossReport->result.absoluteError >= 4 * u &&
          crossReport->result.absoluteError < 4 * u * (1 + 1e-12));

    std::string dot2 = boundsFunction(
        "%p = fmul double %a, %c\n%q = fmul double %b, %d\n%v = fadd double %p, %q\nret double %v",
        "double", "double %a, double %b, double %c, double %d");
    auto cancelled = boundIr(clang, dot2, "test", std::vector<double>{ 0x1p27 + 1, 0x1p27, 0x1p27 - 1, 0x1p27 });
    volatile double a = 0x1p27 + 1, b = 0x1p27 - 1, c = 0x1p27;
    double p = a * b, q = -(c * c);
    CHECK(p + q == 0); // Exact real dot product is -1, not zero.
    CHECK(cancelled && cancelled->result.absoluteError >= 1);

    auto source = readFile(fixturesDirectory() + "bounds/operations.cpp");
    CHECK(source.has_value());
    if (!source)
        return;
    auto compiled = runProcess(clang, std::vector<std::string>{ "-x", "c++", "-O1", "-ffp-contract=off", "-fno-vectorize", "-fno-slp-vectorize", "-S", "-emit-llvm", "-o", "-", "-" }, *source);
    CHECK(compiled && compiled->exitCode == 0);
    if (!compiled || compiled->exitCode != 0)
        return;
    auto realDot = boundIr(clang, compiled->out, "dot3", std::vector<double>(6, 1));
    CHECK(realDot && realDot->roundingOperations == 5 &&
          realDot->result.absoluteError >= 8 * u && realDot->result.absoluteError < 8 * u * (1 + 1e-12));
    for (std::string_view name : { "cross_x", "cross_y", "cross_z" }) {
        auto report = boundIr(clang, compiled->out, name, std::vector<double>(4, 1));
        CHECK(report && report->roundingOperations == 3 && report->result.absoluteError >= 4 * u &&
              report->result.absoluteError < 4 * u * (1 + 1e-12));
    }
    // A = [[1,2,3],[-4,5,-6],[7,-8,9]], |x| <= [4,5,6].
    // |A||x| = [32,77,122]; gamma_3 |A||x| bounds each computed row.
    for (unsigned row = 0; row < 3; ++row) {
        auto report = boundIr(clang, compiled->out, "matvec_row" + std::to_string(row), std::vector<double>{ 4, 5, 6 });
        double scale = std::array<double, 3>{ 32, 77, 122 }[row];
        CHECK(report && report->result.magnitude >= scale && report->result.magnitude < scale * (1 + 1e-12));
        CHECK(report && report->result.absoluteError > 0 &&
              report->result.absoluteError < scale * (3 * u / (1 - 3 * u)) * (1 + 1e-12));
    }
}

void boundsFmaCastsAndHigherOrderTerms(const std::string& clang)
{
    constexpr double u = 0x1p-53;
    std::string parameters = "double %a, double %b, double %c";
    std::string fused = "declare double @llvm.fma.f64(double, double, double)\n" +
                        boundsFunction("%v = call double @llvm.fma.f64(double %a, double %b, double %c)\nret double %v",
                                       "double", parameters);
    auto fma = boundIr(clang, fused, "test", std::vector<double>(3, 1));
    auto separate = boundIr(clang, boundsFunction("%p = fmul double %a, %b\n%v = fadd double %p, %c\nret double %v", "double", parameters),
                            "test", std::vector<double>(3, 1));
    CHECK(fma && fma->roundingOperations == 1 && fma->result.absoluteError >= 2 * u &&
          fma->result.absoluteError < 2 * u * (1 + 1e-12));
    CHECK(separate && separate->roundingOperations == 2 && separate->result.absoluteError >= 3 * u &&
          separate->result.absoluteError < 3 * u * (1 + 1e-12));
    CHECK(fma && separate && fma->result.absoluteError < 0.68 * separate->result.absoluteError);
    // Clang -O2 emits this form for C++ `std::fma(float, float, float)`.
    auto floatFma = boundIr(clang, "declare float @llvm.fma.f32(float, float, float)\n" + boundsFunction("%v = tail call noundef float @llvm.fma.f32(float %a, float %b, float %c) #0\nret float %v", "float", "float %a, float %b, float %c") + "attributes #0 = { nounwind }\n", "test", std::vector<double>(3, 1));
    CHECK(floatFma && floatFma->result.absoluteError >= 2 * 0x1p-24 &&
          floatFma->result.absoluteError < 2 * 0x1p-24 * (1 + 1e-12));
    auto extended = boundIr(clang, boundsFunction("%v = fpext float %a to double\nret double %v", "double", "float %a"), "test", std::vector<double>{ 1 });
    CHECK(extended && extended->roundingOperations == 0 && extended->result.absoluteError == 0);
    auto narrowed = boundIr(clang, boundsFunction("%v = fptrunc double %a to float\nret float %v", "float", "double %a"), "test", std::vector<double>{ 1 });
    CHECK(narrowed && narrowed->roundingOperations == 1 && narrowed->result.absoluteError >= 0x1p-24 &&
          narrowed->result.absoluteError < 0x1p-24 * (1 + 1e-12));
    auto mixed = boundIr(clang, boundsFunction("%p = fmul float %a, %b\n%v = fpext float %p to double\nret double %v", "double", "float %a, float %b"), "test", std::vector<double>{ 1, 1 });
    CHECK(mixed && mixed->result.absoluteError >= 0x1p-24 && mixed->roundingOperations == 1);

    std::string body, previous = "%a";
    for (unsigned i = 0; i < 8; ++i) {
        std::string next = "%v" + std::to_string(i);
        body += next + " = fmul float " + previous + ", " + previous + "\n";
        previous = next;
    }
    auto powers = boundIr(clang, boundsFunction(body + "ret float " + previous, "float", "float %a"),
                          "test", std::vector<double>{ 1 });
    // Eight squarings have multiplicative perturbation exponent 1+2+...+128 = 255.
    double full = std::expm1(255 * std::log1p(0x1p-24));
    CHECK(powers && powers->result.absoluteError >= full &&
          powers->result.absoluteError < full * (1 + 1e-9));
    CHECK(powers && powers->result.absoluteError > 255 * 0x1p-24);
}

// The backend may evaluate `llvm.fmuladd` fused or unfused, so its bound must cover both.
void boundsFmuladdCoversFusedAndUnfusedEvaluation(const std::string& clang)
{
    constexpr double u = 0x1p-53;
    std::string parameters = "double %a, double %b, double %c";
    std::vector<double> magnitudes{ 2, 3, 5 };
    auto muladd = boundIr(clang, "declare double @llvm.fmuladd.f64(double, double, double)\n" + boundsFunction("%v = call double @llvm.fmuladd.f64(double %a, double %b, double %c)\nret double %v", "double", parameters), "test", magnitudes);
    auto fused = boundIr(clang, "declare double @llvm.fma.f64(double, double, double)\n" + boundsFunction("%v = call double @llvm.fma.f64(double %a, double %b, double %c)\nret double %v", "double", parameters), "test", magnitudes);
    auto unfused = boundIr(clang, boundsFunction("%p = fmul double %a, %b\n%v = fadd double %p, %c\nret double %v", "double", parameters), "test", magnitudes);
    CHECK(muladd && fused && unfused);
    if (!muladd || !fused || !unfused)
        return;
    // Hand derivation, |a| <= 2, |b| <= 3, |c| <= 5: unfused rounds the product (6u) and then the
    // sum (u*(6 + 6u + 5)), 17u to first order; fused rounds once, u*(6 + 5) = 11u.
    CHECK(muladd->roundingOperations == 2 && muladd->steps.size() == 1 && muladd->steps[0].opcode == "fmuladd");
    CHECK(muladd->result.magnitude >= 11 && muladd->result.magnitude < 11 * (1 + 1e-12));
    CHECK(muladd->result.absoluteError >= 17 * u && muladd->result.absoluteError < 17 * u * (1 + 1e-12));
    CHECK(muladd->result.absoluteError > fused->result.absoluteError);
    CHECK(muladd->result.absoluteError == unfused->result.absoluteError &&
          muladd->result.magnitude == unfused->result.magnitude);

    // fmuladd.c with Clang's default flags; fmuladd.ll is its committed x86_64-pc-windows-msvc
    // output, the live compile is the host target's.
    auto fixture = readFile(fixturesDirectory() + "bounds/fmuladd.ll");
    auto source = readFile(fixturesDirectory() + "bounds/fmuladd.c");
    CHECK(fixture && source);
    if (!fixture || !source)
        return;
    auto compiled = runProcess(clang, std::vector<std::string>{ "-x", "c", "-O2", "-S", "-emit-llvm", "-o", "-", "-" }, *source);
    CHECK(compiled && compiled->exitCode == 0);
    if (!compiled || compiled->exitCode != 0)
        return;
    for (const std::string& ir : { *fixture, compiled->out }) {
        CHECK(ir.find("tail call double @llvm.fmuladd.f64") != std::string::npos);
        CHECK(ir.find("tail call float @llvm.fmuladd.f32") != std::string::npos);
        // a1*b1 rounded once, then two multiply-adds of sums bounded by 2 and 3: 1 + (1+2) + (1+3)
        // = 8u. A single rounding per multiply-add would give 1 + 2 + 3 = 6u.
        auto dot = boundIr(clang, ir, "dot3", std::vector<double>(6, 1));
        CHECK(dot && dot->roundingOperations == 5 && dot->result.absoluteError >= 8 * u &&
              dot->result.absoluteError < 8 * u * (1 + 1e-12));
        // Binary32 second-order terms are relative O(u), u = 2^-24: bracket 1e-6, not 1e-12.
        auto dotf = boundIr(clang, ir, "dot3f", std::vector<double>(6, 1));
        CHECK(dotf && dotf->result.absoluteError >= 8 * 0x1p-24 &&
              dotf->result.absoluteError < 8 * 0x1p-24 * (1 + 1e-6));
        // |x| <= 1. Inner to outer: (1/8 + 3/8)u, then 1/2u inherited + (3/8 + 7/8)u, then
        // 7/4u inherited + (7/8 + 15/8)u: 36/8 = 4.5u, with magnitude 15/8.
        auto horner = boundIr(clang, ir, "horner", std::vector<double>{ 1 });
        CHECK(horner && horner->roundingOperations == 6 && horner->result.magnitude >= 1.875 &&
              horner->result.magnitude < 1.875 * (1 + 1e-12) && horner->result.absoluteError >= 4.5 * u &&
              horner->result.absoluteError < 4.5 * u * (1 + 1e-12));
    }

    // Both evaluations of dot3f's two multiply-adds against an exact binary64 reference.
    auto bound = boundIr(clang, *fixture, "dot3f", std::vector<double>(6, 2));
    CHECK(bound.has_value());
    if (!bound)
        return;
    // Products and sums of these k/2^14 values, and every float rounding of them, are multiples of
    // 2^-28 below 2^4, so binary64 holds them exactly and one cast to float is the fused result.
    auto fusedAdd = [](float a, float b, float c) { return static_cast<float>(static_cast<double>(a) * b + c); };
    auto unfusedAdd = [](float a, float b, float c) {
        volatile float product = a * b;
        return product + c;
    };
    std::mt19937 generator(5821);
    std::uniform_int_distribution<int> integers(-32768, 32768);
    bool observedError = false, observedDifference = false;
    for (unsigned sample = 0; sample < 1000; ++sample) {
        std::array<float, 6> x;
        for (float& value : x)
            value = static_cast<float>(integers(generator)) / 16384.0f;
        double exact = static_cast<double>(x[0]) * x[3] + static_cast<double>(x[1]) * x[4] +
                       static_cast<double>(x[2]) * x[5];
        volatile float right = x[1] * x[4];
        for (unsigned mask = 0; mask < 4; ++mask) {
            float sum = mask & 1 ? fusedAdd(x[0], x[3], right) : unfusedAdd(x[0], x[3], right);
            float actual = mask & 2 ? fusedAdd(x[2], x[5], sum) : unfusedAdd(x[2], x[5], sum);
            double error = std::abs(static_cast<double>(actual) - exact);
            observedError |= error != 0;
            CHECK(error <= bound->result.absoluteError);
        }
        observedDifference |= fusedAdd(x[0], x[3], right) != unfusedAdd(x[0], x[3], right);
    }
    CHECK(observedError && observedDifference);
}

void boundsUnderflowAndMeasuredFloatErrors(const std::string& clang)
{
    auto tiny = boundIr(clang, boundsFunction("%v = fmul double %a, %b\nret double %v"),
                        "test", std::vector<double>{ 0x1p-537, 0x1p-538 });
    CHECK(tiny && tiny->result.absoluteError >= std::numeric_limits<double>::denorm_min() &&
          tiny->result.absoluteError <= 8 * std::numeric_limits<double>::denorm_min());
    auto floatTiny = boundIr(clang, boundsFunction("%v = fmul float %a, %b\nret float %v", "float", "float %a, float %b"),
                             "test", std::vector<double>{ 0x1p-149, 0.5 });
    volatile float a = 0x1p-149f, b = 0.5f;
    CHECK(a * b == 0);
    CHECK(floatTiny && floatTiny->result.absoluteError >= 0x1p-150 &&
          floatTiny->result.absoluteError < 0x1p-150 * (1 + 1e-6));

    std::string body =
        "%p0 = fmul float %a0, %b0\n%p1 = fmul float %a1, %b1\n%s = fadd float %p0, %p1\n"
        "%p2 = fmul float %a2, %b2\n%v = fadd float %s, %p2\nret float %v";
    auto report = boundIr(clang, boundsFunction(body, "float", "float %a0, float %a1, float %a2, float %b0, float %b1, float %b2"),
                          "test", std::vector<double>(6, 2));
    CHECK(report.has_value());
    if (!report)
        return;
    std::mt19937 generator(71291);
    std::uniform_int_distribution<int> integers(-32768, 32768);
    bool observedError = false;
    for (unsigned sample = 0; sample < 1000; ++sample) {
        std::array<float, 6> x;
        for (float& value : x)
            value = static_cast<float>(integers(generator)) / 16384.0f;
        // Products and sums of these dyadic inputs are exact in binary64.
        double exact = static_cast<double>(x[0]) * x[3] + static_cast<double>(x[1]) * x[4] +
                       static_cast<double>(x[2]) * x[5];
        volatile float p0 = x[0] * x[3], p1 = x[1] * x[4], p2 = x[2] * x[5];
        volatile float sum = p0 + p1;
        float actual = sum + p2;
        double error = std::abs(static_cast<double>(actual) - exact);
        observedError |= error != 0;
        CHECK(error <= report->result.absoluteError);
    }
    CHECK(observedError);
}

void boundsRejectUnsupportedOrInvalidSemantics(const std::string& clang)
{
    struct Case {
        std::string ir;
        std::vector<double> inputs;
        std::string message;
    };
    std::vector<Case> cases{
        { boundsFunction("%v = fadd fast double %a, %b\nret double %v"), { 1, 1 }, "flags" },
        { boundsFunction("%v = fdiv double %a, %b\nret double %v"), { 1, 1 }, "fdiv" },
        { boundsFunction("%v = fmul double %a, %b\nret double %v"), { 1e308, 1e308 }, "overflow" },
        { boundsFunction("%v = fptrunc double %a to float\nret float %v", "float", "double %a"),
          { 1e100 },
          "overflow" },
        { boundsFunction("ret double %a"), { -1, 1 }, "magnitude" },
        { boundsFunction("ret double %a"), { std::numeric_limits<double>::infinity(), 1 }, "magnitude" },
        { boundsFunction("ret double %a"), { std::numeric_limits<double>::quiet_NaN(), 1 }, "magnitude" },
        { boundsFunction("ret double %a"), { 1 }, "every argument" },
        { boundsFunction("ret double %a"), { 1, 1, 1 }, "every argument" },
        { boundsFunction("ret double poison"), { 1, 1 }, "constant" },
        { boundsFunction("ret double 0x7FF0000000000000"), { 1, 1 }, "non-finite" },
        { boundsFunction("%v = fadd double %a, %missing\nret double %v"), { 1, 1 }, "validation" },
        { boundsFunction("br label %next\nnext:\nret double %a"), { 1, 1 }, "instruction" },
        { boundsFunction("%v = load double, ptr %a\nret double %v", "double", "ptr %a"),
          { 1 },
          "scalar" },
        { boundsFunction("%v = fadd <2 x double> %a, %a\nret <2 x double> %v",
                         "<2 x double>", "<2 x double> %a"),
          { 1 },
          "scalar" },
        { "define double @test(double %a) #0 { ret double %a }\n"
          "attributes #0 = { \"denormal-fp-math\"=\"preserve-sign,preserve-sign\" }\n",
          { 1 },
          "attributes" },
        { "define double @test(double %a) strictfp { ret double %a }\n", { 1 }, "attributes" },
        { boundsFunction("%v = fadd double %a, %b, !fpmath !0\nret double %v") + "!0 = !{float 2.0}\n",
          { 1, 1 },
          "metadata" },
        // Clang -fno-signed-zeros (and -ffinite-math-only, -fassociative-math) flags the call.
        { "declare double @llvm.fmuladd.f64(double, double, double)\n" +
              boundsFunction("%v = tail call nsz double @llvm.fmuladd.f64(double %a, double %b, double %a)\nret double %v"),
          { 1, 1 },
          "unflagged" },
        { "declare double @llvm.fma.f64(double, double, double)\n" +
              boundsFunction("%v = call double @llvm.fma.f64(double %a, double %b, double %a) #0\nret double %v") +
              "attributes #0 = { \"denormal-fp-math\"=\"positive-zero\" }\n",
          { 1, 1 },
          "attributes" }
    };
    for (const auto& test : cases) {
        auto result = boundIr(clang, test.ir, "test", test.inputs);
        CHECK(!result);
        if (!result)
            check(result.error().find(test.message) != std::string::npos, result.error().c_str(), __FILE__, __LINE__);
    }
    auto missing = boundIr(clang, boundsFunction("ret double %a"), "absent", std::vector<double>{ 1, 1 });
    CHECK(!missing && missing.error().find("not found") != std::string::npos);
    auto quoted = boundIr(clang, "define double @\"quoted name\"(double %\"a b\") { ret double %\"a b\" }\n",
                          "\"quoted name\"", std::vector<double>{ 2 });
    CHECK(quoted && quoted->result.magnitude == 2);
    int original = std::fegetround();
    CHECK(std::fesetround(FE_UPWARD) == 0);
    auto wrongHost = boundIr(clang, boundsFunction("ret double %a"), "test", std::vector<double>{ 1, 1 });
    CHECK(std::fesetround(original) == 0);
    CHECK(!wrongHost && wrongHost.error().find("analysis host") != std::string::npos);
}

void boundsCliAndScientificJson(const std::string& clang)
{
    JsonWriter number;
    number.beginArray().number(0x1p-53).number(std::numeric_limits<double>::denorm_min()).endArray();
    auto decoded = parseJson(number.text());
    CHECK(decoded && decoded->arrVal[0].numVal == 0x1p-53 &&
          decoded->arrVal[1].numVal == std::numeric_limits<double>::denorm_min());
    bool threw = false;
    try {
        JsonWriter invalid;
        invalid.number(std::numeric_limits<double>::infinity());
    } catch (const std::logic_error&) {
        threw = true;
    }
    CHECK(threw);
    Result help = runForge({ "bounds", "--help" });
    CHECK(help.code == 0 && help.out.starts_with("usage: forge bounds") && help.err.empty());
    CHECK(runForge({ "--help" }).out.find("bounds") != std::string::npos);
    std::string file = fixturesDirectory() + "bounds/dot3.ll";
    Result report = runForge({ "bounds", file, "--function", "dot3", "--magnitudes", "1,1,1,1,1,1" });
    CHECK(report.code == 0 && report.err.empty());
    auto json = parseJson(report.out);
    CHECK(json && json->get("status") && json->get("status")->strVal == "bounded");
    CHECK(json && json->get("assumptions") && json->get("assumptions")->arrVal.size() == 4);
    if (json && json->get("result")) {
        auto ir = readFile(file);
        auto direct = ir ? boundIr(clang, *ir, "dot3", std::vector<double>(6, std::nextafter(1.0, 2.0))) : std::expected<BoundsReport, std::string>(std::unexpected("missing fixture"));
        CHECK(direct && json->get("result")->get("absoluteError")->numVal > direct->result.absoluteError);
        CHECK(json->get("result")->get("absoluteError")->numVal < 8 * 0x1p-53 * (1 + 1e-12));
    }
    for (std::string_view input : { "-1,1,1,1,1,1", "nan,1,1,1,1,1", "1,", "1,,1", "1e-999", "1e999", "1junk" }) {
        Result invalid = runForge({ "bounds", file, "--function", "dot3", "--magnitudes", input });
        CHECK(invalid.code == 2 && invalid.out.empty() && invalid.err.starts_with("forge bounds:"));
    }
    Result missing = runForge({ "bounds", "missing-bounds-file.ll", "--function", "dot3", "--magnitudes", "1" });
    CHECK(missing.code == 2 && missing.out.empty() && missing.err.find("missing-bounds-file") != std::string::npos);
    Result syntax = runForge({ "bounds" });
    CHECK(syntax.code == 2 && syntax.out.empty() && syntax.err.starts_with("forge bounds:"));
    Result wrongCount = runForge({ "bounds", file, "--function", "dot3", "--magnitudes", "1" });
    CHECK(wrongCount.code == 2 && wrongCount.out.empty() && wrongCount.err.find("every argument") != std::string::npos);
}

int runBoundsTests()
{
    int before = checks, failedBefore = failures;
    CompileCommand command;
    command.file = "input.c";
    command.arguments = { "clang" };
    auto clang = findPinnedClang(command);
    CHECK(clang.has_value());
    if (clang) {
        boundsArithmeticMatchesHandDerivedBudgets(*clang);
        boundsDotCrossAndMatvecMatchKnownAnswers(*clang);
        boundsFmaCastsAndHigherOrderTerms(*clang);
        boundsFmuladdCoversFusedAndUnfusedEvaluation(*clang);
        boundsUnderflowAndMeasuredFloatErrors(*clang);
        boundsRejectUnsupportedOrInvalidSemantics(*clang);
        boundsCliAndScientificJson(*clang);
    }
    std::fprintf(stderr, "bounds: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}

namespace {
PsSnapshot makePsTestSnapshot(std::uint64_t timeShiftNs = 0)
{
    PsSnapshot snap;
    snap.capturedAtUnixMs = 1795555200000LL + static_cast<std::int64_t>(timeShiftNs / 1000000ULL);
    snap.logicalProcessors = 4;
    snap.systemMemoryBytes = 8ULL * 1024 * 1024 * 1024;
    snap.availableMemoryBytes = 2ULL * 1024 * 1024 * 1024;
    snap.systemIdleNs = 10'000'000'000ULL;
    snap.systemKernelNs = 12'000'000'000ULL;
    snap.systemUserNs = 3'000'000'000ULL;

    auto mk = [&](std::uint32_t pid, std::uint32_t ppid, const char* name, std::uint64_t createTime) {
        PsProcess p;
        p.pid = pid;
        p.ppid = ppid;
        p.name = name;
        p.createTime = createTime;
        p.startUnixMs = createTime >= 116444736000000000ULL
                            ? static_cast<std::int64_t>((createTime - 116444736000000000ULL) / 10000ULL)
                            : 0;
        p.sessionId = 1;
        p.basePriority = 8;
        p.threads = 2;
        p.handles = 50;
        return p;
    };

    const std::uint64_t baseFt = 134138200000000000ULL;
    // PID 0 Idle
    {
        PsProcess p = mk(0, 0, "System Idle Process", 0);
        p.accessDenied = true;
        p.sessionId = 0;
        snap.processes.push_back(std::move(p));
    }
    // PID 4 System (accessDenied)
    {
        PsProcess p = mk(4, 0, "System", baseFt);
        p.accessDenied = true;
        p.sessionId = 0;
        p.threads = 120;
        p.handles = 2400;
        p.workingSetBytes = 4096 * 100;
        snap.processes.push_back(std::move(p));
    }
    // PID 100 explorer.exe (grandparent of forge)
    {
        PsProcess p = mk(100, 4, "explorer.exe", baseFt + 1000);
        p.exe = "C:\\Windows\\explorer.exe";
        p.commandLine = "C:\\Windows\\explorer.exe";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 40ULL * 1024 * 1024;
        p.commitBytes = 60ULL * 1024 * 1024;
        p.threads = 20;
        p.handles = 500;
        snap.processes.push_back(std::move(p));
    }
    // PID 200 pwsh.exe (parent of forge)
    {
        PsProcess p = mk(200, 100, "pwsh.exe", baseFt + 2000);
        p.exe = "C:\\Program Files\\PowerShell\\7\\pwsh.exe";
        p.commandLine = "pwsh.exe -NoLogo";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 50ULL * 1024 * 1024;
        p.commitBytes = 70ULL * 1024 * 1024;
        p.threads = 8;
        p.handles = 200;
        snap.processes.push_back(std::move(p));
    }
    // PID 300 forge.exe (selfPid)
    {
        PsProcess p = mk(300, 200, "forge.exe", baseFt + 3000);
        p.exe = "C:\\Users\\USER\\Devel\\Forge\\toolkit\\build\\forge.exe";
        p.commandLine = "forge ps";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 5ULL * 1024 * 1024;
        p.commitBytes = 6ULL * 1024 * 1024;
        p.threads = 1;
        p.handles = 40;
        snap.processes.push_back(std::move(p));
    }
    // PID 400 node.exe (sibling of forge, listens on 3000 and udp 5353)
    {
        PsProcess p = mk(400, 200, "node.exe", baseFt + 4000);
        p.exe = "C:\\serverDir\\node.exe";
        p.commandLine = "node server.js --port 3000";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 80ULL * 1024 * 1024;
        p.commitBytes = 90ULL * 1024 * 1024;
        p.cpuKernelNs = 100'000'000ULL;
        p.cpuUserNs = 400'000'000ULL;
        p.ioReadBytes = 1000;
        p.ioWriteBytes = 500;
        p.threads = 11;
        p.handles = 312;
        p.ports.push_back(PsPort{ "tcp4", "listen", "127.0.0.1", 3000 });
        p.ports.push_back(PsPort{ "udp4", "bound", "0.0.0.0", 5353 });
        p.establishedTcpCount = 12;
        snap.processes.push_back(std::move(p));
    }
    // PID 401 worker.exe (child of node, suspended, highest memory & IO)
    {
        PsProcess p = mk(401, 400, "worker.exe", baseFt + 5000);
        p.state = "suspended";
        p.exe = "C:\\serverDir\\worker.exe";
        p.commandLine = "worker.exe --batch";
        p.user = "HOST\\svc";
        p.elevated = true;
        p.integrity = "high";
        p.priorityClass = "below_normal";
        p.privateWorkingSetBytes = 200ULL * 1024 * 1024;
        p.commitBytes = 250ULL * 1024 * 1024;
        p.ioReadBytes = 500'000;
        p.ioWriteBytes = 100'000;
        p.threads = 4;
        p.handles = 80;
        snap.processes.push_back(std::move(p));
    }
    // PID 500 orphan.exe (ppid=400, but created BEFORE 400 -> PID reuse, not a child of 400!)
    {
        PsProcess p = mk(500, 400, "orphan.exe", baseFt + 1500);
        p.exe = "C:\\tools\\orphan.exe";
        p.commandLine = "orphan.exe";
        p.user = "HOST\\dev";
        p.elevated = false;
        p.integrity = "medium";
        p.priorityClass = "normal";
        p.privateWorkingSetBytes = 10ULL * 1024 * 1024;
        p.commitBytes = 12ULL * 1024 * 1024;
        snap.processes.push_back(std::move(p));
    }
    return snap;
}

struct PsRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

PsRunCapture runPs(std::span<const std::string_view> args, const PsBackend& backend, bool colorHelp = false)
{
    PsRunCapture cap;
    Sink out{ &cap.out, writeString, colorHelp };
    Sink err{ &cap.err, writeString, colorHelp };
    cap.code = runPsWithBackend(args, out, err, backend);
    return cap;
}

PsRunCapture runPs(std::initializer_list<std::string_view> args, const PsBackend& backend, bool colorHelp = false)
{
    return runPs(std::span<const std::string_view>(args.begin(), args.size()), backend, colorHelp);
}

PsBackend makeFakePsBackend(PsSnapshot snap, std::vector<std::string>* actionLog = nullptr,
                            PsSnapshotRequest* lastReq = nullptr)
{
    PsBackend b;
    b.selfPid = []() -> std::uint32_t { return 300; };
    b.snapshot = [snap = std::move(snap), lastReq](const PsSnapshotRequest& req) -> std::expected<PsSnapshot, std::string> {
        if (lastReq) *lastReq = req;
        PsSnapshot out = snap;
        if (req.fast) {
            for (auto& p : out.processes) {
                p.exe.reset();
                p.commandLine.reset();
                p.cwd.reset();
                p.user.reset();
                p.elevated.reset();
                p.integrity.reset();
                p.priorityClass.reset();
            }
        } else if (req.includeCwd) {
            for (auto& p : out.processes)
                if (!p.accessDenied) p.cwd = "C:\\work\\" + p.name;
        }
        return out;
    };
    b.sleepMs = [](std::uint64_t) {};
    b.kill = [actionLog](const PsProcess& target, bool graceful, bool force, std::uint64_t timeoutMs,
                         std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (actionLog)
            actionLog->push_back("kill:" + std::to_string(target.pid) + ":g=" + (graceful ? "1" : "0") +
                                 ":f=" + (force ? "1" : "0") + ":t=" + std::to_string(timeoutMs));
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused",
                                   "createTime mismatch" };
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "" };
    };
    b.suspend = [actionLog](const PsProcess& target, std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused",
                                   "createTime mismatch" };
        if (actionLog) actionLog->push_back("suspend:" + std::to_string(target.pid));
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "" };
    };
    b.resume = [actionLog](const PsProcess& target, std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused",
                                   "createTime mismatch" };
        if (actionLog) actionLog->push_back("resume:" + std::to_string(target.pid));
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "" };
    };
    b.setPriority = [actionLog](const PsProcess& target, std::string_view prio,
                                std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused",
                                   "createTime mismatch" };
        if (actionLog) actionLog->push_back("priority:" + std::to_string(target.pid) + ":" + std::string(prio));
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "" };
    };
    b.wait = [](std::uint32_t pid, std::optional<std::uint64_t> timeoutMs,
                std::optional<std::uint64_t>) -> PsWaitResult {
        if (pid == 401)
            return PsWaitResult{ pid, 0, "timed_out", std::nullopt, timeoutMs.value_or(0), "timeout" };
        return PsWaitResult{ pid, 134138200000004000ULL, "exited", 0u, 12, "" };
    };
    return b;
}

void psHelpAndArgValidation()
{
    PsBackend b = makeFakePsBackend(makePsTestSnapshot());
    {
        auto r = runPs({ "--help" }, b);
        CHECK(r.code == 0 && r.err.empty() && r.out.find("usage: forge ps") != std::string::npos);
        CHECK(r.out.find("kill") != std::string::npos && r.out.find("top") != std::string::npos);
    }
    {
        auto r = runPs({ "-h" }, b);
        CHECK(r.code == 0 && r.err.empty() && r.out.find("usage: forge ps") != std::string::npos);
    }
    const std::vector<std::vector<std::string_view>> badArgs = {
        { "--bogus" },
        { "--pid", "abc" },
        { "--port", "0" },
        { "--port", "70000" },
        { "--top", "0" },
        { "--sample", "5" },
        { "--sample", "70000" },
        { "--sort", "bogus" },
        { "--asc", "--desc" },
        { "--state", "zombie" },
        { "kill" },
        { "kill", "400", "401", "--create-time", "123" },
        { "kill", "--name", "node", "--create-time", "123" },
        { "priority", "400" },
        { "priority", "400", "super_high" },
        { "wait" },
        { "top", "--interval", "5" },
    };
    for (const auto& args : badArgs) {
        auto r = runPs(args, b);
        CHECK(r.code == 2 && r.out.empty() && r.err.starts_with("forge ps:"));
    }
}

void psFilteringSortingAndJsonSchema()
{
    PsSnapshotRequest lastReq;
    PsBackend b = makeFakePsBackend(makePsTestSnapshot(), nullptr, &lastReq);

    // Default snapshot + JSON schema + accessDenied nulls
    {
        auto r = runPs({}, b);
        CHECK(r.code == 0 && r.err.empty());
        auto doc = parseJson(r.out);
        CHECK(doc.has_value() && doc->isObject());
        if (doc) {
            const JsonValue* sum = doc->get("summary");
            const JsonValue* procs = doc->get("processes");
            CHECK(sum && sum->get("processCount")->intOr() == 8);
            CHECK(sum && sum->get("accessibleCount")->intOr() == 6);
            CHECK(sum && sum->get("accessDeniedCount")->intOr() == 2);
            CHECK(sum && sum->get("matchedCount")->intOr() == 8);
            CHECK(sum && sum->get("logicalProcessors")->intOr() == 4);
            CHECK(procs && procs->isArray() && procs->arrVal.size() == 8);
            // PID 4 is index 1 (default sort is pid asc)
            const JsonValue& sys = procs->arrVal[1];
            CHECK(sys.get("pid")->intOr() == 4);
            CHECK(sys.get("accessDenied")->boolOr() == true);
            CHECK(sys.get("exe")->isNull() && sys.get("commandLine")->isNull() && sys.get("user")->isNull());
            // PID 400 has ports and establishedTcpCount
            const JsonValue& node = procs->arrVal[5];
            CHECK(node.get("pid")->intOr() == 400);
            CHECK(node.get("establishedTcpCount")->intOr() == 12);
            CHECK(node.get("ports")->arrVal.size() == 2);
        }
    }
    // --pid comma-separated
    {
        auto r = runPs({ "--pid", "400,401" }, b);
        auto doc = parseJson(r.out);
        CHECK(r.code == 0 && doc && doc->get("processes")->arrVal.size() == 2);
    }
    // --name case-insensitive on name and exe
    {
        auto r = runPs({ "--name", "NODE" }, b);
        auto doc = parseJson(r.out);
        CHECK(r.code == 0 && doc && doc->get("processes")->arrVal.size() == 1 &&
              doc->get("processes")->arrVal[0].get("pid")->intOr() == 400);
        auto r2 = runPs({ "--name", "serverdir" }, b);
        auto doc2 = parseJson(r2.out);
        CHECK(r2.code == 0 && doc2 && doc2->get("processes")->arrVal.size() == 2);
    }
    // --cmd, --port (TCP + UDP), --listening, --user, --state
    {
        auto rCmd = runPs({ "--cmd", "SERVER.JS" }, b);
        auto dCmd = parseJson(rCmd.out);
        CHECK(dCmd && dCmd->get("processes")->arrVal.size() == 1 &&
              dCmd->get("processes")->arrVal[0].get("pid")->intOr() == 400);

        auto rTcp = runPs({ "--port", "3000" }, b);
        auto dTcp = parseJson(rTcp.out);
        CHECK(dTcp && dTcp->get("processes")->arrVal.size() == 1 &&
              dTcp->get("processes")->arrVal[0].get("pid")->intOr() == 400);

        auto rUdp = runPs({ "--port", "5353" }, b);
        auto dUdp = parseJson(rUdp.out);
        CHECK(dUdp && dUdp->get("processes")->arrVal.size() == 1 &&
              dUdp->get("processes")->arrVal[0].get("pid")->intOr() == 400);

        auto rLis = runPs({ "--listening" }, b);
        auto dLis = parseJson(rLis.out);
        CHECK(dLis && dLis->get("processes")->arrVal.size() == 1);

        auto rUsr = runPs({ "--user", "SVC" }, b);
        auto dUsr = parseJson(rUsr.out);
        CHECK(dUsr && dUsr->get("processes")->arrVal.size() == 1 &&
              dUsr->get("processes")->arrVal[0].get("pid")->intOr() == 401);

        auto rState = runPs({ "--state", "suspended" }, b);
        auto dState = parseJson(rState.out);
        CHECK(dState && dState->get("processes")->arrVal.size() == 1 &&
              dState->get("processes")->arrVal[0].get("pid")->intOr() == 401);
    }
    // --parent, --descendants, --ancestors (with PID-reuse createTime guard!)
    {
        auto rPar = runPs({ "--parent", "400" }, b);
        auto dPar = parseJson(rPar.out);
        // Must include 401 and exclude 500 (orphan whose createTime < 400's createTime)
        CHECK(dPar && dPar->get("processes")->arrVal.size() == 1 &&
              dPar->get("processes")->arrVal[0].get("pid")->intOr() == 401);

        auto rDesc = runPs({ "--descendants", "200" }, b);
        auto dDesc = parseJson(rDesc.out);
        CHECK(dDesc && dDesc->get("processes")->arrVal.size() == 4); // 200, 300, 400, 401

        auto rAnc = runPs({ "--ancestors", "401" }, b);
        auto dAnc = parseJson(rAnc.out);
        CHECK(dAnc && dAnc->get("processes")->arrVal.size() == 5); // 401 -> 400 -> 200 -> 100 -> 4
    }
    // --sort + --top + matchedCount before truncation
    {
        auto r = runPs({ "--sort", "mem", "--top", "2" }, b);
        auto d = parseJson(r.out);
        CHECK(d && d->get("summary")->get("matchedCount")->intOr() == 8);
        CHECK(d && d->get("processes")->arrVal.size() == 2);
        CHECK(d && d->get("processes")->arrVal[0].get("pid")->intOr() == 401);
        CHECK(d && d->get("processes")->arrVal[1].get("pid")->intOr() == 400);

        auto rAsc = runPs({ "--sort", "mem", "--asc", "--top", "1", "--user", "dev" }, b);
        auto dAsc = parseJson(rAsc.out);
        CHECK(dAsc && dAsc->get("processes")->arrVal[0].get("pid")->intOr() == 300);

        auto rIo = runPs({ "--sort", "io", "--top", "1" }, b);
        auto dIo = parseJson(rIo.out);
        CHECK(dIo && dIo->get("processes")->arrVal[0].get("pid")->intOr() == 401);
    }
    // --fast and --cwd propagate to backend
    {
        auto rFast = runPs({ "--fast", "--pid", "400" }, b);
        auto dFast = parseJson(rFast.out);
        CHECK(rFast.code == 0 && lastReq.fast && !lastReq.includeCwd);
        CHECK(dFast && dFast->get("processes")->arrVal[0].get("exe")->isNull());

        auto rCwd = runPs({ "--cwd", "--pid", "400" }, b);
        auto dCwd = parseJson(rCwd.out);
        CHECK(rCwd.code == 0 && !lastReq.fast && lastReq.includeCwd);
        CHECK(dCwd && dCwd->get("processes")->arrVal[0].get("cwd")->strOr() == "C:\\work\\node.exe");
    }
}

void psTreeBuilderAndCycleGuard()
{
    PsBackend b = makeFakePsBackend(makePsTestSnapshot());
    auto r = runPs({ "--tree", "--sort", "pid", "--asc" }, b);
    auto d = parseJson(r.out);
    CHECK(r.code == 0 && d.has_value());
    if (d) {
        const auto& arr = d->get("processes")->arrVal;
        CHECK(arr.size() == 8);
        // Verify PID 500 (orphan) is a root (depth 0), not under 400, while 401 is under 400 (depth
        // 4)
        std::map<std::int64_t, std::int64_t> depthByPid;
        for (const auto& item : arr) depthByPid[item.get("pid")->intOr()] = item.get("treeDepth")->intOr();
        CHECK(depthByPid[4] == 0);
        CHECK(depthByPid[100] == 1);
        CHECK(depthByPid[200] == 2);
        CHECK(depthByPid[300] == 3);
        CHECK(depthByPid[400] == 3);
        CHECK(depthByPid[401] == 4);
        CHECK(depthByPid[500] == 0);
    }

    // Cycle immunity: 700 <-> 701 with equal createTime
    PsSnapshot cyc;
    PsProcess p1;
    p1.pid = 700;
    p1.ppid = 701;
    p1.name = "a.exe";
    p1.createTime = 134138200000001000ULL;
    PsProcess p2;
    p2.pid = 701;
    p2.ppid = 700;
    p2.name = "b.exe";
    p2.createTime = 134138200000001000ULL;
    cyc.processes = { p1, p2 };
    PsBackend bc = makeFakePsBackend(std::move(cyc));
    auto rc = runPs({ "--tree" }, bc);
    auto dc = parseJson(rc.out);
    CHECK(rc.code == 0 && dc && dc->get("processes")->arrVal.size() == 2);
    auto ra = runPs({ "--ancestors", "700" }, bc);
    auto da = parseJson(ra.out);
    CHECK(ra.code == 0 && da && da->get("processes")->arrVal.size() == 2);
}

void psDeltaComputesCpuAndIoRates()
{
    PsSnapshot before = makePsTestSnapshot();
    PsSnapshot after = before;
    after.systemIdleNs += 1'200'000'000ULL;
    after.systemKernelNs += 1'500'000'000ULL; // includes idle -> 300ms busy kernel
    after.systemUserNs += 500'000'000ULL;     // 500ms busy user -> 800/2000 = 40% total
    after.processes[0].cpuKernelNs += 1'200'000'000ULL; // PID 0 idle ticks must NOT appear as busy cpuPercent
    // PID 400 (index 5): +200ms kernel, +400ms user over 500ms wall on 4 cores -> 30%
    after.processes[5].cpuKernelNs += 200'000'000ULL;
    after.processes[5].cpuUserNs += 400'000'000ULL;
    after.processes[5].ioReadBytes += 1000;
    after.processes[5].ioWriteBytes += 200;
    // PID 401 (index 6): recycled PID (different createTime) -> rates must stay null!
    after.processes[6].createTime += 99999;
    after.processes[6].cpuUserNs += 900'000'000ULL;

    applyPsDelta(after, before, 500'000'000ULL);
    CHECK(!after.processes[0].cpuPercent.has_value());
    CHECK(after.systemCpuPercent && std::fabs(*after.systemCpuPercent - 40.0) < 0.01);
    CHECK(after.systemCpuKernelPercent && std::fabs(*after.systemCpuKernelPercent - 15.0) < 0.01);
    CHECK(after.systemCpuUserPercent && std::fabs(*after.systemCpuUserPercent - 25.0) < 0.01);
    CHECK(after.processes[5].cpuPercent && std::fabs(*after.processes[5].cpuPercent - 30.0) < 0.01);
    CHECK(after.processes[5].ioReadBytesPerSec && std::fabs(*after.processes[5].ioReadBytesPerSec - 2000.0) < 0.01);
    CHECK(after.processes[5].ioWriteBytesPerSec && std::fabs(*after.processes[5].ioWriteBytesPerSec - 400.0) < 0.01);
    CHECK(!after.processes[6].cpuPercent.has_value());
    CHECK(!after.processes[6].ioReadBytesPerSec.has_value());
}

void psActionsSafetyAndOrdering()
{
    std::vector<std::string> log;
    PsBackend b = makeFakePsBackend(makePsTestSnapshot(), &log);

    // Protected PIDs: 0, 4, self (300), parent (200), grandparent (100)
    for (std::string_view pidStr : { "0", "4", "300", "200", "100" }) {
        log.clear();
        auto r = runPs({ "kill", pidStr, "--force" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 1 && log.empty());
        CHECK(d && d->get("results")->arrVal.size() == 1 &&
              d->get("results")->arrVal[0].get("status")->strOr() == "refused");
    }

    // Default kill is graceful, --force is force, --graceful --force escalates
    log.clear();
    CHECK(runPs({ "kill", "400" }, b).code == 0);
    CHECK(log == std::vector<std::string>{ "kill:400:g=1:f=0:t=3000" });

    log.clear();
    CHECK(runPs({ "kill", "400", "--force" }, b).code == 0);
    CHECK(log == std::vector<std::string>{ "kill:400:g=0:f=1:t=3000" });

    log.clear();
    CHECK(runPs({ "kill", "400", "--graceful", "--force", "--timeout", "500" }, b).code == 0);
    CHECK(log == std::vector<std::string>{ "kill:400:g=1:f=1:t=500" });

    // kill --tree --force: suspends parent-first then kills leaves-to-root (401 then 400; NOT
    // orphan 500!)
    log.clear();
    CHECK(runPs({ "kill", "400", "--tree", "--force" }, b).code == 0);
    CHECK((log == std::vector<std::string>{ "suspend:400", "suspend:401", "kill:401:g=0:f=1:t=3000",
                                            "kill:400:g=0:f=1:t=3000" }));

    // suspend --tree is root-to-leaves; resume --tree is leaves-to-root
    log.clear();
    CHECK(runPs({ "suspend", "400", "--tree" }, b).code == 0);
    CHECK((log == std::vector<std::string>{ "suspend:400", "suspend:401" }));

    log.clear();
    CHECK(runPs({ "resume", "400", "--tree" }, b).code == 0);
    CHECK((log == std::vector<std::string>{ "resume:401", "resume:400" }));

    // priority
    log.clear();
    CHECK(runPs({ "priority", "400", "below_normal" }, b).code == 0);
    CHECK(log == std::vector<std::string>{ "priority:400:below_normal" });

    // --create-time mismatch refuses without calling backend
    log.clear();
    {
        auto r = runPs({ "kill", "400", "--force", "--create-time", "999" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 1 && log.empty());
        CHECK(d && d->get("results")->arrVal[0].get("status")->strOr() == "pid_reused");
    }

    // --dry-run never executes
    log.clear();
    {
        auto r = runPs({ "kill", "400", "--tree", "--force", "--dry-run" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 0 && log.empty());
        CHECK(d && d->get("dryRun")->boolOr() == true && d->get("results")->arrVal.size() == 2 &&
              d->get("results")->arrVal[0].get("status")->strOr() == "would_act");
    }

    // Bulk --name matching >1 requires --yes unless --dry-run
    log.clear();
    {
        auto r = runPs({ "kill", "--name", "serverdir", "--force" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 2 && log.empty());
        CHECK(d && d->get("results")->arrVal.size() == 2 &&
              d->get("results")->arrVal[0].get("status")->strOr() == "confirmation_required");

        auto rDry = runPs({ "kill", "--name", "serverdir", "--force", "--dry-run" }, b);
        CHECK(rDry.code == 0 && log.empty());

        auto rYes = runPs({ "kill", "--name", "serverdir", "--force", "--yes" }, b);
        CHECK(rYes.code == 0 && log.size() == 2);

        auto rNone = runPs({ "kill", "--name", "no_such_proc_xyz", "--force", "--yes" }, b);
        CHECK(rNone.code == 1);
    }
}

void psWaitAndTopOnce()
{
    PsBackend b = makeFakePsBackend(makePsTestSnapshot());
    {
        auto r = runPs({ "wait", "400", "--timeout", "2000" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 0 && d && d->get("results")->arrVal.size() == 1);
        CHECK(d && d->get("results")->arrVal[0].get("status")->strOr() == "exited");
        CHECK(d && d->get("results")->arrVal[0].get("exitCode")->intOr(-1) == 0);
    }
    {
        auto r = runPs({ "wait", "401", "--timeout", "50" }, b);
        auto d = parseJson(r.out);
        CHECK(r.code == 1 && d && d->get("results")->arrVal[0].get("status")->strOr() == "timed_out");
    }
    {
        auto r = runPs({ "top", "--once", "--interval", "0", "--width", "100", "--height", "12", "--sort", "mem" }, b);
        CHECK(r.code == 0 && r.err.empty());
        CHECK(r.out.find("\x1b[") == std::string::npos); // plain text on non-color sink
        CHECK(r.out.find("forge ps top") != std::string::npos);
        CHECK(r.out.find("worker.exe") != std::string::npos);
        CHECK(r.out.find("node.exe") != std::string::npos);
        CHECK(r.out.find("3000") != std::string::npos);
    }
    {
        PsSnapshot snap = makePsTestSnapshot();
        PsTopState st;
        st.treeMode = true;
        st.sortField = "pid";
        st.ascending = true;
        st.showDetail = true;
        st.selectedPid = 400;
        std::string ansiFrame = renderPsTopFrame(snap, st, 110, 20, true);
        CHECK(ansiFrame.find("\x1b[H") != std::string::npos);
        CHECK(ansiFrame.find("node server.js --port 3000") != std::string::npos);
    }
    // Interactive key state machine: navigation, sort, filter, detail, pause, guarded prompts, quit
    {
        std::vector<std::string> log;
        PsSnapshot snap = makePsTestSnapshot();
        PsBackend bt = makeFakePsBackend(snap, &log);
        PsTopState st;
        st.sortField = "pid";
        st.ascending = true;
        bool refresh = false;

        CHECK(handlePsTopKey(st, snap, "Home", bt, 10, &refresh) && st.selectedPid == 0);
        CHECK(handlePsTopKey(st, snap, "j", bt, 10, &refresh) && st.selectedPid == 4);
        CHECK(handlePsTopKey(st, snap, "End", bt, 10, &refresh) && st.selectedPid == 500);
        CHECK(handlePsTopKey(st, snap, "k", bt, 10, &refresh) && st.selectedPid == 401);
        CHECK(handlePsTopKey(st, snap, "m", bt, 10, &refresh) && st.sortField == "mem" && !st.ascending);
        CHECK(handlePsTopKey(st, snap, "r", bt, 10, &refresh) && st.ascending);
        CHECK(handlePsTopKey(st, snap, "t", bt, 10, &refresh) && st.treeMode);
        CHECK(handlePsTopKey(st, snap, "Space", bt, 10, &refresh) && st.paused);
        CHECK(handlePsTopKey(st, snap, "Enter", bt, 10, &refresh) && st.showDetail);
        CHECK(handlePsTopKey(st, snap, "+", bt, 10, &refresh) && st.intervalMs == 1500);
        CHECK(handlePsTopKey(st, snap, "-", bt, 10, &refresh) && st.intervalMs == 1000);

        // Filter to "node"
        CHECK(handlePsTopKey(st, snap, "/", bt, 10, &refresh) && st.filterEditing);
        for (std::string_view ch : { "n", "o", "d", "e", "x", "Backspace", "Enter" })
            CHECK(handlePsTopKey(st, snap, ch, bt, 10, &refresh));
        CHECK(!st.filterEditing && st.filter == "node");

        // Trigger guarded force-kill on node.exe (PID 400) via K -> f
        CHECK(handlePsTopKey(st, snap, "K", bt, 10, &refresh) && st.promptMode == "kill");
        CHECK(handlePsTopKey(st, snap, "f", bt, 10, &refresh) && st.promptMode.empty() && refresh);
        CHECK(log.size() == 1 && log[0].starts_with("kill:400:g=0:f=1"));

        // Priority prompt P -> 2 (below_normal)
        log.clear();
        CHECK(handlePsTopKey(st, snap, "P", bt, 10, &refresh) && st.promptMode == "priority");
        CHECK(handlePsTopKey(st, snap, "2", bt, 10, &refresh) && log == std::vector<std::string>{ "priority:400:below_normal" });

        // Cancel prompt K -> n
        log.clear();
        CHECK(handlePsTopKey(st, snap, "K", bt, 10, &refresh) && st.promptMode == "kill");
        CHECK(handlePsTopKey(st, snap, "n", bt, 10, &refresh) && st.promptMode.empty() && log.empty());

        // Clear filter via / -> Esc, select self PID 300, confirm K -> f is refused!
        CHECK(handlePsTopKey(st, snap, "/", bt, 10, &refresh));
        CHECK(handlePsTopKey(st, snap, "Esc", bt, 10, &refresh) && st.filter.empty());
        st.selectedPid = 300;
        log.clear();
        CHECK(handlePsTopKey(st, snap, "K", bt, 10, &refresh));
        CHECK(handlePsTopKey(st, snap, "f", bt, 10, &refresh) && log.empty() &&
              st.statusMessage.find("refused") != std::string::npos);

        // Quit
        CHECK(!handlePsTopKey(st, snap, "q", bt, 10, &refresh));
    }
}
} // namespace

namespace {

using DuFakeDirs = std::map<std::string, DuListing>;

DuEntry duDir(std::string name)
{
    DuEntry entry;
    entry.name = std::move(name);
    entry.isDir = true;
    return entry;
}

// id 0 is "unknown", so the entry can never be a duplicate.
DuEntry duFile(std::string name, std::uint64_t logical, std::uint64_t allocated, std::int64_t mtime = 0, std::uint64_t id = 0)
{
    DuEntry entry;
    entry.name = std::move(name);
    entry.logicalBytes = logical;
    entry.allocatedBytes = allocated;
    entry.mtime = mtime;
    entry.id.lo = id;
    return entry;
}

DuEntry duLink(std::string name)
{
    DuEntry entry;
    entry.name = std::move(name);
    entry.isDir = true;
    entry.isLink = true;
    entry.reparseTag = 0xA0000003;
    return entry;
}

// A directory listing of entries, status Ok.
DuListing duListing(std::vector<DuEntry> entries)
{
    DuListing listing;
    listing.entries = std::move(entries);
    return listing;
}

DuListing duDenied()
{
    DuListing listing;
    listing.status = DuListing::Status::Denied;
    listing.message = "denied";
    return listing;
}

// A source over dirs, keyed by path ("r", "r/a"). Roots resolve to themselves on the volume that
// volumes names (default 7); a path not in dirs fails to open.
DuSource duFakeSource(const DuFakeDirs& dirs, std::map<std::string, std::uint64_t> volumes = {})
{
    DuSource source;
    source.list = [&dirs](const std::string& path) {
        auto found = dirs.find(path);
        if (found != dirs.end())
            return found->second;
        DuListing gone;
        gone.status = DuListing::Status::Failed;
        gone.message = "gone";
        return gone;
    };
    source.openRoot = [&dirs, volumes](const std::string& typed) -> std::expected<DuRoot, std::string> {
        if (!dirs.contains(typed))
            return std::unexpected("no such directory");
        auto volume = volumes.find(typed);
        return DuRoot{ typed, volume == volumes.end() ? 7 : volume->second };
    };
    return source;
}

// Runs forge du on source at time 3,000,000 s, capturing its output.
Result runDu(std::vector<std::string_view> args, const DuSource& source)
{
    Result result;
    result.code = runDuWithSource(args, Sink{ &result.out, writeString }, Sink{ &result.err, writeString }, source, 3000000);
    return result;
}

// The parsed stdout of a run, or null (and a failed check) when it is not one JSON document.
std::optional<JsonValue> duJson(const Result& result)
{
    std::optional<JsonValue> value = parseJson(result.out);
    CHECK(value.has_value());
    return value;
}

// The integer member name of value, -1 when missing.
std::int64_t duInt(const JsonValue* value, std::string_view name)
{
    const JsonValue* member = value != nullptr ? value->get(name) : nullptr;
    return member != nullptr && member->intVal ? *member->intVal : -1;
}

// The i-th child of a parsed node, or null.
const JsonValue* duChild(const JsonValue& node, std::size_t i)
{
    const JsonValue* children = node.get("children");
    return children != nullptr && i < children->arrVal.size() ? &children->arrVal[i] : nullptr;
}

std::string duPath(const JsonValue* node)
{
    const JsonValue* path = node != nullptr ? node->get("path") : nullptr;
    return path != nullptr ? std::string(path->strOr()) : std::string("<missing>");
}

// r: a (2 files), b/c (1 file), 1 file, 1 junction.
DuFakeDirs duSampleTree()
{
    return {
        { "r", duListing({ duDir("a"), duDir("b"), duFile("r1", 10, 4096), duLink("l") }) },
        { "r/a", duListing({ duFile("a1", 100, 4096), duFile("a2", 50, 4096) }) },
        { "r/b", duListing({ duDir("c") }) },
        { "r/b/c", duListing({ duFile("c1", 1000, 4096) }) },
    };
}

void duSizeAndCutoffParsing()
{
    CHECK(formatDuSize(0) == "0 B");
    CHECK(formatDuSize(1023) == "1023 B");
    CHECK(formatDuSize(1024) == "1.0 KiB");
    CHECK(formatDuSize(1536) == "1.5 KiB");
    CHECK(formatDuSize(1048575) == "1023.9 KiB");
    CHECK(formatDuSize(std::uint64_t{ 3 } << 30) == "3.0 GiB");
    CHECK(formatDuSize(std::numeric_limits<std::uint64_t>::max()) == "15.9 EiB");

    CHECK(parseDuCutoff("30d", 10000000) == 10000000 - 30 * 86400);
    CHECK(parseDuCutoff("12h", 100000) == 100000 - 12 * 3600);
    CHECK(parseDuCutoff("90m", 100000) == 100000 - 90 * 60);
    CHECK(parseDuCutoff("2w", 2000000) == 2000000 - 14 * 86400);
    CHECK(parseDuCutoff("45s", 1000) == 955);
    CHECK(parseDuCutoff("0d", 1000) == 1000);
    CHECK(parseDuCutoff("1970-01-02", 5) == 86400);
    CHECK(parseDuCutoff("2024-02-29", 5) == 1709164800);
    CHECK(parseDuCutoff("2000-03-01", 5) == 951868800);
    for (std::string_view bad : { "", "d", "30", "30x", "-5d", "5.5d", "2023-02-29", "1900-02-29", "2024-13-01", "2024-00-10", "2024-01-00", "2024-1-01",
                                  "0000-01-01", "99999999999999999999d", "9223372036854775807w" }) {
        auto cutoff = parseDuCutoff(bad, 1000000);
        CHECK(!cutoff.has_value());
        CHECK(!cutoff.has_value() || cutoff.error().starts_with("forge du: invalid --older-than value"));
    }
    CHECK(!parseDuCutoff("2024-02-30", 5));
    CHECK(parseDuCutoff("2100-02-28", 5).has_value());
    CHECK(!parseDuCutoff("2100-02-29", 5));
}

void duCliValidation()
{
    DuFakeDirs dirs = duSampleTree();
    DuSource source = duFakeSource(dirs);
    for (auto args : std::vector<std::pair<std::vector<std::string_view>, std::string_view>>{
             { { "--bogus" }, "forge du: unknown option '--bogus'" },
             { { "--depth" }, "forge du: --depth needs a value" },
             { { "--depth", "x" }, "forge du: invalid --depth value 'x'" },
             { { "--depth", "-1" }, "forge du: invalid --depth value '-1'" },
             { { "--depth", "33" }, "forge du: --depth must be at most 32" },
             { { "--top", "0" }, "forge du: --top must be at least 1" },
             { { "--largest-files", "1.5" }, "forge du: invalid --largest-files value '1.5'" },
             { { "--threads", "0" }, "forge du: --threads must be 1..64" },
             { { "--threads", "65" }, "forge du: --threads must be 1..64" },
             { { "--ext", "a/b" }, "forge du: invalid --ext entry" },
             { { "--ext", "c,,h" }, "forge du: invalid --ext entry" },
             { { "--ext", "." }, "forge du: invalid --ext entry" },
             { { "--sort", "size" }, "forge du: invalid --sort value 'size'" },
             { { "--older-than", "soon" }, "forge du: invalid --older-than value 'soon'" },
             { { "--text", "--pretty" }, "forge du: --text and --pretty cannot be combined" },
             { { "r", "r/a" }, "forge du: paths overlap: 'r' and 'r/a'" },
             { { "r", "R" }, "forge du: paths overlap" },
             { { "R", "r" }, "forge du: paths overlap" },
             { { "r/a", "r" }, "forge du: paths overlap" },
         }) {
        Result r = runDu(args.first, source);
        CHECK(r.code == 2);
        CHECK(r.out.empty());
        CHECK(r.err.starts_with(args.second));
        CHECK(r.err.ends_with("\n"));
    }
    // A name that merely shares a prefix is not nested.
    dirs["ra"] = duListing({});
    CHECK(runDu({ "r", "ra" }, source).code == 0);

    Result help = runDu({ "--help" }, source);
    CHECK(help.code == 0 && help.err.empty() && help.out.starts_with("usage: forge du"));
    CHECK(runDu({ "-h", "--bogus" }, source).code == 2);

    Result missing = runDu({ "r", "nosuch" }, source);
    CHECK(missing.code == 1 && missing.out.empty());
    CHECK(missing.err == "forge du: nosuch: no such directory\n");

    // Without a scanner (non-Windows) valid arguments name the platform; invalid ones are still
    // rejected first.
    CHECK(runDu({ "r" }, DuSource{}).code == 1);
    CHECK(runDu({ "r" }, DuSource{}).err == "forge du: Windows only\n");
    CHECK(runDu({ "--bogus" }, DuSource{}).code == 2);
    CHECK(runDu({ "--help" }, DuSource{}).code == 0);

    // "--" ends options, so a root may start with '-'.
    dirs["-x"] = duListing({ duFile("f", 1, 1) });
    Result dashed = runDu({ "--", "-x" }, source);
    CHECK(dashed.code == 0);
    auto doc = duJson(dashed);
    CHECK(doc && duPath(&doc->get("roots")->arrVal[0]) == "-x");
    CHECK(runForge({ "du", "--help" }).code == 0);
}

void duTreeDepthTopAndSort()
{
    DuFakeDirs dirs = duSampleTree();
    DuSource source = duFakeSource(dirs);

    Result r = runDu({ "r" }, source);
    CHECK(r.code == 0 && r.err.empty());
    auto doc = duJson(r);
    if (doc) {
        const JsonValue* totals = doc->get("totals");
        CHECK(duInt(totals, "files") == 4 && duInt(totals, "dirs") == 3);
        CHECK(duInt(totals, "logicalBytes") == 1160 && duInt(totals, "allocatedBytes") == 16384);
        const JsonValue& root = doc->get("roots")->arrVal[0];
        CHECK(duPath(&root) == "r");
        CHECK(duInt(&root, "ownFiles") == 1 && duInt(&root, "ownLogicalBytes") == 10 && duInt(&root, "ownAllocatedBytes") == 4096);
        // Allocated order: a (8192) before b (4096); b holds c, which depth 1 does not list.
        CHECK(duPath(duChild(root, 0)) == "r/a" && duPath(duChild(root, 1)) == "r/b" && duChild(root, 2) == nullptr);
        CHECK(duInt(duChild(root, 0), "allocatedBytes") == 8192 && duInt(duChild(root, 0), "logicalBytes") == 150);
        CHECK(duChild(root, 0)->get("collapsed") == nullptr);
        CHECK(duChild(root, 1)->get("collapsed") != nullptr && duInt(duChild(root, 1), "dirs") == 1);
        CHECK(duInt(duChild(root, 1), "files") == 1);
        CHECK(doc->get("truncated")->boolOr(true) == false && doc->get("complete")->boolOr(false) == true);
        // The junction is reported, never entered, and adds no bytes or directories.
        CHECK(duInt(doc->get("reparsePoints"), "count") == 1);
        CHECK(doc->get("reparsePoints")->get("sample")->arrVal[0].get("path")->strOr() == "r/l");
        CHECK(doc->get("reparsePoints")->get("sample")->arrVal[0].get("tag")->strOr() == "0xA0000003");
    }

    auto logicalDoc = duJson(runDu({ "r", "--sort", "logical" }, source));
    if (logicalDoc)
        CHECK(duPath(duChild(logicalDoc->get("roots")->arrVal[0], 0)) == "r/b");

    auto flat = duJson(runDu({ "r", "--depth", "0" }, source));
    if (flat) {
        const JsonValue& root = flat->get("roots")->arrVal[0];
        CHECK(duChild(root, 0) == nullptr && root.get("collapsed") != nullptr);
        CHECK(duInt(&root, "logicalBytes") == 1160);
    }

    auto deep = duJson(runDu({ "r", "--depth", "2" }, source));
    if (deep) {
        const JsonValue* b = duChild(deep->get("roots")->arrVal[0], 1);
        CHECK(b != nullptr && duPath(duChild(*b, 0)) == "r/b/c" && b->get("collapsed") == nullptr);
        CHECK(duInt(duChild(*b, 0), "files") == 1);
    }

    auto top = duJson(runDu({ "r", "--top", "1" }, source));
    if (top) {
        const JsonValue& root = top->get("roots")->arrVal[0];
        CHECK(duChild(root, 0) != nullptr && duChild(root, 1) == nullptr);
        const JsonValue* omitted = root.get("omittedChildren");
        CHECK(duInt(omitted, "count") == 1 && duInt(omitted, "logicalBytes") == 1000 && duInt(omitted, "allocatedBytes") == 4096);
        CHECK(top->get("truncated")->boolOr(false) == true);
        // Totals stay exact when the list is cut.
        CHECK(duInt(top->get("totals"), "logicalBytes") == 1160);
    }

    // Equal-sized directories list by name, whatever order they were read in and wherever --top
    // cuts.
    DuFakeDirs ties;
    std::vector<DuEntry> tieDirs;
    for (int i = 11; i >= 0; --i) {
        char name[8];
        std::snprintf(name, sizeof(name), "d%02d", i);
        tieDirs.push_back(duDir(name));
        ties[std::string("t/") + name] = duListing({ duFile("f", 5, 512) });
    }
    ties["t"] = duListing(tieDirs);
    auto tied = duJson(runDu({ "t", "--top", "5", "--depth", "1" }, duFakeSource(ties)));
    if (tied) {
        const JsonValue& tiedRoot = tied->get("roots")->arrVal[0];
        for (std::size_t i = 0; i < 5; ++i) {
            char want[8];
            std::snprintf(want, sizeof(want), "t/d%02d", static_cast<int>(i));
            CHECK(duPath(duChild(tiedRoot, i)) == want);
        }
    }

    // Two roots: separate trees, summed totals, listed in the order given.
    dirs["s"] = duListing({ duFile("s1", 7, 512) });
    auto two = duJson(runDu({ "s", "r" }, duFakeSource(dirs)));
    if (two) {
        CHECK(duPath(&two->get("roots")->arrVal[0]) == "s" && duPath(&two->get("roots")->arrVal[1]) == "r");
        CHECK(duInt(two->get("totals"), "logicalBytes") == 1167 && duInt(two->get("totals"), "files") == 5);
    }
}

void duHardlinksCountOnce()
{
    // x and y are one file (id 5). The link in the directory that sorts first is kept, whichever
    // order the listings come in.
    DuFakeDirs dirs{
        { "r", duListing({ duDir("b"), duDir("a") }) },
        { "r/a", duListing({ duFile("k", 7, 512, 0, 0), duFile("x", 100, 4096, 0, 5) }) },
        { "r/b", duListing({ duFile("y", 100, 4096, 0, 5), duFile("z", 7, 512, 0, 0), duFile("w", 7, 512, 0, 0) }) },
    };
    auto doc = duJson(runDu({ "r", "--depth", "1", "--largest-files", "9" }, duFakeSource(dirs)));
    if (doc) {
        CHECK(duInt(doc->get("totals"), "files") == 4 && duInt(doc->get("totals"), "logicalBytes") == 121);
        CHECK(duInt(doc->get("hardlinks"), "duplicateLinks") == 1 && duInt(doc->get("hardlinks"), "logicalBytesNotCounted") == 100);
        const JsonValue& root = doc->get("roots")->arrVal[0];
        CHECK(duPath(duChild(root, 0)) == "r/a" && duInt(duChild(root, 0), "files") == 2);
        CHECK(duPath(duChild(root, 1)) == "r/b" && duInt(duChild(root, 1), "files") == 2);
        const JsonValue* largest = doc->get("largestFiles");
        CHECK(largest != nullptr && largest->arrVal.size() == 4 && duPath(&largest->arrVal[0]) == "r/a/x");
    }

    // The same file ID on different volumes is two files; on one volume across roots, one.
    dirs["s"] = duListing({ duFile("x2", 100, 4096, 0, 5) });
    auto sameVolume = duJson(runDu({ "r", "s" }, duFakeSource(dirs)));
    if (sameVolume)
        CHECK(duInt(sameVolume->get("hardlinks"), "duplicateLinks") == 2 && duInt(sameVolume->get("totals"), "files") == 4);
    auto otherVolume = duJson(runDu({ "r", "s" }, duFakeSource(dirs, { { "s", 9 } })));
    if (otherVolume)
        CHECK(duInt(otherVolume->get("hardlinks"), "duplicateLinks") == 1 && duInt(otherVolume->get("totals"), "files") == 5);
}

void duFiltersByExtensionAndAge()
{
    // Now is 3,000,000 s; 2d ago is 2,827,200.
    DuFakeDirs dirs{
        { "r", duListing({ duFile("a.cpp", 10, 10, 1000000), duFile("B.CPP", 20, 20, 2900000), duFile("c.h", 30, 30, 1000000),
                           duFile("d.txt", 40, 40, 1000000), duFile("noext", 50, 50, 1000000), duFile(".cpp", 60, 60, 1000000),
                           duFile("e.tar.gz", 70, 70, 1000000), duFile("edge", 1, 1, 86399), duFile("edge2", 2, 2, 86400),
                           duFile("trail.", 4, 4, 1000000), duDir("sub") }) },
        { "r/sub", duListing({ duFile("s.Cpp", 8, 8, 1000000) }) },
    };
    DuSource source = duFakeSource(dirs);
    auto bytes = [&](std::vector<std::string_view> args) {
        args.insert(args.begin(), "r");
        auto doc = duJson(runDu(args, source));
        return doc ? duInt(doc->get("totals"), "logicalBytes") : std::int64_t{ -1 };
    };
    CHECK(bytes({}) == 10 + 20 + 30 + 40 + 50 + 60 + 70 + 1 + 2 + 4 + 8);
    CHECK(bytes({ "--ext", "cpp,.H" }) == 10 + 20 + 30 + 8);
    CHECK(bytes({ "--ext", "GZ" }) == 70);
    CHECK(bytes({ "--ext", "cpp", "--older-than", "2d" }) == 10 + 8);
    CHECK(bytes({ "--older-than", "1970-01-02" }) == 1);
    CHECK(bytes({ "--older-than", "1970-01-01" }) == 0);
    CHECK(bytes({ "--ext", "h", "--older-than", "1970-01-01" }) == 0);
    // Filters leave directories counted: only matching files add bytes.
    auto none = duJson(runDu({ "r", "--ext", "zzz" }, source));
    CHECK(none && duInt(none->get("totals"), "files") == 0 && duInt(none->get("totals"), "dirs") == 1);
    CHECK(bytes({ "--ext", "cpp", "--ext", "h" }) == 10 + 20 + 30 + 8);
}

// The newestModified of the node named path in a parsed report, "<missing>" when there is none.
std::string duNewest(const JsonValue& root, std::string_view path)
{
    std::vector<const JsonValue*> stack{ &root };
    while (!stack.empty()) {
        const JsonValue* node = stack.back();
        stack.pop_back();
        if (node->get("path") != nullptr && node->get("path")->strOr() == path) {
            const JsonValue* member = node->get("newestModified");
            return member == nullptr ? "<missing>" : member->isNull() ? "null"
                                                                      : std::string(member->strOr());
        }
        if (const JsonValue* children = node->get("children"))
            for (const JsonValue& child : children->arrVal)
                stack.push_back(&child);
    }
    return "<missing>";
}

void duReportsNewestFileTimePerFolder()
{
    // 1,000,000,000 s is 2001-09-09T01:46:40Z. A directory's own time (the 9e9 on "a") is not a
    // file's.
    DuEntry dirA = duDir("a");
    dirA.mtime = 9000000000;
    DuFakeDirs dirs{
        { "r", duListing({ dirA, duDir("b"), duDir("e"), duFile("r1", 10, 10, 1000000000) }) },
        { "r/a", duListing({ duFile("a1", 1, 1, 1000000500), duFile("a2", 1, 1, 1000000300) }) },
        { "r/b", duListing({ duDir("c") }) },
        { "r/b/c", duListing({ duFile("c1", 1, 1, 1000000900), duFile("c2", 1, 1, 86399) }) },
        { "r/e", duListing({}) },
    };
    DuSource source = duFakeSource(dirs);
    auto doc = duJson(runDu({ "r", "--depth", "3", "--top", "100" }, source));
    if (doc) {
        const JsonValue& roots = doc->get("roots")->arrVal[0];
        CHECK(duNewest(roots, "r") == "2001-09-09T02:01:40Z");     // c1, two levels down
        CHECK(duNewest(roots, "r/a") == "2001-09-09T01:55:00Z");
        CHECK(duNewest(roots, "r/b") == "2001-09-09T02:01:40Z");   // nested propagation
        CHECK(duNewest(roots, "r/b/c") == "2001-09-09T02:01:40Z");
        CHECK(duNewest(roots, "r/e") == "null");                   // no file: no time
    }
    // The root's own file is the newest of a folder whose subdirectories are older.
    DuFakeDirs top{ { "t", duListing({ duDir("o"), duFile("n", 1, 1, 1000000000) }) }, { "t/o", duListing({ duFile("f", 1, 1, 951868799) }) } };
    auto topDoc = duJson(runDu({ "t", "--depth", "2" }, duFakeSource(top)));
    CHECK(topDoc && duNewest(topDoc->get("roots")->arrVal[0], "t") == "2001-09-09T01:46:40Z");
    CHECK(topDoc && duNewest(topDoc->get("roots")->arrVal[0], "t/o") == "2000-02-29T23:59:59Z");
    // A file a filter drops is not a file the folder holds: only c2 (86399 s) survives here.
    auto old = duJson(runDu({ "r", "--depth", "3", "--top", "100", "--older-than", "1970-01-02" }, source));
    CHECK(old && duNewest(old->get("roots")->arrVal[0], "r") == "1970-01-01T23:59:59Z");
    CHECK(old && duNewest(old->get("roots")->arrVal[0], "r/a") == "null");
    // Text output: a date column, a dash for a folder with no file.
    Result text = runDu({ "r", "--depth", "3", "--top", "100", "--text" }, source);
    CHECK(text.out.starts_with("  ALLOCATED     LOGICAL     FILES  NEWEST      PATH\n"));
    CHECK(text.out.find("  2001-09-09  r\n") != std::string::npos);
    CHECK(text.out.find("  -" + std::string(13, ' ') + "r/e\n") != std::string::npos);
}

void duLargestFilesAndByExtension()
{
    DuFakeDirs dirs{
        { "r", duListing({ duDir("b"), duDir("a"), duFile("huge.txt", 900, 1000), duFile("noext", 1, 1), duFile("x.TXT", 3, 8) }) },
        { "r/a", duListing({ duFile("big.bin", 500, 512) }) },
        { "r/b", duListing({ duFile("same.bin", 500, 512) }) },
    };
    DuSource source = duFakeSource(dirs);
    auto cut = duJson(runDu({ "r", "--largest-files", "3" }, source));
    if (cut) {
        const JsonValue* largest = cut->get("largestFiles");
        CHECK(largest != nullptr && largest->arrVal.size() == 3);
        if (largest != nullptr && largest->arrVal.size() == 3) {
            // Equal sizes order by directory then listing order, not by thread timing.
            CHECK(duPath(&largest->arrVal[0]) == "r/huge.txt");
            CHECK(duPath(&largest->arrVal[1]) == "r/a/big.bin" && duPath(&largest->arrVal[2]) == "r/b/same.bin");
            CHECK(duInt(&largest->arrVal[0], "logicalBytes") == 900 && duInt(&largest->arrVal[0], "allocatedBytes") == 1000);
        }
        CHECK(duInt(cut.operator->(), "filesCounted") == 5 && cut->get("truncated")->boolOr(false) == true);
    }
    // --largest-files ranks by --sort (allocated vs logical), not always logical.
    DuFakeDirs sparse{ { "s", duListing({ duFile("sparse.bin", 10000, 0), duFile("dense.bin", 100, 4096) }) } };
    DuSource sparseSrc = duFakeSource(sparse);
    auto byAlloc = duJson(runDu({ "s", "--largest-files", "1", "--sort", "allocated" }, sparseSrc));
    auto byLogic = duJson(runDu({ "s", "--largest-files", "1", "--sort", "logical" }, sparseSrc));
    CHECK(byAlloc && duPath(&byAlloc->get("largestFiles")->arrVal[0]) == "s/dense.bin");
    CHECK(byLogic && duPath(&byLogic->get("largestFiles")->arrVal[0]) == "s/sparse.bin");
    auto all = duJson(runDu({ "r", "--largest-files", "10" }, source));
    CHECK(all && all->get("largestFiles")->arrVal.size() == 5 && all->get("truncated")->boolOr(true) == false);
    auto off = duJson(runDu({ "r" }, source));
    CHECK(off && off->get("largestFiles") == nullptr && off->get("byExt") == nullptr);

    auto exts = duJson(runDu({ "r", "--by-ext", "--sort", "logical" }, source));
    if (exts) {
        const JsonValue* rows = exts->get("byExt");
        CHECK(rows != nullptr && rows->arrVal.size() == 3 && duInt(exts.operator->(), "byExtOmitted") == 0);
        if (rows != nullptr && rows->arrVal.size() == 3) {
            CHECK(rows->arrVal[0].get("ext")->strOr() == ".bin" && duInt(&rows->arrVal[0], "files") == 2 && duInt(&rows->arrVal[0], "logicalBytes") == 1000);
            CHECK(rows->arrVal[1].get("ext")->strOr() == ".txt" && duInt(&rows->arrVal[1], "files") == 2 && duInt(&rows->arrVal[1], "logicalBytes") == 903);
            CHECK(rows->arrVal[2].get("ext")->strOr() == "(none)" && duInt(&rows->arrVal[2], "files") == 1);
        }
    }
    auto topExts = duJson(runDu({ "r", "--by-ext", "--top", "2" }, source));
    CHECK(topExts && topExts->get("byExt")->arrVal.size() == 2 && duInt(topExts.operator->(), "byExtOmitted") == 1 &&
          topExts->get("truncated")->boolOr(false) == true);
}

void duPartialScansAreNeverSilent()
{
    DuFakeDirs dirs;
    std::vector<DuEntry> entries;
    for (int i = 0; i < 25; ++i) {
        char name[8];
        std::snprintf(name, sizeof(name), "d%02d", i);
        entries.push_back(duDir(name));
        dirs[std::string("r/") + name] = duDenied();
        entries.push_back(duLink(std::string("l") + name));
    }
    entries.push_back(duDir("broken"));
    entries.push_back(duFile("ok", 5, 5));
    dirs["r"] = duListing(entries);
    dirs["r/broken"].status = DuListing::Status::Failed;
    dirs["r/broken"].message = "boom";
    dirs["r/broken"].entries.push_back(duFile("half", 3, 3));
    DuSource source = duFakeSource(dirs);

    Result r = runDu({ "r", "--top", "100" }, source);
    CHECK(r.code == 0);
    CHECK(r.err == "forge du: partial result: 25 directories denied access, 1 failed\n");
    auto doc = duJson(r);
    if (doc) {
        CHECK(duInt(doc.operator->(), "accessDeniedCount") == 25 && doc->get("accessDenied")->arrVal.size() == 20);
        CHECK(doc->get("accessDenied")->arrVal[0].strOr() == "r/d00" && doc->get("accessDenied")->arrVal[19].strOr() == "r/d19");
        CHECK(duInt(doc.operator->(), "errorCount") == 1 && doc->get("errors")->arrVal[0].get("message")->strOr() == "boom");
        CHECK(doc->get("errors")->arrVal[0].get("path")->strOr() == "r/broken");
        CHECK(duInt(doc->get("reparsePoints"), "count") == 25 && doc->get("reparsePoints")->get("sample")->arrVal.size() == 20);
        CHECK(doc->get("complete")->boolOr(true) == false && doc->get("truncated")->boolOr(false) == true);
        // What a failed listing did read is counted; denied directories add nothing but are still
        // directories.
        CHECK(duInt(doc->get("totals"), "files") == 2 && duInt(doc->get("totals"), "dirs") == 26);
    }
    Result text = runDu({ "r", "--text" }, source);
    CHECK(text.out.find("PARTIAL: 25 directories denied access:") != std::string::npos);
    CHECK(text.out.find("PARTIAL: 1 directories failed:") != std::string::npos);
    CHECK(text.out.find("r/broken: boom") != std::string::npos);
    // When only issue samples are capped (--top keeps every child), --text says so accurately.
    Result sampleOnlyText = runDu({ "r", "--top", "100", "--text" }, source);
    CHECK(sampleOnlyText.out.find("truncated: issue samples were capped") != std::string::npos);
    // Resolved-path overlap check catches aliases that differ lexically (e.g. "." vs absolute
    // path).
    DuSource aliasSrc = source;
    aliasSrc.openRoot = [&](const std::string& p) -> std::expected<DuRoot, std::string> {
        if (p == "alias")
            return DuRoot{ "r/d00", 1 };
        return DuRoot{ p, 1 };
    };
    Result resolvedOverlap = runDu({ "r", "alias" }, aliasSrc);
    CHECK(resolvedOverlap.code == 2 && resolvedOverlap.err.find("overlap") != std::string::npos);

    // A clean scan says so.
    DuFakeDirs clean = duSampleTree();
    Result ok = runDu({ "r" }, duFakeSource(clean));
    CHECK(ok.err.empty() && ok.out.find("\"complete\":true") != std::string::npos && ok.out.find("\"accessDeniedCount\":0") != std::string::npos);

    // One failed listing alone makes the result incomplete.
    DuFakeDirs failedOnly = duSampleTree();
    failedOnly["r/a"].status = DuListing::Status::Failed;
    failedOnly["r/a"].message = "io";
    Result failed = runDu({ "r" }, duFakeSource(failedOnly));
    CHECK(failed.err == "forge du: partial result: 0 directories denied access, 1 failed\n");
    CHECK(failed.out.find("\"complete\":false") != std::string::npos);

    // Exactly the sample limit of reparse points is shown whole, not marked cut.
    DuFakeDirs links;
    std::vector<DuEntry> linkEntries;
    for (int i = 0; i < 20; ++i)
        linkEntries.push_back(duLink("l" + std::to_string(i)));
    links["r"] = duListing(linkEntries);
    auto exact = duJson(runDu({ "r" }, duFakeSource(links)));
    CHECK(exact && exact->get("truncated")->boolOr(true) == false && exact->get("reparsePoints")->get("sample")->arrVal.size() == 20);
}

// 6 x 6 x 8 files with a file ID per (size, name) so many links collide across directories.
void duOutputIsIndependentOfThreadCount()
{
    DuFakeDirs dirs;
    std::vector<DuEntry> top;
    unsigned seed = 12345;
    auto next = [&] { return seed = seed * 1103515245u + 12345u; };
    for (int a = 0; a < 6; ++a) {
        std::string aName = "a" + std::to_string(a);
        top.push_back(duDir(aName));
        std::vector<DuEntry> mid;
        for (int b = 0; b < 6; ++b) {
            std::string bName = "b" + std::to_string(b);
            mid.push_back(duDir(bName));
            std::vector<DuEntry> leaf;
            for (int f = 0; f < 8; ++f) {
                std::uint64_t id = (next() >> 16) % 40 + 1;
                leaf.push_back(duFile("f" + std::to_string(f) + (f % 3 == 0 ? ".cpp" : f % 3 == 1 ? ".h"
                                                                                                  : ""),
                                      id * 37 % 1000 + 1, id * 37 % 1000 + 512, 0, id));
            }
            dirs["r/" + aName + "/" + bName] = duListing(leaf);
        }
        dirs["r/" + aName] = duListing(mid);
    }
    dirs["r"] = duListing(top);
    DuSource source = duFakeSource(dirs);
    std::string reference;
    for (std::string_view threads : { "1", "2", "4", "4", "3" }) {
        Result r = runDu({ "r", "--threads", threads, "--depth", "3", "--top", "5", "--largest-files", "12", "--by-ext" }, source);
        CHECK(r.code == 0 && r.err.empty());
        if (reference.empty())
            reference = r.out;
        CHECK(r.out == reference);
    }
    auto doc = parseJson(reference);
    // The input really had links to deduplicate and files to count.
    CHECK(doc && duInt(doc->get("hardlinks"), "duplicateLinks") > 0 && duInt(doc->get("totals"), "files") > 0);
    CHECK(doc && duInt(doc->get("totals"), "files") + duInt(doc->get("hardlinks"), "duplicateLinks") == 6 * 6 * 8);
}

void duTextAndPrettyRenderings()
{
    DuFakeDirs dirs = duSampleTree();
    DuSource source = duFakeSource(dirs);
    Result text = runDu({ "r", "--text", "--largest-files", "1", "--by-ext", "--top", "1" }, source);
    CHECK(text.code == 0 && text.out.starts_with("  ALLOCATED     LOGICAL     FILES  NEWEST      PATH\n"));
    CHECK(text.out.find("16.0 KiB") != std::string::npos && text.out.find("1.1 KiB") != std::string::npos);
    CHECK(text.out.find("  r/a\n") != std::string::npos);
    CHECK(text.out.find("... 1 more directories") != std::string::npos);
    CHECK(text.out.find("4 files, 3 directories, 16.0 KiB allocated, 1.1 KiB logical") != std::string::npos);
    CHECK(text.out.find("1 links not followed:\n  r/l\n") != std::string::npos);
    CHECK(text.out.find("truncated: ") != std::string::npos);
    CHECK(text.out.find('{') == std::string::npos);

    Result compact = runDu({ "r" }, source);
    Result pretty = runDu({ "r", "--pretty" }, source);
    CHECK(pretty.code == 0 && pretty.out.starts_with("{\n  \"roots\": [\n") && pretty.out.ends_with("\n"));
    auto a = parseJson(compact.out);
    auto b = parseJson(pretty.out);
    CHECK(a && b && formatJsonValue(*a) == formatJsonValue(*b));
    CHECK(compact.out.find('\n') == compact.out.find_last_of('\n') && compact.out.back() == '\n');

    // --depth 32 nests deepest; it must still parse back through --pretty's own parser.
    DuFakeDirs chain;
    std::string path = "c";
    for (int i = 0; i < 40; ++i) {
        chain[path] = duListing({ duDir("d"), duFile("f", 1, 1) });
        path += "/d";
    }
    chain[path] = duListing({});
    Result deep = runDu({ "c", "--depth", "32", "--pretty" }, duFakeSource(chain));
    CHECK(deep.code == 0 && parseJson(deep.out).has_value());
}

#ifdef _WIN32
// A stdout sink for the real scanner.
Result runRealDu(std::vector<std::string_view> args)
{
    Result result;
    result.code = duCommand(args, Sink{ &result.out, writeString }, Sink{ &result.err, writeString });
    return result;
}

void duLiveWindowsTree()
{
    std::string base = makeTempDir();
    std::string root = base.substr(0, base.size() - 1);
    makeDirectory(base + "a");
    makeDirectory(base + "b");
    makeDirectory(base + "denied");
    writeFixture(base + "a\\x.dat", std::string(10000, 'x'));
    CHECK(CreateHardLinkW(utf8ToUtf16(base + "a\\x2.dat").c_str(), utf8ToUtf16(base + "a\\x.dat").c_str(), nullptr) != 0);
    writeFixture(base + "b\\y.dat", std::string(20000, 'y'));
    writeFixture(base + "b\\z.txt", "hello");
    writeFixture(base + "caf\xC3\xA9-\xE6\x97\xA5\xE6\x9C\xAC.txt", "12345678");
    // A junction pointing back at the root: following it would never end.
    const std::string cmd = "C:\\Windows\\System32\\cmd.exe";
    auto junction = runProcess(cmd, std::vector<std::string>{ "/c", "mklink", "/J", base + "loop", root }, "");
    CHECK(junction.has_value() && junction->exitCode == 0);
    // A path past MAX_PATH, made and removed with the \\?\ prefix.
    std::wstring longDir = L"\\\\?\\" + utf8ToUtf16(root);
    for (int i = 0; i < 5; ++i) {
        longDir += L"\\" + std::wstring(60, L'L');
        CHECK(CreateDirectoryW(longDir.c_str(), nullptr) != 0);
    }
    HANDLE longFile = CreateFileW((longDir + L"\\deep.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(longFile != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    WriteFile(longFile, "abc", 3, &written, nullptr);
    CloseHandle(longFile);
    // Everyone is denied listing the directory (SID S-1-1-0 spelled with * so no account name is
    // needed).
    const std::string icacls = "C:\\Windows\\System32\\icacls.exe";
    auto deny = runProcess(icacls, std::vector<std::string>{ base + "denied", "/deny", "*S-1-1-0:(RD)" }, "");
    CHECK(deny.has_value() && deny->exitCode == 0);
    WIN32_FIND_DATAW probe;
    HANDLE probeHandle = FindFirstFileW(utf8ToUtf16(base + "denied\\*").c_str(), &probe);
    bool reallyDenied = probeHandle == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED;
    if (probeHandle != INVALID_HANDLE_VALUE)
        FindClose(probeHandle);

    Result r = runRealDu({ root, "--depth", "1", "--largest-files", "3", "--threads", "4" });
    CHECK(r.code == 0);
    auto doc = parseJson(r.out);
    CHECK(doc.has_value());
    if (doc) {
        const JsonValue* totals = doc->get("totals");
        // x.dat once (its second link is a duplicate), y.dat, z.txt, the Unicode file, deep.txt.
        CHECK(duInt(totals, "files") == 5);
        CHECK(duInt(totals, "logicalBytes") == 10000 + 20000 + 5 + 8 + 3);
        CHECK(duInt(totals, "dirs") == 3 + 5);
        CHECK(duInt(totals, "allocatedBytes") >= 30000 && duInt(totals, "allocatedBytes") < 30000 + 5 * 65536);
        CHECK(duInt(doc->get("hardlinks"), "duplicateLinks") == 1 && duInt(doc->get("hardlinks"), "logicalBytesNotCounted") == 10000);
        CHECK(duInt(doc->get("reparsePoints"), "count") == 1);
        CHECK(doc->get("reparsePoints")->get("sample")->arrVal[0].get("path")->strOr() == slashes(root) + "/loop");
        const JsonValue* largest = doc->get("largestFiles");
        CHECK(largest != nullptr && largest->arrVal.size() == 3);
        if (largest != nullptr && largest->arrVal.size() == 3) {
            CHECK(largest->arrVal[0].get("path")->strOr().ends_with("/b/y.dat"));
            CHECK(largest->arrVal[1].get("path")->strOr().ends_with("/a/x.dat"));
            CHECK(largest->arrVal[2].get("path")->strOr().ends_with("-\xE6\x97\xA5\xE6\x9C\xAC.txt"));
        }
        if (reallyDenied)
            CHECK(duInt(doc.operator->(), "accessDeniedCount") == 1 && doc->get("complete")->boolOr(true) == false);
        else
            CHECK(duInt(doc.operator->(), "accessDeniedCount") == 0);
    }
    Result again = runRealDu({ root, "--depth", "1", "--largest-files", "3", "--threads", "1" });
    CHECK(again.out == r.out);
    // The files were written just now: a far-future cutoff keeps all five, "1d ago" none (the
    // FILETIME-to-Unix conversion).
    auto future = parseJson(runRealDu({ root, "--older-than", "2100-01-01" }).out);
    CHECK(future && duInt(future->get("totals"), "files") == 5);
    auto recent = parseJson(runRealDu({ root, "--older-than", "1d" }).out);
    CHECK(recent && duInt(recent->get("totals"), "files") == 0);
    Result unicode = runRealDu({ root, "--largest-files", "20" });
    CHECK(unicode.out.find("caf\xC3\xA9-\xE6\x97\xA5\xE6\x9C\xAC.txt") != std::string::npos);
    Result longRun = runRealDu({ root, "--depth", "6" });
    CHECK(longRun.out.find(std::string(60, 'L')) != std::string::npos);

    Result noSuch = runRealDu({ root + "\\nosuch" });
    CHECK(noSuch.code == 1 && noSuch.err.find("forge du: ") == 0 && noSuch.err.find("nosuch") != std::string::npos);
    Result aFile = runRealDu({ base + "a\\x.dat" });
    CHECK(aFile.code == 1 && aFile.err.find("not a directory") != std::string::npos);

    (void)runProcess(icacls, std::vector<std::string>{ base + "denied", "/remove:d", "*S-1-1-0" }, "");
    std::error_code ignored;
    std::filesystem::remove_all(std::filesystem::path(L"\\\\?\\" + utf8ToUtf16(root) + L"\\" + std::wstring(60, L'L')), ignored);
    removeAll(base);
}

// Sets path's last-write time to unixSeconds.
void duSetWriteTime(const std::string& path, std::int64_t unixSeconds)
{
    HANDLE file = CreateFileW(utf8ToUtf16(path).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(file != INVALID_HANDLE_VALUE);
    ULARGE_INTEGER ticks;
    ticks.QuadPart = static_cast<ULONGLONG>(unixSeconds + 11644473600LL) * 10000000ULL;
    FILETIME time{ ticks.LowPart, ticks.HighPart };
    CHECK(SetFileTime(file, nullptr, nullptr, &time) != 0);
    CloseHandle(file);
}

// The FILETIME-to-ISO path on real files: times set with SetFileTime come back per folder.
void duLiveNewestFileTime()
{
    std::string base = makeTempDir();
    std::string root = base.substr(0, base.size() - 1);
    makeDirectory(base + "a");
    makeDirectory(base + "a\\sub");
    makeDirectory(base + "e");
    writeFixture(base + "a\\old.txt", "o");
    writeFixture(base + "a\\sub\\new.txt", "n");
    writeFixture(base + "top.txt", "t");
    duSetWriteTime(base + "a\\old.txt", 1000000000);    // 2001-09-09T01:46:40Z
    duSetWriteTime(base + "a\\sub\\new.txt", 1500000000); // 2017-07-14T02:40:00Z
    duSetWriteTime(base + "top.txt", 1200000000);      // 2008-01-10T21:20:00Z
    auto doc = parseJson(runRealDu({ root, "--depth", "3" }).out);
    CHECK(doc.has_value());
    if (doc) {
        const JsonValue& tree = doc->get("roots")->arrVal[0];
        std::string slashed = slashes(root);
        CHECK(duNewest(tree, slashed) == "2017-07-14T02:40:00Z");
        CHECK(duNewest(tree, slashed + "/a") == "2017-07-14T02:40:00Z");
        CHECK(duNewest(tree, slashed + "/a/sub") == "2017-07-14T02:40:00Z");
        CHECK(duNewest(tree, slashed + "/e") == "null");
    }
    removeAll(base);
}
#endif
} // namespace

int runDuTests()
{
    int before = checks, failedBefore = failures;
    duSizeAndCutoffParsing();
    duCliValidation();
    duTreeDepthTopAndSort();
    duHardlinksCountOnce();
    duFiltersByExtensionAndAge();
    duReportsNewestFileTimePerFolder();
    duLargestFilesAndByExtension();
    duPartialScansAreNeverSilent();
    duOutputIsIndependentOfThreadCount();
    duTextAndPrettyRenderings();
#ifdef _WIN32
    duLiveWindowsTree();
    duLiveNewestFileTime();
#endif
    std::fprintf(stderr, "du: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}

namespace {
struct SortRun {
    int code = 0;
    std::string out;
    std::string err;
};

SortRun runSort(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    SortRun run;
    Sink out{ &run.out, writeString, false };
    Sink err{ &run.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    run.code = runSortWithIo(std::span<const std::string_view>(args.begin(), args.size()), out, err, io);
    return run;
}

// What `forge sort args` writes for stdinText; a run that fails or complains gives "<failed>".
std::string sorted(std::initializer_list<std::string_view> args, std::string stdinText)
{
    SortRun run = runSort(args, std::move(stdinText));
    return run.code == 0 && run.err.empty() ? run.out : "<failed>";
}

// Whether `forge sort args` fails with exit 2, names what is wrong, and writes nothing to stdout.
bool sortRejects(std::initializer_list<std::string_view> args, std::string_view named)
{
    SortRun run = runSort(args, "b\na\n");
    return run.code == 2 && run.out.empty() && run.err.find(named) != std::string::npos;
}

void sortDefaultIsBytewiseOverLinesOfAnyShape()
{
    CHECK(sorted({}, "b\na\nB\n") == "B\na\nb\n");
    CHECK(sorted({}, "b\na") == "a\nb\n");           // a last line without LF is a line, output ends in LF
    CHECK(sorted({}, "") == "");
    CHECK(sorted({}, "\n\n") == "\n\n");
    CHECK(sorted({}, "b\r\na\r\n") == "a\r\nb\r\n"); // CR is line content
    CHECK(sorted({}, "a\r\na\n") == "a\na\r\n");     // so "a" sorts before "a\r"
    CHECK(sorted({}, "\xFF\n\xC3\xA9\n\x80\n") == "\x80\n\xC3\xA9\n\xFF\n"); // invalid bytes pass, compared unsigned
    CHECK(sorted({ "-" }, "b\na\n") == "a\nb\n");
    CHECK(sorted({ "--", "-" }, "b\na\n") == "a\nb\n");
}

void sortNumbersAreExactAndStated()
{
    CHECK(sorted({ "-n" }, "10\n9\n-3\n2.5\n-0\n0.0\nabc\n 7\n1e3\n+5\n") == "-3\n+5\n-0\n0.0\nabc\n1e3\n2.5\n 7\n9\n10\n");
    CHECK(sortCompareNumbers("99999999999999999999999", "100000000000000000000000", false) < 0); // beyond double
    CHECK(sortCompareNumbers("1.10", "1.1", false) == 0);
    CHECK(sortCompareNumbers("-1", "-2", false) > 0);
    CHECK(sortCompareNumbers("-0", "0", false) == 0);
    CHECK(sortCompareNumbers(".5", "0.4", false) > 0);
    CHECK(sortCompareNumbers("-.5", "-0.4", false) < 0);
    CHECK(sortCompareNumbers("1.0000000000000000000001", "1", false) > 0);
    CHECK(sorted({ "-nr" }, "1\n3\n2\n") == "3\n2\n1\n");
}

void sortHumanNumbersUse1024AndSuffixFirst()
{
    CHECK(sorted({ "-h" }, "1K\n1000\n2M\n1.5K\n-1K\n999\n3G\n") == "-1K\n999\n1000\n1K\n1.5K\n2M\n3G\n");
    CHECK(sortCompareNumbers("2000K", "1M", true) < 0); // suffix decides before the number
    CHECK(sortCompareNumbers("1k", "1K", true) == 0);
    CHECK(sortCompareNumbers("0K", "0", true) == 0);
    CHECK(sortCompareNumbers("-1M", "-2K", true) < 0);
    CHECK(sortCompareNumbers("1T", "1G", true) > 0);
    CHECK(sortCompareNumbers("1K", "1K", false) == 0 && sortCompareNumbers("1K", "2", false) < 0); // -n ignores the suffix
}

void sortVersionsCompareDigitRunsByValue()
{
    CHECK(sortCompareVersions("a2", "a10", false) < 0);
    CHECK(sortCompareVersions("a02", "a2", false) == 0);
    CHECK(sortCompareVersions("a1.10", "a1.9", false) > 0);
    CHECK(sortCompareVersions("a", "a1", false) < 0);
    CHECK(sortCompareVersions("1.0", "1.0.1", false) < 0);
    CHECK(sortCompareVersions("x99999999999999999999", "x100000000000000000000", false) < 0);
    CHECK(sortCompareVersions("A1", "a1", true) == 0 && sortCompareVersions("A1", "a1", false) < 0);
    CHECK(sorted({ "-V" }, "v1.10\nv1.9\nv1.9.1\nv1.09\n") == "v1.09\nv1.9\nv1.9.1\nv1.10\n");
}

void sortReverseCaseAndStability()
{
    CHECK(sorted({ "-i" }, "b\nA\na\nB\n") == "A\na\nB\nb\n");
    CHECK(sorted({ "-ir" }, "b\nA\na\nB\n") == "b\nB\na\nA\n"); // the last resort reverses too
    CHECK(sorted({ "-s", "-i" }, "b\nA\na\nB\n") == "A\na\nb\nB\n");
    CHECK(sorted({ "-s", "-ir" }, "b\nA\na\nB\n") == "b\nB\nA\na\n"); // equal keys keep input order under -r -s
    CHECK(sorted({ "-s", "-i" }, "\xC3\xA9\n\xC3\x89\n") == "\xC3\x89\n\xC3\xA9\n"); // only a-z fold: É < é stays
    CHECK(sorted({ "-i" }, "_\nZ\na\n") == "a\nZ\n_\n");                                 // folds up, as GNU: '_' after 'Z'
    CHECK(sorted({ "-r" }, "a\nc\nb\n") == "c\nb\na\n");
    CHECK(sorted({ "-nis" }, "2\n1\n") == "1\n2\n"); // flags cluster
}

void sortUniqueKeepsTheFirstOfEachKey()
{
    CHECK(sorted({ "-u" }, "b\na\nb\nA\n") == "A\na\nb\n");
    CHECK(sorted({ "-u", "-i" }, "b\nB\na\nA\n") == "a\nb\n");
    CHECK(sorted({ "-u", "-n" }, "1\n01\n1.0\n2\n") == "1\n2\n");
    CHECK(sorted({ "-u", "-r" }, "a\nb\na\n") == "b\na\n");
    CHECK(sorted({ "-u", "-k1,1" }, "a 2\nb 1\na 1\n") == "a 2\nb 1\n");
}

void sortKeysSelectFieldsWithGnuBlankRules()
{
    CHECK(sorted({ "-k2n" }, "b 2\na 10\nc 1\n") == "c 1\nb 2\na 10\n");
    CHECK(sorted({ "-k2,2" }, "a 10\nc 1\nb 2\n") == "c 1\na 10\nb 2\n");
    CHECK(sorted({ "-t:", "-k2,2" }, "x:b:1\ny:a:2\n") == "y:a:2\nx:b:1\n");
    CHECK(sorted({ "-t", ":", "-k2" }, "x:b:1\ny:a:0\n") == "y:a:0\nx:b:1\n"); // to the end of the line
    CHECK(sorted({ "-t:", "-k2" }, "z\nb:1\n") == "z\nb:1\n");                  // missing field is empty
    CHECK(sorted({ "-k1,1", "-k2n" }, "a 2\nb 1\na 1\n") == "a 1\na 2\nb 1\n");
    CHECK(sorted({ "-n", "-k2,2" }, "a 10\nb 9\n") == "b 9\na 10\n");        // inherits the global kind
    CHECK(sorted({ "-n", "-k1,1r" }, "10 a\n9 b\n") == "9 b\n10 a\n");       // own modifier replaces it: text, reversed
    CHECK(sorted({ "-k2,2" }, "b  x\na x\n") == "b  x\na x\n");              // a field keeps its leading blanks
    CHECK(sorted({ "-s", "-k1,2" }, "a 1 z\na 1 y\n") == "a 1 z\na 1 y\n"); // the end field bounds the key
    CHECK(sorted({ "-k1,1r", "-k2,2n" }, "a 2\nb 1\na 1\n") == "b 1\na 1\na 2\n");
    CHECK(sorted({ "-k2,2hr" }, "x 1K\ny 2M\nz 5\n") == "y 2M\nx 1K\nz 5\n");
    CHECK(sorted({ "-k2,2V" }, "x v10\ny v9\n") == "y v9\nx v10\n");
    CHECK(sorted({ "-k2,2i" }, "1 b\n2 A\n") == "2 A\n1 b\n");
}

void sortRejectsWhatItDoesNotSupport()
{
    CHECK(sortRejects({ "-x" }, "unknown option '-x'"));
    CHECK(sortRejects({ "--bogus" }, "unknown option '--bogus'"));
    CHECK(sortRejects({ "-k0" }, "invalid -k"));
    CHECK(sortRejects({ "-k1.2" }, "character positions"));
    CHECK(sortRejects({ "-k2,1" }, "before the start field"));
    CHECK(sortRejects({ "-k1q" }, "unknown modifier"));
    CHECK(sortRejects({ "-k1nh" }, "mutually exclusive"));
    CHECK(sortRejects({ "-nh" }, "mutually exclusive"));
    CHECK(sortRejects({ "-t", "ab" }, "exactly one byte"));
    CHECK(sortRejects({ "--top", "x" }, "invalid --top"));
    CHECK(sortRejects({ "--top=" }, "invalid --top"));
    CHECK(sortRejects({ "--top" }, "needs a value"));
    CHECK(sortRejects({ "-o" }, "needs a value"));
    CHECK(sortRejects({ "--freq", "-n" }, "--freq"));
    CHECK(sortRejects({ "--freq", "-u" }, "--freq"));
    SortRun tty = runSort({}, "a\n", true);
    CHECK(tty.code == 2 && tty.out.empty() && tty.err.find("terminal") != std::string::npos);
    SortRun missing = runSort({ "no-such-file-forge-sort" });
    CHECK(missing.code == 1 && missing.out.empty() && missing.err.find("forge sort:") == 0);
    SortRun help = runSort({ "--help" }, {}, true);
    CHECK(help.code == 0 && help.err.empty() && help.out.find("usage: forge sort") == 0);
}

void sortTopAndJsonReportTheWholeResult()
{
    SortRun top = runSort({ "--top", "2" }, "d\nb\nc\na\n");
    CHECK(top.code == 0 && top.out == "a\nb\n" && top.err.find("truncated: --top 2 of 4") != std::string::npos);
    SortRun whole = runSort({ "--top=4" }, "d\nb\nc\na\n");
    CHECK(whole.code == 0 && whole.out == "a\nb\nc\nd\n" && whole.err.empty());
    CHECK(sorted({ "--json", "--top", "2" }, "d\nb\nc\na\n") == "{\"lines\":[\"a\",\"b\"],\"total\":4,\"truncated\":true}\n");
    CHECK(sorted({ "--json", "--top", "4" }, "d\nb\nc\na\n") == "{\"lines\":[\"a\",\"b\",\"c\",\"d\"],\"total\":4,\"truncated\":false}\n");
    CHECK(sorted({ "--json", "--top", "0" }, "d\nb\n") == "{\"lines\":[],\"total\":2,\"truncated\":true}\n");
    CHECK(sorted({ "--json" }, "") == "{\"lines\":[],\"total\":0,\"truncated\":false}\n");
    CHECK(sorted({ "--json", "-u", "--top", "2" }, "b\na\nb\nc\n") == "{\"lines\":[\"a\",\"b\"],\"total\":3,\"truncated\":true}\n");
    CHECK(sorted({ "--json", "-r", "--top", "1" }, "a\nc\nb\n") == "{\"lines\":[\"c\"],\"total\":3,\"truncated\":true}\n");
    CHECK(sorted({ "--json" }, "a\"b\n\t\n") == "{\"lines\":[\"\\t\",\"a\\\"b\"],\"total\":2,\"truncated\":false}\n");
    SortRun invalid = runSort({ "--json" }, "ok\n\xFF\n");
    CHECK(invalid.code == 1 && invalid.out.empty() && invalid.err.find("input line") != std::string::npos);

    // The top-N path (partial sort) must give exactly the head of the full sort, ties included.
    std::string many;
    for (int i = 0; i < 3000; ++i)
        many += std::to_string((i * 7919) % 1009) + " " + std::to_string(i % 5) + "\n";
    std::string full = sorted({ "-n", "-k1,1" }, many);
    std::string head = runSort({ "-n", "-k1,1", "--top", "100" }, many).out;
    std::size_t cut = 0;
    for (int i = 0; i < 100; ++i)
        cut = full.find('\n', cut) + 1;
    CHECK(full != "<failed>" && head == full.substr(0, cut));
}

void sortFreqCountsIdenticalLines()
{
    CHECK(sorted({ "--freq" }, "b\na\nb\nc\na\nb\n") == "3\tb\n2\ta\n1\tc\n");
    CHECK(sorted({ "--freq" }, "y\nx\n") == "1\tx\n1\ty\n"); // ties by line
    CHECK(sorted({ "--freq" }, "a\r\na\n") == "1\ta\n1\ta\r\n");
    CHECK(sorted({ "--freq", "--json" }, "b\na\nb\n") == "{\"counts\":[{\"line\":\"b\",\"count\":2},{\"line\":\"a\",\"count\":1}],\"lines\":3,\"total\":2,\"truncated\":false}\n");
    CHECK(sorted({ "--freq", "--json", "--top", "1" }, "b\na\nb\n") == "{\"counts\":[{\"line\":\"b\",\"count\":2}],\"lines\":3,\"total\":2,\"truncated\":true}\n");
    SortRun cut = runSort({ "--freq", "--top", "1" }, "b\na\nb\n");
    CHECK(cut.code == 0 && cut.out == "2\tb\n" && cut.err.find("1 of 2 distinct") != std::string::npos);
    CHECK(sorted({ "--freq" }, "") == "");
}

void sortReadsFilesStdinAndWritesAtomically()
{
    std::string dir = makeTempDir();
    std::string one = dir + "one.txt", two = dir + "two.txt", empty = dir + "empty.txt";
    writeFixture(one, "b\na");
    writeFixture(two, "c\n");
    writeFixture(empty, "");
    std::string_view oneView = one, twoView = two, emptyView = empty;
    CHECK(sorted({ oneView, twoView, "-", emptyView }, "d") == "a\nb\nc\nd\n"); // "a" and "c" stay separate lines
    CHECK(sorted({ oneView, "-", "-" }, "z\n") == "a\nb\nz\n");                 // stdin is read once

    SortRun inPlace = runSort({ "-o", oneView, oneView, twoView });
    auto content = readFile(one);
    CHECK(inPlace.code == 0 && inPlace.out.empty() && content && *content == "a\nb\nc\n");
    SortRun clustered = runSort({ "-ro" + one, oneView });
    content = readFile(one);
    CHECK(clustered.code == 0 && content && *content == "c\nb\na\n");
    SortRun absent = runSort({ "-o", dir + "absent.txt", oneView });
    CHECK(absent.code == 1 && absent.err.find("forge sort:") == 0 && absent.out.empty());
    removeAll(dir);
}

#ifdef _WIN32
void sortRealStdinIsBinaryAndNulIsEmptyInput()
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    auto piped = runProcess(forge, std::vector<std::string>{ "sort" }, "b\r\na\r\n");
    CHECK(piped.has_value() && piped->exitCode == 0 && piped->out == "a\r\nb\r\n");
    auto empty = runProcess("C:\\Windows\\System32\\cmd.exe", std::vector<std::string>{ "/c", forge + " sort <nul" }, "");
    CHECK(empty.has_value() && empty->exitCode == 0 && empty->out.empty() && empty->err.empty());
}
#endif

struct GrepRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

GrepRunCapture runGrep(std::span<const std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    GrepRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io{ [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; },
               [stdinTty]() -> bool { return stdinTty; } };
    cap.code = runGrepWithIo(args, out, err, io);
    return cap;
}

GrepRunCapture runGrep(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    return runGrep(std::span<const std::string_view>(args.begin(), args.size()), std::move(stdinText), stdinTty);
}

// Whether pattern (with options) matches line.
bool grepMatches(std::string_view pattern, std::string_view line, GrepPatternOptions options = {})
{
    auto matcher = compileGrepPattern(pattern, options);
    CHECK(matcher.has_value());
    return matcher && matcher->matchLine(line);
}

// The 1-based numbers of the selected lines of text, and optionally the stored text of every stored
// line.
std::vector<std::uint64_t> grepSelectedLines(std::string_view pattern, std::string_view text, const GrepSearchOptions& options = {},
                                             GrepPatternOptions patternOptions = {})
{
    auto matcher = compileGrepPattern(pattern, patternOptions);
    CHECK(matcher.has_value());
    std::vector<std::uint64_t> lines;
    if (!matcher)
        return lines;
    GrepFileHits hits = searchGrepBuffer(text, *matcher, options);
    for (const GrepLine& l : hits.lines)
        if (!l.context)
            lines.push_back(l.line);
    return lines;
}

// "ignored", "kept" (re-included by '!') or "none" for relPath under the rules of ignoreText.
std::string grepIgnore(std::string_view ignoreText, std::string_view relPath, bool isDirectory = false)
{
    std::vector<GrepIgnoreRule> rules = parseGrepIgnoreFile(ignoreText);
    auto decision = grepIgnoreDecision(rules, relPath, isDirectory);
    return !decision ? "none" : (*decision ? "ignored" : "kept");
}

void grepWriteFile(const std::string& dir, std::string_view relative, std::string_view content)
{
    std::filesystem::path path = pathFromUtf8(dir + std::string(relative));
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream file(path, std::ios::binary);
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
    CHECK(file.good());
}

void grepRegexSyntaxAndSemantics()
{
    // Literals, '.', anchors and groups, over code points
    CHECK(grepMatches("a.c", "abc"));
    CHECK(grepMatches("a.c", "a\xC3\xA9"
                             "c"));
    CHECK(!grepMatches("a.c", "a\xC3\xA9\xC3\xA9"
                              "c"));
    CHECK(grepMatches("^ab+c$", "abbbc") && !grepMatches("^ab+c$", "abxc") && !grepMatches("^ab+c$", "xabc"));
    CHECK(grepMatches("colou?r", "my color") && grepMatches("colou?r", "colour") && !grepMatches("colou?r", "colr"));
    CHECK(grepMatches("(foo|bar)baz", "xbarbaz") && !grepMatches("(foo|bar)baz", "foobar"));
    CHECK(grepMatches("(?:ab)+c?$", "xxabab") && !grepMatches("^(?:ab)+c?$", "aba"));
    CHECK(grepMatches("^$", "") && !grepMatches("^$", " "));
    CHECK(grepMatches("x*", "") && grepMatches("x*", "anything"));
    CHECK(grepMatches("(a*)*b", "aaab") && !grepMatches("(a*)*b", "aaac"));

    // Counted repeats, classes and escapes
    CHECK(!grepMatches("a{2,3}", "a") && grepMatches("a{2,3}", "aa") && grepMatches("^a{2,3}$", "aaa") && !grepMatches("^a{2,3}$", "aaaa"));
    CHECK(grepMatches("^a{2}$", "aa") && grepMatches("^a{2,}$", "aaaaa") && !grepMatches("^a{2,}$", "a"));
    CHECK(grepMatches("\\d{3}-\\d{4}", "call 555-1234") && !grepMatches("\\d{3}-\\d{4}", "55-1234"));
    CHECK(grepMatches("[^0-9]+", "12a") && !grepMatches("^[^0-9]+$", "123"));
    CHECK(grepMatches("^[[:alpha:]]+$", "abc") && !grepMatches("^[[:alpha:]]+$", "ab1"));
    CHECK(grepMatches("\\w+@\\w+", "me@host") && grepMatches("\\S+", "x") && !grepMatches("\\S", "  "));
    CHECK(grepMatches("a\\.b", "a.b") && !grepMatches("a\\.b", "axb"));
    CHECK(grepMatches("[à-ÿ]", "é") && !grepMatches("[à-ÿ]", "e"));
    CHECK(grepMatches("\\bcat\\b", "a cat.") && !grepMatches("\\bcat\\b", "concat") && grepMatches("\\Bcat", "concat"));
    CHECK(grepMatches("a$|^b", "xa") && grepMatches("a$|^b", "bx") && !grepMatches("a$|^b", "xax"));

    // A lazy '?' picks the same lines; stray invalid UTF-8 matches '.' but not a letter class
    CHECK(grepMatches("a.*?b", "a--b"));
    CHECK(grepMatches("a.b", "a\xFF"
                             "b") &&
          !grepMatches("a[a-z]b", "a\xFF"
                                  "b"));

    // Options: -i folds ASCII, Latin-1, Greek and Cyrillic; -w; -F
    GrepPatternOptions ignoreCase;
    ignoreCase.ignoreCase = true;
    CHECK(grepMatches("needle", "A NEEDLE", ignoreCase) && grepMatches("[a-z]+", "ABC", ignoreCase) && grepMatches("É", "é", ignoreCase));
    CHECK(grepMatches("ΣΑΣ", "σας", ignoreCase) == false && grepMatches("Привет", "привет", ignoreCase));
    CHECK(!grepMatches("needle", "A NEEDLE"));
    GrepPatternOptions word;
    word.wholeWord = true;
    CHECK(!grepMatches("foo", "foo_bar", word) && grepMatches("foo", "a foo b", word) && grepMatches("foo", "foo-bar", word));
    CHECK(grepMatches("foo.*", "foo bar", word) && !grepMatches("foo", "foobar foo_", word));
    GrepPatternOptions fixed;
    fixed.fixed = true;
    CHECK(!grepMatches("a.c", "abc", fixed) && grepMatches("a.c", "xa.cx", fixed) && grepMatches("(a|b)*", "(a|b)*", fixed));
    fixed.ignoreCase = true;
    CHECK(grepMatches("A.C", "a.c", fixed) && !grepMatches("A.C", "abc", fixed));

    // The literal prefilter: what it extracts and when it is the whole answer
    auto plain = compileGrepPattern("hello", {});
    CHECK(plain && plain->requiredLiteral() == "hello" && plain->isPureLiteral());
    auto mixed = compileGrepPattern("ab+cdef\\d", {});
    CHECK(mixed && mixed->requiredLiteral() == "cdef" && !mixed->isPureLiteral());
    auto folded = compileGrepPattern("Hello", ignoreCase);
    CHECK(folded && folded->requiredLiteral() == "hello" && folded->isPureLiteral());
    auto anchored = compileGrepPattern("^hello", {});
    CHECK(anchored && anchored->requiredLiteral() == "hello" && !anchored->isPureLiteral());
    auto leftmost = compileGrepPattern("b+", {});
    std::size_t column = 99;
    CHECK(leftmost && leftmost->matchLine("aabbb", &column) && column == 2);
    auto alternation = compileGrepPattern("xyz|b", {});
    CHECK(alternation && alternation->matchLine("aab xyz", &column) && column == 2);

    // Unsupported syntax is rejected by name, never approximated
    for (std::string_view bad : { "(a)\\1", "(?=a)", "(?<n>a)", "(?i)a", "a**", "a++", "a{1001}", "a{3,2}", "a{,3}", "(", ")", "[a", "[z-a]", "\\q", "\\p{L}", "*a",
                                  "^*", "[[:foo:]]" }) {
        auto r = compileGrepPattern(bad, {});
        CHECK(!r && r.error().starts_with("invalid pattern: "));
    }
    CHECK(!compileGrepPattern("a\nb", {}));
    CHECK(!compileGrepPattern("a{1000}{1000}", {}));
    CHECK(compileGrepPattern("(?:)", {}).has_value() && compileGrepPattern("a{0}", {}).has_value());

    // Linear time: this pattern takes exponential time in a backtracking engine
    std::string spoiler(5000, 'a');
    CHECK(!grepMatches("(a*)*b", spoiler) && !grepMatches("(a|aa)+$b", spoiler));
}

void grepLiteralFinderSimdEqualsScalar()
{
    CHECK(grepFindLiteral("hello world", "world") == 6 && grepFindLiteral("hello", "xyz") == std::string::npos);
    CHECK(grepFindLiteral("abc", "") == 0 && grepFindLiteral("ab", "abc") == std::string::npos);
    CHECK(grepFindLiteral("say HeLLo", "hello", true) == 4 && grepFindLiteral("say HeLLo", "hello", false) == std::string::npos);
    std::string long40(40, 'x');
    CHECK(grepFindLiteral(long40 + "needle", "needle") == 40 && grepFindLiteral(long40 + "needle", "needle", false, false) == 40);
    CHECK(grepFindLiteral(long40 + "NEEDLE", "needle", true) == 40);

    // A deterministic sweep over small alphabets and every length around the 16-byte vector width
    std::uint32_t state = 12345;
    auto next = [&] {
        state = state * 1664525u + 1013904223u;
        return state >> 16;
    };
    int disagreements = 0;
    for (int trial = 0; trial < 4000; ++trial) {
        std::string haystack(next() % 80, 'a');
        for (char& c : haystack)
            c = "aAbB"[next() % 4];
        std::string needle(1 + next() % 5, 'a');
        for (char& c : needle)
            c = "aAbB"[next() % 4];
        for (bool ignoreCase : { false, true }) {
            std::size_t simd = grepFindLiteral(haystack, needle, ignoreCase, true);
            std::size_t scalar = grepFindLiteral(haystack, needle, ignoreCase, false);
            std::string h = haystack, n = needle;
            if (ignoreCase) {
                for (char& c : h)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                for (char& c : n)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            std::size_t reference = h.find(n);
            if (simd != scalar || scalar != reference)
                ++disagreements;
        }
    }
    CHECK(disagreements == 0);
}

void grepBufferSearch()
{
    const std::string text = "one\ntwo needle\nthree\nfour needle\nfive\n";
    CHECK((grepSelectedLines("needle", text) == std::vector<std::uint64_t>{ 2, 4 }));
    GrepSearchOptions invert;
    invert.invert = true;
    CHECK((grepSelectedLines("needle", text, invert) == std::vector<std::uint64_t>{ 1, 3, 5 }));

    auto matcher = compileGrepPattern("needle", {});
    GrepSearchOptions column;
    column.needColumn = true;
    GrepFileHits hits = searchGrepBuffer(text, *matcher, column);
    CHECK(hits.total == 2 && hits.lines.size() == 2 && hits.lines[0].column == 5 && hits.lines[1].column == 6);
    CHECK(std::string_view(hits.text).substr(hits.lines[0].textOffset, hits.lines[0].textLength) == "two needle");

    // Context: each line once, flags and ordinals set
    GrepSearchOptions context;
    context.before = 1;
    context.after = 1;
    GrepFileHits withContext = searchGrepBuffer(text, *matcher, context);
    CHECK(withContext.total == 2 && withContext.lines.size() == 5);
    CHECK(withContext.lines[0].context && !withContext.lines[1].context && withContext.lines[2].context && withContext.lines[2].line == 3 &&
          withContext.lines[2].ordinal == 0 && !withContext.lines[3].context && withContext.lines[3].ordinal == 1 && withContext.lines[4].context);
    GrepSearchOptions wide;
    wide.before = 100;
    wide.after = 100;
    CHECK(searchGrepBuffer(text, *matcher, wide).lines.size() == 5);
    GrepSearchOptions beforeOne;
    beforeOne.before = 1;
    CHECK(searchGrepBuffer("\nneedle\n", *matcher, beforeOne).lines.size() == 2);

    // The total stays exact past the storage cap; maxSelected stops the scan
    GrepSearchOptions capped;
    capped.maxStored = 1;
    GrepFileHits cappedHits = searchGrepBuffer(text, *matcher, capped);
    CHECK(cappedHits.total == 2 && cappedHits.lines.size() == 1);
    GrepSearchOptions stopped;
    stopped.maxSelected = 1;
    CHECK(searchGrepBuffer(text, *matcher, stopped).total == 1);
    GrepSearchOptions countOnly;
    countOnly.collect = false;
    GrepFileHits counted = searchGrepBuffer(text, *matcher, countOnly);
    CHECK(counted.total == 2 && counted.lines.empty());

    // Line ends: CRLF is stripped, a last line needs no '\n', an empty buffer has no lines
    CHECK((grepSelectedLines("needle$", "a\r\nneedle\r\nb") == std::vector<std::uint64_t>{ 2 }));
    CHECK((grepSelectedLines("needle", "needle") == std::vector<std::uint64_t>{ 1 }));
    CHECK(grepSelectedLines("x*", "").empty());
    CHECK((grepSelectedLines("^$", "a\n\nb\n\n") == std::vector<std::uint64_t>{ 2, 4 }));
    CHECK((grepSelectedLines("b", "a\nb\n\nb") == std::vector<std::uint64_t>{ 2, 4 }));

    // A literal found inside a long run of non-matching lines still reports the right line number
    std::string many;
    for (int i = 0; i < 5000; ++i)
        many += "filler line\n";
    many += "the needle\n";
    CHECK((grepSelectedLines("needle", many) == std::vector<std::uint64_t>{ 5001 }));
}

void grepIgnoreRules()
{
    CHECK(grepIgnore("*.log", "a.log") == "ignored" && grepIgnore("*.log", "dir/a.log") == "ignored" && grepIgnore("*.log", "a.txt") == "none");
    CHECK(grepIgnore("build/", "build", true) == "ignored" && grepIgnore("build/", "build") == "none");
    CHECK(grepIgnore("/root.txt", "root.txt") == "ignored" && grepIgnore("/root.txt", "sub/root.txt") == "none");
    CHECK(grepIgnore("docs/*.md", "docs/a.md") == "ignored" && grepIgnore("docs/*.md", "x/docs/a.md") == "none" &&
          grepIgnore("docs/*.md", "docs/sub/a.md") == "none");
    CHECK(grepIgnore("**/gen", "gen") == "ignored" && grepIgnore("**/gen", "a/b/gen") == "ignored");
    CHECK(grepIgnore("a/**/z", "a/z") == "ignored" && grepIgnore("a/**/z", "a/b/c/z") == "ignored" && grepIgnore("a/**/z", "b/z") == "none");
    CHECK(grepIgnore("out/**", "out/x/y") == "ignored" && grepIgnore("out/**", "out", true) == "none");
    CHECK(grepIgnore("*.log\n!keep.log", "keep.log") == "kept" && grepIgnore("*.log\n!keep.log", "a.log") == "ignored");
    CHECK(grepIgnore("!keep.log\n*.log", "keep.log") == "ignored");
    CHECK(grepIgnore("\\#hash", "#hash") == "ignored" && grepIgnore("# comment", "comment") == "none" && grepIgnore("\\!x", "!x") == "ignored");
    CHECK(grepIgnore("a  ", "a") == "ignored" && grepIgnore("a\\ ", "a ") == "ignored");
    CHECK(grepIgnore("f?.c", "fa.c") == "ignored" && grepIgnore("f?.c", "f.c") == "none");
    CHECK(grepIgnore("[abc].txt", "b.txt") == "ignored" && grepIgnore("[abc].txt", "d.txt") == "none" && grepIgnore("[!abc].txt", "d.txt") == "ignored");
    CHECK(grepIgnore("[a-c].txt", "b.txt") == "ignored" && grepIgnore("*é*", "café") == "ignored");
    CHECK(grepIgnore("\xEF\xBB\xBF*.o\r\n", "x.o") == "ignored");
    CHECK(parseGrepIgnoreFile("\n#c\n  \n").empty() && parseGrepIgnoreFile("a\nb\n").size() == 2);
    auto rule = parseGrepIgnoreLine("!/a/b/");
    CHECK(rule && rule->negate && rule->dirOnly && rule->anchored && rule->segments.size() == 2);
}

void grepCommandOnATree()
{
    std::string dir = makeTempDir();
    std::string shown = dir;
    for (char& c : shown)
        if (c == '\\')
            c = '/';
    grepWriteFile(dir, ".gitignore", "*.log\nbuild/\n!keep.log\n/rootonly.txt\n");
    grepWriteFile(dir, "a.txt", "alpha\nbeta needle\ngamma\nneedle again\n");
    grepWriteFile(dir, "b.log", "needle in log\n");
    grepWriteFile(dir, "keep.log", "needle keep\n");
    grepWriteFile(dir, "rootonly.txt", "needle\n");
    grepWriteFile(dir, "build/x.txt", "needle\n");
    grepWriteFile(dir, "sub/.gitignore", "inner.txt\n*.tmp\n");
    grepWriteFile(dir, "sub/rootonly.txt", "needle sub\n");
    grepWriteFile(dir, "sub/inner.txt", "needle\n");
    grepWriteFile(dir, "sub/c.txt", "needle one\nneedle two\n");
    grepWriteFile(dir, "bin.dat", std::string_view("needle\0binary\n", 14));
    grepWriteFile(dir, ".git/config", "needle\n");

    // Default run: ignore rules, binary skipping, sorted output, every counter
    auto json = runGrep({ "--json", "needle", dir });
    CHECK(json.code == 0 && json.err.empty());
    auto doc = parseJson(json.out);
    CHECK(doc.has_value());
    if (doc) {
        CHECK(doc->get("total")->intOr() == 6 && doc->get("returned")->intOr() == 6 && !doc->get("truncated")->boolOr());
        CHECK(doc->get("skippedBinary")->intOr() == 1 && doc->get("skippedIgnored")->intOr() == 4 && doc->get("accessDeniedCount")->intOr() == 0);
        CHECK(doc->get("filesSearched")->intOr() == 6 && doc->get("filesMatched")->intOr() == 4);
        CHECK(doc->get("ignoreFilesUsed")->intOr() == 2 && doc->get("ignoreRulesUsed")->intOr() == 6 && doc->get("ignoreEnabled")->boolOr());
        const auto& matches = doc->get("matches")->arrVal;
        CHECK(matches.size() == 6);
        if (matches.size() == 6) {
            CHECK(matches[0].get("path")->strVal == shown + "a.txt" && matches[0].get("line")->intOr() == 2 && matches[0].get("col")->intOr() == 6 &&
                  matches[0].get("text")->strVal == "beta needle");
            CHECK(matches[2].get("path")->strVal == shown + "keep.log" && matches[3].get("path")->strVal == shown + "sub/c.txt" &&
                  matches[5].get("path")->strVal == shown + "sub/rootonly.txt");
        }
    }

    // Thread count never changes the output
    auto one = runGrep({ "--json", "--threads", "1", "needle", dir });
    auto four = runGrep({ "--json", "--threads", "4", "needle", dir });
    CHECK(one.out == four.out && one.out == json.out);

    // A wider tree (many directories, nested rules): the walk's output order and counters do not
    // depend on the thread count.
    grepWriteFile(dir, "wide/.gitignore", "skip*\n");
    for (int d = 0; d < 12; ++d)
        for (int e = 0; e < 3; ++e) {
            std::string leaf = "wide/d" + std::to_string(d) + "/e" + std::to_string(e) + "/";
            grepWriteFile(dir, leaf + "f.txt", "needle " + std::to_string(d * 3 + e) + "\n");
            grepWriteFile(dir, leaf + "skip.txt", "needle\n");
        }
    auto wide1 = runGrep({ "--json", "--threads", "1", "needle", dir });
    auto wide2 = runGrep({ "--json", "--threads", "2", "needle", dir });
    auto wide8 = runGrep({ "--json", "--threads", "8", "needle", dir });
    auto wideText = runGrep({ "--threads", "8", "needle", dir + "wide" });
    CHECK(wide1.out == wide2.out && wide1.out == wide8.out && wide1.out != json.out);
    CHECK(std::count(wideText.out.begin(), wideText.out.end(), '\n') == 36 && wideText.out.find("skip.txt") == std::string::npos);
    std::filesystem::remove_all(pathFromUtf8(dir + "wide"));

    // --no-ignore, --binary, --limit, --count, --files, --max-per-file, --glob, --type
    auto noIgnore = parseJson(runGrep({ "--json", "--no-ignore", "needle", dir }).out);
    CHECK(noIgnore && noIgnore->get("total")->intOr() == 10 && noIgnore->get("skippedIgnored")->intOr() == 0 && !noIgnore->get("ignoreEnabled")->boolOr());
    auto binary = parseJson(runGrep({ "--json", "--binary", "needle", dir }).out);
    CHECK(binary && binary->get("total")->intOr() == 7 && binary->get("skippedBinary")->intOr() == 0);
    auto limited = runGrep({ "--json", "--limit", "2", "needle", dir });
    auto limitedDoc = parseJson(limited.out);
    CHECK(limitedDoc && limitedDoc->get("total")->intOr() == 6 && limitedDoc->get("returned")->intOr() == 2 && limitedDoc->get("truncated")->boolOr() &&
          limitedDoc->get("matches")->arrVal.size() == 2);
    auto limitedPlain = runGrep({ "--limit", "2", "needle", dir });
    CHECK(limitedPlain.code == 0 && limitedPlain.err.find("showing 2 of 6") != std::string::npos);
    auto counts = parseJson(runGrep({ "--json", "-c", "needle", dir }).out);
    CHECK(counts && counts->get("counts")->arrVal.size() == 4 && counts->get("counts")->arrVal[0].get("count")->intOr() == 2 &&
          counts->get("total")->intOr() == 6 && counts->get("returned")->intOr() == 4 && !counts->get("truncated")->boolOr());
    auto countsLimited = parseJson(runGrep({ "--json", "-c", "--limit", "2", "needle", dir }).out);
    CHECK(countsLimited && countsLimited->get("counts")->arrVal.size() == 2 && countsLimited->get("total")->intOr() == 6 &&
          countsLimited->get("returned")->intOr() == 2 && countsLimited->get("truncated")->boolOr());
    auto countsLimitedText = runGrep({ "-c", "--limit", "2", "needle", dir });
    CHECK(countsLimitedText.code == 0 && countsLimitedText.err.find("showing 2 of 4 files") != std::string::npos);
    auto files = parseJson(runGrep({ "--json", "-l", "needle", dir }).out);
    CHECK(files && files->get("files")->arrVal.size() == 4 && files->get("total")->intOr() == 4);
    CHECK(runGrep({ "-l", "needle", dir }).out == shown + "a.txt\n" + shown + "keep.log\n" + shown + "sub/c.txt\n" + shown + "sub/rootonly.txt\n");
    auto perFile = parseJson(runGrep({ "--json", "-m", "1", "needle", dir }).out);
    CHECK(perFile && perFile->get("total")->intOr() == 4);
    auto glob = parseJson(runGrep({ "--json", "--glob", "!*.log", "needle", dir }).out);
    CHECK(glob && glob->get("total")->intOr() == 5);
    // --glob obeys argument order (last matching rule wins) and supports dir-only globs.
    auto globReinclude = parseJson(runGrep({ "--json", "--glob", "!*.log", "--glob", "keep.log", "needle", dir }).out);
    CHECK(globReinclude && globReinclude->get("total")->intOr() == 1);
    auto globExclAfterIncl = parseJson(runGrep({ "--json", "--glob", "*.txt", "--glob", "!a.txt", "needle", dir }).out);
    auto globInclAfterExcl = parseJson(runGrep({ "--json", "--glob", "!a.txt", "--glob", "*.txt", "needle", dir }).out);
    CHECK(globExclAfterIncl && globExclAfterIncl->get("total")->intOr() == 3);
    CHECK(globInclAfterExcl && globInclAfterExcl->get("total")->intOr() == 5);
    auto globDirExclude = parseJson(runGrep({ "--json", "--glob", "!sub/", "needle", dir }).out);
    CHECK(globDirExclude && globDirExclude->get("total")->intOr() == 3);
    auto type = parseJson(runGrep({ "--json", "--type", "txt", "needle", dir }).out);
    CHECK(type && type->get("total")->intOr() == 5 && type->get("skippedFiltered")->intOr() == 4);
    CHECK(parseJson(runGrep({ "--json", "-v", "-c", "needle", dir + "a.txt" }).out)->get("total")->intOr() == 2);
    // -v --json omits "col" (no match span exists on an inverted line).
    auto invJson = parseJson(runGrep({ "--json", "-v", "needle", dir + "a.txt" }).out);
    CHECK(invJson && invJson->get("matches")->arrVal.size() == 2 && invJson->get("matches")->arrVal[0].get("col") == nullptr);
    // Searching a subdirectory with a trailing slash loads ancestor and local .gitignore once each.
    auto subTrailing = parseJson(runGrep({ "--json", "needle", dir + "sub/" }).out);
    CHECK(subTrailing && subTrailing->get("total")->intOr() == 3 && subTrailing->get("ignoreFilesUsed")->intOr() == 2);
    // Multi-file --limit with -A preserves after-context on the boundary file even when the next
    // line also matches.
    auto multiAfter = runGrep({ "-A1", "--limit", "4", "needle", dir + "a.txt", dir + "keep.log", dir + "sub/c.txt" });
    CHECK(multiAfter.out.find("sub/c.txt:1:needle one\n" + shown + "sub/c.txt-2-needle two\n") != std::string::npos);

    // Plain output and context
    std::string a = shown + "a.txt";
    CHECK(runGrep({ "-C1", "needle", dir + "a.txt" }).out == a + "-1-alpha\n" + a + ":2:beta needle\n" + a + "-3-gamma\n" + a + ":4:needle again\n");
    grepWriteFile(dir, "d.txt", "needle\nx\nx\nx\nneedle\n");
    std::string d = shown + "d.txt";
    CHECK(runGrep({ "-C1", "needle", dir + "d.txt" }).out == d + ":1:needle\n" + d + "-2-x\n--\n" + d + "-4-x\n" + d + ":5:needle\n");
    CHECK(runGrep({ "needle", dir + "d.txt" }).out == d + ":1:needle\n" + d + ":5:needle\n");
    grepWriteFile(dir, "crlf.txt", "needle\r\nother\r\n");
    CHECK(runGrep({ "needle$", dir + "crlf.txt" }).out == shown + "crlf.txt:1:needle\n");

    std::error_code ec;
    std::filesystem::remove_all(pathFromUtf8(dir), ec);
    removeAll(dir);
}

void grepStdinAndArguments()
{
    CHECK(runGrep({ "needle" }, "a needle\nb\n").out == "(stdin):1:a needle\n");
    CHECK(runGrep({ "needle", "-" }, "a needle\nb\n").code == 0);
    CHECK(runGrep({ "-v", "a" }, "a\nb\n").out == "(stdin):2:b\n");
    CHECK(runGrep({ "-F", "-i", "A.C" }, "a.c\nabc\n").out == "(stdin):1:a.c\n");
    CHECK(runGrep({ "-iw", "the" }, "The end\nother\n").out == "(stdin):1:The end\n");
    CHECK(runGrep({ "-e", "-x" }, "a -x\n").out == "(stdin):1:a -x\n");
    CHECK(runGrep({ "--", "-x" }, "a -x\n").code == 0);
    CHECK(runGrep({ "-A1", "a" }, "a\nb\nc\n").out == "(stdin):1:a\n(stdin)-2-b\n");
    // -A with --limit keeps after-context even when the immediately following line also matches.
    CHECK(runGrep({ "-A1", "--limit", "1", "a" }, "a1\na2\nb\n").out == "(stdin):1:a1\n(stdin)-2-a2\n");
    // --json sanitizes invalid UTF-8 bytes in file content to U+FFFD so output is valid UTF-8 JSON.
    auto badUtf8Line = runGrep({ "--json", "caf" }, "caf\xE9\n");
    CHECK(badUtf8Line.code == 0 && validateUtf8(badUtf8Line.out));
    auto badUtf8Doc = parseJson(badUtf8Line.out);
    CHECK(badUtf8Doc && badUtf8Doc->get("matches")->arrVal[0].get("text")->strVal == "caf\xEF\xBF\xBD");
    // Invalid UTF-8 pattern is rejected with exit 2.
    auto badUtf8Pat = runGrep({ "\xFF" }, "a\n");
    CHECK(badUtf8Pat.code == 2 && badUtf8Pat.err.find("UTF-8") != std::string::npos);
    CHECK(runGrep({ "zzz" }, "a\n").code == 1 && runGrep({ "zzz" }, "a\n").out.empty());

    auto binary = runGrep({ "needle" }, std::string("a\0needle", 8));
    CHECK(binary.code == 1 && binary.err.find("binary") != std::string::npos);
    CHECK(runGrep({ "--binary", "needle" }, std::string("a\0needle", 8)).code == 0);

    auto tty = runGrep({ "x" }, "", true);
    CHECK(tty.code == 2 && tty.out.empty() && tty.err.find("terminal") != std::string::npos);
    auto help = runGrep({ "--help" });
    CHECK(help.code == 0 && help.err.empty() && help.out.find("usage: forge grep") != std::string::npos);
    CHECK(runGrep({ "-h" }).code == 0);

    // Every bad argument is a named error on stderr, exit 2, nothing on stdout
    for (std::initializer_list<std::string_view> bad : { std::initializer_list<std::string_view>{}, { "--bogus", "x" }, { "-z", "x" }, { "--limit", "x", "p" }, { "--limit" }, { "--threads", "0", "p" }, { "-m", "0", "p" }, { "--files", "--count", "p" }, { "--type", "nope", "p" }, { "(a)\\1" }, { "p", "no-such-path-for-forge-grep" }, { "--json=1", "p" } }) {
        auto r = runGrep(bad, "x\n");
        CHECK(r.code == 2 && r.out.empty() && r.err.find("forge grep:") == 0);
    }
}

// The spans find reports for pattern in line from offset from (empty when nothing matches).
std::vector<std::size_t> grepSpans(std::string_view pattern, std::string_view line, std::size_t from = 0, GrepPatternOptions options = {})
{
    options.captures = true;
    auto matcher = compileGrepPattern(pattern, options);
    CHECK(matcher.has_value());
    std::vector<std::size_t> spans;
    if (!matcher || !matcher->find(line, from, spans))
        return {};
    return spans;
}

void grepCaptureSpans()
{
    const std::size_t no = std::string_view::npos;
    using Spans = std::vector<std::size_t>;
    // Groups number by their '(' from the left; (?:..) does not count; an unused group is unset
    CHECK((grepSpans("(\\w+)=(\\d+)", "x key=42;") == Spans{ 2, 8, 2, 5, 6, 8 }));
    CHECK((grepSpans("a(?:b)(c)", "abc") == Spans{ 0, 3, 2, 3 }));
    CHECK((grepSpans("((a)b)", "ab") == Spans{ 0, 2, 0, 2, 0, 1 }));
    CHECK((grepSpans("(a)|(b)", "b") == Spans{ 0, 1, no, no, 0, 1 }));
    CHECK((grepSpans("(\\d)+", "x123") == Spans{ 1, 4, 3, 4 }));
    // Leftmost-first: the earlier alternative wins, greedy takes most, lazy least
    CHECK((grepSpans("(a|ab)(c|bcd)", "abcd") == Spans{ 0, 4, 0, 1, 1, 4 }));
    CHECK((grepSpans("a.*b", "a1b2b") == Spans{ 0, 5 }) && (grepSpans("a.*?b", "a1b2b") == Spans{ 0, 3 }));
    CHECK((grepSpans("a{1,3}?", "aaa") == Spans{ 0, 1 }) && (grepSpans("a{1,3}", "aaa") == Spans{ 0, 3 }));
    CHECK((grepSpans("x*", "abc", 1) == Spans{ 1, 1 }) && grepSpans("zz", "abc").empty());
    // From an offset, anchors and \b still see the whole line
    CHECK(grepSpans("^a", "aa", 1).empty() && (grepSpans("\\bb", "ab b", 1) == Spans{ 3, 4 }));
    // -i, -w and -F
    GrepPatternOptions folded;
    folded.ignoreCase = true;
    CHECK((grepSpans("(É)", "café", 0, folded) == Spans{ 3, 5, 3, 5 }));
    GrepPatternOptions word;
    word.wholeWord = true;
    CHECK((grepSpans("foo", "foobar foo", 0, word) == Spans{ 7, 10 }));
    GrepPatternOptions fixed;
    fixed.fixed = true;
    CHECK((grepSpans("(a)", "x(a)", 0, fixed) == Spans{ 1, 4 }));
    GrepPatternOptions captures;
    captures.captures = true;
    CHECK(compileGrepPattern("(a)(?:b)(c)", captures)->groupCount() == 2 && compileGrepPattern("(a)(c)", {})->groupCount() == 0);

    // find's start agrees with the leftmost column matchLine reports on every line of a
    // deterministic sweep
    std::uint32_t state = 777;
    auto next = [&] {
        state = state * 1664525u + 1013904223u;
        return state >> 16;
    };
    int disagreements = 0;
    for (std::string_view pattern : { "a+b", "(a|b)*c", "a?b?c", "[ab]{2,3}", "\\bab", "(a|ab)(c|bcd)", "a.*?b", "b+$", "^a*", "(ab|a)(bc)?" }) {
        GrepPatternOptions plain;
        GrepPatternOptions withCaptures;
        withCaptures.captures = true;
        auto search = compileGrepPattern(pattern, plain);
        auto capture = compileGrepPattern(pattern, withCaptures);
        for (int trial = 0; trial < 300; ++trial) {
            std::string line(next() % 12, 'a');
            for (char& c : line)
                c = "abcd "[next() % 5];
            std::size_t column = 0;
            bool matched = search->matchLine(line, &column);
            std::vector<std::size_t> spans;
            bool found = capture->find(line, 0, spans);
            if (matched != found || (found && spans[0] != column))
                ++disagreements;
        }
    }
    CHECK(disagreements == 0);
}

// grepReplaceBuffer for pattern and template on bytes; configure adjusts the spec and the pattern
// options.
GrepReplaceResult grepReplace(std::string_view pattern, std::string_view replacement, std::string_view bytes,
                              const std::function<void(GrepReplaceSpec&)>& configure = {}, GrepPatternOptions options = {})
{
    options.captures = true;
    auto matcher = compileGrepPattern(pattern, options);
    CHECK(matcher.has_value());
    if (!matcher)
        return {};
    auto parsed = parseGrepReplaceTemplate(replacement, options.fixed, matcher->groupCount());
    CHECK(parsed.has_value());
    if (!parsed)
        return {};
    GrepReplaceSpec spec;
    spec.matcher = &*matcher;
    spec.replacement = *parsed;
    if (configure)
        configure(spec);
    return grepReplaceBuffer(bytes, spec);
}

// The buffer after the replacement, or "(unchanged)" when nothing was replaced.
std::string grepReplaced(std::string_view pattern, std::string_view replacement, std::string_view bytes,
                         const std::function<void(GrepReplaceSpec&)>& configure = {}, GrepPatternOptions options = {})
{
    GrepReplaceResult r = grepReplace(pattern, replacement, bytes, configure, options);
    return r.replacements == 0 ? std::string("(unchanged)") : r.text;
}

void grepReplaceTemplatesAndBuffers()
{
    // Group references, $0, $$, ${N} next to a digit
    CHECK(grepReplaced("(\\w+)\\.size\\(\\)", "std::size($1)", "a.size() + b.size()\nnone\n") == "std::size(a) + std::size(b)\nnone\n");
    CHECK(grepReplace("(\\w+)\\.size\\(\\)", "std::size($1)", "a.size() + b.size()\nnone\n").replacements == 2);
    CHECK(grepReplaced("(\\w)(\\w)", "$2$1", "ab cd\n") == "ba dc\n");
    CHECK(grepReplaced("(x)", "${1}0 $0 $$1", "x\n") == "x0 x $1\n");
    CHECK(grepReplaced("(a)|(b)", "[$1$2]", "ab\n") == "[a][b]\n");
    // -F: the pattern and the template are both literal
    GrepPatternOptions fixed;
    fixed.fixed = true;
    CHECK(grepReplaced("a.b", "$1$$", "x a.b axb\n", {}, fixed) == "x $1$$ axb\n");
    // Bad templates are named errors
    for (std::string_view bad : { "$", "a$", "$x", "${1", "${}", "${x}" }) {
        auto r = parseGrepReplaceTemplate(bad, false, 2);
        CHECK(!r && r.error().find("'$'") != std::string::npos);
    }
    auto missing = parseGrepReplaceTemplate("$3", false, 2);
    CHECK(!missing && missing.error() == "--replace: $3 refers to group 3, but the pattern has 2 capture groups");
    CHECK(!parseGrepReplaceTemplate("${2}", false, 1) && parseGrepReplaceTemplate("${1}", false, 1));
    CHECK(!parseGrepReplaceTemplate("a\nb", false, 0) && !parseGrepReplaceTemplate("a\rb", true, 0) && !parseGrepReplaceTemplate("\xFF", true, 0));

    // A byte-order mark is not part of line 1 and is kept; CRLF, LF, mixed endings and a missing
    // last LF stay
    CHECK(grepReplaced("^foo", "baz", "\xEF\xBB\xBF"
                                      "foo\r\nfoo x\r\nlast foo") == "\xEF\xBB\xBF"
                                                                     "baz\r\nbaz x\r\nlast foo");
    CHECK(grepReplaced("foo$", "bar", "a foo\r\nb foo\nc foo") == "a bar\r\nb bar\nc bar");
    CHECK(grepReplaced("a", "b", "a1\r\na2\na3\r\n\r\na4") == "b1\r\nb2\nb3\r\n\r\nb4");
    CHECK(grepReplaced("é", "e", "\xEF\xBB\xBF"
                                 "café\r\n") == "\xEF\xBB\xBF"
                                                "cafe\r\n");
    CHECK(grepReplaced("zz", "y", "\xEF\xBB\xBF"
                                  "a\r\n") == "(unchanged)");

    // Matches do not overlap; an empty match where the last one ended is skipped
    CHECK(grepReplaced("aa", "b", "aaa\n") == "ba\n");
    CHECK(grepReplaced("x*", "-", "abc") == "-a-b-c-");
    CHECK(grepReplaced("a*", "-", "baaac") == "-b-c-");
    CHECK(grepReplaced("$", ";", "a\r\nb\n") == "a;\r\nb;\n");

    // Line guards: every --when must match, any --unless excludes
    std::string guarded = "x keep\nx\nx keep skip\nx keep too\n";
    CHECK(grepReplaced("x", "y", guarded, [&](GrepReplaceSpec& s) {
              s.whenLine.push_back(*compileGrepPattern("keep", {}));
              s.unlessLine.push_back(*compileGrepPattern("skip", {}));
          }) == "y keep\nx\nx keep skip\ny keep too\n");
    CHECK(grepReplaced("x", "y", guarded, [&](GrepReplaceSpec& s) {
              s.whenLine.push_back(*compileGrepPattern("keep", {}));
              s.whenLine.push_back(*compileGrepPattern("too", {}));
          }) == "x keep\nx\nx keep skip\ny keep too\n");
    // File guards look at every line of the buffer
    CHECK(grepReplaced("x", "y", guarded, [&](GrepReplaceSpec& s) { s.whenFile.push_back(*compileGrepPattern("^#include", {})); }) == "(unchanged)");
    CHECK(grepReplaced("x", "y", "#include <a>\nx\n", [&](GrepReplaceSpec& s) { s.whenFile.push_back(*compileGrepPattern("^#include", {})); }) ==
          "#include <a>\ny\n");
    CHECK(grepReplaced("x", "y", guarded, [&](GrepReplaceSpec& s) { s.unlessFile.push_back(*compileGrepPattern("skip", {})); }) == "(unchanged)");
    // Line ranges are 1-based and inclusive, counted with the byte-order mark ignored
    CHECK(grepReplaced("x", "y", "\xEF\xBB\xBFx\nx\nx\nx\n", [](GrepReplaceSpec& s) {
              s.firstLine = 2;
              s.lastLine = 3;
          }) == "\xEF\xBB\xBFx\ny\ny\nx\n");
    CHECK(grepReplaced("x", "y", "x\nx\n", [](GrepReplaceSpec& s) { s.firstLine = 3; }) == "(unchanged)");
}

// A text of the lines 1 to 20, each replaced by changes[line] where given.
std::string grepNumberedLines(const std::map<int, std::string>& changes = {})
{
    std::string text;
    for (int i = 1; i <= 20; ++i)
        text += (changes.count(i) ? changes.at(i) : std::to_string(i)) + "\n";
    return text;
}

// unifiedDiff against goldens produced by git diff --no-index -c core.autocrlf=false (git 2.x,
// 2026-12-03).
void grepUnifiedDiffMatchesGitGoldens()
{
    std::string head = "--- a/old\n+++ b/new\n";
    auto diff = [](std::string_view oldText, std::string_view newText) { return unifiedDiff("a/old", "b/new", oldText, newText); };
    // Two changes with 7 unchanged lines between them: two hunks
    CHECK(diff(grepNumberedLines(), grepNumberedLines({ { 3, "three" }, { 11, "eleven" } })) ==
          head + "@@ -1,6 +1,6 @@\n 1\n 2\n-3\n+three\n 4\n 5\n 6\n@@ -8,7 +8,7 @@\n 8\n 9\n 10\n-11\n+eleven\n 12\n 13\n 14\n");
    // 6 unchanged lines between: one hunk; then a separate hunk near the end
    CHECK(diff(grepNumberedLines(), grepNumberedLines({ { 3, "three" }, { 10, "ten" }, { 19, "eighteen" } })) ==
          head + "@@ -1,13 +1,13 @@\n 1\n 2\n-3\n+three\n 4\n 5\n 6\n 7\n 8\n 9\n-10\n+ten\n 11\n 12\n 13\n" +
              "@@ -16,5 +16,5 @@\n 16\n 17\n 18\n-19\n+eighteen\n 20\n");
    // A CR is part of its line; a last line without LF is marked
    CHECK(diff("a\r\nb\r\nc", "a\r\nB\nc\n") == head + "@@ -1,3 +1,3 @@\n a\r\n-b\r\n-c\n\\ No newline at end of file\n+B\n+c\n");
    CHECK(diff("a\nb\n", "a\nb") == head + "@@ -1,2 +1,2 @@\n a\n-b\n+b\n\\ No newline at end of file\n");
    // Empty sides and single lines
    CHECK(diff("", "x\ny\n") == head + "@@ -0,0 +1,2 @@\n+x\n+y\n");
    CHECK(diff("x\ny\n", "") == head + "@@ -1,2 +0,0 @@\n-x\n-y\n");
    CHECK(diff("a\n", "b\n") == head + "@@ -1 +1 @@\n-a\n+b\n");
    CHECK(diff("same\n", "same\n").empty());
}

void grepReplaceRefusesAFileChangedSinceRead()
{
    std::string dir = makeTempDir();
    std::string path = dir + "f.txt";
    grepWriteFile(dir, "f.txt", "old\n");
    auto read = readFile(path);
    CHECK(read && *read == "old\n");
    grepWriteFile(dir, "f.txt", "edited elsewhere\n");
    auto stale = replaceFileContentsIfUnchanged(path, *read, "new\n");
    CHECK(!stale && stale.error().find("changed on disk") != std::string::npos);
    CHECK(readFile(path).value_or("") == "edited elsewhere\n");
    CHECK(replaceFileContentsIfUnchanged(path, "edited elsewhere\n", "new\n") && readFile(path).value_or("") == "new\n");
    removeAll(dir);
}

void grepReplaceCommand()
{
    std::string dir = makeTempDir();
    std::string shown = dir;
    for (char& c : shown)
        if (c == '\\')
            c = '/';
    const std::string bomCrlf = "\xEF\xBB\xBF"
                                "int foo;\r\nfoo();\r\n";
    grepWriteFile(dir, "a.txt", "one foo\ntwo\nthree foo\n");
    grepWriteFile(dir, "sub/b.cpp", bomCrlf);
    grepWriteFile(dir, "c.txt", "nothing\n");
    grepWriteFile(dir, "bin.dat", std::string_view("x\0y\n", 4));
    auto content = [&](std::string_view name) { return readFile(dir + std::string(name)).value_or("(unreadable)"); };

    // The preview is a unified diff and writes nothing
    std::string expected = "--- a/" + shown + "a.txt\n+++ b/" + shown + "a.txt\n@@ -1,3 +1,3 @@\n-one foo\n+one bar\n two\n-three foo\n+three bar\n" +
                           "--- a/" + shown + "sub/b.cpp\n+++ b/" + shown + "sub/b.cpp\n@@ -1,2 +1,2 @@\n" +
                           "-\xEF\xBB\xBFint foo;\r\n-foo();\r\n+\xEF\xBB\xBFint bar;\r\n+bar();\r\n";
    auto preview = runGrep({ "--replace", "bar", "foo", dir });
    CHECK(preview.code == 0 && preview.out == expected && preview.err.find("4 replacements in 2 files (preview") != std::string::npos);
    CHECK(content("a.txt") == "one foo\ntwo\nthree foo\n" && content("sub/b.cpp") == bomCrlf);
    CHECK(runGrep({ "--replace", "bar", "--threads", "1", "foo", dir }).out == runGrep({ "--replace", "bar", "--threads", "4", "foo", dir }).out);
    auto json = parseJson(runGrep({ "--json", "--replace", "bar", "foo", dir }).out);
    CHECK(json && !json->get("applied")->boolOr() && json->get("filesScanned")->intOr() == 3 && json->get("filesChanged")->intOr() == 2 &&
          json->get("replacements")->intOr() == 4 && json->get("skippedBinary")->intOr() == 1 && json->get("skipped")->arrVal.empty());
    if (json && json->get("files")->arrVal.size() == 2)
        CHECK(json->get("files")->arrVal[0].get("path")->strVal == shown + "a.txt" && json->get("files")->arrVal[0].get("replacements")->intOr() == 2);

    // Guards through the command line
    auto guarded = runGrep({ "--replace", "bar", "--unless", "three", "--lines", "1:2", "foo", dir + "a.txt" });
    CHECK(guarded.code == 0 && guarded.out.find("+one bar\n") != std::string::npos && guarded.out.find("three bar") == std::string::npos);
    CHECK(runGrep({ "--replace", "bar", "--when-file", "int", "foo", dir }).out.find("a.txt") == std::string::npos);

    // --apply writes, keeping the byte-order mark and CRLF; a second run has nothing to do
    auto applied = runGrep({ "--replace", "bar", "--apply", "foo", dir });
    CHECK(applied.code == 0 && applied.out.empty() && applied.err.find("4 replacements written in 2 files") != std::string::npos);
    CHECK(content("a.txt") == "one bar\ntwo\nthree bar\n" &&
          content("sub/b.cpp") == "\xEF\xBB\xBF"
                                  "int bar;\r\nbar();\r\n");
    CHECK(content("bin.dat") == std::string("x\0y\n", 4));
    auto again = runGrep({ "--replace", "bar", "--apply", "foo", dir });
    CHECK(again.code == 1 && again.out.empty());

    // A binary or invalid UTF-8 file that would change is refused by name, and then nothing is
    // written
    grepWriteFile(dir, "bin2.dat", std::string_view("bar\0\n", 5));
    grepWriteFile(dir, "latin1.txt", "bar caf\xE9\n");
    auto refused = runGrep({ "--json", "--replace", "baz", "--apply", "bar", dir });
    auto refusedDoc = parseJson(refused.out);
    CHECK(refused.code == 2 && refusedDoc && !refusedDoc->get("applied")->boolOr() && refusedDoc->get("skipped")->arrVal.size() == 2);
    if (refusedDoc && refusedDoc->get("skipped")->arrVal.size() == 2) {
        CHECK(refusedDoc->get("skipped")->arrVal[0].get("path")->strVal == shown + "bin2.dat" &&
              refusedDoc->get("skipped")->arrVal[0].get("reason")->strVal.find("binary") != std::string::npos);
        CHECK(refusedDoc->get("skipped")->arrVal[1].get("reason")->strVal.find("UTF-8") != std::string::npos);
    }
    CHECK(content("a.txt") == "one bar\ntwo\nthree bar\n" && content("latin1.txt") == "bar caf\xE9\n");
    auto refusedText = runGrep({ "--replace", "baz", "bar", dir });
    CHECK(refusedText.code == 2 && refusedText.err.find(shown + "bin2.dat: binary") != std::string::npos);

    // Bad combinations are named errors, exit 2, nothing on stdout
    for (const std::vector<std::string_view>& bad : std::vector<std::vector<std::string_view>>{ { "--apply", "x", "p" }, { "--when", "y", "x", "p" }, { "--lines", "1:2", "x", "p" }, { "--replace", "y", "-v", "x", "p" }, { "--replace", "y", "-c", "x", "p" }, { "--replace", "y", "-C", "2", "x", "p" }, { "--replace", "y", "x" }, { "--replace", "y", "x", "-" }, { "--replace", "y", "--lines", "3:1", "x", "p" }, { "--replace", "y", "--lines", "0:1", "x", "p" }, { "--replace", "y", "--lines", "a", "x", "p" } }) {
        auto r = runGrep(bad, "x\n");
        CHECK(r.code == 2 && r.out.empty() && r.err.find("forge grep:") == 0);
    }
    auto noGroup = runGrep({ "--replace", "$2", "(o)", dir + "a.txt" });
    CHECK(noGroup.code == 2 && noGroup.err.find("refers to group 2, but the pattern has 1 capture group") != std::string::npos);
    auto badGuard = runGrep({ "--replace", "y", "--when", "(", "o", dir + "a.txt" });
    CHECK(badGuard.code == 2 && badGuard.err.find("invalid pattern") != std::string::npos);
    removeAll(dir);
}

#ifdef _WIN32
void grepRealStdinIsBinaryAndNulIsEmptyInput()
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    auto piped = runProcess(forge, std::vector<std::string>{ "grep", "b" }, "a\r\nb\r\n");
    CHECK(piped.has_value() && piped->exitCode == 0 && piped->out == "(stdin):2:b\n");
    auto empty = runProcess("C:\\Windows\\System32\\cmd.exe", std::vector<std::string>{ "/c", forge + " grep x <nul" }, "");
    CHECK(empty.has_value() && empty->exitCode == 1 && empty->out.empty() && empty->err.empty());
    // Searching "./" never emits a spurious leading "/".
    std::string dir = makeTempDir();
    std::string root = dir.substr(0, dir.size() - 1);
    grepWriteFile(dir, "top.txt", "needle\n");
    {
        auto prevCwd = std::filesystem::current_path();
        std::filesystem::current_path(pathFromUtf8(root));
        auto relDotSlash = runGrep({ "needle", "./" });
        std::filesystem::current_path(prevCwd);
        CHECK(relDotSlash.code == 0 && relDotSlash.out == "top.txt:1:needle\n");
    }
    // Deep path past MAX_PATH (>260 chars) is walked and matched via \\?\.
    std::wstring longDir = L"\\\\?\\" + utf8ToUtf16(root);
    for (int i = 0; i < 5; ++i) {
        longDir += L"\\" + std::wstring(60, L'G');
        CHECK(CreateDirectoryW(longDir.c_str(), nullptr) != 0);
    }
    HANDLE longFile = CreateFileW((longDir + L"\\deep.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(longFile != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    WriteFile(longFile, "deep needle\n", 12, &written, nullptr);
    CloseHandle(longFile);
    auto longSearch = runGrep({ "deep needle", root });
    CHECK(longSearch.code == 0 && longSearch.out.find("/deep.txt:1:deep needle\n") != std::string::npos);
    std::error_code ignored;
    std::filesystem::remove_all(std::filesystem::path(L"\\\\?\\" + utf8ToUtf16(root) + L"\\" + std::wstring(60, L'G')), ignored);
    removeAll(dir);
}
#endif
} // namespace

int runSortTests()
{
    int before = checks, failedBefore = failures;
#ifdef _WIN32
    sortRealStdinIsBinaryAndNulIsEmptyInput();
#endif
    sortDefaultIsBytewiseOverLinesOfAnyShape();
    sortNumbersAreExactAndStated();
    sortHumanNumbersUse1024AndSuffixFirst();
    sortVersionsCompareDigitRunsByValue();
    sortReverseCaseAndStability();
    sortUniqueKeepsTheFirstOfEachKey();
    sortKeysSelectFieldsWithGnuBlankRules();
    sortRejectsWhatItDoesNotSupport();
    sortTopAndJsonReportTheWholeResult();
    sortFreqCountsIdenticalLines();
    sortReadsFilesStdinAndWritesAtomically();
    std::fprintf(stderr, "sort: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}

int runGrepTests()
{
    int before = checks, failedBefore = failures;
#ifdef _WIN32
    grepRealStdinIsBinaryAndNulIsEmptyInput();
#endif
    grepRegexSyntaxAndSemantics();
    grepLiteralFinderSimdEqualsScalar();
    grepBufferSearch();
    grepIgnoreRules();
    grepCommandOnATree();
    grepStdinAndArguments();
    grepCaptureSpans();
    grepReplaceTemplatesAndBuffers();
    grepUnifiedDiffMatchesGitGoldens();
    grepReplaceRefusesAFileChangedSinceRead();
    grepReplaceCommand();
    std::fprintf(stderr, "grep: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
int runJsonTests();
int runPlanTests();

int runPsTests()
{
    int before = checks, failedBefore = failures;
    psHelpAndArgValidation();
    psFilteringSortingAndJsonSchema();
    psTreeBuilderAndCycleGuard();
    psDeltaComputesCpuAndIoRates();
    psActionsSafetyAndOrdering();
    psWaitAndTopOnce();
#ifdef _WIN32
    {
        std::string nativeErr;
        Sink errSink{ &nativeErr, writeString };
        int nativeFail = psNativeTests(errSink);
        if (!nativeErr.empty())
            std::fwrite(nativeErr.data(), 1, nativeErr.size(), stderr);
        CHECK(nativeFail == 0);
    }
#endif
    std::fprintf(stderr, "ps: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}

namespace {
struct JsonRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

JsonRunCapture runJson(std::span<const std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    JsonRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    cap.code = runJsonWithIo(args, out, err, io);
    return cap;
}

JsonRunCapture runJson(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    return runJson(std::span<const std::string_view>(args.begin(), args.size()), std::move(stdinText), stdinTty);
}

void jsonParserDetailedDiagnosticsAndNumRaw()
{
    // Exact numeric lexeme preservation (bit-for-bit round-trip) without breaking numVal/intVal
    for (std::string_view lex : { "1.5", "1.0", "-0.0", "1e20", "18446744073709551615", "9223372036854775807", "0" }) {
        auto parsed = parseJsonDetailed(lex);
        CHECK(parsed.has_value() && parsed->isNumber() && parsed->numRaw == lex);
    }

    // Multi-line LF and CRLF error positions (1-based line and column, 0-based offset)
    {
        auto err = parseJsonDetailed("{\n  \"a\": 1,\n  \"b\": @\n}");
        CHECK(!err.has_value());
        if (!err) {
            CHECK(err.error().line == 3);
            CHECK(err.error().column == 8);
            CHECK(err.error().offset == 19);
            CHECK(!err.error().message.empty());
        }
    }
    {
        auto err = parseJsonDetailed("{\r\n  \"a\" 1\r\n}");
        CHECK(!err.has_value());
        if (!err) {
            CHECK(err.error().line == 2);
            CHECK(err.error().column == 7);
            CHECK(err.error().message.find(':') != std::string::npos || err.error().message.find("colon") != std::string::npos);
        }
    }
    // Trailing garbage reports exact position
    {
        auto err = parseJsonDetailed("{\"a\":1}  extra");
        CHECK(!err.has_value());
        if (!err) {
            CHECK(err.error().line == 1);
            CHECK(err.error().column == 10);
            CHECK(err.error().message.find("trailing") != std::string::npos);
        }
    }
    // RFC 8259 string strictness: invalid escape and unescaped control character
    {
        auto badEsc = parseJsonDetailed("\"bad\\xescape\"");
        CHECK(!badEsc.has_value());
        if (!badEsc) CHECK(badEsc.error().line == 1 && badEsc.error().column == 6);

        std::string withCtrl = "\"a";
        withCtrl.push_back('\x07');
        withCtrl += "b\"";
        auto badCtrl = parseJsonDetailed(withCtrl);
        CHECK(!badCtrl.has_value());
        if (!badCtrl) CHECK(badCtrl.error().line == 1 && badCtrl.error().column == 3);
    }
    // Strings are scanned 16 bytes at a time: the closing quote, an escape, a control byte and a
    // byte >= 0x80 (which must not read as a control byte when compared unsigned) are each found at
    // every offset across two 16-byte blocks and the scalar tail.
    for (std::size_t k = 0; k < 40; ++k) {
        const std::string run(k, 'a');
        auto plain = parseJson("\"" + run + "\"");
        CHECK(plain && plain->strVal == run);
        auto escaped = parseJson("\"" + run + "\\n" + run + "\"");
        CHECK(escaped && escaped->strVal == run + "\n" + run);
        auto high = parseJson("\"" + run + "\xC3\xA9" + run + "\"");
        CHECK(high && high->strVal == run + "\xC3\xA9" + run);
        auto ctrl = parseJsonDetailed("\"" + run + "\x1F" + run + "\"");
        CHECK(!ctrl && ctrl.error().column == k + 2);
        auto open = parseJsonDetailed("\"" + run);
        CHECK(!open && open.error().message == "unterminated string");
        std::string written;
        appendJsonString(written, run + "\"\\\x01\n\xC3\xA9" + run);
        CHECK(written == "\"" + run + "\\\"\\\\\\u0001\\n\xC3\xA9" + run + "\"");
    }
    // JsonDocument: lookups, iteration and lazy decoding on the flat node array; parsing the next
    // text into the same document reuses it, and toValue matches parseJson.
    {
        JsonDocument doc;
        const std::string first = R"({"a":[1,{"b":"x\ny"},true],"key":"v","n":-2.5e1,"s":"42abc","e":{},"z":null})";
        auto root = doc.parse(first);
        CHECK(root && root->isObject() && root->size() == 6);
        if (root) {
            JsonRef a = root->get("a");
            CHECK(a.isArray() && a.size() == 3);
            CHECK(a.at(0).intOr(-1) == 1 && a.at(2).boolOr(false) && !a.at(3));
            CHECK(a.at(1).get("b").str() == "x\ny");     // escaped: decoded on read
            CHECK(a.at(1).get("b").str() == "x\ny");     // read twice: the same decoded slot
            CHECK(root->get("key").str() == "v");        // escaped key matches decoded
            CHECK(root->get("n").doubleOr() == -25.0 && root->get("n").intOr(7) == -25);
            CHECK(root->get("s").intOr() == 42);         // a string's leading integer, as JsonValue
            CHECK(root->get("e").isObject() && root->get("e").size() == 0);
            CHECK(root->get("z").isNull());
            JsonRef none = root->get("missing");
            CHECK(!none && !none.isNull() && !none.isObject() && none.str().empty() && none.size() == 0);
            CHECK(!root->get("a").get("b") && !root->get("n").at(0)); // wrong kinds give none
            std::string order;
            for (auto [key, value] : root->members())
                order += std::string(key) + (value.isArray() ? "[]" : "") + ",";
            CHECK(order == "a[],key,n,s,e,z,");
            std::size_t count = 0;
            for (JsonRef item : a.items())
                count += item ? 1 : 0;
            CHECK(count == 3);

            auto owned = parseJson(first);
            JsonValue copy = root->toValue();
            CHECK(owned && copy.objKeys == owned->objKeys);
            CHECK(copy.get("a")->arrVal[1].get("b")->strVal == "x\ny");
            CHECK(copy.get("n")->numRaw == "-2.5e1" && copy.get("n")->intVal == -25);
        }
        auto second = doc.parse(R"(["p\tq", "r"])");
        CHECK(second && second->at(0).str() == "p\tq" && second->at(1).str() == "r" && second->size() == 2);
        auto bad = doc.parse("[1,]");
        auto badValue = parseJsonDetailed("[1,]");
        CHECK(!bad && !badValue && bad.error().offset == badValue.error().offset &&
              bad.error().message == badValue.error().message);
    }
    // Depth limit (>128) gives named error
    {
        std::string deep(130, '[');
        deep.append(130, ']');
        auto err = parseJsonDetailed(deep);
        CHECK(!err.has_value());
        if (!err) CHECK(err.error().message.find("depth") != std::string::npos);
    }
    // Empty / whitespace-only input fails at end
    {
        auto err = parseJsonDetailed("   \n  ");
        CHECK(!err.has_value());
        if (!err) CHECK(err.error().line == 2 && err.error().column == 3);
    }
}

void jsonFormatCompactPrettyAndSortKeys()
{
    auto doc = parseJsonDetailed(
        "{\"z\":18446744073709551615,\"a\":{\"d\":1.0,\"c\":1.5,\"e\":1e20,\"empty\":{},\"arr\":[]},\"m\":\"hi\\n\\\"you\\\"\"}");
    CHECK(doc.has_value());
    if (!doc) return;

    std::string compact = formatJsonValue(*doc, 0, false);
    CHECK(compact == "{\"z\":18446744073709551615,\"a\":{\"d\":1.0,\"c\":1.5,\"e\":1e20,\"empty\":{},\"arr\":[]},\"m\":\"hi\\n\\\"you\\\"\"}");

    std::string compactSorted = formatJsonValue(*doc, 0, true);
    CHECK(compactSorted == "{\"a\":{\"arr\":[],\"c\":1.5,\"d\":1.0,\"e\":1e20,\"empty\":{}},\"m\":\"hi\\n\\\"you\\\"\",\"z\":18446744073709551615}");

    auto simple = parseJsonDetailed("{\"b\":2,\"a\":[1,true,null,{}]}");
    CHECK(simple.has_value());
    if (simple) {
        std::string pretty2 = formatJsonValue(*simple, 2, true);
        std::string expected =
            "{\n"
            "  \"a\": [\n"
            "    1,\n"
            "    true,\n"
            "    null,\n"
            "    {}\n"
            "  ],\n"
            "  \"b\": 2\n"
            "}";
        CHECK(pretty2 == expected);
    }

    // Programmatic JsonValue without numRaw falls back cleanly
    JsonValue prog;
    prog.kind = JsonValue::Kind::number;
    prog.numVal = 42.0;
    prog.intVal = 42;
    CHECK(formatJsonValue(prog, 0, false) == "42");
    prog.intVal.reset();
    prog.numVal = 3.25;
    CHECK(formatJsonValue(prog, 0, false) == "3.25");
}

void jsonQueryPathsWildcardsSlicesAndFilters()
{
    const std::string sample = R"({
        "name": "forge",
        "a.b": { "with space": 99, "": "emptyKey" },
        "nums": [10, 20, 30, 40, 50],
        "meta": { "ver": 2, "active": true },
        "procs": [
            {"pid": 100, "name": "Node.exe", "mem": 80, "elevated": false, "tag": "web", "info": {"ok": true}},
            {"pid": 200, "name": "worker.exe", "mem": 200, "elevated": true, "tag": null, "info": {"ok": false}},
            {"pid": 300, "name": "node-helper", "mem": 40, "elevated": false, "tag": "cli", "info": {"ok": true}}
        ],
        "dup": {"x": 1, "x": 2}
    })";
    auto doc = parseJsonDetailed(sample);
    CHECK(doc.has_value());
    if (!doc) return;

    // Root and concrete fields / bracket keys / duplicate last-write semantics
    {
        auto r = jsonQuery(*doc, ".");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0] == &(*doc));
    }
    {
        auto r = jsonQuery(*doc, ".name");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0]->strOr() == "forge");
    }
    {
        auto r = jsonQuery(*doc, ".[\"a.b\"][\"with space\"]");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0]->intOr() == 99);
    }
    {
        auto r = jsonQuery(*doc, "[\"a.b\"][\"\"]");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0]->strOr() == "emptyKey");
    }
    {
        auto r = jsonQuery(*doc, ".dup.x");
        CHECK(r && !r->isMulti && r->values.size() == 1 && r->values[0]->intOr() == 2);
    }
    // Indices: positive, negative, out-of-bounds
    {
        auto r0 = jsonQuery(*doc, ".nums[0]");
        auto rm1 = jsonQuery(*doc, ".nums[-1]");
        auto rm5 = jsonQuery(*doc, ".nums[-5]");
        auto oob1 = jsonQuery(*doc, ".nums[5]");
        auto oob2 = jsonQuery(*doc, ".nums[-6]");
        CHECK(r0 && r0->values[0]->intOr() == 10);
        CHECK(rm1 && rm1->values[0]->intOr() == 50);
        CHECK(rm5 && rm5->values[0]->intOr() == 10);
        CHECK(!oob1.has_value() && !oob2.has_value());
    }
    // Wildcards: [] and .*
    {
        auto r = jsonQuery(*doc, ".procs[].pid");
        CHECK(r && r->isMulti && r->values.size() == 3);
        if (r && r->values.size() == 3) {
            CHECK(r->values[0]->intOr() == 100 && r->values[1]->intOr() == 200 && r->values[2]->intOr() == 300);
        }
        auto rm = jsonQuery(*doc, ".meta.*");
        CHECK(rm && rm->isMulti && rm->values.size() == 2);
    }
    // Slices: [start:end], [:end], [start:], negative indices, empty slice
    {
        auto s1 = jsonQuery(*doc, ".nums[1:4]");
        CHECK(s1 && s1->isMulti && s1->values.size() == 3 && s1->values[0]->intOr() == 20 && s1->values[2]->intOr() == 40);
        auto s2 = jsonQuery(*doc, ".nums[:2]");
        CHECK(s2 && s2->isMulti && s2->values.size() == 2 && s2->values[1]->intOr() == 20);
        auto s3 = jsonQuery(*doc, ".nums[-2:]");
        CHECK(s3 && s3->isMulti && s3->values.size() == 2 && s3->values[0]->intOr() == 40 && s3->values[1]->intOr() == 50);
        auto s4 = jsonQuery(*doc, ".nums[4:2]");
        CHECK(s4 && s4->isMulti && s4->values.empty());
    }
    // Filters: ==, !=, <, <=, >, >=, ~=, truthy presence, nested dotted field
    {
        auto fGt = jsonQuery(*doc, ".procs[?mem > 50].pid");
        CHECK(fGt && fGt->isMulti && fGt->values.size() == 2 && fGt->values[0]->intOr() == 100 && fGt->values[1]->intOr() == 200);

        auto fGe = jsonQuery(*doc, ".procs[?mem >= 80].pid");
        CHECK(fGe && fGe->isMulti && fGe->values.size() == 2);

        auto fLt = jsonQuery(*doc, ".procs[?mem < 80].pid");
        CHECK(fLt && fLt->isMulti && fLt->values.size() == 1 && fLt->values[0]->intOr() == 300);

        auto fLe = jsonQuery(*doc, ".procs[?mem <= 80].pid");
        CHECK(fLe && fLe->isMulti && fLe->values.size() == 2);

        auto fEqStr = jsonQuery(*doc, ".procs[?tag == \"web\"].pid");
        CHECK(fEqStr && fEqStr->isMulti && fEqStr->values.size() == 1 && fEqStr->values[0]->intOr() == 100);

        auto fEqBare = jsonQuery(*doc, ".procs[?tag == cli].pid");
        CHECK(fEqBare && fEqBare->isMulti && fEqBare->values.size() == 1 && fEqBare->values[0]->intOr() == 300);

        auto fEqNull = jsonQuery(*doc, ".procs[?tag == null].pid");
        CHECK(fEqNull && fEqNull->isMulti && fEqNull->values.size() == 1 && fEqNull->values[0]->intOr() == 200);

        auto fNeBool = jsonQuery(*doc, ".procs[?elevated != false].pid");
        CHECK(fNeBool && fNeBool->isMulti && fNeBool->values.size() == 1 && fNeBool->values[0]->intOr() == 200);

        auto fSub = jsonQuery(*doc, ".procs[?name ~= NODE].pid");
        CHECK(fSub && fSub->isMulti && fSub->values.size() == 2 && fSub->values[0]->intOr() == 100 && fSub->values[1]->intOr() == 300);

        auto fTruthy = jsonQuery(*doc, ".procs[?elevated].pid");
        CHECK(fTruthy && fTruthy->isMulti && fTruthy->values.size() == 1 && fTruthy->values[0]->intOr() == 200);

        auto fNested = jsonQuery(*doc, ".procs[?info.ok == true].pid");
        CHECK(fNested && fNested->isMulti && fNested->values.size() == 2);
    }
    // Invalid path syntax rejected
    for (std::string_view bad : { "", "..", ".a.", ".a[", ".a[abc]", ".a[-]", ".a[?]", ".a[?x ~~ y]", "foo" }) {
        auto r = jsonQuery(*doc, bad);
        CHECK(!r.has_value());
    }
}

void jsonShapeSummarizationAndCaps()
{
    auto doc = parseJsonDetailed(R"({
        "n": 1,
        "s": "hi",
        "b": true,
        "z": null,
        "emptyArr": [],
        "items": [
            {"id": 1, "exe": "a.exe", "nested": {"x": 1}},
            {"id": 2, "exe": null, "nested": {"x": 2}}
        ]
    })");
    CHECK(doc.has_value());
    if (!doc) return;

    JsonValue sh = jsonShape(*doc, 4, 32);
    CHECK(sh.get("type") && sh.get("type")->strOr() == "object");
    CHECK(sh.get("keyCount") && sh.get("keyCount")->intOr() == 6);
    CHECK(!sh.get("omittedKeys"));
    const JsonValue* keys = sh.get("keys");
    CHECK(keys && keys->get("n")->strOr() == "number");
    CHECK(keys && keys->get("s")->strOr() == "string");
    CHECK(keys && keys->get("b")->strOr() == "bool");
    CHECK(keys && keys->get("z")->strOr() == "null");
    CHECK(keys && keys->get("emptyArr")->get("length")->intOr() == 0);
    const JsonValue* items = keys ? keys->get("items") : nullptr;
    CHECK(items && items->get("type")->strOr() == "array" && items->get("length")->intOr() == 2);
    const JsonValue* elem = items ? items->get("element") : nullptr;
    CHECK(elem && elem->get("type")->strOr() == "object");
    CHECK(elem && elem->get("keys")->get("id")->strOr() == "number");
    CHECK(elem && elem->get("keys")->get("exe")->strOr() == "string|null");

    // --max-keys cap adds omittedKeys
    JsonValue cappedKeys = jsonShape(*doc, 4, 2);
    CHECK(cappedKeys.get("keyCount") && cappedKeys.get("keyCount")->intOr() == 6);
    CHECK(cappedKeys.get("keys") && cappedKeys.get("keys")->objKeys.size() == 2);
    CHECK(cappedKeys.get("omittedKeys") && cappedKeys.get("omittedKeys")->intOr() == 4);

    // --depth cap omits keys beyond depth
    JsonValue shallow = jsonShape(*doc, 1, 32);
    const JsonValue* shallowItems = shallow.get("keys") ? shallow.get("keys")->get("items") : nullptr;
    CHECK(shallowItems && shallowItems->get("type") && shallowItems->get("type")->strOr() == "array" &&
          shallowItems->get("length") && shallowItems->get("length")->intOr() == 2 && !shallowItems->get("element"));
    JsonValue depth0 = jsonShape(*doc, 0, 32);
    CHECK(depth0.get("type") && depth0.get("type")->strOr() == "object" && depth0.get("keyCount") &&
          depth0.get("keyCount")->intOr() == 6 && !depth0.get("keys"));
}

void jsonDiffSemanticAndLimit()
{
    // Key order, whitespace, and numeric representation equivalence
    auto a = parseJsonDetailed("{\"b\": 1.0, \"a\": [1, 2], \"dup\": 1, \"dup\": 2}");
    auto b = parseJsonDetailed("{\n  \"dup\": 2,\n  \"a\": [1e0, 2],\n  \"b\": 1\n}");
    CHECK(a && b);
    if (a && b) {
        JsonDiffResult d = jsonDiff(*a, *b);
        CHECK(d.equal && d.totalChanges == 0 && !d.truncated && d.changes.empty());
    }

    // Precision boundary: distinct 64-bit integers (both signed and unsigned) that round to the
    // same double MUST differ!
    auto bigA = parseJsonDetailed("{\"id\": 9007199254740992, \"u\": 18446744073709551614}");
    auto bigB = parseJsonDetailed("{\"id\": 9007199254740993, \"u\": 18446744073709551615}");
    CHECK(bigA && bigB);
    if (bigA && bigB) {
        JsonDiffResult d = jsonDiff(*bigA, *bigB);
        CHECK(!d.equal && d.totalChanges == 2 && d.changes[0].op == "replace" && d.changes[0].path == ".id" &&
              d.changes[1].op == "replace" && d.changes[1].path == ".u");
    }

    // Add, remove, replace across objects, canonical bracket keys, and arrays + --limit
    auto x = parseJsonDetailed("{\"keep\":1,\"gone\":2,\"a.b\":{\"x\":10},\"arr\":[1,2,3]}");
    auto y = parseJsonDetailed("{\"keep\":1,\"added\":9,\"a.b\":{\"x\":20},\"arr\":[1,20]}");
    CHECK(x && y);
    if (x && y) {
        JsonDiffResult full = jsonDiff(*x, *y);
        CHECK(!full.equal && full.totalChanges == 5 && !full.truncated && full.changes.size() == 5);

        bool sawBracket = false, sawArrReplace = false, sawArrRemove = false, sawAdd = false, sawRemove = false;
        for (const auto& c : full.changes) {
            if (c.path == ".[\"a.b\"].x" && c.op == "replace" && c.oldVal && c.oldVal->intOr() == 10 && c.newVal && c.newVal->intOr() == 20)
                sawBracket = true;
            if (c.path == ".arr[1]" && c.op == "replace") sawArrReplace = true;
            if (c.path == ".arr[2]" && c.op == "remove" && c.oldVal && c.oldVal->intOr() == 3 && !c.newVal) sawArrRemove = true;
            if (c.path == ".added" && c.op == "add" && !c.oldVal && c.newVal && c.newVal->intOr() == 9) sawAdd = true;
            if (c.path == ".gone" && c.op == "remove" && c.oldVal && c.oldVal->intOr() == 2 && !c.newVal) sawRemove = true;
        }
        CHECK(sawBracket && sawArrReplace && sawArrRemove && sawAdd && sawRemove);

        JsonDiffResult limited = jsonDiff(*x, *y, 2);
        CHECK(!limited.equal && limited.totalChanges == 5 && limited.truncated && limited.changes.size() == 2);
    }
}

void jsonSetAndDelMutations()
{
    auto doc = parseJsonDetailed("{\"a\":1,\"arr\":[10,20],\"dup\":1,\"dup\":2,\"big\":18446744073709551615}");
    CHECK(doc.has_value());
    if (!doc) return;

    JsonValue v99;
    v99.kind = JsonValue::Kind::number;
    v99.numVal = 99;
    v99.intVal = 99;
    v99.numRaw = "99";

    // Update existing key, create new key, replace array element, negative index, append [-]
    CHECK(jsonSet(*doc, ".a", v99).has_value());
    CHECK(doc->get("a")->intOr() == 99);
    CHECK(jsonSet(*doc, ".created", v99).has_value());
    CHECK(doc->get("created")->intOr() == 99);
    CHECK(jsonSet(*doc, ".arr[-1]", v99).has_value());
    CHECK(doc->get("arr")->arrVal[1].intOr() == 99);
    CHECK(jsonSet(*doc, ".arr[-]", v99).has_value());
    CHECK(doc->get("arr")->arrVal.size() == 3 && doc->get("arr")->arrVal[2].intOr() == 99);
    // Exact numRaw preserved on untouched sibling
    CHECK(formatJsonValue(*doc).find("\"big\":18446744073709551615") != std::string::npos);

    // Duplicate key deduplication on set and del
    CHECK(jsonSet(*doc, ".dup", v99).has_value());
    {
        auto q = jsonQuery(*doc, ".dup");
        CHECK(q && q->values[0]->intOr() == 99);
    }
    CHECK(jsonDel(*doc, ".dup").has_value());
    CHECK(!jsonQuery(*doc, ".dup").has_value());

    // Delete array element with negative index
    CHECK(jsonDel(*doc, ".arr[-1]").has_value());
    CHECK(doc->get("arr")->arrVal.size() == 2);

    // Root replacement works for set, rejected for del
    CHECK(!jsonDel(*doc, ".").has_value());
    CHECK(!jsonDel(*doc, ".arr[-]").has_value());

    // Wildcards, slices, filters, non-final [-], missing parents rejected
    for (std::string_view nonConcrete : { ".arr[]", ".*", ".arr[0:1]", ".arr[?x == 1]", ".arr[-].x", ".missing.x", ".arr[99]" }) {
        CHECK(!jsonSet(*doc, nonConcrete, v99).has_value());
        CHECK(!jsonDel(*doc, nonConcrete).has_value());
    }

    CHECK(jsonSet(*doc, ".", v99).has_value());
    CHECK(doc->isNumber() && doc->intOr() == 99);
}

void jsonCliAndEndToEndTests()
{
    // Help & top-level forge --help wiring
    {
        auto r = runJson({ "--help" });
        CHECK(r.code == 0 && r.err.empty());
        CHECK(r.out.find("usage: forge json") != std::string::npos);
        CHECK(r.out.find("shape") != std::string::npos && r.out.find("diff") != std::string::npos);
        CHECK(runForge({ "--help" }).out.find("  json ") != std::string::npos);
        CHECK(runForge({ "json", "-h" }).code == 0);
    }

    // TTY guard: interactive TTY with no file fails immediately with exit 2
    {
        auto r = runJson({ "shape" }, "{\"a\":1}", true);
        CHECK(r.code == 2 && r.out.empty() && r.err.find("stdin") != std::string::npos);
        auto rc = runJson({ "check" }, "{\"a\":1}", true);
        CHECK(rc.code == 2 && rc.out.empty());
    }

    // Piped stdin (omitted file and explicit "-")
    {
        std::string payload = "{\"items\":[{\"k\":\"a\",\"v\":1},{\"k\":\"b\",\"v\":2},{\"k\":\"c\",\"v\":3}]}";
        auto r1 = runJson({ "get", ".items[].k", "--raw" }, payload, false);
        CHECK(r1.code == 0 && r1.out == "a\nb\nc\n");

        auto r2 = runJson({ "get", ".items[].k", "-", "--count" }, payload, false);
        CHECK(r2.code == 0 && r2.out == "3\n");

        auto r3 = runJson({ "get", ".items[].k", "--first", "--raw" }, payload, false);
        CHECK(r3.code == 0 && r3.out == "a\n");

        auto r4 = runJson({ "get", ".items[].k", "--limit", "2" }, payload, false);
        CHECK(r4.code == 0);
        auto d4 = parseJson(r4.out);
        CHECK(d4 && d4->get("totalMatches")->intOr() == 3 && d4->get("truncated")->boolOr() == true &&
              d4->get("matches")->arrVal.size() == 2);

        auto r4Raw = runJson({ "get", ".items[].k", "--limit", "2", "--raw" }, payload, false);
        CHECK(r4Raw.code == 0 && r4Raw.out == "a\nb\n" && r4Raw.err.find("truncated") != std::string::npos);
    }

    // Bad arguments -> exit 2
    const std::vector<std::vector<std::string_view>> badArgs = {
        {},
        { "bogus" },
        { "pretty", "--indent", "0" },
        { "pretty", "--indent", "9" },
        { "pretty", "--in-place", "-" },
        { "compact", "--in-place" },
        { "get" },
        { "get", ".a", "--count", "--first" },
        { "get", ".a", "--limit", "0" },
        { "diff", "onlyOne.json" },
        { "diff", "-", "-" },
        { "set", ".a" },
        { "set", ".a", "not_json", "-" },
        { "del" },
    };
    for (const auto& args : badArgs) {
        auto r = runJson(args, "{\"a\":1}", false);
        CHECK(r.code == 2 && r.out.empty() && r.err.starts_with("forge json:"));
    }

    // Real temp directory: check (valid + invalid), pretty/compact --in-place, diff, set
    // --in-place, del --in-place
    std::string dir = makeTempDir();
    std::string goodPath = dir + "good.json";
    std::string badPath = dir + "bad.json";
    std::string otherPath = dir + "other.json";
    writeFixture(goodPath, "{\"b\":18446744073709551615,\"a\":1.5}");
    writeFixture(badPath, "{\n  \"a\": [1, 2,\n}");
    writeFixture(otherPath, "{\"a\":1.5,\"b\":18446744073709551615}");

    {
        auto rValid = runJson({ "check", goodPath });
        CHECK(rValid.code == 0 && rValid.err.empty());
        auto doc = parseJson(rValid.out);
        CHECK(doc && doc->get("checked")->intOr() == 1 && doc->get("valid")->intOr() == 1 && doc->get("invalid")->intOr() == 0);

        auto rMix = runJson({ "check", goodPath, badPath });
        CHECK(rMix.code == 1 && rMix.err.find(":3:1:") != std::string::npos);
        auto docMix = parseJson(rMix.out);
        CHECK(docMix && docMix->get("checked")->intOr() == 2 && docMix->get("valid")->intOr() == 1 && docMix->get("invalid")->intOr() == 1);
    }
    {
        auto rEq = runJson({ "diff", goodPath, otherPath });
        CHECK(rEq.code == 0);
        auto d = parseJson(rEq.out);
        CHECK(d && d->get("equal")->boolOr() == true && d->get("totalChanges")->intOr() == 0);

        // diff with "-" stdin vs file
        auto rStdinDiff = runJson({ "diff", "-", goodPath }, "{\"a\":2,\"b\":18446744073709551615}", false);
        CHECK(rStdinDiff.code == 1);
        auto dd = parseJson(rStdinDiff.out);
        CHECK(dd && dd->get("equal")->boolOr() == false && dd->get("totalChanges")->intOr() == 1);
    }
    {
        auto rPretty = runJson({ "pretty", goodPath, "--indent", "4", "--sort-keys", "--in-place" });
        CHECK(rPretty.code == 0 && rPretty.out.empty() && rPretty.err.empty());
        auto content = readFile(goodPath);
        CHECK(content && *content == "{\n    \"a\": 1.5,\n    \"b\": 18446744073709551615\n}\n");

        auto rSet = runJson({ "set", ".note", "hello world", goodPath, "--raw", "--in-place" });
        CHECK(rSet.code == 0);
        auto rSetNeg = runJson({ "set", ".neg", "-42", goodPath, "--in-place" });
        CHECK(rSetNeg.code == 0);
        auto rGetNeg = runJson({ "get", ".neg", goodPath });
        CHECK(rGetNeg.code == 0 && rGetNeg.out == "-42\n");
        auto rDelNeg = runJson({ "del", ".neg", goodPath, "--in-place" });
        CHECK(rDelNeg.code == 0);
        auto rGet = runJson({ "get", ".note", goodPath, "--raw" });
        CHECK(rGet.code == 0 && rGet.out == "hello world\n");

        auto rDel = runJson({ "del", ".note", goodPath, "--in-place" });
        CHECK(rDel.code == 0);
        auto rMissing = runJson({ "get", ".note", goodPath });
        CHECK(rMissing.code == 2);

        auto rCompact = runJson({ "compact", goodPath, "--in-place" });
        CHECK(rCompact.code == 0);
        auto compacted = readFile(goodPath);
        CHECK(compacted && *compacted == "{\"a\":1.5,\"b\":18446744073709551615}\n");
    }

    // Real subprocess end-to-end test: actual `forge` binary reading piped stdin (including Ctrl-Z
    // 0x1A test on Windows)
    {
        std::string program = testExecutablePath();
        program.erase(program.find_last_of("/\\") + 1);
#ifdef _WIN32
        program += "forge.exe";
#else
        program += "forge";
#endif
        std::string liveInput = "{\"host\":\"ok\",\"items\":[{\"v\":10},{\"v\":50}],\"big\":18446744073709551615}\n";
        auto child = runProcess(program, std::vector<std::string>{ "json", "get", ".items[?v > 20].v", "--first" }, liveInput);
        CHECK(child.has_value());
        if (child) {
            CHECK(child->exitCode == 0 && child->err.empty() && child->out == "50\n");
        }
        auto childShape = runProcess(program, std::vector<std::string>{ "json", "shape" }, liveInput);
        CHECK(childShape.has_value() && childShape->exitCode == 0);
        if (childShape) {
            auto sdoc = parseJson(childShape->out);
            CHECK(sdoc && sdoc->get("keyCount") && sdoc->get("keyCount")->intOr() == 3);
        }
#ifdef _WIN32
        // Live Windows output from `forge hardware` piped into `forge json`
        auto hw = runProcess(program, std::vector<std::string>{ "hardware", "storage" }, "");
        CHECK(hw.has_value() && hw->exitCode == 0);
        if (hw && hw->exitCode == 0) {
            auto piped = runProcess(program, std::vector<std::string>{ "json", "get", ".storage.status", "--raw" }, hw->out);
            CHECK(piped.has_value() && piped->exitCode == 0 && !piped->out.empty());
        }
#endif
    }

    removeAll(dir);
}
} // namespace

int runJsonTests()
{
    int before = checks, failedBefore = failures;
    jsonParserDetailedDiagnosticsAndNumRaw();
    jsonFormatCompactPrettyAndSortKeys();
    jsonQueryPathsWildcardsSlicesAndFilters();
    jsonShapeSummarizationAndCaps();
    jsonDiffSemanticAndLimit();
    jsonSetAndDelMutations();
    jsonCliAndEndToEndTests();
    std::fprintf(stderr, "json: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}

namespace {

struct PlanRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

PlanRunCapture runPlan(std::span<const std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    PlanRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    cap.code = runPlanWithIo(args, out, err, io);
    return cap;
}

PlanRunCapture runPlan(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    return runPlan(std::span<const std::string_view>(args.begin(), args.size()), std::move(stdinText), stdinTty);
}

struct PlanRng {
    std::uint64_t s;
    explicit PlanRng(std::uint64_t seed) : s(seed) {}
    std::uint64_t next()
    {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    int range(int lo, int hi) { return lo + static_cast<int>(next() % static_cast<std::uint64_t>(hi - lo + 1)); }
};

void planStrictSchemaAndArithmetic()
{
    // Help, missing/unknown subcommand, TTY stdin guard, malformed JSON, missing file
    CHECK(runPlan({ "--help" }).code == 0 && runPlan({ "-h" }).code == 0);
    CHECK(runPlan({ "check", "--help" }).code == 0 && runPlan({ "waves", "--help" }).code == 0);
    CHECK(runPlan({ "critical", "--help" }).code == 0 && runPlan({ "cut", "--help" }).code == 0);
    CHECK(runPlan({ "schedule", "--help" }).code == 0 && runPlan({ "optimize", "--help" }).code == 0);
    CHECK(runPlan({}).code == 2);
    CHECK(runPlan({ "bogus" }).code == 2);
    auto ttyRes = runPlan({ "check" }, "", true);
    CHECK(ttyRes.code == 2 && ttyRes.out.empty() && ttyRes.err.find("terminal") != std::string::npos);
    CHECK(runPlan({ "check" }, "{not json").code == 2);
    CHECK(runPlan({ "check", "nonexistent_plan_file_12345.json" }).code == 1);

    // Empty tasks: [] is valid across all 6 subcommands
    const std::string emptyPlan = R"({"tasks":[]})";
    {
        auto r = runPlan({ "check" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("valid")->boolOr() && j->get("taskCount")->intOr(-1) == 0);
    }
    {
        auto r = runPlan({ "waves" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("waves")->arrVal.empty() && j->get("ready")->arrVal.empty());
    }
    {
        auto r = runPlan({ "critical" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("makespan")->intOr(-1) == 0 &&
              j->get("structuralChokePoints")->arrVal.empty() && j->get("criticalChokePoints")->arrVal.empty());
    }
    {
        auto r = runPlan({ "cut" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "disconnected" && j->get("cutWeight")->intOr(-1) == 0);
    }
    {
        auto r = runPlan({ "schedule" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("makespan")->intOr(-1) == 0 &&
              j->get("entries")->arrVal.empty());
    }
    {
        auto r = runPlan({ "optimize", "--deadline", "0" }, emptyPlan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("makespan")->intOr(-1) == 0);
    }

    // Strict integer & duplicate/unknown key & resource schema rejections (all exit 2)
    const char* badSchemas[] = {
        R"({"tasks":[{"id":"a","duration":1.5}]})",
        R"({"tasks":[{"id":"a","duration":1.0}]})",
        R"({"tasks":[{"id":"a","duration":1e2}]})",
        R"({"tasks":[{"id":"a","duration":-1}]})",
        R"({"tasks":[{"id":"a","cost":-5}]})",
        R"({"workers":0,"tasks":[]})",
        R"({"workers":1.5,"tasks":[]})",
        R"({"capacities":{"gpu":0},"tasks":[]})",
        R"({"tasks":[],"tasks":[]})",
        R"({"tasks":[{"id":"a","duration":1,"duration":2}]})",
        R"({"capacities":{"gpu":1,"gpu":2},"tasks":[]})",
        R"({"unknownTop":1,"tasks":[]})",
        R"({"tasks":[{"id":"a","unknownField":1}]})",
        R"({"meta":123,"tasks":[]})",
        R"({"tasks":[{"id":"a","meta":"notobj"}]})",
        R"({"tasks":[{"id":""}]})",
        R"({"tasks":[{"id":"a","modes":[]}]})",
        R"({"tasks":[{"id":"a","duration":1,"modes":[{"name":"m","duration":1,"cost":0}]}]})",
        R"({"tasks":[{"id":"a","cost":1,"modes":[{"name":"m","duration":1,"cost":0}]}]})",
        R"({"tasks":[{"id":"a","locks":["x"],"modes":[{"name":"m","duration":1,"cost":0}]}]})",
        R"({"tasks":[{"id":"a","modes":[{"name":"m","duration":1,"cost":0},{"name":"m","duration":2,"cost":0}]}]})",
        R"({"capacities":{"gpu":2},"tasks":[{"id":"a","locks":["gpu"]}]})",
        R"({"capacities":{"gpu":1},"tasks":[{"id":"a","locks":["gpu"],"uses":{"gpu":1}}]})",
        R"({"capacities":{"gpu":1},"tasks":[{"id":"a","uses":{"cpu":1}}]})",
        R"({"capacities":{"gpu":1},"tasks":[{"id":"a","uses":{"gpu":2}}]})",
        R"({"tasks":[{"id":"m","duration":0,"locks":["x"]}]})",
        R"({"capacities":{"gpu":1},"tasks":[{"id":"m","duration":0,"uses":{"gpu":1}}]})",
    };
    for (const char* bad : badSchemas) {
        auto r = runPlan({ "check" }, bad);
        CHECK(r.code == 2 && r.out.empty() && !r.err.empty());
    }

    // Valid meta preserved verbatim on --reduce and --emit-plan; lock with capacity 1 allowed
    {
        const std::string withMeta =
            R"({"meta":{"ver":1.5,"owner":"team"},"capacities":{"db":1},"tasks":[{"id":"a","duration":2,"locks":["db"],"meta":{"tag":"x"}},{"id":"b","after":["a"],"modes":[{"name":"n","duration":3,"cost":10},{"name":"f","duration":1,"cost":20}]},{"id":"c","after":["a","b"],"duration":1}]})";
        auto red = runPlan({ "check", "--reduce" }, withMeta);
        CHECK(red.code == 0 && red.err.empty());
        auto rj = parseJson(red.out);
        CHECK(rj && rj->get("meta") && rj->get("meta")->get("ver")->numRaw == "1.5");
        CHECK(rj && rj->get("tasks")->arrVal[2].get("after")->arrVal.size() == 1);

        auto opt = runPlan({ "optimize", "--deadline", "5", "--emit-plan" }, withMeta);
        CHECK(opt.code == 0 && opt.err.empty());
        auto oj = parseJson(opt.out);
        CHECK(oj && oj->get("meta") && oj->get("meta")->get("ver")->numRaw == "1.5");
        CHECK(oj && oj->get("tasks")->arrVal[1].get("modes") == nullptr &&
              oj->get("tasks")->arrVal[1].get("duration")->intOr() == 1);
    }

    // INT64_MAX overflow guards (exit 1, distinct from schema exit 2 and infeasibility)
    {
        const std::string ovfPlan =
            R"({"tasks":[{"id":"a","duration":9223372036854775807},{"id":"b","after":["a"],"duration":1}]})";
        auto rCrit = runPlan({ "critical" }, ovfPlan);
        CHECK(rCrit.code == 1 && rCrit.err.find("overflow") != std::string::npos);
        auto rSched = runPlan({ "schedule" }, ovfPlan);
        CHECK(rSched.code == 1 && rSched.err.find("overflow") != std::string::npos);
    }
    {
        const std::string ovfSlip = R"({"tasks":[{"id":"a","duration":9223372036854775807}]})";
        auto r = runPlan({ "critical", "--slip", "a:+1" }, ovfSlip);
        CHECK(r.code == 1 && r.err.find("overflow") != std::string::npos);
    }
    {
        const std::string ovfOpt =
            R"({"tasks":[{"id":"a","duration":1,"cost":9223372036854775807},{"id":"b","duration":1,"cost":1}]})";
        auto r = runPlan({ "optimize", "--deadline", "5" }, ovfOpt);
        CHECK(r.code == 1 && r.err.find("overflow") != std::string::npos);
    }
}

void planCheckWavesAndCriticalOracles()
{
    // 1. Self-loop, duplicate IDs, unknown dependency, duplicate after
    {
        auto r = runPlan({ "check" }, R"({"tasks":[{"id":"a","after":["a"]}]})");
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("valid")->boolOr() && j->get("sccs")->arrVal.size() == 1);
        if (j && j->get("sccs")->arrVal.size() == 1) {
            const auto& cyc = j->get("sccs")->arrVal[0].get("cycle")->arrVal;
            CHECK(cyc.size() == 2 && cyc[0].strOr() == "a" && cyc[1].strOr() == "a");
        }
        CHECK(runPlan({ "check", "--reduce" }, R"({"tasks":[{"id":"a","after":["a"]}]})").code == 1);
    }
    {
        auto r = runPlan({ "check" }, R"({"tasks":[{"id":"a"},{"id":"a"}]})");
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("valid")->boolOr() && j->get("duplicateIds")->arrVal.size() == 1);
    }
    {
        auto r = runPlan({ "check" }, R"({"tasks":[{"id":"a","after":["missing"]}]})");
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("valid")->boolOr() && j->get("unknownDependencies")->arrVal.size() == 1);
    }
    {
        // Multi-SCC with shortest cycle witness (2-cycle inside a 4-node SCC + separate 3-cycle)
        const std::string multiCycle = R"({"tasks":[
            {"id":"a","after":["d","b"]},
            {"id":"b","after":["a"]},
            {"id":"c","after":["b"]},
            {"id":"d","after":["c"]},
            {"id":"x","after":["z"]},
            {"id":"y","after":["x"]},
            {"id":"z","after":["y"]}
        ]})";
        auto r = runPlan({ "check" }, multiCycle);
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && j->get("sccs")->arrVal.size() == 2);
        if (j && j->get("sccs")->arrVal.size() == 2) {
            const auto& s0 = j->get("sccs")->arrVal[0];
            const auto& c0 = s0.get("cycle")->arrVal;
            // Shortest cycle in {a,b,c,d} is a->b->a (length 2, 3 vertices including close)
            CHECK(s0.get("shortestInScc")->boolOr() && c0.size() == 3 && c0[0].strOr() == "a" &&
                  c0[1].strOr() == "b" && c0[2].strOr() == "a");
            const auto& c1 = j->get("sccs")->arrVal[1].get("cycle")->arrVal;
            CHECK(c1.size() == 4 && c1[0].strOr() == "x" && c1[3].strOr() == "x");
        }
    }

    // 2. Transitive reduction vs brute-force reachability oracle on 40 random DAGs
    PlanRng rng(0x501A2026ULL);
    int trMismatches = 0;
    for (int trial = 0; trial < 40; ++trial) {
        int n = rng.range(4, 12);
        std::vector<std::vector<bool>> adj(n, std::vector<bool>(n, false));
        for (int u = 0; u < n; ++u)
            for (int v = u + 1; v < n; ++v)
                if (rng.range(0, 99) < 40)
                    adj[u][v] = true;

        // Brute-force transitive closure
        auto reach = adj;
        for (int k = 0; k < n; ++k)
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j)
                    if (reach[i][k] && reach[k][j])
                        reach[i][j] = true;

        int expectedRedundant = 0;
        for (int u = 0; u < n; ++u) {
            for (int v = u + 1; v < n; ++v) {
                if (!adj[u][v])
                    continue;
                bool viaMid = false;
                for (int k = u + 1; k < v; ++k)
                    if (reach[u][k] && reach[k][v])
                        viaMid = true;
                if (viaMid)
                    ++expectedRedundant;
            }
        }

        std::string json = "{\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"after\":[";
            bool first = true;
            for (int u = 0; u < v; ++u) {
                if (adj[u][v]) {
                    if (!first)
                        json += ",";
                    first = false;
                    json += "\"t" + std::to_string(u) + "\"";
                }
            }
            json += "]}";
        }
        json += "]}";

        auto r = runPlan({ "check" }, json);
        auto j = parseJson(r.out);
        if (r.code != 0 || !j || static_cast<int>(j->get("redundantEdges")->arrVal.size()) != expectedRedundant) {
            ++trMismatches;
            continue;
        }
        auto red = runPlan({ "check", "--reduce" }, json);
        auto recheck = runPlan({ "check" }, red.out);
        auto rj = parseJson(recheck.out);
        if (red.code != 0 || recheck.code != 0 || !rj || !rj->get("redundantEdges")->arrVal.empty())
            ++trMismatches;
    }
    CHECK(trMismatches == 0);

    // 3. waves: --done closure rejection, --reach, --group report-only, --text, --mermaid
    {
        const std::string p = R"({"tasks":[
            {"id":"a","group":"g1"},
            {"id":"b","after":["a"],"group":"g1"},
            {"id":"c","after":["b"],"group":"g2"},
            {"id":"d","after":["a"],"group":"g2"}
        ]})";
        // Non-closed --done B without A must exit 2 citing A
        auto badDone = runPlan({ "waves", "--done", "b" }, p);
        CHECK(badDone.code == 2 && badDone.err.find("'a'") != std::string::npos);

        // Closed --done a --done b leaves c (wave 0) and d (wave 0)
        auto goodDone = runPlan({ "waves", "--done", "a", "--done", "b" }, p);
        auto gj = parseJson(goodDone.out);
        CHECK(goodDone.code == 0 && gj && gj->get("ready")->arrVal.size() == 2 &&
              gj->get("ready")->arrVal[0].strOr() == "c" && gj->get("ready")->arrVal[1].strOr() == "d");

        // --reach d drops b and c, keeping only {a, d}
        auto reach = runPlan({ "waves", "--reach", "d" }, p);
        auto rj = parseJson(reach.out);
        CHECK(reach.code == 0 && rj && rj->get("taskCount")->intOr() == 2);

        // --group g2 preserves full-graph wave numbers (d=1, c=2) and reports externalIncoming
        auto grp = runPlan({ "waves", "--group", "g2" }, p);
        auto grpJ = parseJson(grp.out);
        CHECK(grp.code == 0 && grpJ && grpJ->get("taskWaves")->get("d")->intOr(-1) == 1 &&
              grpJ->get("taskWaves")->get("c")->intOr(-1) == 2 &&
              grpJ->get("externalIncoming")->arrVal.size() == 2);

        CHECK(runPlan({ "waves", "--text" }, p).code == 0);
        CHECK(runPlan({ "waves", "--mermaid" }, p).out.find("graph LR") != std::string::npos);
    }

    // 4. CPM & Dominator Choke Points vs brute-force oracle on 35 random DAGs (including zero-duration milestones)
    int cpmDomMismatches = 0;
    for (int trial = 0; trial < 35; ++trial) {
        int n = rng.range(3, 10);
        std::vector<int> dur(n);
        for (int i = 0; i < n; ++i)
            dur[i] = (rng.range(0, 9) == 0) ? 0 : rng.range(1, 7);
        std::vector<std::vector<int>> succ(n), pred(n);
        for (int u = 0; u < n; ++u)
            for (int v = u + 1; v < n; ++v)
                if (rng.range(0, 99) < 35) {
                    succ[u].push_back(v);
                    pred[v].push_back(u);
                }

        // Brute-force longest path & source-to-sink reachability
        std::vector<int> sources, sinks;
        for (int v = 0; v < n; ++v) {
            if (pred[v].empty())
                sources.push_back(v);
            if (succ[v].empty())
                sinks.push_back(v);
        }

        // Brute-force all source-to-sink paths
        std::vector<std::pair<int, std::vector<int>>> allPaths;
        std::vector<int> curPath;
        std::function<void(int, int)> enumPaths = [&](int u, int len) {
            curPath.push_back(u);
            if (succ[u].empty()) {
                allPaths.push_back({ len + dur[u], curPath });
            } else {
                for (int w : succ[u])
                    enumPaths(w, len + dur[u]);
            }
            curPath.pop_back();
        };
        for (int s : sources)
            enumPaths(s, 0);

        int bfMakespan = 0;
        for (const auto& [len, p] : allPaths)
            bfMakespan = std::max(bfMakespan, len);

        int bfCritCount = 0;
        std::vector<int> bfStructHit(n, 0), bfCritHit(n, 0);
        for (const auto& [len, p] : allPaths) {
            for (int v : p)
                ++bfStructHit[v];
            if (len == bfMakespan) {
                ++bfCritCount;
                for (int v : p)
                    ++bfCritHit[v];
            }
        }
        std::set<std::string> expStructChokes, expCritChokes;
        for (int v = 0; v < n; ++v) {
            if (bfStructHit[v] == static_cast<int>(allPaths.size()))
                expStructChokes.insert("t" + std::to_string(v));
            if (bfCritHit[v] == bfCritCount)
                expCritChokes.insert("t" + std::to_string(v));
        }

        std::string json = "{\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"duration\":" + std::to_string(dur[v]) + ",\"after\":[";
            for (std::size_t k = 0; k < pred[v].size(); ++k) {
                if (k)
                    json += ",";
                json += "\"t" + std::to_string(pred[v][k]) + "\"";
            }
            json += "]}";
        }
        json += "]}";

        auto r = runPlan({ "critical" }, json);
        auto j = parseJson(r.out);
        if (r.code != 0 || !j) {
            ++cpmDomMismatches;
            continue;
        }
        if (j->get("makespan")->intOr(-1) != bfMakespan || j->get("criticalPathCount")->intOr(-1) != bfCritCount) {
            ++cpmDomMismatches;
            continue;
        }
        std::set<std::string> gotStruct, gotCrit;
        for (const auto& x : j->get("structuralChokePoints")->arrVal)
            gotStruct.insert(x.strVal);
        for (const auto& x : j->get("criticalChokePoints")->arrVal)
            gotCrit.insert(x.strVal);
        if (gotStruct != expStructChokes || gotCrit != expCritChokes)
            ++cpmDomMismatches;
    }
    CHECK(cpmDomMismatches == 0);

    // 5. Disconnected components have no structural choke points; diamond chain saturates criticalPathCount
    {
        const std::string disc = R"({"tasks":[{"id":"a","duration":3},{"id":"b","duration":2}]})";
        auto r = runPlan({ "critical" }, disc);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("structuralChokePoints")->arrVal.empty() &&
              j->get("criticalChokePoints")->arrVal.size() == 1 &&
              j->get("criticalChokePoints")->arrVal[0].strOr() == "a");
    }
    {
        // 65 consecutive diamonds => 2^65 critical paths -> saturates int64_t
        std::string json = "{\"tasks\":[{\"id\":\"d0\",\"duration\":0}";
        for (int k = 0; k < 65; ++k) {
            std::string prev = "d" + std::to_string(k);
            std::string a = "a" + std::to_string(k);
            std::string b = "b" + std::to_string(k);
            std::string nxt = "d" + std::to_string(k + 1);
            json += ",{\"id\":\"" + a + "\",\"after\":[\"" + prev + "\"],\"duration\":1}";
            json += ",{\"id\":\"" + b + "\",\"after\":[\"" + prev + "\"],\"duration\":1}";
            json += ",{\"id\":\"" + nxt + "\",\"after\":[\"" + a + "\",\"" + b + "\"],\"duration\":0}";
        }
        json += "]}";
        auto r = runPlan({ "critical", "--limit", "5" }, json);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("criticalPathsSaturated")->boolOr() && j->get("truncated")->boolOr() &&
              j->get("criticalPaths")->arrVal.size() == 5 && j->get("makespan")->intOr() == 65);
    }

    // 6. --slip sensitivity, blast radius, and --group report-only preservation
    {
        const std::string p = R"({"tasks":[
            {"id":"a:1","duration":2,"cost":10,"group":"be"},
            {"id":"b","after":["a:1"],"duration":5,"cost":20,"group":"be"},
            {"id":"c","after":["a:1"],"duration":3,"cost":15,"group":"fe"},
            {"id":"d","after":["b","c"],"duration":1,"cost":5,"group":"qa"}
        ]})";
        auto r = runPlan({ "critical", "--slip", "c:+4", "--group", "fe" }, p);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("makespan")->intOr() == 8); // full-graph makespan preserved under --group!
        CHECK(j && j->get("tasks")->arrVal.size() == 1 && j->get("tasks")->arrVal[0].get("id")->strOr() == "c" &&
              j->get("tasks")->arrVal[0].get("blastRadius")->intOr(-1) == 1);
        CHECK(j && j->get("slip") && j->get("slip")->get("oldMakespan")->intOr() == 8 &&
              j->get("slip")->get("newMakespan")->intOr() == 10 &&
              j->get("slip")->get("makespanDelta")->intOr() == 2 &&
              j->get("slip")->get("newlyCritical")->arrVal.size() == 1 &&
              j->get("slip")->get("newlyCritical")->arrVal[0].strOr() == "c");
        CHECK(runPlan({ "critical", "--text" }, p).code == 0);
        CHECK(runPlan({ "critical", "--mermaid" }, p).out.find("classDef critical") != std::string::npos);
    }
}

void planCutOracleAndEdgeCases()
{
    // 1. Edge cases: disconnected, zero-weight cut vs disconnected, overlapping from/to, direct edge, INT64_MAX
    {
        const std::string disc = R"({"tasks":[{"id":"a"},{"id":"b"}]})";
        auto r = runPlan({ "cut", "--from", "a", "--to", "b" }, disc);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "disconnected" && j->get("cutWeight")->intOr(-1) == 0);
    }
    {
        // Zero-duration intermediate task => status "cut" with cutWeight 0 (distinct from
        // "disconnected")
        const std::string zeroMid =
            R"({"tasks":[{"id":"a","duration":5},{"id":"m","after":["a"],"duration":0},{"id":"b","after":["m"],"duration":5}]})";
        auto r = runPlan({ "cut", "--vertex", "--weight", "duration", "--from", "a", "--to", "b" }, zeroMid);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "cut" && j->get("cutWeight")->intOr(-1) == 0 &&
              j->get("cutVertices")->arrVal.size() == 1 && j->get("cutVertices")->arrVal[0].strOr() == "m");
    }
    {
        // Overlapping from & to
        const std::string overlap = R"({"tasks":[{"id":"a","duration":3},{"id":"b","after":["a"],"duration":4}]})";
        auto protV = runPlan({ "cut", "--vertex", "--from", "a", "--to", "a" }, overlap);
        auto pj = parseJson(protV.out);
        CHECK(protV.code == 1 && pj && pj->get("status")->strOr() == "unseparable");

        auto edgeOverlap = runPlan({ "cut", "--edge", "--from", "a", "--to", "a" }, overlap);
        auto ej = parseJson(edgeOverlap.out);
        CHECK(edgeOverlap.code == 1 && ej && ej->get("status")->strOr() == "unseparable");

        auto incV = runPlan({ "cut", "--vertex", "--weight", "duration", "--include-endpoints", "--from", "a", "--to", "a" },
                            overlap);
        auto ij = parseJson(incV.out);
        CHECK(incV.code == 0 && ij && ij->get("status")->strOr() == "cut" && ij->get("cutWeight")->intOr() == 3 &&
              ij->get("cutVertices")->arrVal.size() == 1 && ij->get("cutVertices")->arrVal[0].strOr() == "a");

        // Direct from->to edge: unseparable under protected vertex cut, cuttable under --edge
        auto directProt = runPlan({ "cut", "--vertex", "--from", "a", "--to", "b" }, overlap);
        CHECK(directProt.code == 1 && parseJson(directProt.out)->get("status")->strOr() == "unseparable");
        auto directEdge = runPlan({ "cut", "--edge", "--from", "a", "--to", "b" }, overlap);
        auto dej = parseJson(directEdge.out);
        CHECK(directEdge.code == 0 && dej && dej->get("status")->strOr() == "cut" && dej->get("cutWeight")->intOr() == 1);

        // --edge with --weight duration rejected (exit 2)
        CHECK(runPlan({ "cut", "--edge", "--weight", "duration" }, overlap).code == 2);
    }
    {
        // Exact INT64_MAX single-vertex cut succeeds without sentinel confusion; 2 * INT64_MAX
        // overflows cleanly
        const std::string hugeSingle =
            R"({"tasks":[{"id":"s","duration":1},{"id":"m","after":["s"],"duration":9223372036854775807},{"id":"t","after":["m"],"duration":1}]})";
        auto r1 = runPlan({ "cut", "--vertex", "--weight", "duration", "--from", "s", "--to", "t" }, hugeSingle);
        auto j1 = parseJson(r1.out);
        CHECK(r1.code == 0 && j1 && j1->get("status")->strOr() == "cut" &&
              j1->get("cutWeight")->intOr() == std::numeric_limits<std::int64_t>::max());

        const std::string hugeDouble = R"({"tasks":[
            {"id":"s","duration":1},
            {"id":"m1","after":["s"],"duration":9223372036854775807},
            {"id":"m2","after":["s"],"duration":9223372036854775807},
            {"id":"t","after":["m1","m2"],"duration":1}
        ]})";
        auto r2 = runPlan({ "cut", "--vertex", "--weight", "duration", "--from", "s", "--to", "t" }, hugeDouble);
        CHECK(r2.code == 1 && r2.err.find("overflow") != std::string::npos);
    }

    // 2. Dinic vertex & edge cuts vs brute-force subset oracle on 40 random DAGs
    PlanRng rng(0xC0704A5EULL);
    int cutMismatches = 0;
    for (int trial = 0; trial < 40; ++trial) {
        int n = rng.range(4, 9);
        std::vector<int> cost(n);
        for (int i = 0; i < n; ++i)
            cost[i] = rng.range(0, 8);
        std::vector<std::vector<int>> adj(n);
        std::vector<std::pair<int, int>> edges;
        for (int u = 0; u < n; ++u) {
            for (int v = u + 1; v < n; ++v) {
                if (rng.range(0, 99) < 35) {
                    adj[u].push_back(v);
                    edges.emplace_back(u, v);
                }
            }
        }
        int src = 0, dst = n - 1;

        auto connectedWithRemovedVerts = [&](int mask) {
            if ((mask & (1 << src)) || (mask & (1 << dst)))
                return false;
            std::vector<bool> vis(n, false);
            std::queue<int> q;
            vis[src] = true;
            q.push(src);
            while (!q.empty()) {
                int u = q.front();
                q.pop();
                if (u == dst)
                    return true;
                for (int v : adj[u]) {
                    if (!(mask & (1 << v)) && !vis[v]) {
                        vis[v] = true;
                        q.push(v);
                    }
                }
            }
            return false;
        };

        std::string json = "{\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"cost\":" + std::to_string(cost[v]) + ",\"after\":[";
            bool first = true;
            for (auto [u, w] : edges) {
                if (w == v) {
                    if (!first)
                        json += ",";
                    first = false;
                    json += "\"t" + std::to_string(u) + "\"";
                }
            }
            json += "]}";
        }
        json += "]}";

        // Vertex cut (cost-weighted, protected endpoints)
        bool initiallyConn = connectedWithRemovedVerts(0);
        int bfMinV = std::numeric_limits<int>::max();
        if (initiallyConn) {
            int midCount = n - 2;
            for (int m = 0; m < (1 << midCount); ++m) {
                int mask = m << 1;
                if (!connectedWithRemovedVerts(mask)) {
                    int w = 0;
                    for (int i = 1; i < n - 1; ++i)
                        if (mask & (1 << i))
                            w += cost[i];
                    bfMinV = std::min(bfMinV, w);
                }
            }
        }
        auto rv = runPlan({ "cut", "--vertex", "--weight", "cost", "--from", "t0", "--to", "t" + std::to_string(n - 1) },
                          json);
        auto jv = parseJson(rv.out);
        if (!jv) {
            ++cutMismatches;
            continue;
        }
        if (!initiallyConn) {
            if (rv.code != 0 || jv->get("status")->strOr() != "disconnected")
                ++cutMismatches;
        } else if (bfMinV == std::numeric_limits<int>::max()) {
            if (rv.code != 1 || jv->get("status")->strOr() != "unseparable")
                ++cutMismatches;
        } else {
            if (rv.code != 0 || jv->get("status")->strOr() != "cut" || jv->get("cutWeight")->intOr(-1) != bfMinV)
                ++cutMismatches;
            // Verify reported cutVertices actually disconnect src->dst and sum to bfMinV
            int cutMask = 0, sumW = 0;
            for (const auto& cid : jv->get("cutVertices")->arrVal) {
                int idx = std::stoi(cid.strVal.substr(1));
                cutMask |= (1 << idx);
                sumW += cost[idx];
            }
            if (sumW != bfMinV || connectedWithRemovedVerts(cutMask))
                ++cutMismatches;
        }

        // Edge cut (unit-weighted) when edges.size() <= 14
        if (edges.size() <= 14) {
            int bfMinE = std::numeric_limits<int>::max();
            if (initiallyConn) {
                int E = static_cast<int>(edges.size());
                for (int em = 0; em < (1 << E); ++em) {
                    int pc = std::popcount(static_cast<unsigned>(em));
                    if (pc >= bfMinE)
                        continue;
                    std::vector<bool> vis(n, false);
                    std::queue<int> q;
                    vis[src] = true;
                    q.push(src);
                    while (!q.empty()) {
                        int u = q.front();
                        q.pop();
                        for (int ei = 0; ei < E; ++ei) {
                            if (edges[ei].first == u && !(em & (1 << ei)) && !vis[edges[ei].second]) {
                                vis[edges[ei].second] = true;
                                q.push(edges[ei].second);
                            }
                        }
                    }
                    if (!vis[dst])
                        bfMinE = pc;
                }
            }
            auto re = runPlan({ "cut", "--edge", "--from", "t0", "--to", "t" + std::to_string(n - 1) }, json);
            auto je = parseJson(re.out);
            if (!je) {
                ++cutMismatches;
            } else if (!initiallyConn) {
                if (re.code != 0 || je->get("status")->strOr() != "disconnected")
                    ++cutMismatches;
            } else if (re.code != 0 || je->get("status")->strOr() != "cut" || je->get("cutWeight")->intOr(-1) != bfMinE) {
                ++cutMismatches;
            } else {
                // Verify reported cutEdges themselves have size bfMinE and disconnect src -> dst
                const auto& ceArr = je->get("cutEdges")->arrVal;
                std::set<std::pair<int, int>> cutEdgeSet;
                for (const auto& ce : ceArr) {
                    int u = std::stoi(ce.get("from")->strVal.substr(1));
                    int v = std::stoi(ce.get("to")->strVal.substr(1));
                    cutEdgeSet.emplace(u, v);
                }
                std::vector<bool> vis(n, false);
                std::queue<int> q;
                vis[src] = true;
                q.push(src);
                while (!q.empty()) {
                    int u = q.front();
                    q.pop();
                    for (auto [eu, ev] : edges) {
                        if (eu == u && !cutEdgeSet.contains({ eu, ev }) && !vis[ev]) {
                            vis[ev] = true;
                            q.push(ev);
                        }
                    }
                }
                if (static_cast<int>(ceArr.size()) != bfMinE || vis[dst])
                    ++cutMismatches;
            }
        }
    }
    CHECK(cutMismatches == 0);
}

void planScheduleOracleAndScale()
{
    // 1. Unconstrained fast path uses CPM
    {
        const std::string p =
            R"({"tasks":[{"id":"a","duration":2},{"id":"b","after":["a"],"duration":3},{"id":"c","after":["a"],"duration":5}]})";
        auto r = runPlan({ "schedule" }, p);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("method")->strOr() == "cpm" && j->get("status")->strOr() == "optimal" &&
              j->get("makespan")->intOr() == 7 && j->get("objectiveScope")->strOr() == "resource-constrained");
    }

    // 2. Mandatory intentional-idle 2-worker lock fixture: A(1)->C(1)->D(3) + B(3), lock {B, C} -> opt 5 (vs non-delay 7)
    {
        const std::string idleFix = R"({"workers":2,"tasks":[
            {"id":"A","duration":1},
            {"id":"B","duration":3,"locks":["L"]},
            {"id":"C","after":["A"],"duration":1,"locks":["L"]},
            {"id":"D","after":["C"],"duration":3}
        ]})";
        auto r = runPlan({ "schedule" }, idleFix);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("makespan")->intOr(-1) == 5);
        // Even with --exact-limit 0 (pure Serial SGS), LFT finds optimal 5!
        auto rSgs = runPlan({ "schedule", "--exact-limit", "0" }, idleFix);
        auto jSgs = parseJson(rSgs.out);
        CHECK(rSgs.code == 0 && jSgs && jSgs->get("method")->strOr() == "sgs-best" &&
              jSgs->get("makespan")->intOr(-1) == 5);
        // Deadline checks: 5 -> optimal (0), 4 -> infeasible (1)
        CHECK(runPlan({ "schedule", "--deadline", "5" }, idleFix).code == 0);
        auto inf = runPlan({ "schedule", "--deadline", "4" }, idleFix);
        CHECK(inf.code == 1 && parseJson(inf.out)->get("status")->strOr() == "infeasible");
        CHECK(runPlan({ "schedule", "--text" }, idleFix).code == 0);
        CHECK(runPlan({ "schedule", "--mermaid" }, idleFix).out.find("gantt") != std::string::npos);
    }

    // 3. Independent exhaustive start-time oracle on 60 random tiny constrained DAGs
    // (workers + locks + multi-unit capacities + zero-duration milestones)
    PlanRng rng(0x5C4ED01EULL);
    int schedOracleMismatches = 0;
    for (int trial = 0; trial < 60; ++trial) {
        int n = rng.range(4, 6);
        int workers = rng.range(1, 3);
        int gpuCap = rng.range(2, 3);
        std::vector<int> dur(n), lockMask(n, 0), gpuUse(n, 0);
        for (int i = 0; i < n; ++i) {
            dur[i] = (rng.range(0, 7) == 0) ? 0 : rng.range(1, 3);
            if (dur[i] > 0) {
                if (rng.range(0, 2) == 0)
                    lockMask[i] |= 1;
                if (rng.range(0, 3) == 0)
                    lockMask[i] |= 2;
                if (rng.range(0, 2) == 0)
                    gpuUse[i] = rng.range(1, gpuCap);
            }
        }
        std::vector<std::vector<int>> preds(n);
        for (int u = 0; u < n; ++u)
            for (int v = u + 1; v < n; ++v)
                if (rng.range(0, 99) < 35)
                    preds[v].push_back(u);

        int horizon = 0;
        for (int d : dur)
            horizon += d;

        // Completely independent brute-force integer-tick start-time search over [0..horizon]
        int bfOpt = horizon;
        std::vector<int> bfStart(n, 0);
        std::vector<int> wOcc(horizon + 1, 0), l0Occ(horizon + 1, 0), l1Occ(horizon + 1, 0), gOcc(horizon + 1, 0);
        std::function<void(int, int)> brute = [&](int idx, int curMax) {
            if (curMax >= bfOpt)
                return;
            if (idx == n) {
                bfOpt = curMax;
                return;
            }
            int est = 0;
            for (int p : preds[idx])
                est = std::max(est, bfStart[p] + dur[p]);
            if (dur[idx] == 0) {
                bfStart[idx] = est;
                brute(idx + 1, std::max(curMax, est));
                return;
            }
            for (int s = est; s + dur[idx] < bfOpt; ++s) {
                bool ok = true;
                for (int t = s; t < s + dur[idx]; ++t) {
                    if (wOcc[t] + 1 > workers || ((lockMask[idx] & 1) && l0Occ[t] > 0) ||
                        ((lockMask[idx] & 2) && l1Occ[t] > 0) || gOcc[t] + gpuUse[idx] > gpuCap) {
                        ok = false;
                        break;
                    }
                }
                if (!ok)
                    continue;
                for (int t = s; t < s + dur[idx]; ++t) {
                    wOcc[t] += 1;
                    if (lockMask[idx] & 1)
                        l0Occ[t] += 1;
                    if (lockMask[idx] & 2)
                        l1Occ[t] += 1;
                    gOcc[t] += gpuUse[idx];
                }
                bfStart[idx] = s;
                brute(idx + 1, std::max(curMax, s + dur[idx]));
                for (int t = s; t < s + dur[idx]; ++t) {
                    wOcc[t] -= 1;
                    if (lockMask[idx] & 1)
                        l0Occ[t] -= 1;
                    if (lockMask[idx] & 2)
                        l1Occ[t] -= 1;
                    gOcc[t] -= gpuUse[idx];
                }
            }
        };
        brute(0, 0);

        // Serialize to JSON and run forge plan schedule
        std::string json = "{\"workers\":" + std::to_string(workers) + ",\"capacities\":{\"gpu\":" +
                           std::to_string(gpuCap) + "},\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"duration\":" + std::to_string(dur[v]) + ",\"after\":[";
            for (std::size_t k = 0; k < preds[v].size(); ++k) {
                if (k)
                    json += ",";
                json += "\"t" + std::to_string(preds[v][k]) + "\"";
            }
            json += "]";
            if (lockMask[v]) {
                json += ",\"locks\":[";
                bool f = true;
                if (lockMask[v] & 1) {
                    json += "\"L0\"";
                    f = false;
                }
                if (lockMask[v] & 2) {
                    if (!f)
                        json += ",";
                    json += "\"L1\"";
                }
                json += "]";
            }
            if (gpuUse[v] > 0)
                json += ",\"uses\":{\"gpu\":" + std::to_string(gpuUse[v]) + "}";
            json += "}";
        }
        json += "]}";

        auto r = runPlan({ "schedule" }, json);
        auto j = parseJson(r.out);
        if (r.code != 0 || !j || j->get("status")->strOr() != "optimal" || j->get("makespan")->intOr(-1) != bfOpt) {
            ++schedOracleMismatches;
            continue;
        }
        // Independent invariant check on returned schedule
        std::vector<int> gotS(n, -1), gotE(n, -1);
        for (const auto& e : j->get("entries")->arrVal) {
            int idx = std::stoi(e.get("id")->strVal.substr(1));
            gotS[idx] = static_cast<int>(e.get("start")->intOr(-1));
            gotE[idx] = static_cast<int>(e.get("end")->intOr(-1));
        }
        bool invOk = true;
        std::vector<int> cw(bfOpt + 1, 0), cl0(bfOpt + 1, 0), cl1(bfOpt + 1, 0), cg(bfOpt + 1, 0);
        for (int v = 0; v < n; ++v) {
            if (gotS[v] < 0 || gotE[v] != gotS[v] + dur[v] || gotE[v] > bfOpt)
                invOk = false;
            for (int p : preds[v])
                if (gotE[p] > gotS[v])
                    invOk = false;
            for (int t = gotS[v]; t < gotE[v]; ++t) {
                cw[t] += 1;
                if (lockMask[v] & 1)
                    cl0[t] += 1;
                if (lockMask[v] & 2)
                    cl1[t] += 1;
                cg[t] += gpuUse[v];
                if (cw[t] > workers || cl0[t] > 1 || cl1[t] > 1 || cg[t] > gpuCap)
                    invOk = false;
            }
        }
        if (!invOk)
            ++schedOracleMismatches;
    }
    CHECK(schedOracleMismatches == 0);

    // 4. Budget-hit status honesty & SGS-suboptimal exact-BnB improvement + large-capacity overflow guard
    {
        // Classic 2-worker bin-packing {3,3,2,2,2}: all 4 SGS rules give 7, exact-bnb proves 6.
        const std::string binPack = R"({"workers":2,"tasks":[
            {"id":"a","duration":3},
            {"id":"b","duration":3},
            {"id":"c","duration":2},
            {"id":"d","duration":2},
            {"id":"e","duration":2}
        ]})";
        auto sgsOnly = runPlan({ "schedule", "--exact-limit", "0" }, binPack);
        auto sj = parseJson(sgsOnly.out);
        CHECK(sgsOnly.code == 0 && sj && sj->get("makespan")->intOr(-1) == 7);
        auto exactBp = runPlan({ "schedule" }, binPack);
        auto ej = parseJson(exactBp.out);
        CHECK(exactBp.code == 0 && ej && ej->get("status")->strOr() == "optimal" &&
              ej->get("makespan")->intOr(-1) == 6);

        // Large capacity near INT64_MAX must not wrap signed addition and allow concurrent overload
        const std::string bigCap =
            R"({"capacities":{"mem":9223372036854775807},"tasks":[{"id":"a","duration":5,"uses":{"mem":5000000000000000000}},{"id":"b","duration":5,"uses":{"mem":5000000000000000000}}]})";
        auto rBig = runPlan({ "schedule" }, bigCap);
        auto jBig = parseJson(rBig.out);
        CHECK(rBig.code == 0 && jBig && jBig->get("status")->strOr() == "optimal" &&
              jBig->get("makespan")->intOr(-1) == 10);

        // Root energy bound ceil(9/2)=5 <= deadline 5, opt=6.
        // With --max-nodes 1 BnB cannot prove infeasibility -> "unknown" (never "infeasible");
        // with full search BnB proves "infeasible".
        const std::string threeTasks = R"({"workers":2,"tasks":[
            {"id":"a","duration":3},
            {"id":"b","duration":3},
            {"id":"c","duration":3}
        ]})";
        auto unk = runPlan({ "schedule", "--max-nodes", "1", "--deadline", "5" }, threeTasks);
        auto uj = parseJson(unk.out);
        CHECK(unk.code == 1 && uj && uj->get("status")->strOr() == "unknown");
        auto provedInf = runPlan({ "schedule", "--deadline", "5" }, threeTasks);
        auto ij = parseJson(provedInf.out);
        CHECK(provedInf.code == 1 && ij && ij->get("status")->strOr() == "infeasible");
    }

    // 5. Large-scale 5,000-task mixed DAG with huge 10^9 durations + sweep-line invariant verification
    {
        const int N = 5000;
        const std::int64_t baseDur = 1000000000LL;
        std::vector<std::int64_t> durs(N);
        std::vector<std::vector<int>> preds(N);
        std::vector<int> lockOf(N, -1);
        std::vector<int> gpuOf(N, 0);
        std::string json;
        json.reserve(450000);
        json += "{\"workers\":8,\"capacities\":{\"gpu\":4},\"tasks\":[";
        for (int i = 0; i < N; ++i) {
            if (i)
                json += ",";
            durs[i] = (i % 25 == 0) ? 0 : (baseDur + (i % 7) * 100000000LL);
            json += "{\"id\":\"n" + std::to_string(i) + "\",\"duration\":" + std::to_string(durs[i]);
            if (i >= 10) {
                int p1 = i - 10;
                preds[i].push_back(p1);
                json += ",\"after\":[\"n" + std::to_string(p1) + "\"";
                if (i % 3 == 0 && i >= 13) {
                    int p2 = i - 13;
                    preds[i].push_back(p2);
                    json += ",\"n" + std::to_string(p2) + "\"";
                }
                json += "]";
            }
            if (durs[i] > 0 && i % 50 == 1) {
                lockOf[i] = i % 4;
                json += ",\"locks\":[\"lk" + std::to_string(lockOf[i]) + "\"]";
            }
            if (durs[i] > 0 && i % 10 == 2) {
                gpuOf[i] = 2;
                json += ",\"uses\":{\"gpu\":2}";
            }
            json += "}";
        }
        json += "]}";

        auto r = runPlan({ "schedule" }, json);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("method")->strOr() == "sgs-best" &&
              j->get("entries")->arrVal.size() == static_cast<std::size_t>(N));
        if (j && j->get("entries")->arrVal.size() == static_cast<std::size_t>(N)) {
            std::vector<std::int64_t> st(N, -1), en(N, -1);
            std::map<std::int64_t, std::int64_t> wEv, gEv;
            std::map<std::int64_t, std::int64_t> lkEv[4];
            for (const auto& e : j->get("entries")->arrVal) {
                int idx = std::stoi(e.get("id")->strVal.substr(1));
                st[idx] = e.get("start")->intOr(-1);
                en[idx] = e.get("end")->intOr(-1);
                if (durs[idx] > 0) {
                    wEv[st[idx]] += 1;
                    wEv[en[idx]] -= 1;
                    if (gpuOf[idx] > 0) {
                        gEv[st[idx]] += gpuOf[idx];
                        gEv[en[idx]] -= gpuOf[idx];
                    }
                    if (lockOf[idx] >= 0) {
                        lkEv[lockOf[idx]][st[idx]] += 1;
                        lkEv[lockOf[idx]][en[idx]] -= 1;
                    }
                }
            }
            bool scaleOk = true;
            std::int64_t ms = j->get("makespan")->intOr(-1);
            for (int i = 0; i < N; ++i) {
                if (st[i] < 0 || en[i] != st[i] + durs[i] || en[i] > ms)
                    scaleOk = false;
                for (int p : preds[i])
                    if (en[p] > st[i])
                        scaleOk = false;
            }
            auto checkCap = [&](const std::map<std::int64_t, std::int64_t>& ev, std::int64_t cap) {
                std::int64_t cur = 0;
                for (auto [t, d] : ev) {
                    (void)t;
                    cur += d;
                    if (cur < 0 || cur > cap)
                        scaleOk = false;
                }
            };
            checkCap(wEv, 8);
            checkCap(gEv, 4);
            for (int k = 0; k < 4; ++k)
                checkCap(lkEv[k], 1);
            CHECK(scaleOk);
        }
    }
}

void planOptimizeOracleAndWorkflow()
{
    // 1. Biclique {A, B} -> {C, D} recognized as SP-poset (sp-dp); N-poset rejected -> dtctp-bnb
    {
        const std::string biclique = R"({"tasks":[
            {"id":"A","modes":[{"name":"s","duration":4,"cost":10},{"name":"f","duration":2,"cost":30}]},
            {"id":"B","modes":[{"name":"s","duration":5,"cost":10},{"name":"f","duration":2,"cost":25}]},
            {"id":"C","after":["A","B"],"modes":[{"name":"s","duration":4,"cost":10},{"name":"f","duration":2,"cost":20}]},
            {"id":"D","after":["A","B"],"modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]}
        ]})";
        auto r = runPlan({ "optimize", "--deadline", "5" }, biclique);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("method")->strOr() == "sp-dp" && j->get("status")->strOr() == "optimal" &&
              j->get("objectiveScope")->strOr() == "precedence-only" && j->get("makespan")->intOr() <= 5 &&
              j->get("totalCost")->intOr() == 85);

        // --max-states 1 forces SP-DP fallback to dtctp-bnb (still optimal!)
        auto rFall = runPlan({ "optimize", "--deadline", "5", "--max-states", "1" }, biclique);
        auto jf = parseJson(rFall.out);
        CHECK(rFall.code == 0 && jf && jf->get("method")->strOr() == "dtctp-bnb" &&
              jf->get("status")->strOr() == "optimal" && jf->get("totalCost")->intOr() == 85);
    }
    {
        // Forbidden N-poset: A->B, C->B, C->D
        const std::string nPoset = R"({"tasks":[
            {"id":"A","modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]},
            {"id":"B","after":["A","C"],"modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]},
            {"id":"C","modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]},
            {"id":"D","after":["C"],"modes":[{"name":"s","duration":3,"cost":10},{"name":"f","duration":1,"cost":30}]}
        ]})";
        auto r = runPlan({ "optimize", "--deadline", "4" }, nPoset);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("method")->strOr() == "dtctp-bnb" && j->get("status")->strOr() == "optimal");
    }

    // 2. Mandatory 5-task non-nested crashing fixture encoded as discrete modes!
    // A->B, A->E->D, C->D; durations (2->1, 3->2, 3->2, 2->1, 1->0); crash costs (5, 1, 1, 5, 2)
    // Initial makespan = 5. Deadline 4 -> cost 4 ({B,C,E}). Deadline 3 -> cost 12 ({A,B,C,D}, E uncrashed! NOT 14!).
    {
        const std::string nonNested = R"({"tasks":[
            {"id":"A","modes":[{"name":"n","duration":2,"cost":0},{"name":"c","duration":1,"cost":5}]},
            {"id":"B","after":["A"],"modes":[{"name":"n","duration":3,"cost":0},{"name":"c","duration":2,"cost":1}]},
            {"id":"C","modes":[{"name":"n","duration":3,"cost":0},{"name":"c","duration":2,"cost":1}]},
            {"id":"E","after":["A"],"modes":[{"name":"n","duration":1,"cost":0},{"name":"c","duration":0,"cost":2}]},
            {"id":"D","after":["E","C"],"modes":[{"name":"n","duration":2,"cost":0},{"name":"c","duration":1,"cost":5}]}
        ]})";
        auto r4 = runPlan({ "optimize", "--deadline", "4" }, nonNested);
        auto j4 = parseJson(r4.out);
        CHECK(r4.code == 0 && j4 && j4->get("status")->strOr() == "optimal" &&
              j4->get("method")->strOr() == "dtctp-bnb" && j4->get("totalCost")->intOr(-1) == 4);

        auto r3 = runPlan({ "optimize", "--deadline", "3" }, nonNested);
        auto j3 = parseJson(r3.out);
        CHECK(r3.code == 0 && j3 && j3->get("status")->strOr() == "optimal" &&
              j3->get("method")->strOr() == "dtctp-bnb" && j3->get("totalCost")->intOr(-1) == 12);

        // Infeasible deadline 2 -> feasibility-check exit 1; --emit-plan writes nothing on stdout
        auto r2 = runPlan({ "optimize", "--deadline", "2" }, nonNested);
        auto j2 = parseJson(r2.out);
        CHECK(r2.code == 1 && j2 && j2->get("status")->strOr() == "infeasible" &&
              j2->get("method")->strOr() == "feasibility-check");
        auto r2Emit = runPlan({ "optimize", "--deadline", "2", "--emit-plan" }, nonNested);
        CHECK(r2Emit.code == 1 && r2Emit.out.empty());

        // --max-nodes 1 at deadline 4 (root lb=0 < 4) returns honest "feasible" (never "optimal")
        auto rCap = runPlan({ "optimize", "--deadline", "4", "--max-nodes", "1" }, nonNested);
        auto jCap = parseJson(rCap.out);
        CHECK(rCap.code == 0 && jCap && jCap->get("status")->strOr() == "feasible");

        // Two-stage workflow: optimize --emit-plan piped into schedule
        auto emitted = runPlan({ "optimize", "--deadline", "3", "--emit-plan" }, nonNested);
        CHECK(emitted.code == 0 && emitted.err.empty());
        auto piped = runPlan({ "schedule", "-j", "2" }, emitted.out);
        auto pj = parseJson(piped.out);
        CHECK(piped.code == 0 && pj && pj->get("status")->strOr() == "optimal" && pj->get("makespan")->intOr() >= 3);
    }

    // 2b. Regression: overflowing all-cheapest seed in dtctp-bnb --budget still finds finite optimum,
    //     and deep 10,000-node chain does not overflow thread stack in critical/cut/optimize.
    {
        const std::string hugeSeedNPoset = R"({"tasks":[
            {"id":"A","modes":[{"name":"f","duration":1,"cost":10},{"name":"s","duration":9223372036854775807,"cost":0}]},
            {"id":"B","after":["A","C"],"modes":[{"name":"f","duration":1,"cost":10},{"name":"s","duration":10,"cost":0}]},
            {"id":"C","duration":1,"cost":0},
            {"id":"D","after":["C"],"duration":1,"cost":0}
        ]})";
        auto rHuge = runPlan({ "optimize", "--budget", "20" }, hugeSeedNPoset);
        auto jHuge = parseJson(rHuge.out);
        CHECK(rHuge.code == 0 && jHuge && jHuge->get("status")->strOr() == "optimal" &&
              jHuge->get("method")->strOr() == "dtctp-bnb" && jHuge->get("makespan")->intOr(-1) == 2 &&
              jHuge->get("totalCost")->intOr(-1) == 20);

        // Deep 10,000-node chain (must stay iterative without overflowing Windows' 1 MB stack)
        std::string chain;
        chain.reserve(800000);
        chain += "{\"tasks\":[";
        for (int i = 0; i < 10000; ++i) {
            if (i)
                chain += ",";
            chain += "{\"id\":\"c" + std::to_string(i) + "\"";
            if (i > 0)
                chain += ",\"after\":[\"c" + std::to_string(i - 1) + "\"]";
            chain += ",\"modes\":[{\"name\":\"s\",\"duration\":2,\"cost\":0},{\"name\":\"f\",\"duration\":1,\"cost\":1}]}";
        }
        chain += "]}";
        auto rc = runPlan({ "critical", "--limit", "1" }, chain);
        auto jc = parseJson(rc.out);
        CHECK(rc.code == 0 && jc && jc->get("makespan")->intOr(-1) == 20000 &&
              jc->get("criticalPaths")->arrVal.size() == 1);
        auto rcv = runPlan({ "cut", "--vertex", "--from", "c0", "--to", "c9999" }, chain);
        auto jcv = parseJson(rcv.out);
        CHECK(rcv.code == 0 && jcv && jcv->get("status")->strOr() == "cut" && jcv->get("cutWeight")->intOr(-1) == 1);
        auto rce = runPlan({ "cut", "--edge", "--from", "c0", "--to", "c9999" }, chain);
        auto jce = parseJson(rce.out);
        CHECK(rce.code == 0 && jce && jce->get("status")->strOr() == "cut" && jce->get("cutWeight")->intOr(-1) == 1);
        auto ro = runPlan({ "optimize", "--deadline", "15000", "--max-nodes", "20" }, chain);
        auto jo = parseJson(ro.out);
        CHECK(ro.code == 0 && jo && jo->get("method")->strOr() == "dtctp-bnb" &&
              jo->get("makespan")->intOr(-1) <= 15000);
    }

    // 3. Exhaustive mode-enumeration oracle on 50 random SP & non-SP DAGs under both --deadline and --budget
    PlanRng rng(0x0D71F12EULL);
    int optMismatches = 0;
    int spCount = 0, bnbCount = 0;
    for (int trial = 0; trial < 50; ++trial) {
        int n = rng.range(4, 7);
        std::vector<std::vector<int>> preds(n);
        for (int u = 0; u < n; ++u)
            for (int v = u + 1; v < n; ++v)
                if (rng.range(0, 99) < 40)
                    preds[v].push_back(u);

        struct M {
            int d;
            int c;
        };
        std::vector<std::vector<M>> tModes(n);
        for (int v = 0; v < n; ++v) {
            int k = rng.range(1, 3);
            for (int m = 0; m < k; ++m)
                tModes[v].push_back({ rng.range(0, 8), rng.range(0, 20) });
        }

        // Brute-force enumerate all mode combinations
        int totalComb = 1;
        for (int v = 0; v < n; ++v)
            totalComb *= static_cast<int>(tModes[v].size());

        std::vector<std::pair<int, int>> allOutcomes;
        allOutcomes.reserve(totalComb);
        int minMs = std::numeric_limits<int>::max(), maxMs = 0;
        int minCost = std::numeric_limits<int>::max(), maxCost = 0;
        std::vector<int> es(n, 0);
        for (int code = 0; code < totalComb; ++code) {
            int tmp = code;
            int cost = 0;
            int ms = 0;
            for (int v = 0; v < n; ++v) {
                int m = tmp % static_cast<int>(tModes[v].size());
                tmp /= static_cast<int>(tModes[v].size());
                int e = 0;
                for (int p : preds[v])
                    e = std::max(e, es[p]);
                es[v] = e + tModes[v][m].d;
                ms = std::max(ms, es[v]);
                cost += tModes[v][m].c;
            }
            allOutcomes.emplace_back(ms, cost);
            minMs = std::min(minMs, ms);
            maxMs = std::max(maxMs, ms);
            minCost = std::min(minCost, cost);
            maxCost = std::max(maxCost, cost);
        }

        std::string json = "{\"tasks\":[";
        for (int v = 0; v < n; ++v) {
            if (v)
                json += ",";
            json += "{\"id\":\"t" + std::to_string(v) + "\",\"after\":[";
            for (std::size_t k = 0; k < preds[v].size(); ++k) {
                if (k)
                    json += ",";
                json += "\"t" + std::to_string(preds[v][k]) + "\"";
            }
            json += "],\"modes\":[";
            for (std::size_t m = 0; m < tModes[v].size(); ++m) {
                if (m)
                    json += ",";
                json += "{\"name\":\"m" + std::to_string(m) + "\",\"duration\":" + std::to_string(tModes[v][m].d) +
                        ",\"cost\":" + std::to_string(tModes[v][m].c) + "}";
            }
            json += "]}";
        }
        json += "]}";

        // Test --deadline at midpoint
        int T = (minMs + maxMs) / 2;
        int bfBestCost = std::numeric_limits<int>::max();
        for (auto [ms, c] : allOutcomes)
            if (ms <= T)
                bfBestCost = std::min(bfBestCost, c);
        auto rD = runPlan({ "optimize", "--deadline", std::to_string(T) }, json);
        auto jD = parseJson(rD.out);
        if (rD.code != 0 || !jD || jD->get("status")->strOr() != "optimal" ||
            jD->get("totalCost")->intOr(-1) != bfBestCost || jD->get("makespan")->intOr(-1) > T) {
            ++optMismatches;
        } else {
            if (jD->get("method")->strOr() == "sp-dp")
                ++spCount;
            else if (jD->get("method")->strOr() == "dtctp-bnb")
                ++bnbCount;
        }

        // Test --budget at midpoint
        int B = (minCost + maxCost) / 2;
        int bfBestMs = std::numeric_limits<int>::max();
        for (auto [ms, c] : allOutcomes)
            if (c <= B)
                bfBestMs = std::min(bfBestMs, ms);
        auto rB = runPlan({ "optimize", "--budget", std::to_string(B) }, json);
        auto jB = parseJson(rB.out);
        if (rB.code != 0 || !jB || jB->get("status")->strOr() != "optimal" ||
            jB->get("makespan")->intOr(-1) != bfBestMs || jB->get("totalCost")->intOr(-1) > B) {
            ++optMismatches;
        }
    }
    CHECK(optMismatches == 0 && spCount > 0 && bnbCount > 0);
}

void planSchedulePinTests()
{
    // 1. Unconstrained CPM with --pin: pinned task stays fixed, downstream shifts, pinned[] emitted
    {
        const std::string plan = R"({
            "tasks": [
                {"id": "a", "duration": 2},
                {"id": "b", "after": ["a"], "duration": 3},
                {"id": "c", "after": ["b"], "duration": 2}
            ]
        })";
        auto r = runPlan({ "schedule", "--pin", "b:5" }, plan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("method")->strOr() == "cpm" &&
              j->get("makespan")->intOr(-1) == 10);
        const JsonValue* pinned = j ? j->get("pinned") : nullptr;
        CHECK(pinned && pinned->arrVal.size() == 1 && pinned->arrVal[0].get("id")->strOr() == "b" &&
              pinned->arrVal[0].get("start")->intOr(-1) == 5 && pinned->arrVal[0].get("end")->intOr(-1) == 8);
        std::map<std::string, std::pair<std::int64_t, std::int64_t>> se;
        if (j && j->get("entries")) {
            for (const auto& e : j->get("entries")->arrVal)
                se[std::string(e.get("id")->strOr())] = { e.get("start")->intOr(-1), e.get("end")->intOr(-1) };
        }
        CHECK(se["a"] == std::make_pair(std::int64_t{ 0 }, std::int64_t{ 2 }) &&
              se["b"] == std::make_pair(std::int64_t{ 5 }, std::int64_t{ 8 }) &&
              se["c"] == std::make_pair(std::int64_t{ 8 }, std::int64_t{ 10 }));
        auto rt = runPlan({ "schedule", "--pin", "b:5", "--text" }, plan);
        CHECK(rt.code == 0 && rt.out.find("[pinned]") != std::string::npos);
    }

    // 2. Constrained RCPSP with --pin: lock reservation around pinned task & task ID containing ':'
    {
        const std::string plan = R"({
            "workers": 2,
            "tasks": [
                {"id": "db:a", "duration": 2, "locks": ["db"]},
                {"id": "db:b", "duration": 3, "locks": ["db"]},
                {"id": "db:c", "duration": 2, "locks": ["db"]}
            ]
        })";
        auto r = runPlan({ "schedule", "--pin", "db:b:2" }, plan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("status")->strOr() == "optimal" && j->get("makespan")->intOr(-1) == 7);
        std::map<std::string, std::pair<std::int64_t, std::int64_t>> se;
        if (j && j->get("entries")) {
            for (const auto& e : j->get("entries")->arrVal)
                se[std::string(e.get("id")->strOr())] = { e.get("start")->intOr(-1), e.get("end")->intOr(-1) };
        }
        CHECK(se["db:b"] == std::make_pair(std::int64_t{ 2 }, std::int64_t{ 5 }) &&
              ((se["db:a"] == std::make_pair(std::int64_t{ 0 }, std::int64_t{ 2 }) &&
                se["db:c"] == std::make_pair(std::int64_t{ 5 }, std::int64_t{ 7 })) ||
               (se["db:c"] == std::make_pair(std::int64_t{ 0 }, std::int64_t{ 2 }) &&
                se["db:a"] == std::make_pair(std::int64_t{ 5 }, std::int64_t{ 7 }))));
    }

    // 3. Pinned-successor pinLf forces unpinned predecessor to run BEFORE another unpinned task
    {
        const std::string plan = R"({
            "workers": 1,
            "tasks": [
                {"id": "a_other", "duration": 3},
                {"id": "z_pred", "duration": 2},
                {"id": "p_succ", "after": ["z_pred"], "duration": 2}
            ]
        })";
        // Exact BnB and sgs-best (--exact-limit 0) both must schedule z_pred at [0, 2) before
        // p_succ at [2, 4).
        for (const char* lim : { "24", "0" }) {
            auto r = runPlan({ "schedule", "--pin", "p_succ:2", "--exact-limit", lim }, plan);
            auto j = parseJson(r.out);
            CHECK(r.code == 0 && j && j->get("makespan")->intOr(-1) == 7);
            std::map<std::string, std::pair<std::int64_t, std::int64_t>> se;
            if (j && j->get("entries")) {
                for (const auto& e : j->get("entries")->arrVal)
                    se[std::string(e.get("id")->strOr())] = { e.get("start")->intOr(-1), e.get("end")->intOr(-1) };
            }
            CHECK(se["z_pred"] == std::make_pair(std::int64_t{ 0 }, std::int64_t{ 2 }) &&
                  se["p_succ"] == std::make_pair(std::int64_t{ 2 }, std::int64_t{ 4 }) &&
                  se["a_other"] == std::make_pair(std::int64_t{ 4 }, std::int64_t{ 7 }));
        }
    }

    // 4. Infeasible pin cases (all exit 1, status: "infeasible", infeasibleReason present)
    {
        // Pin before earliest precedence start (es)
        const std::string chain = R"({"tasks":[{"id":"a","duration":3},{"id":"b","after":["a"],"duration":2}]})";
        auto r1 = runPlan({ "schedule", "--pin", "b:2" }, chain);
        auto j1 = parseJson(r1.out);
        CHECK(r1.code == 1 && j1 && j1->get("status")->strOr() == "infeasible" &&
              j1->get("infeasibleReason") && !j1->get("infeasibleReason")->strOr().empty());

        // Transitive precedence violation between two pinned tasks: a(2) -> m(3) -> b(2), pin a:0,
        // b:4 (needs >=5)
        const std::string chain3 = R"({
            "tasks": [
                {"id": "a", "duration": 2},
                {"id": "m", "after": ["a"], "duration": 3},
                {"id": "b", "after": ["m"], "duration": 2}
            ]
        })";
        auto r2 = runPlan({ "schedule", "--pin", "a:0", "--pin", "b:4" }, chain3);
        auto j2 = parseJson(r2.out);
        CHECK(r2.code == 1 && j2 && j2->get("status")->strOr() == "infeasible" &&
              j2->get("infeasibleReason") && !j2->get("infeasibleReason")->strOr().empty());

        // Pinned tasks directly overcommit worker/lock capacity
        const std::string par = R"({"workers":1,"tasks":[{"id":"a","duration":3},{"id":"b","duration":3}]})";
        auto r3 = runPlan({ "schedule", "--pin", "a:0", "--pin", "b:2" }, par);
        auto j3 = parseJson(r3.out);
        CHECK(r3.code == 1 && j3 && j3->get("status")->strOr() == "infeasible" &&
              j3->get("infeasibleReason")->strOr().find("workers") != std::string::npos);

        // Pre-validation passes (pinned tasks don't overlap, precedence ok), but exact-bnb proves
        // unpinned predecessors A and B cannot both finish before their pinned successors on 1
        // worker.
        const std::string squeezed = R"({
            "workers": 1,
            "tasks": [
                {"id": "a", "duration": 2},
                {"id": "p", "after": ["a"], "duration": 2},
                {"id": "b", "duration": 2},
                {"id": "q", "after": ["b"], "duration": 2}
            ]
        })";
        auto r4 = runPlan({ "schedule", "--pin", "p:2", "--pin", "q:4" }, squeezed);
        auto j4 = parseJson(r4.out);
        CHECK(r4.code == 1 && j4 && j4->get("status")->strOr() == "infeasible" &&
              j4->get("method")->strOr() == "exact-bnb" && j4->get("infeasibleReason"));
    }

    // 5. CLI validation errors for --pin (all exit 2)
    {
        const std::string p = R"({"tasks":[{"id":"a","duration":2},{"id":"b","after":["a"],"duration":2}]})";
        CHECK(runPlan({ "schedule", "--pin", "missing:0" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "a:0", "--pin", "a:0" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "a:0", "--pin", "a:1" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "a:-1" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "nocolon" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", ":5" }, p).code == 2);
        CHECK(runPlan({ "schedule", "--pin", "a:" }, p).code == 2);
        // --reach drops b, so pinning b fails with unknown task ID (exit 2)
        CHECK(runPlan({ "schedule", "--reach", "a", "--pin", "b:2" }, p).code == 2);
    }
}

void planDiffTests()
{
    const std::string dir = makeTempDir();
    const std::string oldPath = dir + "old.json";
    const std::string newPath = dir + "new.json";
    const std::string cycPath = dir + "cyc.json";

    const std::string oldPlan = R"({
        "workers": 2,
        "tasks": [
            {"id": "a", "duration": 3, "cost": 10, "group": "core"},
            {"id": "b", "after": ["a"], "duration": 4, "cost": 20, "group": "core", "locks": ["db"]},
            {"id": "c", "after": ["a"], "duration": 2, "cost": 5, "group": "ui"},
            {"id": "old_only", "after": ["c"], "duration": 1, "cost": 3}
        ]
    })";
    const std::string newPlan = R"({
        "workers": 2,
        "tasks": [
            {"id": "a", "duration": 2, "cost": 15, "group": "platform"},
            {"id": "b", "after": ["a"], "duration": 2, "cost": 20, "group": "core", "locks": ["cache"]},
            {"id": "c", "after": ["a"], "duration": 5, "cost": 5, "group": "ui"},
            {"id": "new_only", "after": ["c"], "duration": 2, "cost": 7}
        ]
    })";
    const std::string cycPlan = R"({
        "tasks": [
            {"id": "a", "after": ["b"], "duration": 1},
            {"id": "b", "after": ["a"], "duration": 1}
        ]
    })";

    writeFixture(oldPath, oldPlan);
    writeFixture(newPath, newPlan);
    writeFixture(cycPath, cycPlan);

    // 1. Help & CLI error cases
    CHECK(runPlan({ "diff", "--help" }).code == 0);
    CHECK(runPlan({ "diff", oldPath }).code == 2);
    CHECK(runPlan({ "diff", "-", "-" }, oldPlan).code == 2);
    CHECK(runPlan({ "diff", "-", newPath }, "", true).code == 2);

    // 2. Structural + CPM impact diff
    {
        auto r = runPlan({ "diff", oldPath, newPath });
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("oldValid")->boolOr() && j->get("newValid")->boolOr());
        CHECK(j->get("addedTasks")->arrVal.size() == 1 && j->get("addedTasks")->arrVal[0].strOr() == "new_only");
        CHECK(j->get("removedTasks")->arrVal.size() == 1 && j->get("removedTasks")->arrVal[0].strOr() == "old_only");
        CHECK(j->get("modifiedTasks")->arrVal.size() == 3);
        CHECK(j->get("addedEdges")->arrVal.size() == 1 && j->get("removedEdges")->arrVal.size() == 1);
        // Old CPM: a(3)->b(4) makespan 7, cost 38. New CPM: a(2)->c(5)->new_only(2) makespan 9,
        // cost 47.
        CHECK(j->get("oldMakespan")->intOr(-1) == 7 && j->get("newMakespan")->intOr(-1) == 9 &&
              j->get("makespanDelta")->intOr(0) == 2 && j->get("oldTotalCost")->intOr(-1) == 38 &&
              j->get("newTotalCost")->intOr(-1) == 47 && j->get("costDelta")->intOr(0) == 9);
        // Criticality shifted from {a, b} to {a, c, new_only}
        std::set<std::string> newlyCrit, noLongerCrit;
        for (const auto& v : j->get("newlyCritical")->arrVal)
            newlyCrit.emplace(v.strOr());
        for (const auto& v : j->get("noLongerCritical")->arrVal)
            noLongerCrit.emplace(v.strOr());
        CHECK(newlyCrit == std::set<std::string>({ "c", "new_only" }) &&
              noLongerCrit == std::set<std::string>({ "b" }));
        // b and c both shifted es from 3 -> 2 (delta -1); churn = 1 added + 1 removed + 2 shifted =
        // 4
        CHECK(j->get("startShifts")->arrVal.size() == 2 && j->get("churnCount")->intOr(-1) == 4 &&
              !j->get("slackChanges")->arrVal.empty());
    }

    // 3. Scheduled diff with -j 2 and --pin on <new>
    {
        auto r = runPlan({ "diff", "-j", "2", "--pin", "c:4", oldPath, newPath });
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("scheduleDiff"));
        const JsonValue* sd = j->get("scheduleDiff");
        CHECK(sd->get("oldStatus")->strOr() == "optimal" && sd->get("newStatus")->strOr() == "optimal" &&
              sd->get("oldMakespan")->intOr(-1) == 7 && sd->get("newMakespan")->intOr(-1) == 11 &&
              sd->get("makespanDelta")->intOr(0) == 4 && sd->get("movedTasks")->arrVal.size() == 3 &&
              sd->get("churnCount")->intOr(-1) == 5);
    }

    // 4. Stdin ('-') + --text + cyclic plan structural diff vs --schedule rejection
    {
        auto rs = runPlan({ "diff", "-", newPath }, oldPlan);
        auto js = parseJson(rs.out);
        CHECK(rs.code == 0 && js && js->get("makespanDelta")->intOr(0) == 2);

        auto rt = runPlan({ "diff", "--text", "--schedule", oldPath, newPath });
        CHECK(rt.code == 0 && rt.out.find("cpm:") != std::string::npos && rt.out.find("schedule:") != std::string::npos);

        auto rc = runPlan({ "diff", oldPath, cycPath });
        auto jc = parseJson(rc.out);
        CHECK(rc.code == 0 && jc && jc->get("oldValid")->boolOr() && !jc->get("newValid")->boolOr() &&
              !jc->get("oldMakespan"));

        auto rcs = runPlan({ "diff", "--schedule", oldPath, cycPath });
        CHECK(rcs.code == 1 && rcs.err.find("acyclic") != std::string::npos);
    }

    removeAll(dir);
}

void planMcfCrashTests()
{
    // 1. Strict schema validation for minDuration / crashCostPerUnit
    const char* badCrashSchemas[] = {
        R"({"tasks":[{"id":"a","duration":3,"minDuration":4,"crashCostPerUnit":1}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":1}]})",
        R"({"tasks":[{"id":"a","duration":3,"crashCostPerUnit":2}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":-1,"crashCostPerUnit":1}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":1,"crashCostPerUnit":-1}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":1.5,"crashCostPerUnit":1}]})",
        R"({"tasks":[{"id":"a","duration":3,"minDuration":0,"crashCostPerUnit":1,"locks":["db"]}]})",
        R"({"tasks":[{"id":"a","minDuration":1,"crashCostPerUnit":1,"modes":[{"name":"n","duration":2,"cost":0}]}]})",
    };
    for (const char* s : badCrashSchemas) {
        auto r = runPlan({ "check" }, s);
        CHECK(r.code == 2);
    }

    // check --reduce preserves minDuration & crashCostPerUnit verbatim
    {
        const std::string withRedundant = R"({
            "tasks": [
                {"id": "a", "duration": 3, "minDuration": 1, "crashCostPerUnit": 4},
                {"id": "b", "after": ["a"], "duration": 2},
                {"id": "c", "after": ["a", "b"], "duration": 2}
            ]
        })";
        auto rr = runPlan({ "check", "--reduce" }, withRedundant);
        auto jr = parseJson(rr.out);
        CHECK(rr.code == 0 && jr && jr->get("tasks")->arrVal[0].get("minDuration")->intOr(-1) == 1 &&
              jr->get("tasks")->arrVal[0].get("crashCostPerUnit")->intOr(-1) == 4 &&
              jr->get("tasks")->arrVal[2].get("after")->arrVal.size() == 1);
    }

    // 2. MANDATORY 5-task uncrashing counterexample (spec §5.6)
    // A->B, A->E->D, C->D; dur (2,3,3,2,1), minDur (1,2,2,1,0), crashCost (5,1,1,5,2)
    {
        const std::string counterexample = R"({
            "tasks": [
                {"id": "A", "duration": 2, "minDuration": 1, "crashCostPerUnit": 5},
                {"id": "B", "after": ["A"], "duration": 3, "minDuration": 2, "crashCostPerUnit": 1},
                {"id": "C", "duration": 3, "minDuration": 2, "crashCostPerUnit": 1},
                {"id": "E", "after": ["A"], "duration": 1, "minDuration": 0, "crashCostPerUnit": 2},
                {"id": "D", "after": ["C", "E"], "duration": 2, "minDuration": 1, "crashCostPerUnit": 5}
            ]
        })";

        // --deadline 4 => cost 4, crashes {B, C, E}
        auto r4 = runPlan({ "optimize", "--deadline", "4" }, counterexample);
        auto j4 = parseJson(r4.out);
        CHECK(r4.code == 0 && j4 && j4->get("status")->strOr() == "optimal" &&
              j4->get("method")->strOr() == "mcf-crash" && j4->get("makespan")->intOr(-1) == 4 &&
              j4->get("totalCost")->intOr(-1) == 4);

        // --deadline 3 => cost 12 (NOT 14!), crashes {A, B, C, D} and UNCRASHES E (crashedBy == 0)
        auto r3 = runPlan({ "optimize", "--deadline", "3" }, counterexample);
        auto j3 = parseJson(r3.out);
        CHECK(r3.code == 0 && j3 && j3->get("status")->strOr() == "optimal" &&
              j3->get("method")->strOr() == "mcf-crash" && j3->get("makespan")->intOr(-1) == 3 &&
              j3->get("totalCost")->intOr(-1) == 12);
        std::map<std::string, std::int64_t> crashed;
        if (j3 && j3->get("assignments")) {
            for (const auto& a : j3->get("assignments")->arrVal)
                crashed[std::string(a.get("id")->strOr())] = a.get("crashedBy")->intOr(-1);
        }
        CHECK(crashed["A"] == 1 && crashed["B"] == 1 && crashed["C"] == 1 && crashed["D"] == 1 && crashed["E"] == 0);

        // --budget queries
        auto rb12 = runPlan({ "optimize", "--budget", "12" }, counterexample);
        auto jb12 = parseJson(rb12.out);
        CHECK(rb12.code == 0 && jb12 && jb12->get("makespan")->intOr(-1) == 3 && jb12->get("totalCost")->intOr(-1) == 12);

        auto rb11 = runPlan({ "optimize", "--budget", "11" }, counterexample);
        auto jb11 = parseJson(rb11.out);
        CHECK(rb11.code == 0 && jb11 && jb11->get("makespan")->intOr(-1) == 4 && jb11->get("totalCost")->intOr(-1) == 4);

        auto rb3 = runPlan({ "optimize", "--budget", "3" }, counterexample);
        auto jb3 = parseJson(rb3.out);
        CHECK(rb3.code == 0 && jb3 && jb3->get("makespan")->intOr(-1) == 5 && jb3->get("totalCost")->intOr(-1) == 0);

        // --pareto exact breakpoints: (3, 12), (4, 4), (5, 0)
        auto rp = runPlan({ "optimize", "--pareto" }, counterexample);
        auto jp = parseJson(rp.out);
        CHECK(rp.code == 0 && jp && jp->get("status")->strOr() == "optimal" &&
              jp->get("method")->strOr() == "mcf-crash" && jp->get("frontierKind")->strOr() == "breakpoints" &&
              jp->get("complete")->boolOr() && jp->get("totalPoints")->intOr(-1) == 3 &&
              !jp->get("truncated")->boolOr());
        const JsonValue* pts = jp ? jp->get("points") : nullptr;
        CHECK(pts && pts->arrVal.size() == 3 &&
              pts->arrVal[0].get("makespan")->intOr(-1) == 3 && pts->arrVal[0].get("totalCost")->intOr(-1) == 12 &&
              pts->arrVal[0].get("slope")->intOr(-1) == 8 &&
              pts->arrVal[1].get("makespan")->intOr(-1) == 4 && pts->arrVal[1].get("totalCost")->intOr(-1) == 4 &&
              pts->arrVal[1].get("slope")->intOr(-1) == 4 &&
              pts->arrVal[2].get("makespan")->intOr(-1) == 5 && pts->arrVal[2].get("totalCost")->intOr(-1) == 0);

        // --emit-plan strips minDuration/crashCostPerUnit and pipes into check + schedule
        auto re = runPlan({ "optimize", "--deadline", "3", "--emit-plan" }, counterexample);
        auto je = parseJson(re.out);
        CHECK(re.code == 0 && je && !je->get("tasks")->arrVal[0].get("minDuration") &&
              !je->get("tasks")->arrVal[0].get("crashCostPerUnit"));
        auto rc = runPlan({ "check" }, re.out);
        auto rs = runPlan({ "schedule" }, re.out);
        auto js = parseJson(rs.out);
        CHECK(rc.code == 0 && rs.code == 0 && js && js->get("makespan")->intOr(-1) == 3);
    }

    // 3. Exhaustive brute-force oracle on 35 random crashing DAGs (including 0-cost crashes & multi-unit ranges)
    {
        PlanRng rng(0xC4A54123ULL);
        int mismatches = 0;
        for (int trial = 0; trial < 35; ++trial) {
            int n = rng.range(5, 6);
            std::vector<std::vector<int>> preds(n);
            for (int u = 0; u < n; ++u)
                for (int v = u + 1; v < n; ++v)
                    if (rng.range(0, 99) < 42)
                        preds[v].push_back(u);

            std::vector<int> dur(n), minDur(n), baseCost(n), crashCost(n);
            int totalComb = 1;
            for (int v = 0; v < n; ++v) {
                int span = rng.range(0, 3);
                minDur[v] = rng.range(0, 4);
                dur[v] = minDur[v] + span;
                baseCost[v] = rng.range(0, 5);
                crashCost[v] = (rng.range(0, 5) == 0) ? 0 : rng.range(1, 10);
                totalComb *= (span + 1);
            }

            // Brute-force optimal cost for every achievable makespan
            std::map<int, int> bfBestCostForMs;
            int minMs = std::numeric_limits<int>::max(), maxMs = 0;
            int minCost = std::numeric_limits<int>::max(), maxCost = 0;
            std::vector<int> ef(n, 0);
            for (int code = 0; code < totalComb; ++code) {
                int tmp = code;
                int ms = 0;
                int cost = 0;
                for (int v = 0; v < n; ++v) {
                    int span = dur[v] - minDur[v];
                    int crashed = tmp % (span + 1);
                    tmp /= (span + 1);
                    int d = dur[v] - crashed;
                    int e = 0;
                    for (int p : preds[v])
                        e = std::max(e, ef[p]);
                    ef[v] = e + d;
                    ms = std::max(ms, ef[v]);
                    cost += baseCost[v] + crashed * crashCost[v];
                }
                auto it = bfBestCostForMs.find(ms);
                if (it == bfBestCostForMs.end() || cost < it->second)
                    bfBestCostForMs[ms] = cost;
                minMs = std::min(minMs, ms);
                maxMs = std::max(maxMs, ms);
                minCost = std::min(minCost, cost);
                maxCost = std::max(maxCost, cost);
            }

            auto bfMinCostByDeadline = [&](int T) {
                int best = std::numeric_limits<int>::max();
                for (auto [m, c] : bfBestCostForMs)
                    if (m <= T)
                        best = std::min(best, c);
                return best;
            };
            auto bfMinMsByBudget = [&](int B) {
                int best = std::numeric_limits<int>::max();
                for (auto [m, c] : bfBestCostForMs)
                    if (c <= B)
                        best = std::min(best, m);
                return best;
            };

            std::string json = "{\"tasks\":[";
            for (int v = 0; v < n; ++v) {
                if (v)
                    json += ",";
                json += "{\"id\":\"t" + std::to_string(v) + "\",\"after\":[";
                for (std::size_t k = 0; k < preds[v].size(); ++k) {
                    if (k)
                        json += ",";
                    json += "\"t" + std::to_string(preds[v][k]) + "\"";
                }
                json += "],\"duration\":" + std::to_string(dur[v]) + ",\"cost\":" + std::to_string(baseCost[v]) +
                        ",\"minDuration\":" + std::to_string(minDur[v]) +
                        ",\"crashCostPerUnit\":" + std::to_string(crashCost[v]) + "}";
            }
            json += "]}";

            // Check --deadline at minMs, midpoint, and maxMs
            for (int T : { minMs, (minMs + maxMs) / 2, maxMs }) {
                auto r = runPlan({ "optimize", "--deadline", std::to_string(T) }, json);
                auto j = parseJson(r.out);
                if (r.code != 0 || !j || j->get("method")->strOr() != "mcf-crash" ||
                    j->get("totalCost")->intOr(-1) != bfMinCostByDeadline(T) || j->get("makespan")->intOr(-1) > T) {
                    ++mismatches;
                }
            }

            // Check --budget at minCost and midpoint
            for (int B : { minCost, (minCost + maxCost) / 2 }) {
                auto r = runPlan({ "optimize", "--budget", std::to_string(B) }, json);
                auto j = parseJson(r.out);
                if (r.code != 0 || !j || j->get("method")->strOr() != "mcf-crash" ||
                    j->get("makespan")->intOr(-1) != bfMinMsByBudget(B) || j->get("totalCost")->intOr(-1) > B) {
                    ++mismatches;
                }
            }

            // Check --pareto breakpoints reproduce exact min cost at EVERY integer makespan in
            // [minMs, maxMs]
            auto rp = runPlan({ "optimize", "--pareto" }, json);
            auto jp = parseJson(rp.out);
            if (rp.code != 0 || !jp || !jp->get("points") || jp->get("points")->arrVal.empty()) {
                ++mismatches;
            } else {
                const auto& pts = jp->get("points")->arrVal;
                if (pts[0].get("makespan")->intOr(-1) != minMs ||
                    pts.back().get("totalCost")->intOr(-1) != minCost) {
                    ++mismatches;
                }
                for (int T = minMs; T <= maxMs; ++T) {
                    int curveCost = -1;
                    if (T >= pts.back().get("makespan")->intOr(-1)) {
                        curveCost = static_cast<int>(pts.back().get("totalCost")->intOr(-1));
                    } else {
                        for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
                            int t0 = static_cast<int>(pts[i].get("makespan")->intOr(-1));
                            int t1 = static_cast<int>(pts[i + 1].get("makespan")->intOr(-1));
                            if (T >= t0 && T <= t1) {
                                int c1 = static_cast<int>(pts[i + 1].get("totalCost")->intOr(-1));
                                int sl = static_cast<int>(pts[i].get("slope")->intOr(-1));
                                curveCost = c1 + (t1 - T) * sl;
                                break;
                            }
                        }
                    }
                    if (curveCost != bfMinCostByDeadline(T))
                        ++mismatches;
                }
            }
        }
        CHECK(mismatches == 0);
    }

    // 4. Large-scale 10^9 duration crashing + INT64_MAX overflow error (exit 1)
    {
        const std::string huge = R"({
            "tasks": [
                {"id": "a", "duration": 1000000000, "minDuration": 900000000, "crashCostPerUnit": 3},
                {"id": "b", "after": ["a"], "duration": 1000000000, "minDuration": 800000000, "crashCostPerUnit": 7}
            ]
        })";
        auto rd = runPlan({ "optimize", "--deadline", "1850000000" }, huge);
        auto jd = parseJson(rd.out);
        // Crash a by 100,000,000 (cost 300,000,000) + b by 50,000,000 (cost 350,000,000) =
        // 650,000,000
        CHECK(rd.code == 0 && jd && jd->get("makespan")->intOr(-1) == 1850000000 &&
              jd->get("totalCost")->intOr(-1) == 650000000);

        auto rb = runPlan({ "optimize", "--budget", "300000007" }, huge);
        auto jb = parseJson(rb.out);
        CHECK(rb.code == 0 && jb && jb->get("makespan")->intOr(-1) == 1899999999 &&
              jb->get("totalCost")->intOr(-1) == 300000007);

        auto rp = runPlan({ "optimize", "--pareto" }, huge);
        auto jp = parseJson(rp.out);
        CHECK(rp.code == 0 && jp && jp->get("points")->arrVal.size() == 3 &&
              jp->get("points")->arrVal[0].get("makespan")->intOr(-1) == 1700000000 &&
              jp->get("points")->arrVal[0].get("totalCost")->intOr(-1) == 1700000000);

        // Overflow guard: crash cost exceeds INT64_MAX -> named error exit 1
        const std::string ovf = R"({
            "tasks": [
                {"id": "a", "duration": 1000000000000, "minDuration": 0, "crashCostPerUnit": 1000000000000}
            ]
        })";
        auto ro = runPlan({ "optimize", "--deadline", "0" }, ovf);
        CHECK(ro.code == 1 && ro.err.find("overflow") != std::string::npos);
    }
}

void planParetoTests()
{
    // 1. CLI guard: --pareto cannot be combined with --emit-plan
    CHECK(runPlan({ "optimize", "--pareto", "--emit-plan" }, R"({"tasks":[]})").code == 2);

    // 2. Biclique SP-poset ({A,B} -> {C,D}) and non-SP N-poset (A->B, C->B, C->D) vs brute-force Pareto
    auto checkDiscretePareto = [](const std::string& json, const std::string& expectedMethod,
                                  const std::vector<std::pair<std::int64_t, std::int64_t>>& expected) {
        auto r = runPlan({ "optimize", "--pareto" }, json);
        auto j = parseJson(r.out);
        if (r.code != 0 || !j || j->get("status")->strOr() != "optimal" ||
            j->get("method")->strOr() != expectedMethod || j->get("frontierKind")->strOr() != "discrete" ||
            !j->get("complete")->boolOr() || j->get("truncated")->boolOr())
            return false;
        const JsonValue* pts = j->get("points");
        if (!pts || pts->arrVal.size() != expected.size())
            return false;
        for (std::size_t i = 0; i < expected.size(); ++i) {
            if (pts->arrVal[i].get("makespan")->intOr(-1) != expected[i].first ||
                pts->arrVal[i].get("totalCost")->intOr(-1) != expected[i].second)
                return false;
        }
        return true;
    };

    const std::string biclique = R"({
        "tasks": [
            {"id": "A", "modes": [{"name":"s","duration":4,"cost":1},{"name":"f","duration":2,"cost":5}]},
            {"id": "B", "modes": [{"name":"s","duration":3,"cost":1},{"name":"f","duration":1,"cost":4}]},
            {"id": "C", "after": ["A","B"], "modes": [{"name":"s","duration":4,"cost":1},{"name":"f","duration":2,"cost":6}]},
            {"id": "D", "after": ["A","B"], "modes": [{"name":"s","duration":3,"cost":1},{"name":"f","duration":2,"cost":3}]}
        ]
    })";
    // Stage 1 (A||B): (4,2), (3,6), (2,9); Stage 2 (C||D): (4,2), (3,7), (2,9)
    // Series Minkowski + Pareto prune: (4,18), (5,15), (6,11), (7,8), (8,4)
    CHECK(checkDiscretePareto(biclique, "sp-dp", { { 4, 18 }, { 5, 15 }, { 6, 11 }, { 7, 8 }, { 8, 4 } }));

    const std::string nPoset = R"({
        "tasks": [
            {"id": "A", "modes": [{"name":"s","duration":4,"cost":0},{"name":"f","duration":2,"cost":5}]},
            {"id": "C", "modes": [{"name":"s","duration":3,"cost":0},{"name":"f","duration":1,"cost":3}]},
            {"id": "B", "after": ["A","C"], "modes": [{"name":"s","duration":4,"cost":0},{"name":"f","duration":2,"cost":4}]},
            {"id": "D", "after": ["C"], "modes": [{"name":"s","duration":5,"cost":0},{"name":"f","duration":2,"cost":2}]}
        ]
    })";
    // Non-SP N-poset: exhaustively (4,14), (5,11), (6,6), (8,0)
    CHECK(checkDiscretePareto(nPoset, "dtctp-bnb", { { 4, 14 }, { 5, 11 }, { 6, 6 }, { 8, 0 } }));

    // 3. --max-points truncation vs --max-nodes search budget
    {
        auto rTrunc = runPlan({ "optimize", "--pareto", "--max-points", "2" }, biclique);
        auto jTrunc = parseJson(rTrunc.out);
        CHECK(rTrunc.code == 0 && jTrunc && jTrunc->get("status")->strOr() == "optimal" &&
              jTrunc->get("complete")->boolOr() && jTrunc->get("truncated")->boolOr() &&
              jTrunc->get("totalPoints")->intOr(-1) == 5 && jTrunc->get("points")->arrVal.size() == 2);

        // Force BnB budget hit on N-poset with --max-nodes 2
        auto rBud = runPlan({ "optimize", "--pareto", "--max-nodes", "2" }, nPoset);
        auto jBud = parseJson(rBud.out);
        CHECK(rBud.code == 0 && jBud && jBud->get("status")->strOr() == "feasible" &&
              !jBud->get("complete")->boolOr() && !jBud->get("points")->arrVal.empty());
    }

    // 4. --pareto with --deadline and --budget filters (both feasible subset & infeasible empty)
    {
        auto rf = runPlan({ "optimize", "--pareto", "--deadline", "6", "--budget", "12" }, nPoset);
        auto jf = parseJson(rf.out);
        CHECK(rf.code == 0 && jf && jf->get("status")->strOr() == "optimal" &&
              jf->get("points")->arrVal.size() == 2 &&
              jf->get("points")->arrVal[0].get("makespan")->intOr(-1) == 5 &&
              jf->get("points")->arrVal[1].get("makespan")->intOr(-1) == 6);

        // No single solution on N-poset has makespan <= 5 AND cost <= 5 -> infeasible (exit 1)
        auto ri = runPlan({ "optimize", "--pareto", "--deadline", "5", "--budget", "5" }, nPoset);
        auto ji = parseJson(ri.out);
        CHECK(ri.code == 1 && ji && ji->get("status")->strOr() == "infeasible" && ji->get("complete")->boolOr() &&
              ji->get("points")->arrVal.empty());

        // Same infeasible filter test on SP-poset (biclique): makespan <= 5 AND cost <= 10 ->
        // infeasible
        auto risp = runPlan({ "optimize", "--pareto", "--deadline", "5", "--budget", "10" }, biclique);
        auto jisp = parseJson(risp.out);
        CHECK(risp.code == 1 && jisp && jisp->get("status")->strOr() == "infeasible" &&
              jisp->get("points")->arrVal.empty());
    }

    // 5. Mixed plan (modes + small-range crashing) vs exhaustive oracle & large-range rejection
    {
        const std::string mixed = R"({
            "tasks": [
                {"id": "A", "modes": [{"name":"s","duration":4,"cost":1},{"name":"f","duration":2,"cost":7}]},
                {"id": "B", "after": ["A"], "duration": 4, "cost": 2, "minDuration": 1, "crashCostPerUnit": 3}
            ]
        })";
        // A in {(2,7),(4,1)}, B in {(1,11),(2,8),(3,5),(4,2)}
        // Series Pareto: (3,18), (4,15), (5,12), (6,9), (7,6), (8,3)
        CHECK(checkDiscretePareto(mixed, "sp-dp",
                                  { { 3, 18 }, { 4, 15 }, { 5, 12 }, { 6, 9 }, { 7, 6 }, { 8, 3 } }));

        const std::string mixedTooWide = R"({
            "tasks": [
                {"id": "A", "modes": [{"name":"s","duration":4,"cost":1},{"name":"f","duration":2,"cost":7}]},
                {"id": "B", "after": ["A"], "duration": 200, "minDuration": 100, "crashCostPerUnit": 3}
            ]
        })";
        CHECK(runPlan({ "optimize", "--deadline", "150" }, mixedTooWide).code == 2);
    }

    // 6. Random 25-trial SP & non-SP Pareto brute-force oracle
    {
        PlanRng rng(0x9A8E7001ULL);
        int mismatches = 0;
        int spHits = 0, bnbHits = 0;
        for (int trial = 0; trial < 25; ++trial) {
            int n = rng.range(4, 6);
            std::vector<std::vector<int>> preds(n);
            for (int u = 0; u < n; ++u)
                for (int v = u + 1; v < n; ++v)
                    if (rng.range(0, 99) < 42)
                        preds[v].push_back(u);

            std::vector<std::vector<std::pair<int, int>>> tModes(n);
            int totalComb = 1;
            for (int v = 0; v < n; ++v) {
                int k = rng.range(1, 3);
                for (int m = 0; m < k; ++m)
                    tModes[v].emplace_back(rng.range(0, 7), rng.range(0, 15));
                totalComb *= k;
            }

            std::vector<std::pair<int, int>> outcomes;
            outcomes.reserve(totalComb);
            std::vector<int> ef(n, 0);
            for (int code = 0; code < totalComb; ++code) {
                int tmp = code;
                int ms = 0, cost = 0;
                for (int v = 0; v < n; ++v) {
                    int m = tmp % static_cast<int>(tModes[v].size());
                    tmp /= static_cast<int>(tModes[v].size());
                    int e = 0;
                    for (int p : preds[v])
                        e = std::max(e, ef[p]);
                    ef[v] = e + tModes[v][m].first;
                    ms = std::max(ms, ef[v]);
                    cost += tModes[v][m].second;
                }
                outcomes.emplace_back(ms, cost);
            }
            std::sort(outcomes.begin(), outcomes.end());
            std::vector<std::pair<int, int>> bfPareto;
            for (auto [ms, c] : outcomes) {
                if (bfPareto.empty() || c < bfPareto.back().second) {
                    if (!bfPareto.empty() && bfPareto.back().first == ms)
                        bfPareto.back().second = c;
                    else
                        bfPareto.emplace_back(ms, c);
                }
            }

            std::string json = "{\"tasks\":[";
            for (int v = 0; v < n; ++v) {
                if (v)
                    json += ",";
                json += "{\"id\":\"t" + std::to_string(v) + "\",\"after\":[";
                for (std::size_t k = 0; k < preds[v].size(); ++k) {
                    if (k)
                        json += ",";
                    json += "\"t" + std::to_string(preds[v][k]) + "\"";
                }
                json += "],\"modes\":[";
                for (std::size_t m = 0; m < tModes[v].size(); ++m) {
                    if (m)
                        json += ",";
                    json += "{\"name\":\"m" + std::to_string(m) + "\",\"duration\":" +
                            std::to_string(tModes[v][m].first) + ",\"cost\":" + std::to_string(tModes[v][m].second) +
                            "}";
                }
                json += "]}";
            }
            json += "]}";

            auto r = runPlan({ "optimize", "--pareto" }, json);
            auto j = parseJson(r.out);
            if (r.code != 0 || !j || j->get("status")->strOr() != "optimal" || !j->get("complete")->boolOr()) {
                ++mismatches;
                continue;
            }
            if (j->get("method")->strOr() == "sp-dp")
                ++spHits;
            else if (j->get("method")->strOr() == "dtctp-bnb")
                ++bnbHits;
            const auto& pts = j->get("points")->arrVal;
            if (pts.size() != bfPareto.size()) {
                ++mismatches;
                continue;
            }
            for (std::size_t i = 0; i < bfPareto.size(); ++i) {
                if (pts[i].get("makespan")->intOr(-1) != bfPareto[i].first ||
                    pts[i].get("totalCost")->intOr(-1) != bfPareto[i].second)
                    ++mismatches;
            }
        }
        CHECK(mismatches == 0 && spHits > 0 && bnbHits > 0);
    }
}

void planWhatifTests()
{
    // 1. False bottleneck vs true lock-serialized bottleneck + limitingChain resource handoff
    const std::string plan = R"({
        "workers": 2,
        "tasks": [
            {"id": "decoy", "duration": 50},
            {"id": "trainA", "duration": 30, "locks": ["gpu"]},
            {"id": "trainB", "duration": 30, "locks": ["gpu"]}
        ]
    })";
    {
        auto r = runPlan({ "whatif" }, plan);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && r.err.empty() && j.has_value());
        if (j) {
            const auto* base = j->get("baseline");
            CHECK(base && base->get("makespan")->intOr() == 60);
            CHECK(base && base->get("cpmMakespan")->intOr() == 50);
            CHECK(base && base->get("contentionDelay")->intOr() == 10);
            CHECK(base && base->get("idleWorkerTime")->intOr() == 10); // 2*60 - 110 = 10

            const auto* chain = base ? base->get("limitingChain") : nullptr;
            CHECK(chain && chain->isArray() && chain->arrVal.size() == 2);
            if (chain && chain->arrVal.size() == 2) {
                CHECK(chain->arrVal[1].get("blockedBy")->strOr() == "resource");
                CHECK(chain->arrVal[1].get("resource")->strOr() == "gpu");
            }

            const auto* tl = j->get("taskLeverage");
            CHECK(tl && tl->isArray() && tl->arrVal.size() == 3);
            if (tl && tl->arrVal.size() == 3) {
                // trainA and trainB save 10 when halved (60 -> 50); decoy (longest task at 50!)
                // saves 0 even when zeroed!
                CHECK(tl->arrVal[0].get("halveSaved")->intOr() == 10);
                CHECK(tl->arrVal[1].get("halveSaved")->intOr() == 10);
                CHECK(tl->arrVal[2].get("id")->strOr() == "decoy");
                CHECK(tl->arrVal[2].get("halveSaved")->intOr() == 0);
                CHECK(tl->arrVal[2].get("zeroSaved")->intOr() == 0);
                CHECK(tl->arrVal[2].get("falseBottleneck")->boolOr() == true);
            }

            const auto* ll = j->get("lockLeverage");
            CHECK(ll && ll->isArray() && ll->arrVal.size() == 1);
            if (ll && ll->arrVal.size() == 1) {
                CHECK(ll->arrVal[0].get("name")->strOr() == "gpu");
                // With workers=2, decoy(50) + trainA(30) saturate both workers during [0,30), so
                // trainB(30) still finishes at 60 even without the gpu lock!
                CHECK(ll->arrVal[0].get("makespanSaved")->intOr() == 0);
            }
        }
        // With -j 3 workers, removing the gpu lock lets trainA and trainB run in parallel -> saves
        // 10 (60 -> 50)!
        auto r3 = runPlan({ "whatif", "-j", "3" }, plan);
        auto j3 = parseJson(r3.out);
        CHECK(r3.code == 0 && j3 && j3->get("lockLeverage")->arrVal.size() == 1 &&
              j3->get("lockLeverage")->arrVal[0].get("makespanSaved")->intOr() == 10);
    }

    // 2. --trace JSONL overlay + explicit scenario (--drop-lock + --scale + --drop-edge + --workers-to) + validation
    {
        const std::string dir = makeTempDir();
        const std::string traceFile = dir + "trace.jsonl";
        writeFixture(traceFile, "{\"id\":\"a\",\"duration\":10}\n{\"id\":\"b\",\"duration\":40}\n{\"id\":\"c\",\"duration\":20}\n");

        const std::string dag = R"({
            "workers": 1,
            "tasks": [
                {"id": "a", "duration": 1},
                {"id": "b", "after": ["a"], "duration": 1, "locks": ["io"]},
                {"id": "c", "after": ["a"], "duration": 1, "locks": ["io"]}
            ]
        })";

        auto r = runPlan({ "whatif", "--trace", traceFile, "--workers-to", "2", "--drop-lock", "io", "--scale", "b:50" }, dag);
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j.has_value());
        if (j) {
            // Baseline (-j 1 with trace 10+40+20): makespan = 70
            CHECK(j->get("baseline")->get("makespan")->intOr() == 70);
            // Scenario (workers=2, no io lock, b scaled 50% -> 20): a(10) + max(b(20), c(20)) = 30
            // -> saved 40!
            const auto* sc = j->get("scenario");
            CHECK(sc && sc->isObject());
            if (sc && sc->isObject()) {
                CHECK(sc->get("makespan")->intOr() == 30);
                CHECK(sc->get("makespanSaved")->intOr() == 40);
            }
        }

        // Unknown IDs / missing edges / bad locks fail loudly with exit 2
        CHECK(runPlan({ "whatif", "--scale", "missing:50" }, dag).code == 2);
        CHECK(runPlan({ "whatif", "--drop-lock", "nonexistent" }, dag).code == 2);
        CHECK(runPlan({ "whatif", "--drop-edge", "b->c" }, dag).code == 2);
        CHECK(runPlan({ "whatif", "--help" }).code == 0);
        CHECK(runPlan({ "whatif", "--text" }, plan).code == 0);

        removeAll(dir);
    }
}

// --- plan run: every task is this test binary's "plan-step" child, which records its start and end
// ---

std::string planQuote(std::string_view text)
{
    JsonWriter w;
    w.string(text);
    return w.text();
}

// One plan-step task. fields: more JSON members, each followed by a comma. writes: files the step
// writes, relative to the plan's directory.
std::string planStepJson(const std::string& dir, const std::string& id, int sleepMs, int exitCode,
                         const std::string& fields = {}, const std::vector<std::string>& writes = {})
{
    std::string run = "[" + planQuote(testExecutablePath()) + ",\"--child\",\"plan-step\"," + planQuote(dir) + "," +
                      planQuote(id) + ",\"" + std::to_string(sleepMs) + "\",\"" + std::to_string(exitCode) + "\"";
    for (const std::string& w : writes)
        run += "," + planQuote(w);
    return "{\"id\":" + planQuote(id) + "," + fields + "\"run\":" + run + "]}";
}

std::string planOf(const std::vector<std::string>& tasks)
{
    std::string text = "{\"tasks\":[";
    for (std::size_t i = 0; i < tasks.size(); ++i)
        text += (i ? "," : "") + tasks[i];
    return text + "]}";
}

PlanRunCapture runPlanArgs(const std::vector<std::string>& args)
{
    std::vector<std::string_view> views(args.begin(), args.end());
    return runPlan(std::span<const std::string_view>(views));
}

// The {start, end} steady-clock ns a plan-step wrote, or nothing when it did not run.
std::optional<std::pair<long long, long long>> planStepTimes(const std::string& dir, const std::string& name)
{
    auto text = readFile(dir + name + ".times");
    long long start = 0;
    long long end = 0;
    std::istringstream fields(text.value_or(""));
    if (!(fields >> start >> end))
        return std::nullopt;
    return std::make_pair(start, end);
}

void planClearTimes(const std::string& dir, std::initializer_list<const char*> names)
{
    std::error_code ec;
    for (const char* name : names)
        std::filesystem::remove(pathFromUtf8(dir + name + ".times"), ec);
}

// The most intervals open at once; one ending exactly when another starts does not overlap it.
int planMaxOverlap(const std::vector<std::pair<long long, long long>>& intervals)
{
    std::vector<std::pair<long long, int>> events;
    for (auto [s, e] : intervals) {
        events.emplace_back(s, 1);
        events.emplace_back(e, -1);
    }
    std::sort(events.begin(), events.end());
    int open = 0;
    int most = 0;
    for (auto [t, delta] : events) {
        open += delta;
        most = std::max(most, open);
    }
    return most;
}

// A task's field from a `plan run --json` summary, "" when absent.
std::string planRunField(const std::optional<JsonValue>& summary, std::string_view id, const char* field)
{
    const JsonValue* tasks = summary ? summary->get("tasks") : nullptr;
    for (std::size_t i = 0; tasks && i < tasks->arrVal.size(); ++i) {
        const JsonValue& t = tasks->arrVal[i];
        if (t.get("id")->strOr() == id && t.get(field))
            return t.get(field)->isString() ? std::string(t.get(field)->strOr()) : std::to_string(t.get(field)->intOr(-1));
    }
    return {};
}

// Kills pid at once, as Task Manager or kill -9 would: no signal handler or cleanup runs.
void planKillHard(unsigned long pid)
{
#ifdef _WIN32
    if (HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, pid)) {
        TerminateProcess(process, 1);
        CloseHandle(process);
    }
#else
    kill(static_cast<pid_t>(pid), SIGKILL);
#endif
}

bool planProcessGone(unsigned long pid)
{
#ifdef _WIN32
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process)
        return true;
    bool gone = WaitForSingleObject(process, 5000) == WAIT_OBJECT_0;
    CloseHandle(process);
    return gone;
#else
    for (int i = 0; i < 500; ++i) {
        if (kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
#endif
}

void planRunTests()
{
    // 1. Dispatch order at -j 1: least CPM latest start, then id (a, c, b, d; id order or the
    //    waves order would be a, b, c, d), and --dry-run reports that order and the waves without
    //    running anything.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "a", 0, 0, "\"duration\":1,"),
                                        planStepJson(dir, "b", 0, 0, "\"duration\":1,\"after\":[\"a\"],"),
                                        planStepJson(dir, "c", 0, 0, "\"duration\":5,\"after\":[\"a\"],"),
                                        planStepJson(dir, "d", 0, 0, "\"duration\":1,") }));
        auto dry = runPlanArgs({ "run", "--dry-run", "--json", planPath });
        auto dj = parseJson(dry.out);
        CHECK(dry.code == 0 && dj.has_value());
        if (dj) {
            std::string order;
            for (const JsonValue& v : dj->get("order")->arrVal)
                order += std::string(v.strOr()) + " ";
            CHECK(order == "a c b d ");
            CHECK(dj->get("waves")->arrVal.size() == 2 && dj->get("waves")->arrVal[0].arrVal.size() == 2 &&
                  dj->get("waves")->arrVal[0].arrVal[1].strOr() == "d");
            CHECK(dj->get("tasks")->arrVal[0].get("decision")->strOr() == "run");
        }
        CHECK(!planStepTimes(dir, "a") && !std::filesystem::exists(pathFromUtf8(planPath + ".run")));

        auto r = runPlanArgs({ "run", "-j", "1", planPath });
        CHECK(r.code == 0);
        std::vector<std::pair<long long, std::string>> starts;
        for (const char* id : { "a", "b", "c", "d" }) {
            auto t = planStepTimes(dir, id);
            CHECK(t.has_value());
            if (t)
                starts.emplace_back(t->first, id);
        }
        std::sort(starts.begin(), starts.end());
        std::string actual;
        for (const auto& s : starts)
            actual += s.second + " ";
        CHECK(actual == "a c b d ");
        CHECK(r.err.find("[4/4] ok") != std::string::npos);
        removeAll(dir);
    }

    // 2. -j 2 caps four 300 ms independent tasks at two at once (and uses both slots).
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "p1", 300, 0), planStepJson(dir, "p2", 300, 0),
                                        planStepJson(dir, "p3", 300, 0), planStepJson(dir, "p4", 300, 0) }));
        auto r = runPlanArgs({ "run", "-j", "2", planPath });
        CHECK(r.code == 0);
        std::vector<std::pair<long long, long long>> intervals;
        for (const char* id : { "p1", "p2", "p3", "p4" })
            if (auto t = planStepTimes(dir, id))
                intervals.push_back(*t);
        CHECK(intervals.size() == 4 && planMaxOverlap(intervals) == 2);
        removeAll(dir);
    }

    // 3. Tasks sharing lock L never overlap, while an unlocked task runs alongside them.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "l1", 150, 0, "\"locks\":[\"L\"],"),
                                        planStepJson(dir, "l2", 150, 0, "\"locks\":[\"L\"],"),
                                        planStepJson(dir, "l3", 150, 0, "\"locks\":[\"L\"],"),
                                        planStepJson(dir, "free", 450, 0) }));
        auto r = runPlanArgs({ "run", "-j", "4", planPath });
        CHECK(r.code == 0);
        std::vector<std::pair<long long, long long>> locked;
        for (const char* id : { "l1", "l2", "l3" })
            if (auto t = planStepTimes(dir, id))
                locked.push_back(*t);
        CHECK(locked.size() == 3 && planMaxOverlap(locked) == 1);
        auto free = planStepTimes(dir, "free");
        CHECK(free && planMaxOverlap({ *free, locked.empty() ? *free : locked[0] }) == 2);
        removeAll(dir);
    }

    // 4. A failure blocks its dependants; without --keep-going nothing new starts, with it the
    //    independent task still runs. Exit 3 either way.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "a", 0, 3, "\"duration\":10,"),
                                        planStepJson(dir, "b", 0, 0, "\"after\":[\"a\"],"),
                                        planStepJson(dir, "c", 0, 0, "\"duration\":1,") }));
        auto r = runPlanArgs({ "run", "-j", "1", "--json", planPath });
        auto j = parseJson(r.out);
        CHECK(r.code == 3);
        CHECK(planRunField(j, "a", "status") == "failed" && planRunField(j, "a", "exitCode") == "3");
        CHECK(planRunField(j, "b", "status") == "blocked" && planRunField(j, "c", "status") == "not-run");
        CHECK(!planStepTimes(dir, "b") && !planStepTimes(dir, "c"));
        CHECK(r.err.find("failed a (exit code 3") != std::string::npos && r.err.find("; log: ") != std::string::npos);

        auto k = runPlanArgs({ "run", "-j", "1", "--keep-going", "--json", planPath });
        auto kj = parseJson(k.out);
        CHECK(k.code == 3);
        CHECK(planRunField(kj, "b", "status") == "blocked" && planRunField(kj, "c", "status") == "ok");
        CHECK(!planStepTimes(dir, "b") && planStepTimes(dir, "c"));
        // The failed step's stdout went to its log.
        const JsonValue* tasks = kj ? kj->get("tasks") : nullptr;
        CHECK(tasks && readFile(std::string(tasks->arrVal[0].get("log")->strOr())).value_or("") == "step a\n");
        removeAll(dir);
    }

    // 5. timeoutMs kills the task's whole process tree: the child and the grandchild it started.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        const std::string pidFile = dir + "grandchild.pid";
        writeFixture(planPath, "{\"tasks\":[{\"id\":\"t\",\"timeoutMs\":1500,\"run\":[" + planQuote(testExecutablePath()) +
                                   ",\"--child\",\"plan-tree\"," + planQuote(pidFile) + "]}]}");
        auto started = std::chrono::steady_clock::now();
        auto r = runPlanArgs({ "run", "--json", planPath });
        auto elapsed = std::chrono::steady_clock::now() - started;
        auto j = parseJson(r.out);
        CHECK(r.code == 3 && planRunField(j, "t", "status") == "timeout");
        CHECK(elapsed < std::chrono::seconds(20));
        auto pidText = readFile(pidFile);
        CHECK(pidText.has_value());
        if (pidText)
            CHECK(planProcessGone(std::stoul(*pidText)));
        removeAll(dir);
    }

    // 5b. Killing forge itself (no cleanup runs) takes its running task and the task's grandchild with
    //     it, within a bounded time. No timeoutMs: the kill-with-parent guard is independent of it.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        const std::string pidFile = dir + "grandchild.pid";
        const std::string forgePidFile = dir + "forge.pid";
        writeFixture(planPath, "{\"tasks\":[{\"id\":\"t\",\"run\":[" + planQuote(testExecutablePath()) +
                                   ",\"--child\",\"plan-tree\"," + planQuote(pidFile) + "]}]}");
        std::thread forge([&] {
            (void)runProcess(testExecutablePath(),
                             std::vector<std::string>{ "--child", "plan-run", forgePidFile, "run", planPath }, "");
        });
        auto waitFile = [](const std::string& path) {
            for (int i = 0; i < 1000 && readFile(path).value_or("").empty(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return readFile(path);
        };
        auto forgePid = waitFile(forgePidFile);
        auto grandchildPid = waitFile(pidFile);
        auto taskPid = waitFile(pidFile + ".self");
        CHECK(forgePid && grandchildPid && taskPid);
        if (forgePid && grandchildPid && taskPid) {
            planKillHard(std::stoul(*forgePid));
            CHECK(planProcessGone(std::stoul(*taskPid)));
            CHECK(planProcessGone(std::stoul(*grandchildPid)));
            planKillHard(std::stoul(*taskPid));
            planKillHard(std::stoul(*grandchildPid));
        } else if (forgePid) {
            planKillHard(std::stoul(*forgePid));
        }
        forge.join();
        removeAll(dir);
    }

    // 5c. A task that exits on its own leaves its descendants alone: the kill-with-parent guard only
    //     acts when forge dies first.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        const std::string pidFile = dir + "grandchild.pid";
        writeFixture(planPath, "{\"tasks\":[{\"id\":\"t\",\"run\":[" + planQuote(testExecutablePath()) +
                                   ",\"--child\",\"plan-tree\"," + planQuote(pidFile) + ",\"leave\"]}]}");
        auto r = runPlanArgs({ "run", "--json", planPath });
        CHECK(r.code == 0 && planRunField(parseJson(r.out), "t", "status") == "ok");
        auto pidText = readFile(pidFile);
        CHECK(pidText.has_value());
        if (pidText) {
            const unsigned long pid = std::stoul(*pidText);
            CHECK(!planProcessGone(pid));
            planKillHard(pid);
        }
        removeAll(dir);
    }

    // 6. Content-hash skipping: skipped while argv, inputs and outputs are unchanged; rerun when an
    //    input's bytes change, an output disappears, or a file joins an input glob.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        writeFixture(planPath, planOf({ planStepJson(dir, "gen", 0, 0, "\"inputs\":[\"in/*.txt\"],\"outputs\":[\"out/gen.txt\"],",
                                                     { "out/gen.txt" }) }));
        std::filesystem::create_directories(pathFromUtf8(dir + "in"));
        writeFixture(dir + "in/a.txt", "one");
        auto runGen = [&] {
            planClearTimes(dir, { "gen" });
            auto r = runPlanArgs({ "run", "--json", planPath });
            return planRunField(parseJson(r.out), "gen", "status") + (planStepTimes(dir, "gen") ? "+ran" : "");
        };
        CHECK(runGen() == "ok+ran");
        CHECK(runGen() == "skipped");
        auto dry = runPlanArgs({ "run", "--dry-run", planPath });
        CHECK(dry.code == 0 && dry.out.find("gen  skip") != std::string::npos);
        writeFixture(dir + "in/a.txt", "two");
        CHECK(runGen() == "ok+ran");
        std::filesystem::remove(pathFromUtf8(dir + "out/gen.txt"));
        CHECK(runGen() == "ok+ran");
        writeFixture(dir + "in/b.txt", "new");
        CHECK(runGen() == "ok+ran");
        CHECK(runGen() == "skipped");

        // An input pattern that matches nothing fails the task instead of hashing nothing.
        writeFixture(planPath, planOf({ planStepJson(dir, "gen", 0, 0, "\"inputs\":[\"in/*.c\"],\"outputs\":[],") }));
        auto missing = runPlanArgs({ "run", "--json", planPath });
        CHECK(missing.code == 3 && missing.out.find("matches no file") != std::string::npos);
        removeAll(dir);
    }

    // 7. A run's --trace feeds straight into whatif --trace: chain x -> y, so the whatif baseline
    //    makespan is the sum of the two observed durations.
    {
        const std::string dir = makeTempDir();
        const std::string planPath = dir + "plan.json";
        const std::string tracePath = dir + "trace.jsonl";
        writeFixture(planPath, planOf({ planStepJson(dir, "x", 50, 0), planStepJson(dir, "y", 100, 0, "\"after\":[\"x\"],") }));
        auto r = runPlanArgs({ "run", "--trace", tracePath, planPath });
        CHECK(r.code == 0);
        std::int64_t sum = 0;
        const std::string traceText = readFile(tracePath).value_or("");
        for (std::string_view line : splitLines(traceText)) {
            if (auto row = parseJson(line); row && row->get("duration"))
                sum += row->get("duration")->intOr();
        }
        CHECK(sum >= 150);
        auto w = runPlanArgs({ "whatif", "--trace", tracePath, planPath });
        auto wj = parseJson(w.out);
        CHECK(w.code == 0 && wj && wj->get("baseline")->get("makespan")->intOr() == sum);
        removeAll(dir);
    }

    // 8. The run fields: other subcommands ignore them and --reduce keeps them; malformed ones and
    //    a stdin plan without --state-dir are rejected.
    {
        const std::string plan = R"({"tasks":[{"id":"a","run":["x","-y"],"inputs":["i"],"outputs":["o"],"timeoutMs":5},
                                              {"id":"b","after":["a"]}]})";
        CHECK(runPlan({ "waves" }, plan).code == 0);
        auto reduced = parseJson(runPlan({ "check", "--reduce" }, plan).out);
        CHECK(reduced && reduced->get("tasks")->arrVal[0].get("run")->arrVal.size() == 2 &&
              reduced->get("tasks")->arrVal[0].get("timeoutMs")->intOr() == 5);
        CHECK(runPlan({ "waves" }, R"({"tasks":[{"id":"a","run":["x"],"inputs":["i"]}]})").code == 2);
        CHECK(runPlan({ "waves" }, R"({"tasks":[{"id":"a","run":[]}]})").code == 2);
        CHECK(runPlan({ "waves" }, R"({"tasks":[{"id":"a","run":["x"],"timeoutMs":0}]})").code == 2);
        CHECK(runPlan({ "waves" }, R"({"tasks":[{"id":"a","timeoutMs":10}]})").code == 2);
        CHECK(runPlan({ "run" }, plan).code == 2);
        CHECK(runPlan({ "run", "--help" }).code == 0);
    }
}

} // namespace

int runPlanTests()
{
    int before = checks, failedBefore = failures;
    planStrictSchemaAndArithmetic();
    planCheckWavesAndCriticalOracles();
    planCutOracleAndEdgeCases();
    planScheduleOracleAndScale();
    planOptimizeOracleAndWorkflow();
    planSchedulePinTests();
    planDiffTests();
    planMcfCrashTests();
    planParetoTests();
    planWhatifTests();
    planRunTests();
    std::fprintf(stderr, "plan: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}

// --- forge deps & forge impact tests ---

namespace {

struct DepsRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

DepsRunCapture runDepsCmd(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    DepsRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    cap.code = runDepsWithIo(std::span<const std::string_view>(args.begin(), args.size()), out, err, io);
    return cap;
}

DepsRunCapture runImpactCmd(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    DepsRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = [stdinTty]() -> bool { return stdinTty; };
    cap.code = runImpactWithIo(std::span<const std::string_view>(args.begin(), args.size()), out, err, io);
    return cap;
}

DepsRunCapture runPlanForDeps(std::initializer_list<std::string_view> args, std::string stdinText)
{
    DepsRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io;
    io.readStdin = [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; };
    io.stdinIsTty = []() -> bool { return false; };
    cap.code = runPlanWithIo(std::span<const std::string_view>(args.begin(), args.size()), out, err, io);
    return cap;
}

void depsEnsureDir(const std::string& baseDir, std::string_view relDir)
{
    std::string cur = baseDir;
    if (!cur.empty() && (cur.back() == '/' || cur.back() == '\\'))
        cur.pop_back();
    std::size_t pos = 0;
    while (pos < relDir.size()) {
        std::size_t slash = relDir.find('/', pos);
        if (slash == std::string_view::npos)
            slash = relDir.size();
        std::string_view part = relDir.substr(pos, slash - pos);
        if (!part.empty()) {
            cur += "/";
            cur.append(part);
            std::error_code ec;
            if (!std::filesystem::exists(pathFromUtf8(cur), ec))
                makeDirectory(cur);
        }
        pos = (slash == relDir.size()) ? slash : slash + 1;
    }
}

void depsWriteFile(const std::string& baseDir, std::string_view relPath, std::string_view content)
{
    std::size_t slash = relPath.rfind('/');
    if (slash != std::string_view::npos)
        depsEnsureDir(baseDir, relPath.substr(0, slash));
    std::string full = baseDir;
    if (!full.empty() && full.back() != '/' && full.back() != '\\')
        full += "/";
    full.append(relPath);
    writeFixture(full, content);
}

const JsonValue* depsFindNode(const JsonValue& doc, std::string_view file)
{
    const JsonValue* nodes = doc.get("nodes");
    if (nodes == nullptr || !nodes->isArray())
        return nullptr;
    for (const JsonValue& n : nodes->arrVal) {
        if (n.get("file") != nullptr && n.get("file")->strOr() == file)
            return &n;
    }
    return nullptr;
}

bool depsArrayHas(const JsonValue* arr, std::string_view target)
{
    if (arr == nullptr || !arr->isArray())
        return false;
    for (const JsonValue& v : arr->arrVal) {
        if (v.isString() && v.strVal == target)
            return true;
    }
    return false;
}

void depsCppParserAndCompileCommands()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    depsWriteFile(dir, "include/api.h", "#pragma once\n#include <vector>\n");
    depsWriteFile(dir, "quote_inc/local_q.h", "#pragma once\n");
    depsWriteFile(dir, "sys_inc/vendor.hpp", "#pragma once\n");
    depsWriteFile(dir, "cli_inc/extra.h", "#pragma once\n");
    depsWriteFile(dir, "src/util.h", "#pragma once\n#include \"api.h\"\n");
    depsWriteFile(dir, "src/main.cpp",
                  "// #include \"fake_line_comment.h\"\n"
                  "/*\n"
                  " #include \"fake_block_comment.h\"\n"
                  "*/\n"
                  "const char* a = \"#include \\\"fake_str.h\\\"\";\n"
                  "const char* b = R\"tag(\n"
                  "#include \"fake_raw.h\"\n"
                  ")tag\";\n"
                  "int digits = 1'000;\n"
                  "#include \"util.h\"\n"
                  "#include \"local_q.h\"\n"
                  "  #  include <vendor.hpp>\n"
                  "#include \"extra.h\"\n"
                  "#include <iostream>\n"
                  "#include \"missing_local.h\"\n"
                  "#define HDR \"util.h\"\n"
                  "#include HDR\n");
    depsWriteFile(dir, "src/cl_unit.cpp", "#include \"api.h\"\n#include <vendor.hpp>\n");

    // compile_commands.json testing GCC/Clang (-I, -iquote, -isystem) and cl-style (/I, /imsvc)
    JsonWriter cc;
    cc.beginArray()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/main.cpp")
        .key("arguments")
        .beginArray()
        .string("clang++")
        .string("-Iinclude")
        .string("-iquote")
        .string("quote_inc")
        .string("-isystem")
        .string("sys_inc")
        .string("-c")
        .string("src/main.cpp")
        .endArray()
        .endObject()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/cl_unit.cpp")
        .key("arguments")
        .beginArray()
        .string("clang-cl.exe")
        .string("/Iinclude")
        .string("/imsvc")
        .string("sys_inc")
        .string("/c")
        .string("src/cl_unit.cpp")
        .endArray()
        .endObject()
        .endArray();
    depsWriteFile(dir, "compile_commands.json", cc.text() + "\n");

    auto res = runDepsCmd({ "--root", root, "-I", "cli_inc" });
    CHECK(res.code == 0 && res.err.empty());
    auto doc = parseJson(res.out);
    CHECK(doc.has_value());
    if (doc) {
        CHECK(doc->get("stats")->get("compileCommandsUsed")->boolOr());
        CHECK(doc->get("stats")->get("dynamicImports")->intOr() == 1);

        const JsonValue* mainNode = depsFindNode(*doc, "src/main.cpp");
        CHECK(mainNode != nullptr);
        if (mainNode != nullptr) {
            CHECK(mainNode->get("language")->strOr() == "cpp");
            CHECK(mainNode->get("compileUnit")->boolOr());
            CHECK(mainNode->get("role")->strOr() == "entry");
            const JsonValue* deps = mainNode->get("deps");
            CHECK(depsArrayHas(deps, "src/util.h"));
            CHECK(depsArrayHas(deps, "quote_inc/local_q.h"));
            CHECK(depsArrayHas(deps, "sys_inc/vendor.hpp"));
            CHECK(depsArrayHas(deps, "cli_inc/extra.h"));
            CHECK(deps->arrVal.size() == 4);
            CHECK(depsArrayHas(mainNode->get("external"), "iostream"));
            CHECK(mainNode->get("dynamicImports")->intOr() == 1);
            const JsonValue* unres = mainNode->get("unresolved");
            CHECK(unres != nullptr && unres->arrVal.size() == 1);
            if (unres != nullptr && unres->arrVal.size() == 1) {
                CHECK(unres->arrVal[0].get("specifier")->strOr() == "missing_local.h");
                CHECK(unres->arrVal[0].get("line")->intOr() == 15);
            }
        }

        const JsonValue* clNode = depsFindNode(*doc, "src/cl_unit.cpp");
        CHECK(clNode != nullptr && clNode->get("compileUnit")->boolOr());
        if (clNode != nullptr) {
            CHECK(depsArrayHas(clNode->get("deps"), "include/api.h"));
            CHECK(depsArrayHas(clNode->get("deps"), "sys_inc/vendor.hpp"));
        }

        // include/api.h is shared by src/util.h and src/cl_unit.cpp -> fanIn 2 in sharedFiles
        const JsonValue* shared = doc->get("sharedFiles");
        CHECK(shared != nullptr && !shared->arrVal.empty());
        bool foundApiShared = false;
        if (shared != nullptr) {
            for (const JsonValue& sh : shared->arrVal) {
                if (sh.get("file")->strOr() == "include/api.h" && sh.get("fanIn")->intOr() == 2)
                    foundApiShared = true;
            }
        }
        CHECK(foundApiShared);
    }

    // --no-compile-commands disables compile_commands.json usage
    auto noDb = runDepsCmd({ "--root", root, "--no-compile-commands" });
    auto noDbDoc = parseJson(noDb.out);
    CHECK(noDb.code == 0 && noDbDoc && !noDbDoc->get("stats")->get("compileCommandsUsed")->boolOr());

    // Also verify "command" string fallback in compile_commands.json
    JsonWriter ccStr;
    ccStr.beginArray()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/main.cpp")
        .key("command")
        .string("clang++ -Iinclude -iquote quote_inc -isystem sys_inc -c src/main.cpp")
        .endObject()
        .endArray();
    depsWriteFile(dir, "cc_cmd.json", ccStr.text() + "\n");
    auto cmdRes = runDepsCmd({ "--root", root, "--compile-commands", "cc_cmd.json" });
    auto cmdDoc = parseJson(cmdRes.out);
    CHECK(cmdRes.code == 0 && cmdDoc && cmdDoc->get("stats")->get("compileCommandsUsed")->boolOr());
    if (cmdDoc) {
        const JsonValue* mainNode = depsFindNode(*cmdDoc, "src/main.cpp");
        CHECK(mainNode != nullptr && depsArrayHas(mainNode->get("deps"), "quote_inc/local_q.h"));
    }

    removeAll(dir);
}

void depsJsTsParserAndTsconfig()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    // JSONC tsconfig.json with // comments, /* */ comments, trailing commas, baseUrl, and paths
    depsWriteFile(dir, "tsconfig.json",
                  "{\n"
                  "  // JSONC line comment\n"
                  "  \"compilerOptions\": {\n"
                  "    /* block comment */\n"
                  "    \"baseUrl\": \"./src\",\n"
                  "    \"paths\": {\n"
                  "      \"@core/*\": [\"core/*\"],\n"
                  "      \"@exact\": [\"utils/index.ts\"],\n"
                  "    },\n"
                  "  },\n"
                  "}\n");

    depsWriteFile(dir, "src/core/math.ts", "export const add = (a: number, b: number) => a + b;\n");
    depsWriteFile(dir, "src/utils/index.ts", "export const util = () => 1;\n");
    depsWriteFile(dir, "src/side.js", "globalThis.ready = true;\n");
    depsWriteFile(dir, "src/lazy.tsx", "export const Lazy = () => null;\n");
    depsWriteFile(dir, "src/baseMod.ts", "export const baseVal = 42;\n");
    depsWriteFile(dir, "src/reexp.ts",
                  "export { add } from '@core/math';\n"
                  "export type { Foo } from './types';\n");
    depsWriteFile(dir, "src/types.d.ts", "export interface Foo { x: number; }\n");
    depsWriteFile(dir, "src/app.ts",
                  "// import './fake_comment'\n"
                  "/* require('./fake_block') */\n"
                  "const s1 = \"import './fake_str'\";\n"
                  "const r = /import 'fake_regex'/;\n"
                  "const tmpl = `hello ${1 + 2} import './fake_tmpl'`;\n"
                  "import { add } from '@core/math';\n"
                  "import type { Foo } from './types';\n"
                  "import './side';\n"
                  "import { util } from '@exact';\n"
                  "import { baseVal } from 'baseMod';\n"
                  "import { add as add2 } from './core/math.js';\n" // NodeNext .js -> .ts
                  "import React from 'react';\n"
                  "const cjs = require('./utils');\n"
                  "obj.require('./not_cjs');\n"
                  "const p1 = import('./lazy');\n"
                  "const p2 = import(dynamicName);\n"
                  "import './missing_rel';\n");

    auto res = runDepsCmd({ "--root", root });
    CHECK(res.code == 0 && res.err.empty());
    auto doc = parseJson(res.out);
    CHECK(doc.has_value());
    if (doc) {
        CHECK(doc->get("stats")->get("tsconfigUsed")->boolOr());
        const JsonValue* app = depsFindNode(*doc, "src/app.ts");
        CHECK(app != nullptr);
        if (app != nullptr) {
            const JsonValue* deps = app->get("deps");
            CHECK(depsArrayHas(deps, "src/core/math.ts"));
            CHECK(depsArrayHas(deps, "src/types.d.ts"));
            CHECK(depsArrayHas(deps, "src/side.js"));
            CHECK(depsArrayHas(deps, "src/utils/index.ts"));
            CHECK(depsArrayHas(deps, "src/baseMod.ts"));
            CHECK(depsArrayHas(deps, "src/lazy.tsx"));
            CHECK(deps->arrVal.size() == 6);
            CHECK(depsArrayHas(app->get("external"), "react"));
            CHECK(app->get("dynamicImports")->intOr() == 1);
            CHECK(app->get("unresolved")->arrVal.size() == 1);
            if (app->get("unresolved")->arrVal.size() == 1)
                CHECK(app->get("unresolved")->arrVal[0].get("specifier")->strOr() == "./missing_rel");
        }
        const JsonValue* typesNode = depsFindNode(*doc, "src/types.d.ts");
        CHECK(typesNode != nullptr && typesNode->get("role")->strOr() == "header");

        const JsonValue* reexp = depsFindNode(*doc, "src/reexp.ts");
        CHECK(reexp != nullptr && depsArrayHas(reexp->get("deps"), "src/core/math.ts") &&
              depsArrayHas(reexp->get("deps"), "src/types.d.ts"));
    }

    removeAll(dir);
}

void depsPythonParserAndResolution()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    depsWriteFile(dir, "src/pkg/__init__.py", "VERSION = '1.0'\n");
    depsWriteFile(dir, "src/pkg/core.py", "def run(): pass\n");
    depsWriteFile(dir, "src/pkg/helper.py", "def help_fn(): pass\n");
    depsWriteFile(dir, "src/pkg/sub/__init__.py", "");
    depsWriteFile(dir, "src/pkg/sub/worker.py",
                  "# import fake_comment\n"
                  "\"\"\"\n"
                  "import fake_docstring\n"
                  "from .fake_doc import x\n"
                  "\"\"\"\n"
                  "import os, sys as system\n"
                  "import extra_mod\n"
                  "from .. import (\n"
                  "    core,\n"
                  "    helper as h,\n"
                  ")\n"
                  "from .missing_rel import nope\n"
                  "import importlib\n"
                  "m1 = importlib.import_module('pkg.core')\n"
                  "m2 = __import__('os')\n");
    depsWriteFile(dir, "extra_py/extra_mod.py", "X = 1\n");
    depsWriteFile(dir, "tests/test_worker.py",
                  "from pkg.sub import worker\n"
                  "from pkg import core\n");

    auto res = runDepsCmd({ "--root", root, "--python-path", "extra_py" });
    CHECK(res.code == 0 && res.err.empty());
    auto doc = parseJson(res.out);
    CHECK(doc.has_value());
    if (doc) {
        const JsonValue* worker = depsFindNode(*doc, "src/pkg/sub/worker.py");
        CHECK(worker != nullptr);
        if (worker != nullptr) {
            CHECK(worker->get("language")->strOr() == "python");
            const JsonValue* deps = worker->get("deps");
            CHECK(depsArrayHas(deps, "src/pkg/core.py"));
            CHECK(depsArrayHas(deps, "src/pkg/helper.py"));
            CHECK(depsArrayHas(deps, "extra_py/extra_mod.py"));
            CHECK(deps->arrVal.size() == 3);
            CHECK(depsArrayHas(worker->get("external"), "os"));
            CHECK(depsArrayHas(worker->get("external"), "sys"));
            CHECK(depsArrayHas(worker->get("external"), "importlib"));
            CHECK(worker->get("dynamicImports")->intOr() == 2);
            CHECK(worker->get("unresolved")->arrVal.size() == 1);
            if (worker->get("unresolved")->arrVal.size() == 1)
                CHECK(worker->get("unresolved")->arrVal[0].get("specifier")->strOr() == ".missing_rel");
        }
        const JsonValue* testNode = depsFindNode(*doc, "tests/test_worker.py");
        CHECK(testNode != nullptr && testNode->get("role")->strOr() == "test" &&
              depsArrayHas(testNode->get("deps"), "src/pkg/sub/worker.py") &&
              depsArrayHas(testNode->get("deps"), "src/pkg/core.py"));
    }

    removeAll(dir);
}

void depsCyclesIgnoreFocusAndDeterminism()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    // 3-node SCC {a.h, b.h, c.h} with shortcut a->b->a (shortest cycle has length 2, not 3) plus
    // self-loop self.h -> self.h, plus linear leaf.cpp -> a.h, plus ignored file
    depsWriteFile(dir, ".gitignore", "ignored_dir/\n*.gen.h\n");
    depsWriteFile(dir, "ignored_dir/skip.cpp", "#include \"../a.h\"\n");
    depsWriteFile(dir, "auto.gen.h", "#pragma once\n");
    depsWriteFile(dir, "a.h", "#include \"b.h\"\n");
    depsWriteFile(dir, "b.h", "#include \"a.h\"\n#include \"c.h\"\n");
    depsWriteFile(dir, "c.h", "#include \"a.h\"\n");
    depsWriteFile(dir, "self.h", "#include \"self.h\"\n");
    depsWriteFile(dir, "leaf.cpp", "#include \"a.h\"\n");

    // 1. Default honors .gitignore and finds 2 cycles; --fail-on-cycle exits 1
    auto res = runDepsCmd({ "--root", root, "--fail-on-cycle" });
    CHECK(res.code == 1);
    auto doc = parseJson(res.out);
    CHECK(doc.has_value());
    if (doc) {
        CHECK(depsFindNode(*doc, "ignored_dir/skip.cpp") == nullptr);
        CHECK(depsFindNode(*doc, "auto.gen.h") == nullptr);
        const JsonValue* cycles = doc->get("cycles");
        CHECK(cycles != nullptr && cycles->arrVal.size() == 2);
        if (cycles != nullptr && cycles->arrVal.size() == 2) {
            // Cycle 0: {a.h, b.h, c.h}, shortest witness is a.h -> b.h -> a.h
            const JsonValue& c0 = cycles->arrVal[0];
            CHECK(c0.get("shortestInScc")->boolOr());
            CHECK(c0.get("nodes")->arrVal.size() == 3);
            const JsonValue* w0 = c0.get("cycle");
            CHECK(w0->arrVal.size() == 3 && w0->arrVal[0].strOr() == "a.h" &&
                  w0->arrVal[1].strOr() == "b.h" && w0->arrVal[2].strOr() == "a.h");
            // Cycle 1: self.h -> self.h
            const JsonValue& c1 = cycles->arrVal[1];
            const JsonValue* w1 = c1.get("cycle");
            CHECK(w1->arrVal.size() == 2 && w1->arrVal[0].strOr() == "self.h" && w1->arrVal[1].strOr() == "self.h");
        }
    }

    // 2. --no-ignore includes ignored files
    auto noIg = runDepsCmd({ "--root", root, "--no-ignore" });
    auto noIgDoc = parseJson(noIg.out);
    CHECK(noIg.code == 0 && noIgDoc && depsFindNode(*noIgDoc, "ignored_dir/skip.cpp") != nullptr &&
          depsFindNode(*noIgDoc, "auto.gen.h") != nullptr);

    // 3. --of with --depth 1 restricts subgraph accurately
    auto focused = runDepsCmd({ "--root", root, "--of", "leaf.cpp", "--depth", "1" });
    auto focDoc = parseJson(focused.out);
    CHECK(focused.code == 0 && focDoc && focDoc->get("summary")->get("nodes")->intOr() == 2 &&
          depsFindNode(*focDoc, "leaf.cpp") != nullptr && depsFindNode(*focDoc, "a.h") != nullptr &&
          depsFindNode(*focDoc, "b.h") == nullptr);

    // 4. --rdeps-of a.h finds leaf.cpp, b.h, c.h
    auto rdepsFoc = runDepsCmd({ "--root", root, "--rdeps-of", "a.h", "--depth", "1" });
    auto rdepsDoc = parseJson(rdepsFoc.out);
    CHECK(rdepsFoc.code == 0 && rdepsDoc && depsFindNode(*rdepsDoc, "leaf.cpp") != nullptr &&
          depsFindNode(*rdepsDoc, "b.h") != nullptr && depsFindNode(*rdepsDoc, "c.h") != nullptr &&
          depsFindNode(*rdepsDoc, "self.h") == nullptr);

    // 5. Thread-count determinism (--threads 1 == --threads 4)
    auto t1 = runDepsCmd({ "--root", root, "--threads", "1" });
    auto t4 = runDepsCmd({ "--root", root, "--threads", "4" });
    CHECK(t1.code == 0 && t4.code == 0 && t1.out == t4.out);

    removeAll(dir);
}

void impactBlastRadiusGitAndEmitPlan()
{
    std::string dir = makeTempDir();
    std::string root = dir;
    if (!root.empty() && (root.back() == '/' || root.back() == '\\'))
        root.pop_back();

    // Graph:
    //   core.h <- mid.cpp <- app.cpp (entry/compileUnit)
    //   core.h <- helper.cpp <- tests/app_test.cpp (test)
    //   mid.cpp <- tests/app_test.cpp (test)
    //   unrelated.cpp (not impacted)
    //   README.md (outsideGraph)
    depsWriteFile(dir, "src/core.h", "#pragma once\nint coreVal();\n");
    depsWriteFile(dir, "src/mid.h", "#pragma once\n#include \"core.h\"\n");
    depsWriteFile(dir, "src/mid.cpp", "#include \"mid.h\"\n");
    depsWriteFile(dir, "src/app.cpp", "#include \"mid.h\"\nint main() { return 0; }\n");
    depsWriteFile(dir, "src/helper.cpp", "#include \"core.h\"\n");
    depsWriteFile(dir, "tests/app_test.cpp", "#include \"../src/mid.h\"\n#include \"../src/helper.cpp\"\n");
    depsWriteFile(dir, "src/unrelated.cpp", "int ok() { return 1; }\n");
    depsWriteFile(dir, "README.md", "# Docs\n");

    JsonWriter cc;
    cc.beginArray()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/app.cpp")
        .key("arguments")
        .beginArray()
        .string("clang++")
        .string("-c")
        .string("src/app.cpp")
        .endArray()
        .endObject()
        .beginObject()
        .key("directory")
        .string(slashes(root))
        .key("file")
        .string("src/unrelated.cpp")
        .key("arguments")
        .beginArray()
        .string("clang++")
        .string("-c")
        .string("src/unrelated.cpp")
        .endArray()
        .endObject()
        .endArray();
    depsWriteFile(dir, "compile_commands.json", cc.text() + "\n");

    // 1. Direct vs transitive blast radius, exact via witness, outsideGraph, affectedTests/Targets
    {
        auto res = runImpactCmd({ "--root", root, "src/core.h", "README.md" });
        CHECK(res.code == 0 && res.err.empty());
        auto doc = parseJson(res.out);
        CHECK(doc.has_value());
        if (doc) {
            CHECK(doc->get("source")->strOr() == "paths");
            CHECK(depsArrayHas(doc->get("changed"), "src/core.h"));
            CHECK(depsArrayHas(doc->get("outsideGraph"), "README.md"));
            // Direct dependents of core.h: src/helper.cpp, src/mid.h
            const JsonValue* direct = doc->get("directlyAffected");
            CHECK(direct != nullptr && direct->arrVal.size() == 2);
            // Transitive dependents: src/app.cpp (d=2), src/mid.cpp (d=2), tests/app_test.cpp (d=2)
            const JsonValue* trans = doc->get("transitivelyAffected");
            CHECK(trans != nullptr && trans->arrVal.size() == 3);
            // Verify shortest via witness for src/app.cpp: [src/core.h, src/mid.h, src/app.cpp]
            bool checkedAppVia = false;
            if (trans != nullptr) {
                for (const JsonValue& e : trans->arrVal) {
                    if (e.get("file")->strOr() == "src/app.cpp") {
                        const JsonValue* via = e.get("via");
                        CHECK(e.get("distance")->intOr() == 2 && via->arrVal.size() == 3 &&
                              via->arrVal[0].strOr() == "src/core.h" &&
                              via->arrVal[1].strOr() == "src/mid.h" &&
                              via->arrVal[2].strOr() == "src/app.cpp");
                        checkedAppVia = true;
                    }
                }
            }
            CHECK(checkedAppVia);
            CHECK(depsArrayHas(doc->get("affectedTests"), "tests/app_test.cpp"));
            CHECK(depsArrayHas(doc->get("affectedTargets"), "src/app.cpp"));
            CHECK(!depsArrayHas(doc->get("affectedTargets"), "src/unrelated.cpp"));
            CHECK(doc->get("summary")->get("totalImpacted")->intOr() == 6);
            CHECK(doc->get("summary")->get("totalNodes")->intOr() == 7);
            CHECK(!doc->get("truncated")->boolOr(true));
        }
    }

    // 2. --depth 1 stops at direct dependents; --limit 1 truncates display while keeping summary exact
    {
        auto d1 = runImpactCmd({ "--root", root, "--depth", "1", "src/core.h" });
        auto d1Doc = parseJson(d1.out);
        CHECK(d1.code == 0 && d1Doc && d1Doc->get("directlyAffected")->arrVal.size() == 2 &&
              d1Doc->get("transitivelyAffected")->arrVal.empty());

        auto lim = runImpactCmd({ "--root", root, "--limit", "1", "src/core.h" });
        auto limDoc = parseJson(lim.out);
        CHECK(lim.code == 0 && limDoc && limDoc->get("truncated")->boolOr() &&
              limDoc->get("directlyAffected")->arrVal.size() == 1 &&
              limDoc->get("transitivelyAffected")->arrVal.empty() &&
              limDoc->get("summary")->get("totalAffected")->intOr() == 5);
    }

    // 3. --stdin and TTY guard
    {
        auto tty = runImpactCmd({ "--root", root, "--stdin" }, "", true);
        CHECK(tty.code == 2 && tty.out.empty() && tty.err.find("terminal") != std::string::npos);

        auto piped = runImpactCmd({ "--root", root, "--stdin" }, "src/core.h\nREADME.md\n", false);
        auto pDoc = parseJson(piped.out);
        CHECK(piped.code == 0 && pDoc && pDoc->get("source")->strOr() == "stdin" &&
              depsArrayHas(pDoc->get("changed"), "src/core.h") &&
              depsArrayHas(pDoc->get("outsideGraph"), "README.md"));
    }

    // 4. Real git repo: --diff (unstaged + staged + untracked) and --base HEAD~1
    {
        makeRepository(root, { "src/core.h", "src/mid.h", "src/mid.cpp", "src/app.cpp", "src/helper.cpp", "tests/app_test.cpp", "src/unrelated.cpp", "README.md", "compile_commands.json" },
                       "init", __LINE__);
        // Commit 2 modifies src/unrelated.cpp
        depsWriteFile(dir, "src/unrelated.cpp", "int ok() { return 2; }\n");
        commitFiles(root, { "src/unrelated.cpp" }, "edit unrelated", __LINE__);

        // Verify --base HEAD~1 sees src/unrelated.cpp
        auto baseRes = runImpactCmd({ "--root", root, "--base", "HEAD~1" });
        auto baseDoc = parseJson(baseRes.out);
        CHECK(baseRes.code == 0 && baseDoc && baseDoc->get("source")->strOr() == "base" &&
              depsArrayHas(baseDoc->get("changed"), "src/unrelated.cpp") &&
              !depsArrayHas(baseDoc->get("changed"), "src/core.h"));

        // Working tree edits: modify src/core.h (unstaged), stage README.md, add untracked
        // src/new_mod.cpp
        depsWriteFile(dir, "src/core.h", "#pragma once\nint coreVal(); // edited\n");
        depsWriteFile(dir, "README.md", "# Updated Docs\n");
        runGit(root, { "-c", "core.autocrlf=false", "add", "README.md" }, __LINE__);
        depsWriteFile(dir, "src/new_mod.cpp", "#include \"core.h\"\n");

        auto diffRes = runImpactCmd({ "--root", root, "--diff" });
        auto diffDoc = parseJson(diffRes.out);
        CHECK(diffRes.code == 0 && diffDoc && diffDoc->get("source")->strOr() == "diff" &&
              depsArrayHas(diffDoc->get("changed"), "src/core.h") &&
              depsArrayHas(diffDoc->get("changed"), "src/new_mod.cpp") &&
              depsArrayHas(diffDoc->get("outsideGraph"), "README.md") &&
              depsArrayHas(diffDoc->get("affectedTests"), "tests/app_test.cpp"));

        // Default mode (no paths, no --diff) runs --diff automatically
        auto defRes = runImpactCmd({ "--root", root });
        CHECK(defRes.code == 0 && defRes.out == diffRes.out);
    }

    // 5. --emit-plan interoperability with forge plan (check, waves, schedule)
    {
        // Emit impact plan and validate through forge plan check, waves, and schedule
        auto impPlan = runImpactCmd({ "--root", root, "--emit-plan", "--lock-shared", "src/core.h" });
        CHECK(impPlan.code == 0 && impPlan.err.empty());
        auto chk = runPlanForDeps({ "check" }, impPlan.out);
        auto chkDoc = parseJson(chk.out);
        CHECK(chk.code == 0 && chkDoc && chkDoc->get("valid")->boolOr());

        auto wav = runPlanForDeps({ "waves" }, impPlan.out);
        auto wavDoc = parseJson(wav.out);
        CHECK(wav.code == 0 && wavDoc && wavDoc->get("waves")->arrVal.size() >= 2);
        // Bottom-up: src/core.h must be in wave 0 (ready first before dependents)
        if (wavDoc)
            CHECK(depsArrayHas(wavDoc->get("ready"), "src/core.h"));

        auto sch = runPlanForDeps({ "schedule", "-j", "2" }, impPlan.out);
        auto schDoc = parseJson(sch.out);
        CHECK(sch.code == 0 && schDoc && schDoc->get("status")->strOr() == "optimal");

        // Also test forge deps --emit-plan with a cycle (SCC collapsed) + --strict-acyclic +
        // --group-by dir
        depsWriteFile(dir, "cyc/x.h", "#include \"y.h\"\n");
        depsWriteFile(dir, "cyc/y.h", "#include \"x.h\"\n");
        depsWriteFile(dir, "cyc/user.cpp", "#include \"x.h\"\n");

        auto depsPlan = runDepsCmd({ "--root", root, "--emit-plan" });
        CHECK(depsPlan.code == 0 && depsPlan.err.empty());
        auto dChk = runPlanForDeps({ "check" }, depsPlan.out);
        auto dChkDoc = parseJson(dChk.out);
        CHECK(dChk.code == 0 && dChkDoc && dChkDoc->get("valid")->boolOr());
        // Collapsed SCC task ID should start with "scc:cyc/x.h"
        CHECK(depsPlan.out.find("\"scc:cyc/x.h\"") != std::string::npos);

        auto strictPlan = runDepsCmd({ "--root", root, "--emit-plan", "--strict-acyclic" });
        CHECK(strictPlan.code == 1 && strictPlan.out.empty() && strictPlan.err.find("cycle") != std::string::npos);

        auto dirPlan = runDepsCmd({ "--root", root, "--emit-plan", "--group-by", "dir", "--direction", "top-down" });
        CHECK(dirPlan.code == 0 && dirPlan.err.empty());
        auto dirChk = runPlanForDeps({ "check" }, dirPlan.out);
        CHECK(dirChk.code == 0 && parseJson(dirChk.out)->get("valid")->boolOr());
    }

    // 6. --text, --mermaid, --help, and CLI error handling
    {
        auto dHelp = runDepsCmd({ "--help" });
        CHECK(dHelp.code == 0 && dHelp.err.empty() && dHelp.out.starts_with("usage: forge deps"));
        auto iHelp = runImpactCmd({ "--help" });
        CHECK(iHelp.code == 0 && iHelp.err.empty() && iHelp.out.starts_with("usage: forge impact"));

        auto dText = runDepsCmd({ "--root", root, "--text" });
        CHECK(dText.code == 0 && dText.out.find("forge deps") != std::string::npos &&
              dText.out.find("Cycles:") != std::string::npos);
        auto dMer = runDepsCmd({ "--root", root, "--mermaid" });
        CHECK(dMer.code == 0 && dMer.out.starts_with("graph TD\n") && dMer.out.find(" --> ") != std::string::npos);

        auto iText = runImpactCmd({ "--root", root, "--text", "src/core.h" });
        CHECK(iText.code == 0 && iText.out.find("forge impact") != std::string::npos &&
              iText.out.find("Affected Tests:") != std::string::npos);
        auto iMer = runImpactCmd({ "--root", root, "--mermaid", "src/core.h" });
        CHECK(iMer.code == 0 && iMer.out.starts_with("graph TD\n") &&
              iMer.out.find("classDef changed") != std::string::npos);

        // CLI errors -> exit 2, empty stdout, named stderr
        CHECK(runDepsCmd({ "--bogus" }).code == 2);
        CHECK(runDepsCmd({ "--lang", "cobol" }).code == 2);
        CHECK(runDepsCmd({ "--text", "--mermaid" }).code == 2);
        CHECK(runDepsCmd({ "--direction", "sideways" }).code == 2);
        CHECK(runDepsCmd({ "--group-by", "module" }).code == 2);
        CHECK(runImpactCmd({ "--bogus" }).code == 2);
        CHECK(runImpactCmd({ "--diff", "--base", "HEAD" }).code == 2);
        CHECK(runImpactCmd({ "--diff", "src/core.h" }).code == 2);
        CHECK(runImpactCmd({ "--stdin", "src/core.h" }).code == 2);

        // Bad root -> exit 1
        auto badRoot = runDepsCmd({ "--root", root + "/does_not_exist_xyz" });
        CHECK(badRoot.code == 1 && badRoot.out.empty() && badRoot.err.find("does not exist") != std::string::npos);
        auto badImpactRoot = runImpactCmd({ "--root", root + "/does_not_exist_xyz", "a.cpp" });
        CHECK(badImpactRoot.code == 1 && badImpactRoot.out.empty());
    }

    removeAll(dir);
}

} // namespace

int runDepsTests()
{
    int before = checks, failedBefore = failures;
    depsCppParserAndCompileCommands();
    depsJsTsParserAndTsconfig();
    depsPythonParserAndResolution();
    depsCyclesIgnoreFocusAndDeterminism();
    impactBlastRadiusGitAndEmitPlan();
    std::fprintf(stderr, "deps: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}

int runLlvmCommandTests(std::string_view command)
{
    const int before = failures;
    failures += command == "tidy" ? runTidyTests() : runOptTests();
    const std::string dir = makeTempDir();
    std::filesystem::create_directory(pathFromUtf8(dir + "src"));
    std::filesystem::create_directory(pathFromUtf8(dir + "objects"));
    const std::string file = dir + "src/unit with spaces.cpp";
    const std::string shared = dir + "src/shared.h";
    const std::string changedHeader = dir + "src/changed[1].h";
    constexpr std::string_view sharedSource = "int* shared = 0;\n";
    std::string source = "extern int helper(int);\n"
                         "int sample(int n) { int* p = 0; return helper(n) + (p != 0); }\n";
    if (command == "tidy") {
        writeFixture(shared, sharedSource);
        writeFixture(changedHeader, "int* changed = nullptr;\n");
        writeFixture(dir + "src/system.h", "#pragma clang system_header\nint* systemValue = 0;\n");
        source.insert(0, "#include \"shared.h\"\n#include \"changed[1].h\"\n#include \"system.h\"\n");
    }
    writeFixture(file, "int sample(int n) { return n; }\n");
    makeRepository(dir, { "src" }, "initial", __LINE__);
    writeFixture(file, source);
    if (command == "tidy")
        writeFixture(changedHeader, "int* changed = 0;\n");
    commitFiles(dir, { "src" }, "new body", __LINE__);

    JsonWriter db;
    db.beginArray().beginObject().key("directory").string(slashes(dir + "objects")).key("file").string("../src/unit with spaces.cpp").key("arguments").beginArray();
#ifdef _WIN32
    if (command == "tidy")
        db.string("clang-cl").string("/WX").string("/c");
    else
#endif
        db.string("clang++").string("-c").string("-MD").string("-MF").string("original.d").string("-o").string("original.o");
    db.string("../src/unit with spaces.cpp").endArray().endObject().endArray();
    writeFixture(dir + "compile_commands.json", db.text());
    writeFixture(dir + "src/.clang-tidy",
                 "Checks: '-*,modernize-use-nullptr'\nWarningsAsErrors: '*'\nUseColor: true\nSystemHeaders: true\n");

    withCurrentDirectory(dir + "src", [&] {
        const char* count = command == "tidy" ? "checked" : "units";
        auto selected = [&](const Result& result, int expected) {
            auto doc = parseJson(result.out);
            CHECK(doc && doc->get(count) && doc->get(count)->intOr(-1) == expected);
        };
        auto unchanged = runForge({ command });
        CHECK(unchanged.code == 0);
        selected(unchanged, 0);
        auto branch = runForge({ command, "--base", "HEAD^" });
        selected(branch, 1);
        if (command == "tidy") {
            CHECK(branch.code == 1);
            CHECK(branch.out.find("modernize-use-nullptr,-warnings-as-errors") != std::string::npos);
            CHECK(branch.out.find("src/unit with spaces.cpp") != std::string::npos);
            CHECK(branch.out.find("src/shared.h") != std::string::npos);
            CHECK(branch.out.find("src/system.h") == std::string::npos);
            auto system = runForge({ "tidy", "unit with spaces.cpp", "--system-headers" });
            CHECK(system.code == 1 && system.out.find("src/system.h") != std::string::npos);
            auto scoped = runForge({ "tidy", "--base", "HEAD^", "--only-targets", "--text" });
            CHECK(scoped.code == 1 && scoped.out.find("src/changed[1].h") != std::string::npos);
            CHECK(scoped.out.find("src/shared.h") == std::string::npos);
            CHECK(scoped.out.find("modernize-use-nullptr: 3") != std::string::npos);
            auto named = runForge({ "tidy", "unit with spaces.cpp", "--only-targets" });
            CHECK(named.code == 1 && named.out.find("src/changed[1].h") == std::string::npos);
            writeFixture(changedHeader, "int* changed = 0; // unstaged edit\n");
            auto worktree = runForge({ "tidy", "unit with spaces.cpp", "--only-targets" });
            CHECK(worktree.code == 1 && worktree.out.find("src/changed[1].h") != std::string::npos);
            CHECK(readFile(file) == source);
            auto override = runForge({ "tidy", "unit with spaces.cpp", "--checks", "modernize-use-override" });
            CHECK(override.code == 0);
            auto invalid = runForge({ "tidy", "unit with spaces.cpp", "--checks", "does-not-exist" });
            CHECK(invalid.code == 2 && invalid.err.find("no checks enabled") != std::string::npos);
            auto fix = runForge({ "tidy", "--base", "HEAD^", "--only-targets", "--fix" });
            auto fixed = readFile(file);
            CHECK(fix.code == 1 && fixed && fixed->find("nullptr") != std::string::npos);
            auto fixedHeader = readFile(changedHeader);
            CHECK(fixedHeader && fixedHeader->find("nullptr") != std::string::npos);
            CHECK(readFile(shared) == sharedSource);

            writeFixture(shared, "#error failure in excluded header\n");
            commitFiles(dir, { "src/shared.h" }, "broken shared header", __LINE__);
            auto brokenHeader = runForge({ "tidy", "unit with spaces.cpp", "--only-targets" });
            CHECK(brokenHeader.code == 2 && brokenHeader.out.find("failure in excluded header") != std::string::npos);
        } else {
            CHECK(branch.code == 0);
            auto missed = runForge({ "opt", "unit with spaces.cpp", "--text", "--pass", "INLINE" });
            CHECK(missed.code == 0 && missed.out.find("missed [inline/NoDefinition]") != std::string::npos);
            CHECK(missed.out.find("src/unit with spaces.cpp:2:") != std::string::npos);
            CHECK(std::filesystem::is_empty(pathFromUtf8(dir + "objects")));
        }

        writeFixture(file, "#include \"missing.h\"\n");
        auto broken = runForge({ command });
        CHECK(broken.code == 2);
        CHECK((broken.out + broken.err).find("missing.h") != std::string::npos);
    });
    removeAll(dir);
    return failures == before ? 0 : 1;
}

int runLayoutCommandTests()
{
    const int before = failures;
    failures += runLayoutTests();

    const std::string dir = makeTempDir();
    std::filesystem::create_directory(pathFromUtf8(dir + "src"));
    std::filesystem::create_directory(pathFromUtf8(dir + "objects"));

    const std::string header = dir + "src/types.h";
    const std::string mainCpp = dir + "src/main.cpp";
    constexpr std::string_view headerSource =
        "#pragma once\n"
        "#include <cstddef>\n"
        "#include <cstdint>\n"
        "\n"
        "struct Shrinkable {\n"
        "    char a;\n"
        "    double b;\n"
        "    char c;\n"
        "};\n"
        "\n"
        "struct CacheBreaker {\n"
        "    char head;\n"
        "    std::uint64_t payload[7];\n"
        "    char tail;\n"
        "};\n"
        "\n"
        "struct HazardStruct {\n"
        "    char tag;\n"
        "    double val;\n"
        "    char flag;\n"
        "};\n"
        "\n"
        "struct DesignatedOnly {\n"
        "    char a;\n"
        "    double b;\n"
        "    char c;\n"
        "};\n"
        "\n"
        "struct CtorDep {\n"
        "    char a;\n"
        "    double b;\n"
        "    int c;\n"
        "    CtorDep(int x) : a(static_cast<char>(x)), b(static_cast<double>(a) + 1.0), c(x) {}\n"
        "};\n"
        "\n"
        "#pragma pack(push, 1)\n"
        "struct PackedWire {\n"
        "    char a;\n"
        "    double b;\n"
        "    char c;\n"
        "};\n"
        "#pragma pack(pop)\n"
        "\n"
        "extern \"C\" {\n"
        "struct ExternCStruct {\n"
        "    char a;\n"
        "    double b;\n"
        "    char c;\n"
        "};\n"
        "}\n"
        "\n"
        "struct AlignedCounter {\n"
        "    char flag;\n"
        "    alignas(64) int hot;\n"
        "    char tail;\n"
        "};\n"
        "\n"
        "class SplitAccessClass {\n"
        "public:\n"
        "    char a;\n"
        "private:\n"
        "    double b;\n"
        "public:\n"
        "    char c;\n"
        "};\n";

    constexpr std::string_view mainSource =
        "#include \"types.h\"\n"
        "\n"
        "static_assert(sizeof(HazardStruct) == 24);\n"
        "\n"
        "std::size_t exercise() {\n"
        "    HazardStruct h{ 'a', 1.5, 'b' };\n"
        "    auto [t, v, f] = h;\n"
        "    DesignatedOnly d{ .a = 'x', .b = 2.0, .c = 'y' };\n"
        "    DesignatedOnly empty{};\n"
        "    CtorDep cd(7);\n"
        "    Shrinkable s{};\n"
        "    CacheBreaker cb{};\n"
        "    PackedWire pw{};\n"
        "    ExternCStruct ec{};\n"
        "    AlignedCounter ac{};\n"
        "    SplitAccessClass sc{};\n"
        "    (void)t; (void)v; (void)f; (void)d; (void)empty; (void)cd;\n"
        "    (void)s; (void)cb; (void)pw; (void)ec; (void)ac; (void)sc;\n"
        "    return offsetof(HazardStruct, val);\n"
        "}\n";

    writeFixture(header, headerSource);
    writeFixture(mainCpp, mainSource);
    makeRepository(dir, { "src" }, "initial", __LINE__);

    JsonWriter db;
    db.beginArray().beginObject().key("directory").string(slashes(dir + "objects")).key("file").string("../src/main.cpp").key("arguments").beginArray();
#ifdef _WIN32
    db.string("clang-cl").string("/clang:-std=c++23").string("/W4").string("/WX").string("/c");
#else
    db.string("clang++").string("-std=c++23").string("-Wall").string("-Werror").string("-c");
#endif
    db.string("../src/main.cpp").endArray().endObject().endArray();
    writeFixture(dir + "compile_commands.json", db.text());

    auto findStruct = [](const JsonValue& doc, std::string_view name) -> const JsonValue* {
        const JsonValue* arr = doc.get("structs");
        if (!arr || !arr->isArray())
            return nullptr;
        for (const JsonValue& s : arr->arrVal) {
            if (s.get("name") && s.get("name")->strOr() == name)
                return &s;
        }
        return nullptr;
    };
    auto hasHazard = [](const JsonValue& rec, std::string_view kind, std::string_view substr = {}) -> bool {
        const JsonValue* hz = rec.get("hazards");
        if (!hz || !hz->isArray())
            return false;
        for (const JsonValue& h : hz->arrVal) {
            if (h.get("kind") && h.get("kind")->strOr() == kind) {
                if (substr.empty() || (h.get("detail") && h.get("detail")->strOr().find(substr) != std::string_view::npos))
                    return true;
            }
        }
        return false;
    };

    withCurrentDirectory(dir + "src", [&] {
        // Default --all JSON check.
        auto res = runForge({ "layout", "--all" });
        CHECK(res.code == 0);
        auto doc = parseJson(res.out);
        CHECK(doc.has_value());
        if (doc) {
            CHECK(doc->get("units") && doc->get("units")->intOr(-1) == 1);
            CHECK(doc->get("analyzed") && doc->get("analyzed")->intOr(-1) >= 9);

            const JsonValue* shrink = findStruct(*doc, "Shrinkable");
            CHECK(shrink != nullptr);
            if (shrink) {
                CHECK(shrink->get("file")->strOr() == "src/types.h");
                CHECK(shrink->get("sizeBytes")->intOr(-1) == 24);
                CHECK(shrink->get("optimalSizeBytes")->intOr(-1) == 16);
                CHECK(shrink->get("savedBytes")->intOr(-1) == 8);
                CHECK(shrink->get("hazards")->arrVal.empty());
            }

            const JsonValue* cb = findStruct(*doc, "CacheBreaker");
            CHECK(cb != nullptr);
            if (cb) {
                CHECK(cb->get("sizeBytes")->intOr(-1) == 72);
                CHECK(cb->get("optimalSizeBytes")->intOr(-1) == 64);
                CHECK(cb->get("savedCacheLines")->intOr(-1) == 1);
            }

            const JsonValue* hz = findStruct(*doc, "HazardStruct");
            CHECK(hz != nullptr);
            if (hz) {
                CHECK(hasHazard(*hz, "positional-init", "3 elements"));
                CHECK(hasHazard(*hz, "structured-binding"));
                CHECK(hasHazard(*hz, "static-assert"));
                CHECK(hasHazard(*hz, "offsetof"));
            }

            const JsonValue* des = findStruct(*doc, "DesignatedOnly");
            CHECK(des != nullptr);
            if (des) {
                CHECK(!hasHazard(*des, "positional-init"));
            }

            const JsonValue* cd = findStruct(*doc, "CtorDep");
            CHECK(cd != nullptr);
            if (cd) {
                CHECK(hasHazard(*cd, "ctor-init-order", "reordering breaks init order"));
            }

            const JsonValue* ec = findStruct(*doc, "ExternCStruct");
            CHECK(ec != nullptr);
            if (ec) {
                CHECK(hasHazard(*ec, "extern-c"));
            }

            // PackedWire and SplitAccessClass (within-access) save 0B so they are excluded unless
            // --all-structs / --cross-access.
            CHECK(findStruct(*doc, "PackedWire") == nullptr);
            CHECK(findStruct(*doc, "SplitAccessClass") == nullptr);
        }

        // --all-structs includes PackedWire (with packed hazard) and AlignedCounter (with
        // explicit-alignas).
        auto allRes = runForge({ "layout", "--all", "--all-structs" });
        CHECK(allRes.code == 0);
        auto allDoc = parseJson(allRes.out);
        CHECK(allDoc.has_value());
        if (allDoc) {
            const JsonValue* pw = findStruct(*allDoc, "PackedWire");
            CHECK(pw != nullptr && pw->get("savedBytes")->intOr(-1) == 0 && hasHazard(*pw, "packed"));
            const JsonValue* ac = findStruct(*allDoc, "AlignedCounter");
            CHECK(ac != nullptr && ac->get("alignBytes")->intOr(-1) == 64 && hasHazard(*ac, "explicit-alignas"));
            const JsonValue* sc = findStruct(*allDoc, "SplitAccessClass");
            CHECK(sc != nullptr && sc->get("savedBytes")->intOr(-1) == 0 && sc->get("crossAccessSavedBytes")->intOr(-1) == 8);
        }

        // --cross-access shrinks SplitAccessClass from 24B to 16B.
        auto crossRes = runForge({ "layout", "--all", "--cross-access" });
        CHECK(crossRes.code == 0);
        auto crossDoc = parseJson(crossRes.out);
        CHECK(crossDoc.has_value());
        if (crossDoc) {
            const JsonValue* sc = findStruct(*crossDoc, "SplitAccessClass");
            CHECK(sc != nullptr && sc->get("savedBytes")->intOr(-1) == 8 && sc->get("optimalSizeBytes")->intOr(-1) == 16);
        }

        // --text output includes header path, size delta, hazards, and suggested section.
        auto textRes = runForge({ "layout", "--all", "--text" });
        CHECK(textRes.code == 0);
        CHECK(textRes.out.find("src/types.h:") != std::string::npos);
        CHECK(textRes.out.find("24B -> 16B") != std::string::npos);
        CHECK(textRes.out.find("hazard [positional-init]") != std::string::npos);
        CHECK(textRes.out.find("suggested:") != std::string::npos);

        // Parse error exits 2.
        writeFixture(mainCpp, "#include \"no_such_header.h\"\n");
        auto broken = runForge({ "layout", "main.cpp" });
        CHECK(broken.code == 2);
        CHECK(broken.err.find("no_such_header.h") != std::string::npos);
    });

    removeAll(dir);
    return failures == before ? 0 : 1;
}

// forge traits end to end (traits design, "Verification"): one fixture per finding kind with a case
// that is reported and one that is not, every skip reason, the constructor field lists, an
// inconsistent record across two units, a C unit, and argument errors. Fixtures mix plain structs,
// classes with private members and constructors, namespaces, nested types and STL members.
int runTraitsCommandTests()
{
    const int before = failures;
    for (std::string_view bad : { "--jobs 0", "--bogus", "--class", "--all --changed" }) {
        std::vector<std::string_view> args{ "traits" };
        for (std::size_t start = 0; start < bad.size();) {
            std::size_t end = std::min(bad.find(' ', start), bad.size());
            args.push_back(bad.substr(start, end - start));
            start = end + 1;
        }
        Result r = runForge(args);
        CHECK(r.code == 2);
        CHECK(r.err.starts_with("forge traits: "));
    }
    CHECK(runForge({ "traits", "--help" }).out.starts_with("usage: forge traits"));

    const std::string dir = makeTempDir();
    writeFixture(dir + "shared.h",
                 "#pragma once\n"
                 "#include <memory>\n"
                 "#include <string>\n"
                 "#include <utility>\n"
                 "#include <vector>\n"
                 "\n"
                 "namespace shapes {\n"
                 "struct Logged {\n"
                 "    int id;\n"
                 "    std::string name;\n"
                 "    ~Logged() {}\n"
                 "};\n"
                 "struct Plain {\n"
                 "    int id;\n"
                 "    std::string name;\n"
                 "};\n"
                 "struct Holder {\n"
                 "    Logged inner;\n"
                 "    int y = 0;\n"
                 "};\n"
                 "struct Outer {\n"
                 "    Holder held;\n"
                 "};\n"
                 "struct Trivial {\n"
                 "    int a;\n"
                 "    Trivial() = default;\n"
                 "    Trivial(const Trivial&) = default;\n"
                 "    ~Trivial() = default;\n"
                 "};\n"
                 "} // namespace shapes\n"
                 "\n"
                 "struct AssignCopies {\n"
                 "    std::string s;\n"
                 "    AssignCopies() = default;\n"
                 "    AssignCopies(AssignCopies&&) = default;\n"
                 "    AssignCopies(const AssignCopies&) = default;\n"
                 "    AssignCopies& operator=(const AssignCopies&) = default;\n"
                 "};\n"
                 "\n"
                 "class Widget {\n"
                 "public:\n"
                 "    Widget() = default;\n"
                 "    Widget(const Widget&) = default;\n"
                 "    Widget(Widget&& other) : data(std::move(other.data)) {}\n"
                 "private:\n"
                 "    std::vector<int> data;\n"
                 "};\n"
                 "class WidgetNoexcept {\n"
                 "public:\n"
                 "    WidgetNoexcept() = default;\n"
                 "    WidgetNoexcept(const WidgetNoexcept&) = default;\n"
                 "    WidgetNoexcept(WidgetNoexcept&& other) noexcept : data(std::move(other.data)) {}\n"
                 "private:\n"
                 "    std::vector<int> data;\n"
                 "};\n"
                 "struct WidgetHolder {\n"
                 "    Widget w;\n"
                 "};\n"
                 "struct MoveOnly {\n"
                 "    std::unique_ptr<int> p;\n"
                 "    MoveOnly() = default;\n"
                 "    MoveOnly(MoveOnly&& other) : p(std::move(other.p)) {}\n"
                 "};\n"
                 "\n"
                 "struct Inner {\n"
                 "    double v;\n"
                 "    std::string label;\n"
                 "};\n"
                 "#define ZERO_FIELD(name) int name = 0;\n"
                 "struct Point {\n"
                 "    int x;\n"
                 "    int y = 0;\n"
                 "    ZERO_FIELD(z)\n"
                 "    unsigned flags : 4 = 1;\n"
                 "    unsigned mode : 4;\n"
                 "    Inner in;\n"
                 "};\n"
                 "struct Counted {\n"
                 "    int n;\n"
                 "};\n"
                 "class Config {\n"
                 "public:\n"
                 "    Config() : level(1) { ratio = 0.5; }\n"
                 "    int level;\n"
                 "    bool verbose;\n"
                 "    double ratio;\n"
                 "    std::string name;\n"
                 "};\n"
                 "\n"
                 "struct Registry {\n"
                 "    struct Entry {\n"
                 "        std::string key;\n"
                 "        ~Entry();\n"
                 "    };\n"
                 "    std::vector<Entry> entries;\n"
                 "};\n"
                 "\n"
                 "template <class T> struct Box {\n"
                 "    T value;\n"
                 "};\n"
                 "class Owner {\n"
                 "    struct Secret {\n"
                 "        int k;\n"
                 "        std::string s;\n"
                 "    };\n"
                 "    Secret secret;\n"
                 "public:\n"
                 "    Owner() = default;\n"
                 "};\n"
                 "\n"
                 "struct Switch {\n"
                 "    int id;\n"
                 "#ifdef WIDE\n"
                 "    std::string label;\n"
                 "#else\n"
                 "    int label;\n"
                 "#endif\n"
                 "};\n");
    writeFixture(dir + "a.cpp",
                 "#include \"shared.h\"\n"
                 "Registry::Entry::~Entry() = default;\n"
                 "struct { int a; } unnamedGlobal;\n"
                 "typedef struct { int a; } TypedefNamed;\n"
                 "int useAll() {\n"
                 "    struct Local { int w; };\n"
                 "    Local local{};\n"
                 "    shapes::Logged logged{};\n"
                 "    shapes::Logged stolen = std::move(logged);\n"
                 "    stolen = std::move(logged);\n"
                 "    shapes::Logged duplicate = logged;\n"
                 "    duplicate = stolen;\n"
                 "    shapes::Plain plain{};\n"
                 "    shapes::Plain moved = std::move(plain);\n"
                 "    shapes::Trivial trivial{};\n"
                 "    shapes::Trivial copied = std::move(trivial);\n"
                 "    const std::string label = \"x\";\n"
                 "    std::string taken = std::move(label);\n"
                 "    Point point;\n"
                 "    static Point zeroed;\n"
                 "    TypedefNamed named;\n"
                 "    Counted counted{};\n"
                 "    Config config;\n"
                 "    Point* heap = new Point;\n"
                 "    delete heap;\n"
                 "    return local.w + stolen.id + moved.id + copied.a + static_cast<int>(taken.size()) + point.y +\n"
                 "           counted.n + config.level + named.a;\n"
                 "}\n"
                 "// Renamed spells another type at the end of the unit (X11's `#define Status int`):\n"
                 "// the probe's alias compiles but names int, so only the USR check catches it.\n"
                 "struct Renamed { std::string s; ~Renamed() {} };\n"
                 "#define Renamed int\n");
    writeFixture(dir + "b.cpp", "#include \"shared.h\"\nint other() { Switch s{}; return s.id; }\n");
    writeFixture(dir + "c.c", "struct CPoint { int x; };\nint cfunc(void) { struct CPoint p = { 1 }; return p.x; }\n");
    auto writeDatabase = [&](std::vector<std::vector<std::string>> units) {
        JsonWriter db;
        db.beginArray();
        for (const std::vector<std::string>& arguments : units) {
            db.beginObject().key("directory").string(slashes(dir)).key("file").string(arguments.back()).key("arguments").beginArray();
            for (const std::string& argument : arguments)
                db.string(argument);
            db.endArray().endObject();
        }
        db.endArray();
        writeFixture(dir + "compile_commands.json", db.text());
    };
#ifdef _WIN32
    writeDatabase({ { "clang-cl", "/clang:-std=c++20", "/c", "a.cpp" },
                    { "clang-cl", "/clang:-std=c++20", "/DWIDE", "/c", "b.cpp" },
                    { "clang-cl", "/c", "c.c" } });
#else
    writeDatabase({ { "clang++", "-std=c++20", "-c", "a.cpp" },
                    { "clang++", "-std=c++20", "-DWIDE", "-c", "b.cpp" },
                    { "clang", "-c", "c.c" } });
#endif

    auto findings = [](const JsonValue& doc, std::string_view kind, std::string_view record, bool exact = true) {
        std::vector<const JsonValue*> found;
        if (const JsonValue* all = doc.get("findings"); all && all->isArray()) {
            for (const JsonValue& f : all->arrVal) {
                std::string_view name = f.get("record")->strOr();
                if (f.get("kind")->strOr() == kind && (exact ? name == record : name.find(record) != std::string_view::npos))
                    found.push_back(&f);
            }
        }
        return found;
    };
    auto hasCause = [](const JsonValue* finding, std::string_view kind, std::string_view name) {
        if (finding == nullptr)
            return false;
        for (const JsonValue& cause : finding->get("causes")->arrVal) {
            if (cause.get("kind")->strOr() == kind && cause.get("name")->strOr() == name)
                return true;
        }
        return false;
    };
    auto countCauses = [](const JsonValue* finding, std::string_view kind) {
        std::size_t count = 0;
        if (finding != nullptr) {
            for (const JsonValue& cause : finding->get("causes")->arrVal)
                count += cause.get("kind")->strOr() == kind;
        }
        return count;
    };
    auto findClass = [](const JsonValue& doc, std::string_view name) -> const JsonValue* {
        for (const JsonValue& c : doc.get("classes")->arrVal) {
            if (c.get("name")->strOr() == name)
                return &c;
        }
        return nullptr;
    };
    auto strings = [](const JsonValue* array) {
        std::vector<std::string> out;
        if (array != nullptr) {
            for (const JsonValue& s : array->arrVal)
                out.emplace_back(s.strOr());
        }
        return out;
    };

    withCurrentDirectory(dir, [&] {
        Result r = runForge({ "traits", "--all", "--jobs", "2", "--class", "Config", "--class", "Point", "--class", "shapes::Logged" });
        CHECK(r.code == 0);
        auto doc = parseJson(r.out);
        CHECK(doc.has_value());
        if (!doc)
            return;
        CHECK(doc->get("units")->intOr(-1) == 2);
        CHECK(doc->get("records")->intOr(-1) == 19);
        const JsonValue* skipped = doc->get("skipped");
        CHECK(skipped->get("cUnits")->intOr(-1) == 1);
        CHECK(skipped->get("template")->intOr(-1) == 1);
        CHECK(skipped->get("local")->intOr(-1) == 1);
        CHECK(skipped->get("unnamed")->intOr(-1) == 1);
        CHECK(skipped->get("unnameable")->intOr(-1) == 2);
        CHECK(findings(*doc, "move-copies", "Renamed").empty());
        CHECK(skipped->get("unnameableMemberTypes")->intOr(-1) == 1);
        CHECK(skipped->get("unnameableSites")->intOr(-1) == 0);

        // move-copies: a user-declared destructor suppresses the implicit move; an implicit move
        // whose member copies; one whose member's own implicit move copies; a nested type. Not:
        // rule of zero, trivially copyable, vector member.
        auto logged = findings(*doc, "move-copies", "shapes::Logged");
        CHECK(logged.size() == 1 && hasCause(logged[0], "destructor", "~Logged"));
        auto holder = findings(*doc, "move-copies", "shapes::Holder");
        CHECK(holder.size() == 1 && hasCause(holder[0], "field", "inner"));
        auto outer = findings(*doc, "move-copies", "shapes::Outer");
        CHECK(outer.size() == 1 && hasCause(outer[0], "field", "held"));
        CHECK(findings(*doc, "move-copies", "Registry::Entry").size() == 1);
        CHECK(findings(*doc, "move-copies", "shapes::Plain").empty());
        CHECK(findings(*doc, "move-copies", "shapes::Trivial").empty());
        CHECK(findings(*doc, "move-copies", "AssignCopies").empty());
        CHECK(doc->get("summary")->get("move-copies")->intOr(-1) == 4);

        // move-assign-copies: copy assignment and move constructor declared, move assignment not.
        auto assign = findings(*doc, "move-assign-copies", "AssignCopies");
        CHECK(assign.size() == 1 && hasCause(assign[0], "copy-assignment", "operator=") &&
              hasCause(assign[0], "move-constructor", "AssignCopies"));
        CHECK(findings(*doc, "move-assign-copies", "shapes::Plain").empty());
        CHECK(doc->get("summary")->get("move-assign-copies")->intOr(-1) == 5);

        // move-not-noexcept: a user-provided move without noexcept, and a member's. Not: noexcept,
        // or move-only (std::move_if_noexcept moves what cannot be copied).
        auto widget = findings(*doc, "move-not-noexcept", "Widget");
        CHECK(widget.size() == 1 && hasCause(widget[0], "move-constructor", "Widget"));
        CHECK(hasCause(findings(*doc, "move-not-noexcept", "WidgetHolder").at(0), "field", "w"));
        CHECK(findings(*doc, "move-not-noexcept", "WidgetNoexcept").empty());
        CHECK(findings(*doc, "move-not-noexcept", "MoveOnly").empty());
        CHECK(doc->get("summary")->get("move-not-noexcept")->intOr(-1) == 4);

        // indeterminate: Point's x, bit-field mode and in.v at two sites; not y, the macro-made z,
        // or the bit-field flags, which have initializers. Not: value-initialized Counted, Config's
        // user-provided constructor.
        auto point = findings(*doc, "indeterminate", "Point");
        CHECK(point.size() == 1 && hasCause(point[0], "field", "x") && hasCause(point[0], "field", "in.v") &&
              hasCause(point[0], "field", "mode") && !hasCause(point[0], "field", "y") && !hasCause(point[0], "field", "z") &&
              !hasCause(point[0], "field", "flags") && countCauses(point[0], "site") == 2);
        CHECK(findings(*doc, "indeterminate", "Counted").empty());
        CHECK(findings(*doc, "indeterminate", "Config").empty());
        CHECK(findings(*doc, "indeterminate", "TypedefNamed").size() == 1);
        CHECK(doc->get("summary")->get("indeterminate")->intOr(-1) == 2);

        // move-call-copies: std::move of a const std::string and of Logged (construction and
        // assignment). Not: Plain moves, Trivial is trivially copyable.
        auto calls = findings(*doc, "move-call-copies", "", false);
        CHECK(calls.size() == 3);
        auto loggedCalls = findings(*doc, "move-call-copies", "shapes::Logged");
        CHECK(loggedCalls.size() == 2 && hasCause(loggedCalls[0], "destructor", "~Logged"));
        CHECK(findings(*doc, "move-call-copies", "basic_string", false).size() == 1);
        CHECK(findings(*doc, "move-call-copies", "Plain").empty());
        CHECK(findings(*doc, "move-call-copies", "Trivial").empty());

        // inconsistent: WIDE changes Switch::label's type in b.cpp only.
        auto inconsistent = findings(*doc, "inconsistent", "Switch");
        CHECK(inconsistent.size() == 1 && inconsistent[0]->get("detail")->strOr().find("triviallyCopyable") != std::string_view::npos);
        CHECK(doc->get("summary")->get("inconsistent")->intOr(-1) == 1);

        CHECK(doc->get("classes")->arrVal.size() == 3);
        const JsonValue* config = findClass(*doc, "Config");
        CHECK(config && config->get("defaultConstructor")->strOr() == "user-provided");
        CHECK(config && strings(config->get("initializedOnlyByConstructor")) == std::vector<std::string>{ "level" });
        CHECK(config && strings(config->get("notInitializedByConstructor")) == std::vector<std::string>{ "verbose" });
        const JsonValue* pointClass = findClass(*doc, "Point");
        CHECK(pointClass && strings(pointClass->get("indeterminateFields")) == std::vector<std::string>({ "x", "mode", "in.v" }));
        CHECK(pointClass && pointClass->get("initializedOnlyByConstructor") == nullptr);
        const JsonValue* loggedClass = findClass(*doc, "shapes::Logged");
        CHECK(loggedClass && loggedClass->get("moveConstructs")->strOr() == "copy" &&
              !loggedClass->get("traits")->get("triviallyCopyable")->boolOr(true) &&
              loggedClass->get("traits")->get("copyConstructible")->boolOr(false));

        Result all = runForge({ "traits", "--all", "--all-records", "--jobs", "1" });
        auto allDoc = parseJson(all.out);
        CHECK(all.code == 0 && allDoc && allDoc->get("classes")->arrVal.size() == 19);
        CHECK(allDoc && allDoc->get("findings")->arrVal.size() == doc->get("findings")->arrVal.size());

        Result text = runForge({ "traits", "--all", "--text" });
        CHECK(text.code == 0);
        CHECK(text.out.find("move-copies: shapes::Logged: T(T&&) selects the copy constructor") != std::string::npos);
        CHECK(text.out.find("destructor ~Logged: user-declared") != std::string::npos);

        Result missing = runForge({ "traits", "--all", "--class", "Nope" });
        CHECK(missing.code == 2 && missing.err.find("Nope") != std::string::npos);

        writeFixture(dir + "a.cpp", "#include \"no_such_header.h\"\n");
        Result broken = runForge({ "traits", "a.cpp" });
        CHECK(broken.code == 2 && broken.err.find("no_such_header.h") != std::string::npos);

        // The first parse compiles; the probe's __is_nothrow_constructible instantiates a deferred
        // noexcept specification that fails in the header, outside the probe lines.
        writeFixture(dir + "b.cpp",
                     "template <class T> struct Fails {\n"
                     "    static_assert(sizeof(T) == 0, \"instantiated by the probe\");\n"
                     "    static constexpr bool value = true;\n"
                     "};\n"
                     "template <class T> struct Deferred {\n"
                     "    Deferred() = default;\n"
                     "    Deferred(Deferred&&) noexcept(Fails<T>::value) {}\n"
                     "};\n"
                     "struct UsesDeferred {\n"
                     "    Deferred<int> d;\n"
                     "};\n");
        Result probeFailure = runForge({ "traits", "b.cpp" });
        CHECK(probeFailure.code == 2 && probeFailure.err.find("outside its probe lines") != std::string::npos &&
              probeFailure.err.find("instantiated by the probe") != std::string::npos);

        // MSVC's STL from VS 17.10 on wraps namespace std in extern "C++" under C++20
        // (_USE_EXTERN_CXX_EVERYWHERE_FOR_STL), so std's semantic parent is a linkage spec, not the
        // unit. Declared here rather than included so the case does not depend on the local STL.
        writeFixture(dir + "b.cpp",
                     "extern \"C++\" {\n"
                     "namespace std {\n"
                     "template <class T> struct remove_reference { using type = T; };\n"
                     "template <class T> struct remove_reference<T&> { using type = T; };\n"
                     "template <class T> constexpr typename remove_reference<T>::type&& move(T&& t) noexcept\n"
                     "{\n"
                     "    return static_cast<typename remove_reference<T>::type&&>(t);\n"
                     "}\n"
                     "} // namespace std\n"
                     "}\n"
                     "struct Resource {\n"
                     "    Resource();\n"
                     "    Resource(const Resource&);\n"
                     "    ~Resource();\n"
                     "};\n"
                     "void use()\n"
                     "{\n"
                     "    Resource a;\n"
                     "    Resource b = std::move(a);\n"
                     "}\n");
        Result linkage = runForge({ "traits", "b.cpp" });
        auto linkageDoc = parseJson(linkage.out);
        CHECK(linkage.code == 0 && linkageDoc && findings(*linkageDoc, "move-call-copies", "Resource").size() == 1);
    });
    removeAll(dir);
    return failures == before ? 0 : 1;
}

#include "testsClean.inc"
#include "testsWatch.inc"

int runCleanTests()
{
    int before = failures;
    runCleanTestSuite();
    return failures == before ? 0 : 1;
}

int runWatchTests()
{
    int before = failures;
    runWatchTestSuite();
    return failures == before ? 0 : 1;
}

void benchAlternatesPairsAndGatesOnTheInterval()
{
    const std::string dir = makeTempDir();
    const std::string log = dir + "bench order.txt";
    const std::string worker = testExecutablePath();
    auto compare = [&](std::string_view a, std::string_view b) {
        return runForge({ "bench", "--runs", "4", "--warmup", "1", "--max-regression", "10",
                          "--", worker, "--child", "bench", log, "A", a,
                          "--vs", worker, "--child", "bench", log, "B", b });
    };
    auto checkReport = [&](const Result& result, bool regression, bool medianOverThreshold) {
        CHECK(result.code == (regression ? 3 : 0));
        CHECK(result.err.find("child stderr") == std::string::npos);
        auto report = parseJson(result.out);
        CHECK(report);
        if (!report)
            return;
        const auto* comparison = report->get("comparison");
        const auto* ci = comparison ? comparison->get("ci95_pct") : nullptr;
        const auto* gate = comparison ? comparison->get("regression") : nullptr;
        CHECK(gate && gate->isBool() && gate->boolVal == regression);
        CHECK(ci && ci->isArray() && ci->arrVal.size() == 2);
        if (ci && ci->arrVal.size() == 2) {
            double low = ci->arrVal.front().doubleOr();
            double high = ci->arrVal.back().doubleOr();
            const auto* estimate = comparison->get("median_change_pct");
            CHECK(estimate && low <= estimate->doubleOr() && estimate->doubleOr() <= high);
            CHECK(estimate && (estimate->doubleOr() > 10) == medianOverThreshold);
            CHECK((low > 10) == regression);
        }
        for (auto side : { "a", "b" }) {
            const auto* summary = report->get(side);
            const auto* samples = summary ? summary->get("samples_ms") : nullptr;
            CHECK(samples && samples->isArray() && samples->arrVal.size() == 4);
            if (!samples || samples->arrVal.size() != 4)
                continue;
            std::vector<double> sorted;
            for (const auto& sample : samples->arrVal)
                sorted.push_back(sample.doubleOr());
            std::sort(sorted.begin(), sorted.end());
            const auto* min = summary->get("min_ms");
            const auto* median = summary->get("median_ms");
            const auto* p95 = summary->get("p95_ms");
            CHECK(min && min->doubleOr() == sorted.front() && sorted.front() > 0);
            CHECK(median && median->doubleOr() == (sorted[1] + sorted[2]) / 2);
            CHECK(p95 && p95->doubleOr() == sorted.back());
        }
    };
    checkReport(compare("0", "180"), true, true);
    CHECK(readFile(log) == "ABABBAABBA");
    checkReport(compare("180", "0"), false, false);
    CHECK(readFile(log) == "ABABBAABBAABABBAABBA");
    const std::string mixed = dir + "bench mixed.txt";
    auto overlap = runForge({ "bench", "--runs", "4", "--warmup", "0", "--max-regression", "10",
                              "--", worker, "--child", "bench", mixed, "A", "0", "180",
                              "--vs", worker, "--child", "bench", mixed, "B", "180", "0" });
    checkReport(overlap, false, true);
    removeAll(dir);
}

void benchRejectsInvalidInputsAndStopsOnChildFailure()
{
    const std::string worker = testExecutablePath();
    const std::string dir = makeTempDir();
    const std::string missing = dir + "missing benchmark binary";
    for (auto args : std::vector<std::vector<std::string_view>>{
             { "bench", "--runs", "1", "--", worker, "--vs", worker },
             { "bench", "--max-regression", "nan", "--", worker, "--vs", worker },
             { "bench", "--", worker, "--vs" },
             { "bench", "--", worker, "--vs", worker, "--vs", worker } }) {
        auto bad = runForge(args);
        CHECK(bad.code == 2 && bad.out.empty() && bad.err.starts_with("forge bench:"));
    }
    auto failed = runForge({ "bench", "--warmup", "0", "--", worker, "--child", "echo", "7",
                             "--vs", missing });
    CHECK(failed.code == 1 && failed.out.empty() && failed.err.find("A exited with code 7") != std::string::npos);
    CHECK(failed.err.find("cannot start") == std::string::npos);
    auto noProgram = runForge({ "bench", "--warmup", "0", "--", missing, "--vs", worker });
    CHECK(noProgram.code == 1 && noProgram.out.empty() && noProgram.err.find("cannot start") != std::string::npos);

    auto checkPartial = [](const Result& result, std::size_t a, std::size_t b) {
        CHECK(result.code == 1 && result.err.find("cannot start") != std::string::npos);
        auto report = parseJson(result.out);
        CHECK(report);
        if (!report)
            return;
        const auto* pairs = report->get("pairs");
        CHECK(pairs && pairs->intOr(-1) == static_cast<std::int64_t>(std::min(a, b)));
        const auto* comparison = report->get("comparison");
        CHECK(comparison && comparison->isNull());
        for (auto [side, count] : { std::pair{ "a", a }, std::pair{ "b", b } }) {
            const auto* summary = report->get(side);
            const auto* samples = summary ? summary->get("samples_ms") : nullptr;
            CHECK(samples && samples->isArray() && samples->arrVal.size() == count);
            const auto* min = summary ? summary->get("min_ms") : nullptr;
            CHECK(min && (count == 0 ? min->isNull() : min->doubleOr() > 0));
        }
    };
    checkPartial(runForge({ "bench", "--warmup", "0", "--", worker, "--child", "echo", "0",
                            "--vs", missing }),
                 1, 0);

    const std::string copy = dir + "benchmark copy.exe";
    std::filesystem::copy_file(pathFromUtf8(worker), pathFromUtf8(copy));
    Result late;
    struct FailureFixture {
        std::string& err;
        const std::string& copy;
    } fixture{ late.err, copy };
    Sink removeBeforeSecondPair{ &fixture, [](void* ctx, std::string_view text) {
                                    auto& f = *static_cast<FailureFixture*>(ctx);
                                    f.err += text;
                                    if (text == "forge bench: pair 2/2 (B A)\n")
                                        CHECK(std::filesystem::remove(pathFromUtf8(f.copy)));
                                } };
    const std::string_view args[] = { "--runs", "2", "--warmup", "0", "--max-regression", "0",
                                      "--", worker, "--child", "echo", "0", "--vs", copy, "--child", "echo", "0" };
    late.code = benchCommand(args, Sink{ &late.out, writeString }, removeBeforeSecondPair);
    checkPartial(late, 1, 1);
    removeAll(dir);
}

int runBenchTests()
{
    int before = failures;
    benchAlternatesPairsAndGatesOnTheInterval();
    benchRejectsInvalidInputsAndStopsOnChildFailure();
    return failures == before ? 0 : 1;
}

Result runPackFixture(std::vector<std::string_view> args, std::string_view input)
{
    Result result;
    JsonIo io{ [=] { return std::string(input); }, [] { return false; } };
    result.code = runPackWithIo(args, Sink{ &result.out, writeString }, Sink{ &result.err, writeString }, io);
    return result;
}

void packKeepsGroupAssignmentsAcrossReorderedAndAddedRows()
{
    const std::string_view x = R"({"g":"x","id":1})";
    const std::string_view y = R"({"g":"y","id":2})";
    const std::string_view z = R"({"g":"z","id":3})";
    const std::string_view escaped = R"({"g":"\u0078","id":4})";
    const std::string_view numeric = R"({"g":1,"id":5})";
    const std::string_view text = R"({"g":"1","id":6})";
    const std::string argsText = "\xEF\xBB\xBF" + std::string(x) + "\r\n\r\n" + std::string(y) + "\n" + std::string(z);
    auto first = runPackFixture({ "--group", "g", "--ratios", "60:20:20" }, argsText);
    CHECK(first.code == 0);
    auto expected = [](std::string_view split, std::string_view record) {
        return "{\"split\":\"" + std::string(split) + "\",\"record\":" + std::string(record) + "}\n";
    };
    CHECK(first.out == expected("val", x) + expected("test", y) + expected("train", z));
    auto more = runPackFixture({ "--group", "g", "--ratios", "60:20:20" },
                               std::string(y) + "\n" + std::string(escaped) + "\n" + std::string(text) + "\n" + std::string(x) + "\n" + std::string(numeric) + "\n" + std::string(z));
    CHECK(more.code == 0);
    CHECK(more.out == expected("test", y) + expected("val", escaped) + expected("train", text) + expected("val", x) + expected("val", numeric) + expected("train", z));
}

void packUsesFirstFittingWindowAndDoesNotMixSplits()
{
    auto result = runPackFixture({ "--group", "g", "--ctx", "10", "--length-field", "n" },
                                 R"({"g":"z","n":2,"id":"first small"})"
                                 "\n"
                                 R"({"g":"z","n":8})"
                                 "\n"
                                 R"({"g":"y","n":1})"
                                 "\n"
                                 R"({"g":"z","n":7})"
                                 "\n"
                                 R"({"g":"z","n":4})"
                                 "\n"
                                 R"({"g":"z","n":2,"id":"second small"})"
                                 "\n"
                                 R"({"g":"z","n":5})"
                                 "\n");
    CHECK(result.code == 0);
    CHECK(result.out ==
          R"({"split":"train","tokens":10,"padding":0,"records":[{"g":"z","n":8},{"g":"z","n":2,"id":"first small"}]})"
          "\n"
          R"({"split":"train","tokens":9,"padding":1,"records":[{"g":"z","n":7},{"g":"z","n":2,"id":"second small"}]})"
          "\n"
          R"({"split":"train","tokens":9,"padding":1,"records":[{"g":"z","n":5},{"g":"z","n":4}]})"
          "\n"
          R"({"split":"val","tokens":1,"padding":9,"records":[{"g":"y","n":1}]})"
          "\n");
    auto single = runPackFixture({ "--ctx", "10" }, R"({"tokens":10,"id":9007199254740993})");
    CHECK(single.code == 0);
    CHECK(single.out == R"({"tokens":10,"padding":0,"records":[{"tokens":10,"id":9007199254740993}]})"
                        "\n");
}

void packRejectsInvalidRecordsWithoutPartialOutput()
{
    for (std::string_view invalid : { R"({"tokens":11,"g":"x"})", R"({"tokens":2.5,"g":"x"})",
                                      R"({"tokens":2,"g":"x","g":"y"})", R"({"tokens":2})", "{" }) {
        auto result = runPackFixture({ "--ctx", "10", "--group", "g" },
                                     "{\"tokens\":2,\"g\":\"x\"}\n\n" + std::string(invalid));
        CHECK(result.code == 1 && result.out.empty() && result.err.find("<stdin>:3:") != std::string::npos);
    }
    auto badRatio = runPackFixture({ "--group", "g", "--ratios", "80:10:9" }, "");
    CHECK(badRatio.code == 2 && badRatio.out.empty() && badRatio.err.find("--ratios") != std::string::npos);
}

int runPackTests()
{
    const int before = failures;
    packKeepsGroupAssignmentsAcrossReorderedAndAddedRows();
    packUsesFirstFittingWindowAndDoesNotMixSplits();
    packRejectsInvalidRecordsWithoutPartialOutput();
#ifdef _WIN32
    const auto exe = testExecutablePath();
    const auto forge = exe.substr(0, exe.find_last_of("/\\") + 1) + "forge.exe";
    auto piped = runProcess(forge, std::vector<std::string>{ "pack", "--ctx", "10" }, "{\"tokens\":2}\n\x1a\n");
    CHECK(piped && piped->exitCode == 1 && piped->out.empty() && piped->err.find("<stdin>:2:") != std::string::npos);
#endif
    return failures == before ? 0 : 1;
}

int runEvalTests()
{
    const int before = failures;
    const std::string dir = makeTempDir();
    const std::string basePath = dir + "base.jsonl";
    const std::string candPath = dir + "cand.jsonl";
    const std::string candShuffledPath = dir + "cand_shuffled.jsonl";

    const std::string baseJsonl =
        "{\"id\":\"q1\",\"doc\":\"d1\",\"cat\":\"math\",\"score\":1.0}\n"
        "{\"id\":\"q2\",\"doc\":\"d1\",\"cat\":\"math\",\"score\":1.0}\n"
        "{\"id\":\"q3\",\"doc\":\"d2\",\"cat\":\"code\",\"score\":1.0}\n"
        "{\"id\":4,\"doc\":\"d2\",\"cat\":\"code\",\"score\":1.0}\n"
        "{\"id\":\"4\",\"doc\":\"d3\",\"cat\":\"code\",\"score\":0.5}\n";

    // Candidate regresses across every cluster -> deterministic bootstrap CI strictly shows
    // regression
    const std::string candJsonl =
        "{\"id\":\"q1\",\"doc\":\"d1\",\"cat\":\"math\",\"score\":0.2}\n"
        "{\"id\":\"q2\",\"doc\":\"d1\",\"cat\":\"math\",\"score\":0.2}\n"
        "{\"id\":\"q3\",\"doc\":\"d2\",\"cat\":\"code\",\"score\":0.3}\n"
        "{\"id\":4,\"doc\":\"d2\",\"cat\":\"code\",\"score\":0.3}\n"
        "{\"id\":\"4\",\"doc\":\"d3\",\"cat\":\"code\",\"score\":0.1}\n";

    const std::string candShuffled =
        "{\"id\":\"4\",\"score\":0.1}\n"
        "{\"id\":4,\"score\":0.3}\n"
        "{\"id\":\"q2\",\"score\":0.2}\n"
        "{\"id\":\"q3\",\"score\":0.3}\n"
        "{\"id\":\"q1\",\"score\":0.2}\n";

    writeFixture(basePath, baseJsonl);
    writeFixture(candPath, candJsonl);
    writeFixture(candShuffledPath, candShuffled);

    // 1. Regression gate triggers exit 3, and candidate row reordering produces byte-identical JSON
    auto gatedFail = runForge({ "eval", "diff", "--group", "doc", "--slice", "cat", "--max-regression", "0.1",
                                basePath, candPath });
    CHECK(gatedFail.code == 3);
    auto reordered = runForge({ "eval", "--group", "doc", "--slice", "cat", "--max-regression", "0.1",
                                basePath, candShuffledPath });
    CHECK(reordered.code == 3 && reordered.out == gatedFail.out);
    if (auto j = parseJson(gatedFail.out)) {
        CHECK(j->get("examples")->intOr() == 5);
        CHECK(j->get("clusters")->intOr() == 3);
        CHECK(j->get("losses")->intOr() == 5 && j->get("wins")->intOr() == 0);
        CHECK(j->get("gate")->get("regression")->boolOr() == true);
        CHECK(j->get("slices")->arrVal.size() == 2);
        CHECK(j->get("regressions")->arrVal.size() == 5);
    }

    // 2. With --lower-is-better (e.g., loss/error), lower candidate scores are wins -> gate passes (exit 0)!
    auto lowerWins = runForge({ "eval", "--lower-is-better", "--max-regression", "0.05", basePath, candPath });
    CHECK(lowerWins.code == 0);
    if (auto j = parseJson(lowerWins.out)) {
        CHECK(j->get("wins")->intOr() == 5 && j->get("losses")->intOr() == 0);
        CHECK(j->get("gate")->get("regression")->boolOr() == false);
    }

    // 3. Reject missing ID, extra ID, duplicate ID, and mismatched group without partial stdout
    const std::string missingPath = dir + "missing.jsonl";
    writeFixture(missingPath, "{\"id\":\"q1\",\"score\":1.0}\n");
    auto missRes = runForge({ "eval", basePath, missingPath });
    CHECK(missRes.code == 1 && missRes.out.empty() && missRes.err.find("ID mismatch") != std::string::npos);

    const std::string dupPath = dir + "dup.jsonl";
    writeFixture(dupPath, "{\"id\":\"q1\",\"score\":1.0}\n{\"id\":\"q1\",\"score\":0.5}\n");
    auto dupRes = runForge({ "eval", dupPath, missingPath });
    CHECK(dupRes.code == 1 && dupRes.out.empty() && dupRes.err.find("duplicate id") != std::string::npos);

    const std::string badGroupPath = dir + "bad_group.jsonl";
    writeFixture(badGroupPath,
                 "{\"id\":\"q1\",\"doc\":\"WRONG\",\"score\":0.2}\n"
                 "{\"id\":\"q2\",\"doc\":\"d1\",\"score\":0.2}\n"
                 "{\"id\":\"q3\",\"doc\":\"d2\",\"score\":0.3}\n"
                 "{\"id\":4,\"doc\":\"d2\",\"score\":0.3}\n"
                 "{\"id\":\"4\",\"doc\":\"d3\",\"score\":0.1}\n");
    auto grpRes = runForge({ "eval", "--group", "doc", basePath, badGroupPath });
    CHECK(grpRes.code == 1 && grpRes.out.empty() && grpRes.err.find("group mismatch") != std::string::npos);

    removeAll(dir);
    return failures == before ? 0 : 1;
}

int runShrinkTests()
{
    const int before = failures;
    const std::string dir = makeTempDir();
    const std::string worker = testExecutablePath();

    // 1. Retains two non-adjacent JSONL records that only fail together while avoiding syntax-error exit code
    const std::string jsonlIn = dir + "failing.jsonl";
    const std::string jsonlOut = dir + "min.jsonl";
    std::string content;
    for (int i = 0; i < 24; ++i) {
        if (i == 4)
            content += "{\"idx\":4,\"tag\":\"TRIGGER_ALPHA\"}\n";
        else if (i == 19)
            content += "{\"idx\":19,\"tag\":\"TRIGGER_BETA\"}\n";
        else
            content += "{\"idx\":0,\"noise\":\"same_repeated_row\"}\n";
    }
    writeFixture(jsonlIn, content);

    auto shrunk = runForge({ "shrink", "--out", jsonlOut, "--err-grep", "alpha+beta", jsonlIn, "--",
                             worker, "--child", "shrink-bug", "{}" });
    CHECK(shrunk.code == 0);
    if (auto j = parseJson(shrunk.out)) {
        CHECK(j->get("mode")->strOr() == "jsonl");
        CHECK(j->get("targetExitCode")->intOr() == 42);
        CHECK(j->get("originalUnits")->intOr() == 24);
        CHECK(j->get("minimizedUnits")->intOr() == 2);
        CHECK(j->get("oneMinimal")->boolOr() == true);
        const auto* kept = j->get("keptIndices");
        CHECK(kept && kept->arrVal.size() == 2 && kept->arrVal[0].intOr() == 4 && kept->arrVal[1].intOr() == 19);
    }
    auto minText = readFile(jsonlOut);
    CHECK(minText && minText->find("TRIGGER_ALPHA") != std::string::npos &&
          minText->find("TRIGGER_BETA") != std::string::npos && minText->find("same_repeated_row") == std::string::npos);

    // 2. Stdin delivery + --in-place atomic replacement + exit 1 when initial input does not fail
    const std::string textIn = dir + "lines.txt";
    writeFixture(textIn, "noise\nTRIGGER_ALPHA\nmiddle\nTRIGGER_BETA\ntail\n");
    auto inPlace = runForge({ "shrink", "--in-place", textIn, "--", worker, "--child", "shrink-bug" });
    CHECK(inPlace.code == 0);
    CHECK(readFile(textIn) == "TRIGGER_ALPHA\nTRIGGER_BETA\n");

    const std::string passingIn = dir + "passing.txt";
    writeFixture(passingIn, "harmless line\n");
    auto noFail = runForge({ "shrink", passingIn, "--", worker, "--child", "shrink-bug" });
    CHECK(noFail.code == 1 && noFail.out.empty());

    removeAll(dir);
    return failures == before ? 0 : 1;
}

int runShakeTests()
{
    const int before = failures;
    const std::string dir = makeTempDir();
    const std::string worker = testExecutablePath();

    withCurrentDirectory(dir, [&] {
        std::error_code ec;
        std::filesystem::create_directories("in", ec);
        writeFixture("in/a.txt", "alpha");
        writeFixture("in/b.txt", "beta");

        // 1. Deterministic command passes all factors (exit 0)
        auto pure = runForge({ "shake", "--in", "in", "--out", "out", "--", worker, "--child", "shake-probe", "pure" });
        CHECK(pure.code == 0);
        if (auto j = parseJson(pure.out)) {
            CHECK(j->get("deterministic")->boolOr() == true);
            CHECK(j->get("differingFactors")->arrVal.empty());
            CHECK(j->get("minimalDiffPair")->isNull());
        }

        // 2. Timezone-sensitive command caught by 'tz' factor (exit 3)
        auto tz = runForge({ "shake", "--factors", "repeat,tz", "--out", "out", "--", worker, "--child", "shake-probe", "tz" });
        CHECK(tz.code == 3);
        if (auto j = parseJson(tz.out)) {
            CHECK(j->get("deterministic")->boolOr() == false);
            CHECK(j->get("differingFactors")->arrVal.size() == 1 &&
                  j->get("differingFactors")->arrVal[0].strOr() == "tz");
            CHECK(j->get("minimalDiffPair")->get("factor")->strOr() == "tz");
        }

        // 3. Input creation/mtime order sensitivity caught by 'order' factor, and thread sensitivity by 'threads'
        auto ord = runForge({ "shake", "--in", "in", "--factors", "order", "--", worker, "--child", "shake-probe", "order" });
        CHECK(ord.code == 3);

        auto thr = runForge({ "shake", "--factors", "threads", "--threads-var", "FORGE_TEST_THREADS", "--",
                              worker, "--child", "shake-probe", "threads" });
        CHECK(thr.code == 3);

        // 4. Failing baseline command rejected with exit 1 instead of false-positive determinism
        auto badBase = runForge({ "shake", "--factors", "repeat", "--", worker, "--child", "fail" });
        CHECK(badBase.code == 1 && badBase.out.empty());

        // 5. init is opt-in, and an unknown factor is a usage error.
        if (auto j = parseJson(pure.out)) {
            for (const auto& f : j->get("factors")->arrVal)
                CHECK(f.get("factor")->strOr() != "init");
        }
        auto badFactor = runForge({ "shake", "--factors", "bogus", "--", worker, "--child", "shake-probe", "pure" });
        CHECK(badFactor.code == 2);

        // 6. init: a program built by the command under shake. An uninitialized local reads 0 under
        // the baseline's zero fill and 0xAAAAAAAA under the pattern fill (exit 3); a program that
        // reads none is identical (exit 0); a command that compiles nothing has no proof (exit 1).
        writeFixture("uninit.cpp",
                     "#include <cstdio>\n"
                     "__attribute__((noinline)) int f(int n) { int x; if (n > 100) x = 1; return x; }\n"
                     "int main(int argc, char**) { std::printf(\"%d\\n\", f(argc)); }\n");
        writeFixture("clean.cpp",
                     "#include <cstdio>\n"
                     "int main(int argc, char**) { int x = argc; std::printf(\"%d\\n\", x); }\n");
        auto bad = runForge({ "shake", "--factors", "init", "--in", "uninit.cpp", "--out", "none", "--",
                              worker, "--child", "shake-build", "uninit.cpp" });
        CHECK(bad.code == 3);
        if (auto j = parseJson(bad.out)) {
            CHECK(j->get("differingFactors")->arrVal.size() == 1 &&
                  j->get("differingFactors")->arrVal[0].strOr() == "init");
            CHECK(j->get("minimalDiffPair")->get("diff")->get("stdoutChanged")->boolOr() == true);
            CHECK(j->get("minimalDiffPair")->get("baseline")->get("env")->get("CCC_OVERRIDE_OPTIONS")->strOr() ==
                  "+-ftrivial-auto-var-init=zero");
            CHECK(j->get("minimalDiffPair")->get("perturbed")->get("env")->get("CCC_OVERRIDE_OPTIONS")->strOr() ==
                  "+-ftrivial-auto-var-init=pattern");
#ifdef _WIN32
            CHECK(j->get("factors")->arrVal[0].get("note")->strOr().find("heap is not varied") != std::string::npos);
#endif
        }
        auto good = runForge({ "shake", "--factors", "init", "--in", "clean.cpp", "--out", "none", "--",
                               worker, "--child", "shake-build", "clean.cpp" });
        CHECK(good.code == 0);
        auto nothing = runForge({ "shake", "--factors", "init", "--out", "none", "--", worker, "--child", "shake-probe", "pure" });
        CHECK(nothing.code == 1 && nothing.out.empty());
    });

    removeAll(dir);
    return failures == before ? 0 : 1;
}

int runLocksTests()
{
    const int before = failures;

    // Pure cross-platform LocksBackend checks: self exclusion, reason/path dedup, ancestor
    // protection, multi-holder confirmation gate, PID reuse guard, and --yes execution.
    PsSnapshot snap;
    PsProcess parentP;
    parentP.pid = 100;
    parentP.ppid = 1;
    parentP.name = "shell";
    parentP.createTime = 1000;
    PsProcess selfP;
    selfP.pid = 200;
    selfP.ppid = 100;
    selfP.name = "forge";
    selfP.createTime = 2000;
    PsProcess holderA;
    holderA.pid = 301;
    holderA.ppid = 1;
    holderA.name = "stale-app";
    holderA.createTime = 3000;
    holderA.exe = "C:/work/build/stale-app.exe";
    PsProcess holderB;
    holderB.pid = 302;
    holderB.ppid = 1;
    holderB.name = "worker";
    holderB.createTime = 3500;
    snap.processes = { parentP, selfP, holderA, holderB };

    std::vector<std::uint32_t> killedPids;
    LocksBackend backend;
    backend.ps.selfPid = []() -> std::uint32_t { return 200; };
    backend.ps.snapshot = [&](const PsSnapshotRequest&) -> std::expected<PsSnapshot, std::string> { return snap; };
    backend.ps.kill = [&](const PsProcess& target, bool, bool, std::uint64_t,
                          std::optional<std::uint64_t> expectedCt) -> PsActionResult {
        if (expectedCt && *expectedCt != target.createTime)
            return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "pid_reused", "reused" };
        killedPids.push_back(target.pid);
        return PsActionResult{ target.pid, target.ppid, target.name, target.createTime, "ok", "terminated" };
    };
    backend.probePath = [&](std::string_view p, const PsSnapshot&) -> std::expected<LocksProbeResult, std::string> {
        if (p == "missing")
            return std::unexpected("cannot inspect 'missing': path does not exist");
        LocksProbeResult r;
        r.targetPath = "C:/work/build";
        r.isDirectory = true;
        if (p == "protected") {
            // Ancestor PID 100 + self PID 200
            r.hits = { { 100, 1000, "shell", "cwd", "C:/work/build" },
                       { 200, 2000, "forge", "handle", "C:/work/build" } };
        } else if (p == "multi") {
            r.hits = { { 301, 3000, "stale-app", "image", "C:/work/build/stale-app.exe" },
                       { 301, 3000, "stale-app", "handle", "C:/work/build/out.pdb" },
                       { 302, 3500, "worker", "cwd", "C:/work/build" } };
        }
        return r;
    };

    auto runWith = [&](std::initializer_list<std::string_view> a) {
        Result res;
        std::vector<std::string_view> v(a.begin(), a.end());
        res.code = runLocksWithBackend(v, Sink{ &res.out, writeString }, Sink{ &res.err, writeString }, backend);
        return res;
    };

    // Unlocked path returns 0 with locked: false
    auto unlocked = runWith({ "clean-dir" });
    CHECK(unlocked.code == 0 && parseJson(unlocked.out)->get("locked")->boolOr(true) == false);

    // Missing path returns 1
    CHECK(runWith({ "missing" }).code == 1);

    // Self PID 200 is excluded, and ancestor PID 100 is refused under --kill!
    auto prot = runWith({ "protected", "--kill", "--force" });
    CHECK(prot.code == 1 && killedPids.empty());
    if (auto j = parseJson(prot.out)) {
        CHECK(j->get("holderCount")->intOr() == 1);
        CHECK(j->get("holders")->arrVal[0].get("pid")->intOr() == 100);
        CHECK(j->get("killResults")->arrVal[0].get("status")->strOr() == "refused");
    }

    // Multiple holders merge reasons per PID, require --yes on --kill (exit 2), and succeed with
    // --yes!
    auto multiNoYes = runWith({ "multi", "--kill", "--force" });
    CHECK(multiNoYes.code == 2 && killedPids.empty());
    if (auto j = parseJson(multiNoYes.out)) {
        CHECK(j->get("holderCount")->intOr() == 2);
        CHECK(j->get("holders")->arrVal[0].get("reasons")->arrVal.size() == 2);
        CHECK(j->get("killResults")->arrVal[0].get("status")->strOr() == "confirmation_required");
    }

    auto multiYes = runWith({ "multi", "--kill", "--force", "--yes" });
    CHECK(multiYes.code == 0 && killedPids == (std::vector<std::uint32_t>{ 301, 302 }));

    return failures == before ? 0 : 1;
}

int runInspectTests()
{
    const int before = failures;
    const std::string fixtures = fixturesDirectory();
    const std::string dir = makeTempDir();

    auto copyBin = [&](const std::string& src, const std::string& dst) {
        auto bytes = readFile(src);
        CHECK(bytes.has_value());
        if (bytes)
            writeFixture(dst, *bytes);
    };

    std::error_code ec;
    std::filesystem::create_directories(pathFromUtf8(dir + "app"), ec);
    std::filesystem::create_directories(pathFromUtf8(dir + "path1"), ec);
    std::filesystem::create_directories(pathFromUtf8(dir + "path2"), ec);

    copyBin(fixtures + "peX64/main.dll", dir + "app/main.dll");

    auto runResolve = [&](const InspectEnv& env, std::initializer_list<std::string_view> args) {
        Result res;
        std::vector<std::string_view> v(args.begin(), args.end());
        res.code = runInspectResolve(v, Sink{ &res.out, writeString }, Sink{ &res.err, writeString }, env);
        return res;
    };
    auto runPath = [&](const InspectEnv& env, std::initializer_list<std::string_view> args) {
        Result res;
        std::vector<std::string_view> v(args.begin(), args.end());
        res.code = runInspectPath(v, Sink{ &res.out, writeString }, Sink{ &res.err, writeString }, env);
        return res;
    };

    InspectEnv env;
    env.listSeparator = ';';
    env.caseInsensitiveFs = true;
    env.pathextEnv = ".EXE;.DLL";
    env.pathEnv = dir + "path1;" + dir + "path2;" + dir + "missing_dir;" + dir + "path1";

    // 1. Missing eager DLL -> exit 1
    {
        auto r = runResolve(env, { "--resolve", dir + "app/main.dll" });
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("ok")->boolOr(true));
        CHECK(j && j->get("missingLibraries")->arrVal.size() == 1 &&
              j->get("missingLibraries")->arrVal[0].get("library")->strOr() == "dep.dll");
        // lazy.dll is delay-load -> listed in missingDelayLoads, not missingLibraries
        CHECK(j && j->get("missingDelayLoads")->arrVal.size() == 1 &&
              j->get("missingDelayLoads")->arrVal[0].get("library")->strOr() == "lazy.dll");
    }

    // 2. Architecture mismatch (aarch64 DLL earlier in PATH shadowing valid x86-64 DLL in path2!) -> exit 1
    copyBin(fixtures + "peArm64/dep.dll", dir + "path1/dep.dll");
    copyBin(fixtures + "peX64/dep.dll", dir + "path2/dep.dll");
    {
        auto r = runResolve(env, { "--resolve", dir + "app/main.dll" });
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && j->get("machineMismatches")->arrVal.size() == 1);
        if (j && j->get("machineMismatches")->arrVal.size() == 1) {
            const auto& mm = j->get("machineMismatches")->arrVal[0];
            CHECK(mm.get("expectedMachine")->strOr() == "x86-64");
            CHECK(mm.get("actualMachine")->strOr() == "aarch64");
            CHECK(mm.get("shadowedValidPath")->strOr().find("path2/dep.dll") != std::string_view::npos);
        }
    }

    // 3. Missing symbol (x86-64 DLL without dep's exports) -> exit 1
    copyBin(fixtures + "peX64/lazy.dll", dir + "path1/dep.dll");
    {
        auto r = runResolve(env, { "--resolve", dir + "app/main.dll" });
        auto j = parseJson(r.out);
        CHECK(r.code == 1 && j && !j->get("missingSymbols")->arrVal.empty());
    }

    // 4. Valid x86-64 dep.dll in path1 (shadowing path2/dep.dll) -> exit 0, reports shadowedLibraries!
    copyBin(fixtures + "peX64/dep.dll", dir + "path1/dep.dll");
    {
        auto r = runResolve(env, { "--resolve", dir + "app/main.dll" });
        auto j = parseJson(r.out);
        CHECK(r.code == 0 && j && j->get("ok")->boolOr() == true);
        CHECK(j && j->get("shadowedLibraries")->arrVal.size() == 1);
    }

    // 5. --path audits missing dirs, duplicate dirs, setx 1024-char warning, and shadowed binaries
    {
        auto rAll = runPath(env, { "--path" });
        auto jAll = parseJson(rAll.out);
        CHECK(rAll.code == 0 && jAll);
        if (jAll) {
            CHECK(jAll->get("missingDirCount")->intOr() == 1);
            CHECK(jAll->get("duplicateDirCount")->intOr() == 1);
            CHECK(jAll->get("shadowedCommands")->arrVal.size() == 1);
            CHECK(jAll->get("shadowedCommands")->arrVal[0].get("command")->strOr() == "dep");
        }

        auto rFound = runPath(env, { "--path", "dep" });
        CHECK(rFound.code == 0);
        auto rMiss = runPath(env, { "--path", "nonexistent_tool" });
        CHECK(rMiss.code == 1);

        InspectEnv truncEnv = env;
        truncEnv.pathEnv.resize(1024, 'x');
        auto rTrunc = runPath(truncEnv, { "--path" });
        CHECK(rTrunc.code == 0 && parseJson(rTrunc.out)->get("nearSetxTruncationLimit")->boolOr() == true);
    }

    removeAll(dir);
#ifdef _WIN32
    forgeLoadsOnlyKernel32AndNtdllAtStartup();
    delayLoadFailureIsANamedError();
#endif
    return failures == before ? 0 : 1;
}

int runCpuTests()
{
    int beforeChecks = checks, beforeFailures = failures;

    // 1. Help text preserves existing WPR flags and documents --sample-child.
    {
        Result help = runForge({ "cpu", "--help" });
        CHECK(help.code == 0);
        CHECK(help.err.empty());
        CHECK(help.out.find("--sample-child") != std::string::npos);
        CHECK(help.out.find("--capture") != std::string::npos);
        CHECK(help.out.find("--cancel-stdin") != std::string::npos);
        CHECK(help.out.find("--elevate-recorder") != std::string::npos);
    }

    // 2. Self-test passes cleanly.
    {
        Result selfTest = runForge({ "cpu", "--self-test" });
        CHECK(selfTest.code == 0);
    }

    // 3. Invalid CLI forms fail with clear errors.
    {
        Result badFlag = runForge({ "cpu", "--sample-child", "--bogus", "--", "x" });
        CHECK(badFlag.code == 1);
        CHECK(badFlag.err.starts_with("forge cpu: "));
        Result missingExe = runForge({ "cpu", "--sample-child", "--", "definitely-no-such-forge-binary-xyz" });
        CHECK(missingExe.code == 1);
        CHECK(missingExe.err.starts_with("forge cpu: "));
    }

    const std::string selfExe = testExecutablePath();
    const std::string dir = makeTempDir();
    const std::string outFile = dir + "profile.json";
    const std::string childLog = dir + "child.log";

    // 4. End-to-end unelevated child sampling (JSON + --out + --child-log).
    {
        Result sampled = runForge({ "cpu", "--sample-child", "--interval-ms", "2", "--duration-ms", "5000",
                                    "--out", outFile, "--child-log", childLog,
                                    "--", selfExe, "--child", "cpu-busy", "180" });
        CHECK(sampled.code == 0);
        auto saved = readFile(outFile);
        CHECK(saved.has_value() && *saved == sampled.out);
        auto logged = readFile(childLog);
        CHECK(logged.has_value() && (logged->find("done") != std::string::npos || logged->find("zero") != std::string::npos));
        auto j = parseJson(sampled.out);
        CHECK(j.has_value());
        if (j) {
            CHECK(j->get("schemaVersion")->intOr() == 3);
            CHECK(j->get("mode")->strOr() == "cpu");
            CHECK(j->get("targetComplete")->boolOr() == true);
            CHECK(j->get("targetRunningAtTraceStop")->boolOr() == false);
            CHECK(j->get("targetExitCode")->intOr() == 0);
            CHECK(j->get("stopReason")->strOr() == "exited");
            CHECK(j->get("captureComplete")->boolOr() == true);
            CHECK(j->get("analysisComplete")->boolOr() == true);
            CHECK(j->get("threadBreakdownComplete")->boolOr() == true);
            CHECK(j->get("callPathAnalysisComplete")->boolOr() == true);
            CHECK(j->get("eventsLost")->intOr() == 0);
            CHECK(j->get("buffersLost")->intOr() == 0);
            const auto stackHits = j->get("stackHits")->intOr();
            CHECK(stackHits > 0);
            const auto* funcs = j->get("functions");
            CHECK(funcs != nullptr && !funcs->arrVal.empty());
            bool sawHotspot = false;
            bool sawCaller = false;
            bool sawSource = false;
            if (funcs) {
                std::int64_t selfSum = 0;
                for (const auto& fn : funcs->arrVal) {
                    const std::string_view name = fn.get("name")->strOr();
                    const std::int64_t selfH = fn.get("selfHits")->intOr();
                    const std::int64_t inclH = fn.get("inclusiveHits")->intOr();
                    selfSum += selfH;
                    CHECK(selfH <= inclH && inclH <= stackHits);
                    if (name.find("forgeCpuTestHotspot") != std::string::npos) {
                        sawHotspot = true;
                        if (const auto* sp = fn.get("sourcePath"); sp && !sp->strOr().empty() &&
                                                                   fn.get("sourceLine")->intOr() > 0)
                            sawSource = true;
                        if (const auto* callers = fn.get("callers")) {
                            for (const auto& c : callers->arrVal) {
                                if (c.get("name")->strOr().find("forgeCpuTestCaller") != std::string::npos &&
                                    c.get("multiInclusiveHits")->intOr() > 0)
                                    sawCaller = true;
                            }
                        }
                    }
                }
                CHECK(selfSum == stackHits);
            }
            CHECK(sawHotspot);
#ifdef _WIN32
            CHECK(sawCaller);
            CHECK(sawSource);
#else
            (void)sawCaller;
            (void)sawSource;
#endif
        }
    }

    // 5. --text hotspot table output.
    {
        Result textRun = runForge({ "cpu", "--sample-child", "--interval-ms", "2", "--duration-ms", "5000",
                                    "--text", "--top", "10", "--", selfExe, "--child", "cpu-busy", "160" });
        CHECK(textRun.code == 0);
        CHECK(textRun.out.find("Top functions (by self hits):") != std::string::npos);
        CHECK(textRun.out.find("Top functions (by inclusive hits):") != std::string::npos);
        CHECK(textRun.out.find("Threads (") != std::string::npos);
        CHECK(textRun.out.find("forgeCpuTestHotspot") != std::string::npos);
    }

    // 6. --duration-ms stops sampling promptly and terminates the owned child cleanly.
    {
        const auto t0 = std::chrono::steady_clock::now();
        Result bounded = runForge({ "cpu", "--sample-child", "--interval-ms", "2", "--duration-ms", "120",
                                    "--", selfExe, "--child", "cpu-busy", "5000" });
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
        CHECK(bounded.code == 0);
        CHECK(elapsedMs < 3500);
        auto j = parseJson(bounded.out);
        CHECK(j.has_value());
        if (j) {
            CHECK(j->get("stopReason")->strOr() == "duration");
            CHECK(j->get("targetRunningAtTraceStop")->boolOr() == true);
            CHECK(j->get("targetComplete")->boolOr() == false);
            CHECK(j->get("stackHits")->intOr() > 0);
        }
    }

#ifdef _WIN32
    // 7. A 60-frame stack sampled at the default interval: whole stacks, the sampling rate kept, and
    // each sampled thread held only to read its registers and copy its stack. The child times its
    // own stalls; their median is the hold per sample. Measured with this child: the old sampler,
    // walking live memory while holding the thread, held it 6.3 ms per sample; walking cached memory
    // while holding it, 0.64 ms; copying the stack and walking after resume, 0.04 ms. Three profiles:
    // a sampler that walks before it has read the module list fails the walk check in 26 of 30, so
    // it passes three with probability about 0.2%.
    for (int round = 0; round < 3; ++round) {
        Result sampled = runForge({ "cpu", "--sample-child", "--max-depth", "256", "--child-log", childLog,
                                    "--", selfExe, "--child", "cpu-deep", "500000", "60" });
        CHECK(sampled.code == 0);
        std::size_t stalls = 0;
        double ms = 0, medianStallUs = 0;
        if (auto logged = readFile(childLog)) {
            char* end = nullptr;
            ms = std::strtod(logged->c_str(), &end);
            stalls = std::strtoull(end, &end, 10);
            medianStallUs = std::strtod(end, &end);
        }
        std::fprintf(stderr, "cpu: 60-frame child %.1f ms sampled, %zu stalls, median %.1f us\n", ms, stalls, medianStallUs);
        CHECK(stalls >= 20 && medianStallUs < 300);
        auto profile = parseJson(sampled.out);
        CHECK(profile.has_value());
        // Asked for one sample per 2 ms, the old sampler managed one per 12 ms on 60-frame stacks.
        if (profile) CHECK(profile->get("samplePeriodUs")->doubleOr(1e9) < 8000);
        // Every walk through the work loop reaches its only caller, and every walk through that
        // reaches the thread's root frame, 60 frames out. Inclusive hits count a sample once
        // however often the function recurs in it.
        std::int64_t work = -1, recurse = -1, root = -1;
        if (profile && profile->get("functions"))
            for (const auto& fn : profile->get("functions")->arrVal) {
                const std::string_view name = fn.get("name")->strOr();
                const std::int64_t inclusive = fn.get("inclusiveHits")->intOr();
                if (name.ends_with("!forgeCpuTestWork")) work = inclusive;
                if (name.ends_with("!forgeCpuTestRecurse")) recurse = inclusive;
                if (name.ends_with("!RtlUserThreadStart")) root = inclusive;
            }
        CHECK(work > 0 && recurse >= work && root >= recurse);
    }

    // 8. A walk ends at the bottom frame of the process start: samples of a child spinning in a TLS
    // callback before main, under `LdrInitializeThunk`, show no caller below it, and no frame in no
    // module except as a whole walk. Ten profiles: without framesOfWalk, a profile failed this in 10
    // of 30, so ten pass with probability about 0.67^10, 2%; with it, 0 of 60 failed.
    for (int round = 0; round < 10; ++round) {
        Result sampled = runForge({ "cpu", "--sample-child", "--", selfExe, "--child", "loader-spin" });
        CHECK(sampled.code == 0);
        auto profile = parseJson(sampled.out);
        CHECK(profile.has_value());
        std::int64_t loaderHits = 0;
        std::string stray;
        if (profile && profile->get("functions"))
            for (const auto& fn : profile->get("functions")->arrVal) {
                const std::string_view name = fn.get("name")->strOr();
                // Code in no module may be sampled, but only as a whole walk: a leaf with nothing
                // walked above it.
                if (name.starts_with("unknown!") &&
                    (!fn.get("callers")->arrVal.empty() || !fn.get("callees")->arrVal.empty()))
                    stray += " " + std::string(name);
                if (name != "ntdll.dll!LdrInitializeThunk") continue;
                loaderHits = fn.get("inclusiveHits")->intOr();
                for (const auto& caller : fn.get("callers")->arrVal)
                    stray += " caller " + std::string(caller.get("name")->strOr());
            }
        if (!stray.empty())
            std::fprintf(stderr, "cpu: process start %lld hits, stray frames:%s\n", static_cast<long long>(loaderHits),
                         stray.c_str());
        CHECK(loaderHits > 0 && stray.empty());
    }
#endif

    removeAll(dir);
    std::fprintf(stderr, "cpu: %d checks, %d failures\n", checks - beforeChecks, failures - beforeFailures);
    return failures == beforeFailures ? 0 : 1;
}

int runAllTests()
{
    isolateFromCallersRepository();
    callersGitVariablesAreCleared();
    helpPrintsUsageToStdoutAndSucceeds();
    helpStylingChangesOnlyPresentation();
    versionReportsEmbeddedBuildWithoutHelpStyling();
    noArgumentsPrintsUsageToStderrAndFails();
    unknownCommandIsNamedAndFails();
    runHardwareTests();
    runCpuTests();
    memoryHelpValidationAndNativeBoundaryHonorSinks();
#ifdef _WIN32
    nativeMemoryDispatchAndLiteralUnicodeTarget();
#endif
    argumentsArriveExactly();
    stdinComesBackIntact();
    floodChildFinishesWithBothOutputsComplete();
    stderrIsKeptSeparateFromStdout();
    exitCodeIsPassedThrough();
    nonexistentProgramIsANamedError();
    parseToolVersionExtractsXDotYDotZ();
    parseToolVersionOnTextWithNoVersionIsEmpty();
    selectClangFormatChoosesFirstMatchAfterNonMatch();
    selectClangFormatErrorListsCandidates();
    selectClangFormatErrorForNone();
    toolchainDirectoryIsThePinnedLlvmUnderTheCacheRoot();
    findsPinnedClangFormatOnThisMachine();
    lfRoundTrips();
    crlfDecodesToLfAndRoundTrips();
    mixedDecodesToLfAndIsWrittenAsLf();
    loneCrSurvivesBothWays();
    crCrLfDecodesToLoneCrThenLf();
    bomRemovedThenRestored();
    bomNotAtStartIsOrdinaryText();
    continuationByteWhereLeadExpectedGivesLineAndByte();
    invalidLeadBytesAreRejected();
    sequenceCutShortByNonContinuationByteIsRejected();
    sequenceCutShortByEndIsRejected();
    overlongEncodingsAreRejected();
    surrogateIsRejected();
    aboveMaxCodePointIsRejected();
    validMultiByteTextIsAccepted();
    emptyInputDecodesToEmptyLf();
    lineCommentInsideStringLiteralIsNotAComment();
    lineCommentInsideCharLiteralIsNotAComment();
    blockCommentStartInsideStringLiteralIsNotAComment();
    blockCommentStartInsideCharLiteralIsNotAComment();
    quoteCharLiteralBeforeLineCommentIsRecognized();
    backslashStringLiteralBeforeLineCommentIsRecognized();
    escapedQuoteInsideStringDoesNotEndLiteral();
    encodingPrefixesDoNotChangeStringLexing();
    encodingPrefixesDoNotChangeCharLexing();
    digitSeparatorBeforeDigitIsNotACharLiteral();
    digitSeparatorBeforeLetterIsNotACharLiteral();
    rawStringWithCustomDelimiterProtectsCloseParenQuoteAndCommentMarkers();
    rawStringSpanningLinesIsOneLiteral();
    identifierEndingInRIsNotARawStringPrefix();
    blockCommentSpanningLinesIgnoresLineCommentMarker();
    lineCommentIgnoresBlockCommentMarkers();
    backslashNewlineContinuesLineComment();
    unterminatedBlockCommentIsANamedError();
    unterminatedRawStringIsANamedError();
    rawStringDelimiterWithASpaceIsANamedError();
    emptyInputHasNoComments();
    realBlockComment();
    realLineComments();
    realFormulaComment();
    lineRunSplitsWhenMarkerChanges();
    lineRunSplitsWhenIndentationChanges();
    trailingLineCommentIsExcludedFromUnits();
    trailingBlockCommentIsExcludedFromUnits();
    blockCommentWithCodeAfterCloseIsExcludedFromUnits();
    backslashContinuedLineCommentIsExcludedAndEndsARun();
    oneLineBlockIsASingleUnit();
    blockClosingOnItsOwnLineHasNoEmptyTrailingContentLine();
    blockClosingOnTheLastTextLineKeepsThatLinesText();
    openerIsStarStarForDoubleStarOpener();
    openerIsStarForTripleStarOpener();
    lineRunParagraphsSplitAtEmptyCommentLine();
    blockParagraphsSplitAtEmptyContinuationLine();
    indentedByTwoColumnsIsProtected();
    indentedByOnlyOneColumnIsNotProtected();
    twoRunsOfDoubleSpacesAreProtectedAsTable();
    oneRunOfDoubleSpacesIsNotProtected();
    bannerProtectsATenCharRuler();
    codeProtectsALineEndingInSemicolon();
    numberedProtectsADigitDotItem();
    introProtectsAColonBeforeABulletList();
    bulletProtectsADashItem();
    urlProtectsAnHttpLink();
    labelWordOnFirstLineDoesNotProtect();
    labelWordOnLaterLineProtects();
    directiveLineProtectsEveryParagraphInTheUnit();
    mixedContinuationPrefixProtectsEveryParagraphInTheUnit();
    hardBreakNeedsAnEarlyLineThatEndsASentence();
    closingTailDoesNotWidenTheWidestLine();
    realHardBreakAfterIndependentSentence();
    realHardBreakAfterFormulaColon();
    realDoxygenParamBlockIsProtected();
    realNotationTableIsProtected();
    identicalTextsHaveNoChangedLines();
    emptyBaseAgainstTrailingNewlineGivesOneRangeCoveringEveryLine();
    emptyBaseAgainstNoTrailingNewlineGivesOneRangeCoveringEveryLine();
    bothEmptyHaveNoChangedLines();
    finalNewlineAddedOrRemovedChangesNoLine();
    insertionGivesARangeOnlyOnTheInsertedLine();
    deletionOnlyGivesNoRange();
    replacementGivesARangeOnTheReplacedLine();
    twoSeparatedHunksGiveTwoRanges();
    unequalInsertionAndDeletionAtTheSameSpotGiveOneRange();
    changedLinesMatchesADynamicProgrammingLcsReferenceOnRandomInputs();
    changedLinesOnLargeDisjointTextsUsesLinearSpaceAndReportsItsTime();
    lineRunJoinsIntoFewerLines();
    starBlockContinuationLineKeepsStarPrefix();
    unprefixedBlockContinuationLineKeepsPlainPrefix();
    paragraphOnBlocksFirstLineUsesOpenerThenContinuationPrefix();
    hardBreakIsKept();
    wordLongerThanWidthIsAloneOnItsLine();
    closingTailForcesLastWordToNewLine();
    protectedParagraphIsUntouched();
    codeOutsideCommentsIsUntouched();
    tabInPrefixIsCopiedAsTab();
    idempotenceOnRealFixtures();
    reflowsRealBlockComment();
    reflowsRealLineComments();
    reflowsRealKeepsBreakAfterDistinctSentence();
    continuationPrefixSurvivesASecondPass();
    reflowRangeTouchingOnlyTheSecondParagraphsLastLineReflowsOnlyIt();
    reflowWithEmptyRangesChangesNothing();
    formatAllWithPathsGivesItsError();
    nonCppPathIsRejectedBeforeAnythingIsFormatted();
    formatAllOutsideGitRepositoryGivesTheGitError();
    topHelpIsAnIndexAndCommandHelpsCarryTheContract();
    formatPathsFormatsNamedFilesInArgumentOrderAndSecondRunPrintsNothing();
    styleForRootNamesTheRepositoryFileOrTheBuiltInStyle();
    everyFormUsesTheRepositoryClangFormat();
    allFormatsTrackedCppFilesOnlyLeavingUntrackedCppAndTrackedTxtUntouched();
    formatWithNoArgumentsFormatsChangedLinesAndUntrackedFilesThenPrintsNothingOnASecondRun();
    formatWithNoArgumentsOnACleanTreeGivesTheNoFilesMessage();
    formatWithNoArgumentsOutsideARepositoryGivesTheGitError();
    formatChangedWithPathsScopesDiffToNamedFilesAndLeavesOtherFilesUntouched();
    formatChangedWithPathsIgnoresUnrelatedConflictAndFailsOnNamedConflict();
    listChangedFilesFindsExactlyTheExpectedTargetsInOrderWithTheirBases();
    unmergedFileGivesTheNamedError();
    removeAllDeletesSubdirectoriesAndReadOnlyFiles();
#ifdef _WIN32
    makeTempDirSkipsNamesThatExist(); // POSIX's makeTempDir uses mkdtemp, which needs no such retry
#endif

    spellWordListSkipsHeaderCommentsAndBlanks();
    {
        Dictionary dictionary; // SCOWL's list loads once; each test sets its own added words
        addWordList(std::string_view(englishWordsText, englishWordsSize), dictionary.listed);
        spellListedWordsAndTheirListedFormsAreKnown(dictionary);
        spellListedStemsGetNoRuleFormsEvenWhenAdded(dictionary);
        spellAddedStemsGetTheRegularForms(dictionary);
        spellPrefixedWordsNeedTheListOrTheAddedWords(dictionary);
        spellReportsCommentWordsWithLinesAndCodePointColumns(dictionary);
        spellSkipsCodeChunks(dictionary);
        spellHandlesApostrophesHyphensCapitalsAndIdentifiers(dictionary);
        spellKnowsAnIdentifierPartWrittenAlone(dictionary);
    }
    spellCommandReportsUnknownWordsAndPassesCleanFiles();
    spellFilesReportsOnlyLinesThatDifferFromTheBase();
    spellFilesKnowsIdentifiersFromLaterFiles();
    spellArgumentsFollowFormats();
    spellChangedWithPathsScopesChecksToModifiedLinesOfNamedFiles();
    runClaimsTests();
    runBoundsTests();

    readPeChecksItsOwnMagicAndSignature();
    inspectPeFixturesMatchTheirExpectedJson();
    inspectResolvesADependencyOnlyBesideTheImporterIgnoringCase();
    guardedBufferCrashesOnAReadPastTheEnd();
    inspectEveryTruncationOfEachPeFixtureGivesTheFullReportOrANamedError();
    inspectRejectsUnsupportedPeByName();
    inspectRejectsAnExportTableCountThatWouldOverAllocate();
    lookupTableEntryPastTheTruncatedFileIsANamedErrorNotACrash();
    inspectElfFixturesMatchTheirExpectedJson();
    elfResolvesThroughRunpathAndIgnoresRpathWhenBothArePresent();
    inspectEveryTruncationOfEachElfFixtureGivesTheFullReportOrANamedError();
    elfRejectsUnsupportedFilesByName();
    elfDoesNotExportAHiddenSymbol();
    elfExportsAGnuUniqueSymbol();
    elfIgnoresTheVersionSymbolsHiddenBit();
    elfStaticBinaryHasNoDynamicSection();
#ifndef _WIN32
    testsBinaryNeedsOnlyGlibc();
#endif
    inspectCommandSkipsReportsAndCountsErrors();
    inspectSortsFilesByTheirFullReportPathNotPerDirectoryLevel();
#ifndef _WIN32
    inspectRejectsAFileNameThatIsNotValidUtf8();
#endif
    runSeekTests();
    runPsTests();
    runLocksTests();
    runInspectTests();
    runJsonTests();
    runPlanTests();
    runDepsTests();
    runDuTests();
    runSortTests();
    runCleanTests();
    runPackTests();
    runEvalTests();
    runShrinkTests();
    runShakeTests();
    runWatchTests();
    runBenchTests();
    runGrepTests();
    runLlvmCommandTests("tidy");
    runLlvmCommandTests("opt");
    runLayoutCommandTests();
    runTraitsCommandTests();
    failures += runBloatTests();
    failures += runBuildtimeTests();
    failures += runOdrTests();
    failures += runHeadersTests();
    failures += runTrapsTests();
    failures += runTableTests();
    failures += runRunTests();
    failures += runFileTests();
    failures += runLinesTests();
    inspectReadsPeAndElfInOneRun();
    inspectHelpAndMissingPaths();
    inspectJsonEscapesAndWritesAnEmptyList();
    mapFileGivesTheBytesAndEmptyAndMissingFiles();

    // findToolCandidates + selectTool, once, shared by every test below that needs the real pinned
    // clang-format (design "Tests").
    {
        auto candidates = findToolCandidates("clang-format");
        auto selected = selectTool("clang-format", candidates);
        CHECK(selected.has_value());
        std::string sharedClangFormat = selected.value_or(std::string());
        clangFormatChangesAreApplied(sharedClangFormat);
        reflowAppliesAfterClangFormat(sharedClangFormat);
        textNeedingASecondPassSettles(sharedClangFormat);
        formatStyleKeepsBlockCommentContinuationAligned(sharedClangFormat);
        formatStyleKeepsLineCommentPrefixAsWritten(sharedClangFormat);
        formatStyleAddsNoNamespaceEndComment(sharedClangFormat);
        driftGivesNonConvergenceError();
        failGivesTheClangFormatErrorWithItsStderr();
        formatTextWithBaseEqualToCurrentReturnsCurrentWithoutRunningClangFormat(sharedClangFormat);
        formatTextFormatsOnlyAnInsertedMisformattedLine(sharedClangFormat);
        formatTextReflowsOnlyTheParagraphContainingAnEditedLine(sharedClangFormat);
        formatTextOnADeletionOnlyEditReturnsCurrentUnchanged(sharedClangFormat);
        formatTextRecomputesRangesAfterClangFormatShiftsLines(sharedClangFormat);
        formatTextLeavesAnUnchangedParagraphAloneWhenClangFormatRemovesLinesBeforeIt(sharedClangFormat);
        commentsWrapAtTheRepositoryColumnLimit(sharedClangFormat);
#ifdef _WIN32
        formatTextWithMoreRangesThanFitOnACommandLineGivesANamedErrorWithNoCrash(sharedClangFormat);
#endif
        crlfFileWithBomComesBackFormattedWithCrlfAndTheMark(sharedClangFormat);
        secondFormatFileReturnsFalseAndLeavesTheFileUnchanged(sharedClangFormat);
        invalidUtf8FileGivesTheDecodeErrorAndIsUntouched(sharedClangFormat);
#ifdef _WIN32
        lockedFileGivesAWriteOrReadErrorAndLeavesNoTempFile(sharedClangFormat);
#else
        unwritableDirectoryGivesAWriteErrorAndLeavesNoTempFile(sharedClangFormat);
#endif
        formatFileWithACrlfHeadVersionChangesOnlyTheEditedLine(sharedClangFormat);
        oneWorkerAndEightWorkersProduceByteIdenticalResults(sharedClangFormat);
        oneInvalidUtf8FileGivesItsErrorWhileOthersStillFormat(sharedClangFormat);
    }
    compileCommandsAreReadFromTheArgumentsForm();
    compileCommandsRejectWhatTheyCannotRead();
    irArgumentsForAClStyleCompiler();
    irArgumentsForAGccStyleCompiler();
    irArgumentsDecideTheStyleFromTheCompilerName();
    blockOrderValueNumbersAndConstantsDoNotChangeTokens();
    aReversedComparisonIsADifferentToken();
    lifetimeMarkersAreNotTokens();
    codeReachedOnlyByUnwindingIsNotRead();
    aDirectCallKeepsItsLinkageNameAndAnIndirectOneDoesNot();
    onlyTheUnitsOwnFunctionsAreRead();
    aWindowsPathMatchesWhateverItsCaseAndSeparators();
    foreignInlinedCodeIsOneTokenPerCallSiteAndOwnInlinedCodeStaysExpanded();
    malformedIrIsANamedError();
    aRenamedFunctionHasTheSameTokensAndTheCacheFollowsItsFiles();
    aHeaderThatShadowsAnIncludedOneIsACacheMissForSimilar();
    repeatsOfAKnownSequenceAreTheLeftMaximalOnes();
    repeatsMatchABruteForceReferenceOnRandomSequences();
    aGroupsBitsAreTheInformationOfItsTokens();
    aRareTokenOutweighsACommonOne();
    aOneLineLoweringDoesNotOutrankDistributedEvidence();
    aRepeatDoesNotCrossFromOneFunctionToTheNext();
    occurrencesSharingALineAreOnePlace();
    tokensWithoutALineAddNoBits();
    aGroupNeedsAtLeastFourTokensAndIsReportedOnce();
    occurrencesWithTheSameFileAndLinesAreOne();
    anOccurrenceIsTheNonZeroLinesOfItsTokens();
    aRegionFoundByBothPassesIsOneGroupWithTheHigherBits();
    coverageIsByTheLineSetNotTheSpan();
    aNestedGroupIsDroppedFromTheAudit();
    jsonNumbersAreParsedExactlyAndWithinTheirRanges();
    jsonNumbersRejectMalformedSyntaxAndDoubleRangeErrors();
    jsonNumberConversionsIgnoreTheNumericLocale();
    jsonFixedNumbersKeepTheirPrintfFormatting();
    jsonWriterEscapesAStringTheWayRfc8259Does();
    jsonWriterSeparatesAndNestsWithoutWhitespace();
    jsonWriterWritesNumbersInTheFormTheCallerChooses();
    jsonWriterRejectsMisuseByName();
    similarArgumentsAreCheckedAndNamed();
    similarNeedsACompileDatabaseAtTheRepositoryRoot();
    thePinnedClangFindsTheLabelledPairsAndRanksNoControlAboveThem();
    similarChangedExplicitFilesAndBrokenUnits();
    similarExplainAlignsSourceAndIrForOnlyTheSelectedUnits();
    similarBaseOnlyMatchesBranchCodeAgainstExistingCode();
    floatAndHexConstantsAreNormalizedInCanonicalTokens();
    irBpeCompressesFrequentIdiomsAndLeavesRareClonesIntact();
    dominantLineClusterPreventsGiantInlinedBoundingBoxes();
    dropNestedGroupsCollapsesOffByOneJitterOverlaps();
    dropNestedGroupsMidpointBucketMatchesNaiveOracle();
    relativeIncludeDirectoryAndBinaryTokenCacheWork();
    proactiveIntentSearchExtractsPolyglotFunctionsAndRanksByBm25();
    likeModeRanksEditedAndReorderedFunctionsByIrShingles();
    persistentManifestAndShingleIndexHitRecoverAndInvalidate();
    runKeysTests();
    if (failures != 0) {
        std::fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    std::fprintf(stderr, "%d checks passed\n", checks);
    return 0;
}

#ifdef _WIN32
// wmain rather than main: a "--child" run must recover the exact bytes of its own arguments (the
// non-ASCII UTF-8 case in argumentsArriveExactly), which narrow argv cannot do because the CRT
// builds it through the ANSI code page, not UTF-8.
int wmain(int argc, wchar_t** argv)
{
    // Binary mode: the flood and stdin-round-trip child modes must not have "\n" become "\r\n".
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i)
        args.push_back(utf16ToUtf8(argv[i]));
    if (!args.empty() && args[0] == "--child")
        return runChildMode(args);
    if (args == std::vector<std::string>{ "--seek" }) return runSeekTests();
    if (args == std::vector<std::string>{ "--claims" }) return runClaimsTests();
    if (args == std::vector<std::string>{ "--bounds" }) return runBoundsTests();
    if (args == std::vector<std::string>{ "--ps" }) return runPsTests();
    if (args == std::vector<std::string>{ "--locks" }) return runLocksTests();
    if (args == std::vector<std::string>{ "--inspect" }) return runInspectTests();
    if (args == std::vector<std::string>{ "--hardware" }) return runHardwareTests();
    if (args == std::vector<std::string>{ "--cpu" }) return runCpuTests();
    if (args == std::vector<std::string>{ "--json" }) return runJsonTests();
    if (args == std::vector<std::string>{ "--plan" }) return runPlanTests();
    if (args == std::vector<std::string>{ "--deps" }) return runDepsTests();
    if (args == std::vector<std::string>{ "--du" }) return runDuTests();
    if (args == std::vector<std::string>{ "--sort" }) return runSortTests();
    if (args == std::vector<std::string>{ "--clean" }) return runCleanTests();
    if (args == std::vector<std::string>{ "--pack" }) return runPackTests();
    if (args == std::vector<std::string>{ "--eval" }) return runEvalTests();
    if (args == std::vector<std::string>{ "--shrink" }) return runShrinkTests();
    if (args == std::vector<std::string>{ "--shake" }) return runShakeTests();
    if (args == std::vector<std::string>{ "--watch" }) return runWatchTests();
    if (args == std::vector<std::string>{ "--bench" }) return runBenchTests();
    if (args == std::vector<std::string>{ "--grep" }) return runGrepTests();
    if (args == std::vector<std::string>{ "--similar" }) return runSimilarTests();
    if (args == std::vector<std::string>{ "--keys" }) return runKeysTests();
    if (args == std::vector<std::string>{ "--tidy" }) return runLlvmCommandTests("tidy");
    if (args == std::vector<std::string>{ "--opt" }) return runLlvmCommandTests("opt");
    if (args == std::vector<std::string>{ "--layout" }) return runLayoutCommandTests();
    if (args == std::vector<std::string>{ "--traits" }) return runTraitsCommandTests();
    if (args == std::vector<std::string>{ "--bloat" }) return runBloatTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--buildtime" }) return runBuildtimeTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--odr" }) return runOdrTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--headers" }) return runHeadersTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--traps" }) return runTrapsTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--table" }) return runTableTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--run" }) return runRunTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--file" }) return runFileTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--lines" }) return runLinesTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--seek-benchmark" }) return benchmarkSeek();
    if (auto childMode = getEnvVar(childModeEnvVar))
        return runChildMode(std::vector<std::string>{ "--child", *childMode });
    return runAllTests();
}
#else
// Linux argv is already UTF-8 bytes, so no conversion is needed here as wmain's is on Windows.
int main(int argc, char** argv)
{
    std::signal(SIGPIPE, SIG_IGN); // as forge's own main does; see its comment for why
    std::vector<std::string> args(argv + 1, argv + argc);
    if (!args.empty() && args[0] == "--child")
        return runChildMode(args);
    if (args == std::vector<std::string>{ "--seek" }) return runSeekTests();
    if (args == std::vector<std::string>{ "--claims" }) return runClaimsTests();
    if (args == std::vector<std::string>{ "--bounds" }) return runBoundsTests();
    if (args == std::vector<std::string>{ "--ps" }) return runPsTests();
    if (args == std::vector<std::string>{ "--locks" }) return runLocksTests();
    if (args == std::vector<std::string>{ "--inspect" }) return runInspectTests();
    if (args == std::vector<std::string>{ "--hardware" }) return runHardwareTests();
    if (args == std::vector<std::string>{ "--cpu" }) return runCpuTests();
    if (args == std::vector<std::string>{ "--json" }) return runJsonTests();
    if (args == std::vector<std::string>{ "--plan" }) return runPlanTests();
    if (args == std::vector<std::string>{ "--deps" }) return runDepsTests();
    if (args == std::vector<std::string>{ "--du" }) return runDuTests();
    if (args == std::vector<std::string>{ "--sort" }) return runSortTests();
    if (args == std::vector<std::string>{ "--clean" }) return runCleanTests();
    if (args == std::vector<std::string>{ "--pack" }) return runPackTests();
    if (args == std::vector<std::string>{ "--eval" }) return runEvalTests();
    if (args == std::vector<std::string>{ "--shrink" }) return runShrinkTests();
    if (args == std::vector<std::string>{ "--shake" }) return runShakeTests();
    if (args == std::vector<std::string>{ "--watch" }) return runWatchTests();
    if (args == std::vector<std::string>{ "--bench" }) return runBenchTests();
    if (args == std::vector<std::string>{ "--grep" }) return runGrepTests();
    if (args == std::vector<std::string>{ "--similar" }) return runSimilarTests();
    if (args == std::vector<std::string>{ "--keys" }) return runKeysTests();
    if (args == std::vector<std::string>{ "--tidy" }) return runLlvmCommandTests("tidy");
    if (args == std::vector<std::string>{ "--opt" }) return runLlvmCommandTests("opt");
    if (args == std::vector<std::string>{ "--layout" }) return runLayoutCommandTests();
    if (args == std::vector<std::string>{ "--traits" }) return runTraitsCommandTests();
    if (args == std::vector<std::string>{ "--bloat" }) return runBloatTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--buildtime" }) return runBuildtimeTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--odr" }) return runOdrTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--headers" }) return runHeadersTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--traps" }) return runTrapsTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--table" }) return runTableTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--run" }) return runRunTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--file" }) return runFileTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--lines" }) return runLinesTests() == 0 ? 0 : 1;
    if (args == std::vector<std::string>{ "--seek-benchmark" }) return benchmarkSeek();
    if (auto childMode = getEnvVar(childModeEnvVar))
        return runChildMode(std::vector<std::string>{ "--child", *childMode });
    return runAllTests();
}
#endif
