// Declarations shared by forge's sources.
#pragma once

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Where text goes: stdout or stderr in forge.exe, a string in tests.
struct Sink {
    void* context;
    void (*write)(void* context, std::string_view text);
    bool colorHelp = false;
    // Called after each whole record a streaming command writes, so a reader (or a kill) never sees
    // half of it; null when the sink is not buffered.
    void (*flush)(void* context) = nullptr;
};

// Writes text to a sink. sink: where the text goes. text: what to write.
void say(Sink sink, std::string_view text);

// Flushes a sink that buffers (stdout), so what was written so far survives a kill. sink: the sink.
void flushSink(Sink sink);

// Help-only styling. Data/progress sinks and captured help remain byte-for-byte plain.
bool terminalHelpColor(FILE* stream);
void sayHelp(Sink sink, std::string_view text);

// Runs one forge command line and returns its exit code.
// args: the arguments after the program name. out: normal output. err: progress and errors.
int run(std::span<const std::string_view> args, Sink out, Sink err);

// Whether the process ends when run returns: set by main (wmain) before it calls run, never by the
// tests, which call run in-process again and again. A command may then leave its large containers
// to the system at its end instead of freeing them one by one (leaveUnfreed).
extern bool processEndsAfterRun;

// Leaves values unfreed when the process ends after run (processEndsAfterRun), so their memory goes
// back with the process's; otherwise lets them be freed as usual. values: moved in.
template <class... Values>
void leaveUnfreed(Values&&... values)
{
    if (processEndsAfterRun)
        (void)new std::tuple<std::remove_cvref_t<Values>...>(std::move(values)...);
}

// What to say about an option name a command no longer takes (one name per idea: --jobs, --top,
// --out, -ms durations, --apply): "--threads is now --jobs", or nullopt when it is not one. command:
// the command as its parser names itself ("grep", "ps top", "plan critical"). arg: an argument the
// parser did not recognise as an option, any "=value" included. Called only from a parser's
// unknown-option path, so option values and arguments after `--` are never read as retired names;
// the caller prints the message with its usual prefix and exits 2.
std::optional<std::string> retiredOption(std::string_view command, std::string_view arg);

// Reads a worker count at args[index]: "-j N", "--jobs N" or "--jobs=N", leaving index on the last
// argument read. nullopt when args[index] is none of those; otherwise the count (at least 1) or a
// named error such as "-j requires a positive integer".
std::optional<std::expected<std::size_t, std::string>> parseJobsOption(std::span<const std::string_view> args,
                                                                       std::size_t& index);

// --- forge hardware: fast unelevated Windows hardware investigation ---

enum HardwareSection : std::uint32_t {
    HARDWARE_SECTION_SYSTEM = 1u << 0,
    HARDWARE_SECTION_CPU = 1u << 1,
    HARDWARE_SECTION_MEMORY = 1u << 2,
    HARDWARE_SECTION_GPU = 1u << 3,
    HARDWARE_SECTION_DISPLAYS = 1u << 4,
    HARDWARE_SECTION_STORAGE = 1u << 5,
    HARDWARE_SECTION_NETWORK = 1u << 6,
    HARDWARE_SECTION_PCI = 1u << 7,
    HARDWARE_SECTION_USB = 1u << 8,
    HARDWARE_SECTION_POWER = 1u << 9,
    HARDWARE_SECTION_PROBLEMS = 1u << 10,
    HARDWARE_SECTION_THERMALS = 1u << 11,
    HARDWARE_SECTION_FAST_DEFAULT = HARDWARE_SECTION_SYSTEM | HARDWARE_SECTION_CPU | HARDWARE_SECTION_MEMORY |
        HARDWARE_SECTION_GPU | HARDWARE_SECTION_DISPLAYS | HARDWARE_SECTION_STORAGE |
        HARDWARE_SECTION_NETWORK | HARDWARE_SECTION_PCI | HARDWARE_SECTION_USB |
        HARDWARE_SECTION_POWER | HARDWARE_SECTION_PROBLEMS,
    HARDWARE_SECTION_ALL = HARDWARE_SECTION_FAST_DEFAULT | HARDWARE_SECTION_THERMALS
};

struct HardwareOptions {
    std::uint32_t sections = HARDWARE_SECTION_FAST_DEFAULT;
    bool help = false;
    bool explicitSections = false;
};

struct SmbiosBios {
    std::string vendor;
    std::string version;
    std::string releaseDate;
};

struct SmbiosBoard {
    std::string manufacturer;
    std::string product;
    std::string version;
};

struct SmbiosChassis {
    std::string manufacturer;
    std::string type;
};

struct SmbiosMemoryArray {
    bool present = false;
    std::uint32_t slots = 0;
    std::uint64_t maxCapacityBytes = 0;
    std::string ecc;
};

struct SmbiosDimm {
    std::string locator;
    std::string bank;
    bool populated = false;
    std::optional<std::uint64_t> sizeBytes;
    std::string type;
    std::string formFactor;
    std::optional<std::uint32_t> speedMtps;
    std::optional<std::uint32_t> configuredSpeedMtps;
    std::string manufacturer;
    std::string partNumber;
};

struct SmbiosData {
    std::string version;
    std::string manufacturer;
    std::string product;
    std::string systemVersion;
    std::string sku;
    std::string family;
    std::string processorSocket;
    SmbiosBios bios;
    SmbiosBoard board;
    SmbiosChassis chassis;
    SmbiosMemoryArray memoryArray;
    std::vector<SmbiosDimm> dimms;
};

struct NvmeHealthLog {
    std::uint8_t criticalWarning = 0;
    std::optional<int> temperatureCelsius;
    std::uint8_t availableSparePercent = 0;
    std::uint8_t availableSpareThresholdPercent = 0;
    std::uint8_t percentageUsed = 0;
    std::optional<std::uint64_t> dataReadBytes;
    std::optional<std::uint64_t> dataWrittenBytes;
    std::uint64_t powerCycles = 0;
    std::uint64_t powerOnHours = 0;
    std::uint64_t unsafeShutdowns = 0;
    std::uint64_t mediaErrors = 0;
    std::uint64_t errorLogEntries = 0;
};

struct PciHardwareId {
    std::string vendorId;
    std::string deviceId;
    std::string subsystemId;
    std::string revision;
};

struct UsbHardwareId {
    std::string vendorId;
    std::string productId;
    std::string revision;
};

struct HardwareThermalZone {
    std::string name;
    double celsius = 0.0;
    std::optional<std::uint32_t> passiveLimitPercent;
    std::optional<std::uint32_t> throttleReasons;
};

// Parses `forge hardware` CLI arguments after "hardware". Returns options or a named error.
std::expected<HardwareOptions, std::string> parseHardwareArgs(std::span<const std::string_view> args);
// Usage text for `forge hardware --help`.
std::string_view hardwareUsage();
// Parses a Windows RawSMBIOSData buffer (GetSystemFirmwareTable('RSMB', 0, ...)) safely.
std::expected<SmbiosData, std::string> parseSmbiosTable(std::span<const std::uint8_t> raw);
// Parses a 512-byte NVMe SMART / Health Information Log (Log Page 0x02).
std::expected<NvmeHealthLog, std::string> parseNvmeHealthLog(std::span<const std::uint8_t> raw);
// Expands indirect INF registry strings ("@inf,%tok%;%1 ...;(arg1,...)") without hitting
// DriverStore.
std::string expandIndirectInfString(std::string_view raw);
// Extracts lowercase 0x-prefixed PCI vendor, device, subsystem, and revision IDs from a PnP ID.
PciHardwareId parsePciHardwareId(std::string_view id);
// Extracts lowercase 0x-prefixed USB vendor, product, and revision IDs from a PnP ID.
UsbHardwareId parseUsbHardwareId(std::string_view id);
// Decodes a big-endian EDID 3-letter PNP manufacturer code stored in Windows uint16_t format.
std::string decodeEdidManufacturer(std::uint16_t raw);
// Classifies a 16-byte little-endian Windows GUID into a canonical GPT partition type name or UUID.
std::string classifyPartitionGuid(std::span<const std::uint8_t, 16> rawGuid);
// Computes battery health percentage (full / design * 100), or nullopt when design is 0.
std::optional<double> batteryHealthPercent(std::uint64_t fullChargedMwh, std::uint64_t designMwh);
// Parses a Windows PerfLib v2 PERF_DATA_HEADER buffer for Thermal Zone Information (counterset).
std::expected<std::vector<HardwareThermalZone>, std::string> parseThermalPerfData(std::span<const std::uint8_t> raw);
// Implements `forge hardware`. args: arguments after "hardware".
int hardwareCommand(std::span<const std::string_view> args, Sink out, Sink err);

// One cache level of this machine: its geometry as the OS reports it (hardwareCaches), and the
// fields `forge hardware measure` measures, which stay empty until measured (an instruction cache
// has none).
struct MachineCache {
    unsigned level = 0;
    std::string kind; // "data", "unified" or "instruction"
    std::uint64_t bytes = 0;
    unsigned lineBytes = 0;
    unsigned ways = 0; // a fully associative cache has bytes / lineBytes; 0 when the OS says none
    // The chase size: the bytes the latency chase reads (its footprint), as many as the read probe
    // reads; measurePlan sets it for each data level.
    std::optional<std::uint64_t> chaseBytes;
    std::optional<double> latencyCycles; // load-to-use, pointer chase well inside the cache
    std::optional<double> readBytesPerCycle;
    std::optional<double> writeBytesPerCycle; // sequential stores; measured for the first data cache alone
    double spread = 0.0; // worst (max / min - 1) over the repetitions of the measurements

    bool operator==(const MachineCache&) const = default;
};

// The machine's caches, one entry per level and kind, as the OS reports them (Windows:
// GetLogicalProcessorInformationEx; Linux: /sys/devices/system/cpu/cpu0/cache). Sorted by level,
// then kind. Returns a named error when none is found.
std::expected<std::vector<MachineCache>, std::string> hardwareCaches();
// The processor's nominal clock in Hz as the OS reports it: on Windows the largest MaxMhz
// CallNtPowerInformation gives a processor (1,498 MHz on an i5-1035G4 whose bursts ran at 3.0 to
// 3.3 GHz); none where it gives none, and on Linux, where it is not read.
std::optional<double> nominalClockHz();
// The processor's vendor as CPUID leaf 0 spells it ("GenuineIntel", "AuthenticAMD"); empty off
// x86-64, which has no CPUID.
std::string cpuVendor();
// A cache size in bytes: digits with an optional K, M or G (powers of 1024), as sysfs writes it
// ("48K", "6144K", "32M") and `forge cache run --geometry` takes it; nullopt for anything else,
// including a size that does not fit 64 bits.
std::optional<std::uint64_t> parseSysfsCacheSize(std::string_view text);

// --- forge hardware measure: constants measured on this machine ---

// One class and width, e.g. "fma.v256": results per operand-to-result latency and per cycle.
struct MachineOp {
    std::string name;
    double latency = 0.0;  // core cycles from an operand to the result
    double perCycle = 0.0; // independent results per core cycle
    double spread = 0.0;   // worst (max / min - 1) over the repetitions of the two measurements

    bool operator==(const MachineOp&) const = default;
};

// What `forge hardware measure` finds and `forge opt --machine` reads: machineModelJson writes it
// as a forge-machine-1 file, readMachineModel reads one back.
struct MachineModel {
    std::string cpuName;
    unsigned logical = 0;
    double cyclesPerSecond = 0.0;
    std::string clockMethod;
    std::vector<MachineOp> ops;
    std::optional<double> issuePerCycle; // instructions the core issues per cycle; empty when unmeasured
    std::vector<MachineCache> caches;
    double memoryLatencyNs = 0.0;
    double memoryReadGBs = 0.0;
    double memorySpread = 0.0;
    std::string memoryUnmeasured;            // why memory was not measured (then 0 above); empty when it was
    std::vector<unsigned> coreLogical;      // logical processors measured
    std::vector<std::vector<double>> coreNs; // [i][j] one-way ns between coreLogical[i] and [j]

    bool operator==(const MachineModel&) const = default;
};

// The model as compact forge-machine-1 JSON. The key "load" repeats the first data cache's latency
// for readers of the file; readMachineModel takes it from "caches". Values keep three decimals
// (cyclesPerSecond none); the spreads and the caches' ways are not written. With memoryUnmeasured
// set, "memory" is absent and "unmeasured": {"memory": reason} is written in its place.
std::string machineModelJson(const MachineModel& model);
// A forge-machine-1 file as a MachineModel: what machineModelJson wrote reads back equal. An absent
// key leaves the default; another schema, a value of the wrong kind, a negative number, an
// operation without a positive latency and perCycle, or a coreToCore matrix without one row and one
// column per processor is a named error.
std::expected<MachineModel, std::string> readMachineModel(std::string_view text);
// The model as a table for people.
std::string machineModelText(const MachineModel& model);
// Measures this machine. quick: a run well under a second whose values are only roughly right.
// progress: one line per phase. Returns a named error when the machine cannot be measured.
std::expected<MachineModel, std::string> measureMachine(bool quick, Sink progress);
// A random permutation of 0..lines-1 that is one cycle: next[i] is the line after line i, and
// following next from any line visits every line once before returning. lines: at least 1. seed:
// the same seed gives the same cycle.
std::vector<std::uint32_t> measureChaseCycle(std::size_t lines, std::uint64_t seed);
// The visit order of a page-local chase over a buffer of `lines` lines (as line indices): every
// page in random order, each page finished before the next, and inside a page one line from each
// 128-byte pair (a random one of the two), in random order. The adjacent-line prefetcher fetches
// the other line of a pair, so none of its fetches is ever used; the order is neither ascending nor
// descending, so a streamer finds no stream. lineBytes: bytes per line. pageBytes: bytes per page.
// seed: the same seed gives the same order.
std::vector<std::uint32_t> measurePageWalk(std::size_t lines, std::size_t lineBytes, std::size_t pageBytes, std::uint64_t seed);
// The buffer sizes of the latency curve: 4 KiB up, two per doubling, multiples of 256 bytes, ending
// at exactly 4 * lastLevelBytes, or at 128 MiB when that is smaller.
std::vector<std::uint64_t> measureCurveSizes(std::uint64_t lastLevelBytes);
// The index in the ascending sizes of the one to measure a cache with: the largest size whose chase
// buffer spans at most half of cacheBytes and that is above smallerBytes (the next smaller level,
// so it misses there), or nullopt when none. A chase below 1 MiB spans its footprint; from 1 MiB
// the page-local walk takes one line of each 128-byte pair, so with 64-byte lines it spans twice
// its footprint and with longer lines its footprint. lineBytes: the cache line.
std::optional<std::size_t> measurePickLevel(std::span<const std::uint64_t> sizes, unsigned lineBytes, std::uint64_t cacheBytes,
                                            std::uint64_t smallerBytes);
// What `forge hardware measure` measures the data caches and memory with, from the cache table
// alone.
struct MeasurePlan {
    unsigned lineBytes = 0;           // the first data cache's line
    std::vector<std::uint64_t> sizes; // the latency curve: measureCurveSizes of the last data level
    std::vector<std::size_t> levels;  // the data levels, as indices in the table, ascending
    std::vector<std::size_t> picked;  // for each of levels, the index in sizes of its chase
    std::uint64_t memoryBytes = 0;    // the memory buffer; 0 when memory is not measured
    std::string memoryUnmeasured;     // why memory is not measured; empty when it is
};
// The plan for caches, a table as hardwareCaches gives it, recording each data level's chase size
// in its chaseBytes. quick: the --quick memory buffer. A named error for a table with no data
// cache, an unsupported line size, or a level no curve size fits.
std::expected<MeasurePlan, std::string> measurePlan(std::span<MachineCache> caches, bool quick);
// Whether the 256-bit and FMA kernels may run, from CPUID leaf 1 ECX, leaf 7 EBX and XCR0: AVX and
// OSXSAVE set, the OS saving XMM and YMM state, and the AVX2 and FMA bits set.
bool measureHasAvx2Fma(std::uint32_t ecx1, std::uint32_t ebx7, std::uint64_t xcr0);
// Implements `forge hardware measure`. args: arguments after "measure".
int measureCommand(std::span<const std::string_view> args, Sink out, Sink err);
// Usage text for `forge hardware measure --help`.
std::string_view measureUsage();

int seekCommand(std::span<const std::string_view> args, Sink out, Sink err);

// One name in a seek snapshot. id is the NTFS file reference number, the only identity the
// unprivileged USN journal reports; hard links are several names with one id.
struct SeekName {
    std::string path;
    std::uint64_t id;
    bool operator==(const SeekName&) const = default;
};

// The journal state a snapshot is complete up to on one volume. drive is 'A'..'Z'; journal is the
// USN journal's ID; every change with a USN below checkpoint is already in the snapshot.
struct SeekVolume {
    char drive;
    std::uint64_t journal;
    std::int64_t checkpoint;
    bool operator==(const SeekVolume&) const = default;
};

struct SeekSnapshot {
    std::uint64_t timestamp;
    std::vector<SeekVolume> volumes;
    std::vector<SeekName> names; // sorted by path
};

// Immutable seek snapshots (format 2); search results own their paths and do not borrow the mapped
// bytes. names may be in any order and repeat a path; every name's drive must be one of volumes.
// timestamp is seconds since the Unix epoch.
std::expected<std::string, std::string> makeSeekIndex(std::span<const SeekName> names, std::span<const SeekVolume> volumes,
                                                      std::uint64_t timestamp);
// Validates bytes completely and returns what makeSeekIndex was given, names sorted by path. With
// an overlay (see advanceSeekOverlay), returns the snapshot as the overlay leaves it: its names
// without the dropped ones and with the added ones, at the overlay's checkpoints and timestamp.
std::expected<SeekSnapshot, std::string> readSeekIndex(std::string_view bytes, std::string_view overlay = {});

// One file ID the journal reported since a snapshot's checkpoint. rewalk: the journal says a
// directory's permissions or reparse state changed, so what is listable below it may have changed
// with no record for any of it.
struct SeekChange {
    std::uint64_t id;
    bool rewalk;
};

// What a file ID is now: every name it has (one for a directory, one per hard link for a file).
struct SeekResolved {
    std::vector<std::string> paths;
    bool directory;
};

// Catch-up for one volume in two passes over the old names, so a caller holding a million names in
// a mapped snapshot copies only the ones a change affects. Construct (every touched ID is resolved
// once, here); note() every old name; seal(); then affects() says which old names must be handed to
// replace(), whose result takes their place. The old names not affected stay as they are.
// drive: the volume's letter, since a file ID means nothing outside its volume. changes: the IDs
// touched since the old names were listed, in any order and with repeats. resolve: an ID's current
// names, or nothing when it is gone or not visible.
class SeekCatchUp
{
public:
    SeekCatchUp(char drive, std::span<const SeekChange> changes,
                const std::function<std::optional<SeekResolved>(std::uint64_t)>& resolve);
    // Whether id is one of the touched IDs. An old name whose ID is not touched needs no note(), so
    // a caller can skip it without reading its path.
    bool touches(std::uint64_t id) const;
    // First pass: one old name and its ID.
    void note(std::string_view path, std::uint64_t id);
    // Ends the first pass; affects() and replace() are meaningful only after it.
    void seal();
    // Second pass: whether this old name is touched, lies below a directory that moved or went, or
    // lies below a directory that must be walked again.
    bool affects(std::string_view path, std::uint64_t id) const;
    // After seal(): the paths that affect what is below them: where a touched name used to be, and
    // each directory to be walked. An affected old name is touched or below one of these, so a
    // caller holding its names in path order need look only there.
    std::vector<std::string> reached() const;
    // What stands in place of the affected old names: the touched IDs' current names, the names
    // that followed a moved directory, and what walk finds below each directory that needs one.
    // walk returns every visible name below a directory path. Unsorted.
    std::vector<SeekName> replace(std::span<const SeekName> affected,
                                  const std::function<std::vector<SeekName>(std::string_view)>& walk) const;

private:
    bool onDrive(std::string_view path) const;
    bool belowWalked(std::string_view path) const;

    char drive;
    std::unordered_map<std::uint64_t, bool> rewalk; // every touched ID, and whether any record asked for a walk
    std::unordered_map<std::uint64_t, std::optional<SeekResolved>> now;
    // Where each touched name used to be, and what became of it: its new path, or null when it is
    // gone. An old name below one of these did not get a record of its own.
    std::map<std::string, const std::string*, std::less<>> moved;
    std::unordered_set<std::uint64_t> known; // touched IDs the old names already held
    std::set<std::string, std::less<>> walked;
};

// One volume's part of a catch-up: the journal state reached, and the IDs touched on the way there.
struct SeekVolumeChanges {
    SeekVolume reached;
    std::vector<SeekChange> changes;
};

// A snapshot is too large to rewrite for every query, so what catch-ups changed is kept beside it
// as an overlay: which snapshot entries no longer hold, the names added, and the checkpoints
// reached. base: the snapshot. overlay: empty, or the result of an earlier call for this base.
// volumes: one entry for each of the snapshot's volumes, on the same journal and at or after the
// checkpoint held so far. resolve: a file ID's current names on the given drive, or nothing when it
// is gone or not visible. walk: every visible name below a directory path. timestamp: seconds since
// the Unix epoch, stored as the overlay's. Returns the next overlay; base is never modified.
std::expected<std::string, std::string>
advanceSeekOverlay(std::string_view base, std::string_view overlay, std::span<const SeekVolumeChanges> volumes,
                   const std::function<std::optional<SeekResolved>(char, std::uint64_t)>& resolve,
                   const std::function<std::vector<SeekName>(std::string_view)>& walk, std::uint64_t timestamp);

// Brings names up to date on one volume. drive: the volume's letter; names on other drives pass
// through, since a file ID means nothing outside its volume. changes: the IDs touched since names was
// listed, in any order and with repeats. resolve: an ID's current names, or nothing when it is gone
// or not visible. walk: every visible name below a directory path. The result is what listing the
// volume now would give, provided resolve and walk agree with that listing about what is visible;
// it is sorted by path. The order of changes does not matter because only current state is asked for.
std::vector<SeekName> applySeekChanges(char drive, std::span<const SeekName> names, std::span<const SeekChange> changes,
                                       const std::function<std::optional<SeekResolved>(std::uint64_t)>& resolve,
                                       const std::function<std::vector<SeekName>(std::string_view)>& walk);
// overlay: empty, or what advanceSeekOverlay returned for this snapshot; the search then covers the
// snapshot as the overlay leaves it, ranked as one list.
std::expected<std::vector<std::string>, std::string> searchSeekIndex(std::string_view bytes, std::string_view query,
                                                                     std::size_t limit, unsigned workers,
                                                                     std::string_view overlay = {});

// How a query matches a text, for seek's names and `forge similar --find`'s function names. tier: 0
// the whole text, 1 a prefix, 2 a substring, 3 an in-order subsequence; gaps: characters skipped
// between the first and last matched (0 below tier 3); start: where the match begins; length: the
// text's length. Lower is better, compared in that order.
struct TextScore {
    unsigned tier;
    std::size_t gaps;
    std::size_t start;
    std::size_t length;
};

// How query matches text, or nothing. text, query: case-folded UTF-8; points: query's code points.
std::optional<TextScore> scoreText(std::string_view text, std::string_view query, std::u32string_view points);

// Sink-based memory help and syntax validation; valid runtime modes return a named error directing
// callers to the native CLI entry, whose streaming JSON and fixture protocol use OS handles.
int memoryCommand(std::span<const std::string_view> args, Sink out, Sink err);
int cpuCommand(std::span<const std::string_view> args, Sink out, Sink err);

// Where an address in a module's code is: the function and source line it belongs to, the innermost
// inlined frame when the address is inlined code. Each is empty (line 0) when the symbols do not
// say. outer: the function whose machine code holds the address, which for inlined code is the one
// it was inlined into, else function itself; outerOffset: that function's first byte, as an offset
// like the address's.
struct CodeLocation {
    std::string function; // UTF-8
    std::string file;     // UTF-8
    std::uint32_t line = 0;
    std::string outer; // UTF-8
    std::uint64_t outerOffset = 0;
};

// The locations of addresses in one module, read offline from its symbols: on Windows through
// dbghelp from the matching PDB beside the module; on Linux from the ELF symbol tables, which name
// functions but carry no lines. modulePath: the module's file, UTF-8. offsets: each address minus
// the module's load address (Windows) or load bias (Linux). Returns one location per offset, or a
// named error when the module's symbols cannot be read.
std::expected<std::vector<CodeLocation>, std::string> locateCode(std::string_view modulePath,
                                                                 std::span<const std::uint64_t> offsets);
int retroCommand(std::span<const std::string_view> args, Sink out, Sink err);
int boundsCommand(std::span<const std::string_view> args, Sink out, Sink err);

struct BoundsValue {
    std::string name;
    std::string precision;
    double magnitude = 0;
    double absoluteError = 0;
};

struct BoundsStep {
    BoundsValue value;
    std::string opcode;
    int irLine = 0;
};

struct BoundsReport {
    std::string function;
    std::vector<BoundsValue> inputs;
    std::vector<BoundsStep> steps;
    BoundsValue result;
    unsigned roundingOperations = 0;
};

// Validates/canonicalizes IR with clang's LLVM reader (no optimization passes), then bounds a
// single-block scalar function relative to the same graph over the reals. Input magnitudes bound
// exact, finite floating-point arguments. Unsupported semantics and possible overflow are errors.
std::expected<BoundsReport, std::string> boundIr(std::string_view clang, std::string_view ir,
                                                 std::string_view function, std::span<const double> magnitudes);

#ifdef _WIN32
// Native CLI only, not concurrent: argv[0] is "memory". Uses actual stdin/stdout/stderr handles.
int runMemory(int argc, const wchar_t* const* argv);
std::expected<std::wstring, std::string> localProfilePath(std::wstring path);
std::expected<void, std::string> verifyLocalProfilePdb(std::wstring_view executable);

// Converts UTF-16 text, the form Windows gives arguments and paths in, to UTF-8. text: the UTF-16.
std::string utf16ToUtf8(std::wstring_view text);
// Like utf16ToUtf8, but rejects unpaired surrogates and leaves the Win32 error available.
std::optional<std::string> utf16ToUtf8Strict(std::wstring_view text);

struct _GUID;
std::string formatGuidLower(const _GUID& guid);

// Converts UTF-8 text to UTF-16, for the Win32 calls that need it. text: the UTF-8.
std::wstring utf8ToUtf16(std::string_view text);

// The stderr line forge's delay-load failure hook prints before exiting 1. loadFailed: the DLL did
// not load (else it lacks the function); dll: its name; function: the import's name, or null for an
// import by ordinal; ordinal: that import's ordinal; error: the Windows error code.
std::string delayLoadFailureMessage(bool loadFailed, const char* dll, const char* function, unsigned long ordinal,
                                    unsigned long error);

// The program CreateProcessW is given for `program`. A name with a directory part is that file,
// from the current directory, so it is made absolute: CreateProcessW searched for `dir/app.exe` as
// for a bare name, a search that skips the current directory when
// NoDefaultCurrentDirectoryInExePath is set, and failed to start it where `dir\app.exe` and
// `./dir/app.exe` ran. A bare name is left to the search.
// program: UTF-8. The error names the program.
std::expected<std::wstring, std::string> programModulePath(std::string_view program);

// Closes a Windows HANDLE (CloseHandle), so this header needs no windows.h. handle: an open handle.
void closeNativeHandle(void* handle) noexcept;

// An owned Windows HANDLE (a void*), closed when the owner goes. Empty means nullptr or
// INVALID_HANDLE_VALUE: CreateFileW fails with the second, OpenProcess and CreateEventW with the
// first, and closing either is an error. An empty one holds nullptr.
struct Handle {
    void* value = nullptr;

    Handle() = default;
    explicit Handle(void* handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept
    {
        if (this != &other)
            reset(std::exchange(other.value, nullptr));
        return *this;
    }
    ~Handle() { reset(); }
    explicit operator bool() const noexcept
    {
        return value != nullptr && value != reinterpret_cast<void*>(std::intptr_t{ -1 });
    }

    // Closes what is owned and takes handle (default: nothing).
    void reset(void* handle = nullptr) noexcept
    {
        if (*this)
            closeNativeHandle(value);
        value = handle;
    }
};

// A waitable timer whose 1 ms wait ends after 1.5 ms (measured; 15.8 ms on the fallback timer,
// `replaceHoldStep` has the measurements): a high-resolution timer (Windows 10 1803 and later),
// else an ordinary one, which waits the system tick; both auto-reset. Empty when neither can be
// made.
Handle createFineTimer();
#endif

// What a finished child process wrote and how it exited. exitCode: the process's own exit code on
// Windows; on POSIX, that same value when the process exited normally, or 128 + the signal number
// when a signal killed it (the shell's convention, since there is no separate field for that case).
struct ProcessResult {
    int exitCode;
    std::string out;
    std::string err;
    bool timedOut = false; // ProcessControl::timeoutMs elapsed and the child's process tree was killed
};

// Optional controls for runProcess. timeoutMs (1..4294967294, the longest finite single Win32
// wait): once the child has run this long, kill it and every process it started (a Job Object on
// Windows; on POSIX the child's own process group, which a descendant leaves only through setsid()
// or setpgid()) and set ProcessResult::timedOut. The deadline covers the child's own exit; while
// capturing, a descendant that outlives the child and holds its output open still delays the
// return. outputPath: send the child's stdout and stderr, interleaved in write order, to this file
// (UTF-8, created or truncated, relative to forge's working directory) instead of capturing them;
// ProcessResult::out and err then stay empty. killWithParent: the child and its descendants die when
// forge does, never orphaned. Windows: a Job Object with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, held
// only by forge, so the kernel kills the tree however forge ends (TerminateProcess included); the
// limit is lifted once the child exits normally, so a descendant that outlives it is left alone.
// POSIX: the child gets a process group of its own and PR_SET_PDEATHSIG SIGKILL; forge's SIGTERM,
// SIGHUP and SIGINT handlers kill each group. SIGKILL of forge then kills only the direct child,
// not its descendants (unverified on Linux: no Linux machine to run it on).
struct ProcessControl {
    std::optional<std::uint64_t> timeoutMs;
    std::string_view outputPath;
    bool killWithParent = false;
};

// Runs program with arguments, writes input to its stdin and closes it, and captures stdout and
// stderr. program: path of the executable, UTF-8. arguments: those after the program name.
// input: the bytes for stdin. workingDirectory: optional UTF-8 working directory for the child
// (empty inherits the caller's working directory). envOverrides: optional (NAME, VALUE) overrides
// layered onto the caller's environment without mutating global process state. control: timeout and
// output redirection. Safe to call from several threads at once: on Windows the child inherits only
// its own three standard handles, never another concurrent child's pipes or log file.
std::expected<ProcessResult, std::string>
runProcess(std::string_view program, std::span<const std::string> arguments, std::string_view input,
           std::string_view workingDirectory = {},
           std::span<const std::pair<std::string, std::string>> envOverrides = {},
           const ProcessControl& control = {});

// Runs program with arguments (UTF-8) and all three standard streams redirected to the null device.
// Returns the exit code with runProcess's signal convention, or a launch/wait error.
std::expected<int, std::string> runProcessQuiet(std::string_view program, std::span<const std::string> arguments);

// Runs program with arguments (UTF-8) on forge's own stdin, stdout and stderr, waits for it, and
// returns its exit code: on Windows the whole 32-bit code as an int (-2 stays -2), on POSIX
// runProcess's convention (128 + the signal number when a signal killed it). program without a
// directory is searched on PATH. Forge ignores Ctrl+C (and Ctrl+Break, SIGQUIT) while it waits, so
// the child alone decides what that does; on POSIX the child starts with SIGINT, SIGQUIT and
// SIGPIPE at their defaults, though forge itself ignores SIGPIPE. Returns a launch or wait error
// otherwise. envOverrides: (NAME, VALUE) pairs layered onto forge's environment for the child.
// outputToStderr: the child writes its stdout to forge's stderr too, so forge's stdout carries only
// what forge itself writes.
std::expected<int, std::string> runProcessInherited(std::string_view program, std::span<const std::string> arguments,
                                                    std::span<const std::pair<std::string, std::string>> envOverrides = {},
                                                    bool outputToStderr = false);

// Appends Unicode code point cp encoded as UTF-8 to out (ignores values above U+10FFFF).
void appendUtf8(std::string& out, std::uint32_t cp);

// bytes with each byte that does not start a valid UTF-8 sequence (RFC 3629: no overlong form,
// surrogate or code point above U+10FFFF) replaced by U+FFFD; valid sequences are copied as is.
std::string sanitizeUtf8(std::string_view bytes);

// Parses an unsigned base-10 integer (ASCII digits only, no sign or whitespace).
std::optional<std::uint64_t> parseUnsignedInt64(std::string_view text);

// SplitMix64 mixing step, also used to distribute the FNV-1a hash across buckets.
inline std::uint64_t splitmix64(std::uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

// FNV-1a's 64-bit offset basis, and one of its steps: value folded into hash. A value wider than a
// byte (a spelling's id) is folded whole, as one step.
inline constexpr std::uint64_t fnv1aBasis = 14695981039346656037ull;
inline std::uint64_t fnv1aStep(std::uint64_t hash, std::uint64_t value)
{
    return (hash ^ value) * 1099511628211ull;
}

// Stable FNV-1a over bytes, followed by SplitMix64.
inline std::uint64_t fnv1a64(std::string_view bytes)
{
    std::uint64_t h = fnv1aBasis;
    for (unsigned char c : bytes)
        h = fnv1aStep(h, c);
    return splitmix64(h);
}

// Returns path in generic UTF-8 form ('/' separators).
std::string pathToUtf8(const std::filesystem::path& path);

#ifdef _WIN32
// Wraps argument in double quotes escaped per MSVC argv splitting rules.
std::wstring quoteWindowsArg(std::wstring_view argument);
#endif

// A parsed JSON value (RFC 8259): a tagged union with typed accessors. Numbers are stored as both a
// finite double and, when representable, int64 (fractions truncate toward zero).
// Duplicate object keys are kept and get() finds the first.
struct JsonValue {
    enum class Kind {
        nullValue,
        boolean,
        number,
        string,
        array,
        object
    };
    Kind kind = Kind::nullValue;
    bool boolVal = false;
    double numVal = 0.0;
    std::optional<std::int64_t> intVal;
    std::string numRaw; // exact validated RFC 8259 numeric lexeme (empty if built programmatically)
    std::string strVal;
    std::vector<JsonValue> arrVal;
    std::vector<std::string> objKeys;
    std::vector<JsonValue> objVals;

    bool isNull() const { return kind == Kind::nullValue; }
    bool isBool() const { return kind == Kind::boolean; }
    bool isNumber() const { return kind == Kind::number; }
    bool isString() const { return kind == Kind::string; }
    bool isArray() const { return kind == Kind::array; }
    bool isObject() const { return kind == Kind::object; }

    const JsonValue* get(std::string_view key) const
    {
        if (kind != Kind::object)
            return nullptr;
        for (std::size_t i = 0; i < objKeys.size(); ++i)
            if (objKeys[i] == key)
                return &objVals[i];
        return nullptr;
    }

    JsonValue* getMut(std::string_view key)
    {
        if (kind != Kind::object)
            return nullptr;
        for (std::size_t i = 0; i < objKeys.size(); ++i)
            if (objKeys[i] == key)
                return &objVals[i];
        return nullptr;
    }

    void setKey(std::string key, JsonValue val)
    {
        if (kind != Kind::object) {
            kind = Kind::object;
            objKeys.clear();
            objVals.clear();
        }
        for (std::size_t i = 0; i < objKeys.size(); ++i) {
            if (objKeys[i] == key) {
                objVals[i] = std::move(val);
                return;
            }
        }
        objKeys.push_back(std::move(key));
        objVals.push_back(std::move(val));
    }

    std::string_view strOr(std::string_view fallback = "") const
    {
        return kind == Kind::string ? std::string_view(strVal) : fallback;
    }

    std::int64_t intOr(std::int64_t fallback = 0) const
    {
        if (kind == Kind::number)
            return intVal.value_or(fallback);
        if (kind == Kind::string) {
            std::int64_t v = fallback;
            std::from_chars(strVal.data(), strVal.data() + strVal.size(), v);
            return v;
        }
        return fallback;
    }

    double doubleOr(double fallback = 0.0) const
    {
        return kind == Kind::number ? numVal : fallback;
    }

    bool boolOr(bool fallback = false) const
    {
        return kind == Kind::boolean ? boolVal : fallback;
    }
};

// Location and message for a JSON syntax or range error. line and column are 1-based byte offsets
// within their line; offset is the 0-based byte offset in the input.
struct JsonParseError {
    std::size_t line = 1;
    std::size_t column = 1;
    std::size_t offset = 0;
    std::string message;
};

// Parses one JSON document with line/column diagnostics. text: the whole document in UTF-8.
// Rejects malformed RFC 8259 syntax, nesting deeper than 128 levels, and numbers outside the finite
// double range (including nonzero values that underflow to zero).
std::expected<JsonValue, JsonParseError> parseJsonDetailed(std::string_view text);

// Parses one JSON document. text: the whole document in UTF-8. Delegates to parseJsonDetailed.
std::optional<JsonValue> parseJson(std::string_view text);

// Appends text to out as a quoted JSON string: '"', '\\' and control bytes escaped (\b \f \n \r \t,
// else \u00XX), every other byte copied as is. text: UTF-8.
void appendJsonString(std::string& out, std::string_view text);

class JsonDocument;

// A value inside a JsonDocument, or none: a missing key or a non-container lookup, false in a test
// and answering every is*() with false. Valid until its document parses another text; `->` reads
// like the JsonValue pointers get() returns. Not for concurrent use with the same document.
class JsonRef
{
public:
    JsonRef() = default;
    explicit operator bool() const { return doc_ != nullptr; }
    const JsonRef* operator->() const { return this; }

    bool isNull() const { return is(JsonValue::Kind::nullValue); }
    bool isBool() const { return is(JsonValue::Kind::boolean); }
    bool isNumber() const { return is(JsonValue::Kind::number); }
    bool isString() const { return is(JsonValue::Kind::string); }
    bool isArray() const { return is(JsonValue::Kind::array); }
    bool isObject() const { return is(JsonValue::Kind::object); }

    // The member named key of an object; none otherwise.
    JsonRef get(std::string_view key) const;
    // An array's item i, found by stepping over the items before it; none past the end or for
    // anything else. Iterate items() to visit them all.
    JsonRef at(std::size_t i) const;
    // A string's value, escapes decoded on first read; "" for anything else.
    std::string_view str() const;
    std::string_view strOr(std::string_view fallback = "") const { return isString() ? str() : fallback; }
    // As JsonValue: an integral number, or a string holding a leading integer.
    std::int64_t intOr(std::int64_t fallback = 0) const;
    double doubleOr(double fallback = 0.0) const;
    bool boolOr(bool fallback = false) const;
    // An object's member count or an array's item count; 0 for anything else.
    std::size_t size() const;
    // An owning copy, for a value kept after the document moves on.
    JsonValue toValue() const;

    // An array's items in order (empty for anything else).
    class Items
    {
    public:
        struct Iterator {
            const JsonDocument* doc;
            std::uint32_t index;
            JsonRef operator*() const { return JsonRef(doc, index); }
            Iterator& operator++();
            bool operator==(const Iterator&) const = default;
        };
        Iterator begin() const { return { doc_, first_ }; }
        Iterator end() const { return { doc_, last_ }; }

    private:
        friend class JsonRef;
        const JsonDocument* doc_ = nullptr;
        std::uint32_t first_ = 0;
        std::uint32_t last_ = 0;
    };
    Items items() const;

    // An object's members in order (empty for anything else).
    class Members
    {
    public:
        struct Member; // defined after JsonRef, which it holds
        struct Iterator {
            const JsonDocument* doc;
            std::uint32_t index; // the key's node
            Member operator*() const;
            Iterator& operator++();
            bool operator==(const Iterator&) const = default;
        };
        Iterator begin() const { return { doc_, first_ }; }
        Iterator end() const { return { doc_, last_ }; }

    private:
        friend class JsonRef;
        const JsonDocument* doc_ = nullptr;
        std::uint32_t first_ = 0;
        std::uint32_t last_ = 0;
    };
    Members members() const;

private:
    friend class JsonDocument;
    JsonRef(const JsonDocument* doc, std::uint32_t index) : doc_(doc), index_(index) {}
    bool is(JsonValue::Kind kind) const;
    const JsonDocument* doc_ = nullptr;
    std::uint32_t index_ = 0;
};

struct JsonRef::Members::Member {
    std::string_view key;
    JsonRef value;
};

// One parsed JSON text as a flat array of nodes in document order (an object's node is followed by
// key, value, key, value...) that refer into the text. Parsing allocates nothing per value, and
// parsing the next text reuses the storage: reading a JSON-lines file line by line allocates only
// while the arrays grow to the largest line. Same syntax, limits and errors as parseJsonDetailed,
// which builds its JsonValue from this. The text must outlive every JsonRef into it.
class JsonDocument
{
public:
    std::expected<JsonRef, JsonParseError> parse(std::string_view text);

private:
    friend class JsonRef;
    friend struct JsonParser; // forge.cpp: fills nodes_
    static constexpr std::uint32_t notDecoded = 0xFFFFFFFF;
    struct Node {
        std::string_view text; // string: the bytes between the quotes, still escaped; number: its lexeme
        double num = 0.0;
        std::int64_t intVal = 0;
        std::uint32_t end = 0;   // index one past this value's subtree
        std::uint32_t count = 0; // members of an object, items of an array
        mutable std::uint32_t decoded = notDecoded; // escaped string: its slot in decoded_
        JsonValue::Kind kind = JsonValue::Kind::nullValue;
        bool escaped = false; // a string with escapes, decoded on first read
        bool hasInt = false;  // as JsonValue::intVal
        bool boolVal = false;
    };
    std::string_view decode(const Node& node) const;
    static void decodeInto(const Node& node, std::string& out);
    std::vector<Node> nodes_;
    // Decoded escaped strings; a deque so earlier slots never move, reused (capacity kept) by the
    // next parse.
    mutable std::deque<std::string> decoded_;
    mutable std::size_t decodedUsed_ = 0;
};

// --- forge json: cross-platform JSON query, shape, format, diff, check, set, and del ---

struct JsonIo {
    std::function<std::expected<std::string, std::string>()> readStdin;
    std::function<bool()> stdinIsTty;
};

// Formats a parsed JsonValue as compact (indent == 0) or indented (indent 1..8) JSON.
// Preserves exact numeric lexemes via numRaw when present. sortKeys sorts object keys recursively.
std::string formatJsonValue(const JsonValue& value, int indent = 0, bool sortKeys = false);

// Summarizes the structure of a JSON document (types, object keys capped at maxKeys, array lengths
// and merged element schemas, stopping expansion at maxDepth).
JsonValue jsonShape(const JsonValue& value, std::size_t maxDepth = 4, std::size_t maxKeys = 32);

struct JsonDiffEntry {
    std::string op; // "add", "remove", or "replace"
    std::string path;
    std::optional<JsonValue> oldVal;
    std::optional<JsonValue> newVal;
};

struct JsonDiffResult {
    std::vector<JsonDiffEntry> changes;
    std::size_t totalChanges = 0;
    bool equal = true;
    bool truncated = false;
};

// Structural semantic diff between a and b, ignoring formatting and object key order. Duplicate
// object keys use last-write semantics. limit caps entries in changes while still counting
// totalChanges.
JsonDiffResult jsonDiff(const JsonValue& a, const JsonValue& b, std::optional<std::size_t> limit = std::nullopt);

struct JsonQueryResult {
    bool isMulti = false;
    std::vector<const JsonValue*> values;
};

// Evaluates a forge json path expression against root. Returns non-owning pointers into root, or a
// named error for invalid path syntax or a missing concrete target.
std::expected<JsonQueryResult, std::string> jsonQuery(const JsonValue& root, std::string_view pathExpr);

// A forge json path naming one value, parsed once to look it up in many documents (forge table).
class JsonPath
{
public:
    // The value the path names in root (last-write for duplicate keys), or nullptr when a key is
    // absent, an index is out of range, or a step meets the wrong kind of value.
    const JsonValue* find(const JsonValue& root) const;

private:
    struct Impl;
    std::shared_ptr<const Impl> impl_;
    friend std::expected<JsonPath, std::string> compileJsonPath(std::string_view expr);
};

// Parses expr with `forge json get`'s syntax (.a.b, ["key"], [i], [-i]); rejects a path that can
// name more than one value ([], .*, slices, filters) or [-] with a named error.
std::expected<JsonPath, std::string> compileJsonPath(std::string_view expr);

// Sets an object key (creating if absent) or replaces/appends (`[-]`) an array element at pathExpr.
// Rejects wildcards, slices, filters, and missing parent containers with a named error.
std::expected<void, std::string> jsonSet(JsonValue& root, std::string_view pathExpr, JsonValue newValue);

// Deletes an object key or array element at concrete pathExpr. Rejects root `.`, `[-]`, wildcards,
// slices, filters, and missing targets with a named error.
std::expected<void, std::string> jsonDel(JsonValue& root, std::string_view pathExpr);

// Runs `forge json` with injectable stdin I/O (used by tests and jsonCommand).
int runJsonWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io);

// Implements `forge json`. args: arguments after "json".
int jsonCommand(std::span<const std::string_view> args, Sink out, Sink err);

// The process's real stdin, read to the end (json, sort and grep); wmain puts stdin in binary mode
// for each.
std::expected<std::string, std::string> readRealStdin();

// Whether the process's stdin is an interactive terminal.
bool realStdinIsTty();

// --- forge du: fast parallel disk-usage and space-hog analyzer (Windows scan; the core is
// cross-platform) ---

// A file's identity on its volume, as the file system reports it (NTFS: the 64-bit file ID in lo,
// hi 0; ReFS: all 128 bits). Hard links of one file share it. lo and hi both 0: unknown, never
// deduplicated.
struct DuId {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
};

// One directory entry as a DuSource lists it.
struct DuEntry {
    std::string name;                     // UTF-8
    bool isDir = false;
    bool isLink = false;                  // a symlink, junction or other reparse directory: reported, never followed or counted
    std::uint32_t reparseTag = 0;         // the reparse tag when the entry is a reparse point, else 0
    std::uint64_t logicalBytes = 0;       // end of file; 0 for directories and links
    std::uint64_t allocatedBytes = 0;     // bytes the file system allocated; 0 for directories and links
    std::int64_t mtime = 0;               // last write, Unix seconds
    DuId id;
};

// One directory's contents. status Denied: access refused (entries empty); Failed: any other error,
// named in message (entries hold what was read before it).
struct DuListing {
    enum class Status { Ok,
                        Denied,
                        Failed };
    Status status = Status::Ok;
    std::string message;
    std::vector<DuEntry> entries;
};

// A scan root resolved by a DuSource: the path list() takes, and the volume its file IDs belong to.
struct DuRoot {
    std::string path;
    std::uint64_t volume = 0;
};

// Where `forge du` reads directories from, so the aggregation runs on a synthetic tree in tests.
// list: the entries of the directory at a path (UTF-8, '/'-joined below a root's path); may be
// called from several threads at once. openRoot: resolves a path the user typed, or names why it is
// not a readable directory. Both empty: the platform has no scanner (`forge du: Windows only`).
struct DuSource {
    std::function<DuListing(const std::string& path)> list;
    std::function<std::expected<DuRoot, std::string>(const std::string& typed)> openRoot;
};

// Formats bytes with a binary unit and one truncated decimal ("1.5 MiB", "512 B").
std::string formatDuSize(std::uint64_t bytes);

// The cutoff Unix time of an --older-than value: "N" + s, m, h, d or w (that long before
// nowUnixSeconds), or a UTC date YYYY-MM-DD. Files last written strictly before it match. Returns a
// named error for anything else.
std::expected<std::int64_t, std::string> parseDuCutoff(std::string_view text, std::int64_t nowUnixSeconds);

// Runs `forge du` on source. args: the arguments after "du". nowUnixSeconds: the clock for relative
// --older-than values. Exit codes: 0 scanned, 1 a path cannot be opened or no scanner, 2 invalid
// arguments.
int runDuWithSource(std::span<const std::string_view> args, Sink out, Sink err, const DuSource& source, std::int64_t nowUnixSeconds);

// Implements `forge du` on the real file system (Windows only). args: the arguments after "du".
int duCommand(std::span<const std::string_view> args, Sink out, Sink err);

// --- forge sort: fast sort, unique and frequency count over UTF-8 lines (sort design) ---

// -1, 0 or 1 ordering the leading numbers of a and b exactly (no floating point): blanks, optional
// '-', digits, optional '.' and digits; anything else ends the number and no digits reads as zero.
// human: also a suffix K/k M G T P E Z Y after the number, ordered by suffix first (GNU's rule).
int sortCompareNumbers(std::string_view a, std::string_view b, bool human);

// -1, 0 or 1 ordering a and b as version strings: digit runs compare by value (leading zeros
// ignored, any length), every other byte by its value, first difference decides, a prefix sorts
// first. fold: ASCII case ignored.
int sortCompareVersions(std::string_view a, std::string_view b, bool fold);

// Runs `forge sort` with injectable stdin (JsonIo, shared with json). args: the arguments after
// "sort".
int runSortWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io);

// Implements `forge sort`. args: arguments after "sort".
int sortCommand(std::span<const std::string_view> args, Sink out, Sink err);

// Implements `forge clean`. args: arguments after "clean".
int cleanCommand(std::span<const std::string_view> args, Sink out, Sink err);

// Implements `forge pack`. args: arguments after "pack", with injectable stdin for tests.
int runPackWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io);
int packCommand(std::span<const std::string_view> args, Sink out, Sink err);

// Implements `forge watch`. args: arguments after "watch".
int watchCommand(std::span<const std::string_view> args, Sink out, Sink err);

// Implements `forge bench`. args: arguments after "bench".
int benchCommand(std::span<const std::string_view> args, Sink out, Sink err);

// --- forge grep: fast recursive text search ---

// How a pattern is read. fixed: a literal string, not a regex. ignoreCase: ASCII letters and the
// simple case pairs of Latin-1, Latin Extended-A, Greek and Cyrillic match each other (design "Case
// folding"). wholeWord: a match must not touch a word character on either side (as git grep -w).
struct GrepPatternOptions {
    bool fixed = false;
    bool ignoreCase = false;
    bool wholeWord = false;
    bool captures = false; // number the '( )' groups so GrepMatcher::find reports their spans (--replace)
};

// One line that matched. start: offset of the line's first byte. end: offset of its '\n' (or the
// buffer's end). column: 1-based byte column of the match start, or 0 when no column was asked for.
struct GrepLineRange {
    std::size_t start;
    std::size_t end;
    std::size_t column;
};

// A compiled pattern: a linear-time Pike-style NFA over UTF-8 code points, with a literal prefilter
// when every match must contain a fixed string. Immutable after compileGrepPattern, so one matcher
// is shared by all search threads.
class GrepMatcher
{
public:
    // Whether line (no '\n'; a trailing '\r' is the caller's to strip) contains a match. column: if
    // not null, receives the 0-based byte offset of the leftmost match start.
    bool matchLine(std::string_view line, std::size_t* column = nullptr) const;

    // The first matching line that starts at or after from (a line start) in bytes, or nothing.
    // needColumn: fill GrepLineRange::column (costs a full leftmost-match scan of that line).
    std::optional<GrepLineRange> nextMatchingLine(std::string_view bytes, std::size_t from, bool needColumn) const;

    // The literal every match must contain (lower-case ASCII under ignoreCase), or empty: tests
    // read it.
    std::string_view requiredLiteral() const;

    // Whether finding requiredLiteral() already proves the line matches (no NFA run needed).
    bool isPureLiteral() const;

    // The leftmost-first match in line (no '\n') that starts at or after from, a code point
    // boundary: of the matches starting there, the one Perl would pick (an earlier alternative
    // wins, a greedy repeat takes as much as it can, a lazy one as little). Anchors and \b look at
    // the whole line. spans receives 2 * (groupCount() + 1) byte offsets into line: [0], [1] the
    // whole match, [2k], [2k + 1] group k's last span, both npos for a group that took no part.
    // Returns false, spans untouched, when nothing matches.
    bool find(std::string_view line, std::size_t from, std::vector<std::size_t>& spans) const;

    // The number of capturing '( )' groups when compiled with GrepPatternOptions::captures, else 0.
    std::size_t groupCount() const;

private:
    struct Impl;
    std::shared_ptr<const Impl> impl_;
    friend std::expected<GrepMatcher, std::string> compileGrepPattern(std::string_view pattern, GrepPatternOptions options);
};

// Compiles pattern (UTF-8, no line break). Regex syntax: literals, '.', [classes] with ranges,
// negation and [:alpha:]-style names, \d \w \s \D \W \S \b \B \t, ^ $, (..) and (?:..), '|',
// * + ? {m} {m,} {m,n} (counts up to 1000; a trailing '?' makes a repeat lazy, which changes the
// span find reports but never which lines match). Backreferences,
// lookaround, named groups, inline flags, possessive/nested quantifiers and unknown escapes are
// rejected with a named error, never approximated. Returns the matcher or "invalid pattern: ...".
std::expected<GrepMatcher, std::string> compileGrepPattern(std::string_view pattern, GrepPatternOptions options);

// The offset of the first occurrence of needle in haystack, or std::string::npos. ignoreCase folds
// ASCII letters only (needle's non-ASCII bytes compare exactly). useSimd: false forces the portable
// path, so tests can check that both agree.
std::size_t grepFindLiteral(std::string_view haystack, std::string_view needle, bool ignoreCase = false, bool useSimd = true);

// What to collect from one buffer.
struct GrepSearchOptions {
    std::size_t before = 0;             // context lines before each stored selected line
    std::size_t after = 0;              // context lines after each stored selected line
    std::size_t maxStored = SIZE_MAX;   // store at most this many selected lines (all are still counted)
    std::size_t maxSelected = SIZE_MAX; // stop after this many selected lines (total is then capped at it)
    bool invert = false;                // select the lines that do not match
    bool collect = true;                // false: count only
    bool needColumn = false;            // fill GrepLine::column
};

// One stored line. ordinal: index among the stored selected lines of the selected line this line is
// (or is the context of). text: GrepFileHits::text[textOffset, textOffset + textLength), without
// '\n' or a trailing '\r'.
struct GrepLine {
    std::uint64_t line;
    std::size_t column;
    std::size_t ordinal;
    bool context;
    std::size_t textOffset;
    std::size_t textLength;
};

// The result of searching one buffer. total: exact number of selected lines, stored or not. lines:
// stored selected and context lines in file order, each line once.
struct GrepFileHits {
    std::uint64_t total = 0;
    std::vector<GrepLine> lines;
    std::string text;
};

// Searches bytes line by line (lines end at '\n'; a final line needs no '\n'; an empty buffer has
// no lines).
GrepFileHits searchGrepBuffer(std::string_view bytes, const GrepMatcher& matcher, const GrepSearchOptions& options);

// A parsed --replace template: literal text and group references (0: the whole match), in order.
struct GrepReplaceTemplate {
    struct Piece {
        std::string text; // used when group is -1
        int group = -1;
    };
    std::vector<Piece> pieces;
};

// Parses a --replace template. literal (-F): text is used as it stands. Otherwise "$$" is one '$',
// "$N" (the longest run of digits) and "${N}" insert group N, $0 the whole match, and any other '$'
// is an error. groups: the pattern's group count; a reference past it is a named error, as is a
// line break or invalid UTF-8 in text.
std::expected<GrepReplaceTemplate, std::string> parseGrepReplaceTemplate(std::string_view text, bool literal, std::size_t groups);

// What --replace does to one buffer. A line is rewritten only when it lies in [firstLine, lastLine]
// (1-based), matches every whenLine pattern and no unlessLine pattern; the buffer is touched at all
// only when each whenFile pattern matches some line and no unlessFile pattern matches any.
struct GrepReplaceSpec {
    const GrepMatcher* matcher = nullptr; // compiled with captures
    GrepReplaceTemplate replacement;
    std::vector<GrepMatcher> whenLine;
    std::vector<GrepMatcher> unlessLine;
    std::vector<GrepMatcher> whenFile;
    std::vector<GrepMatcher> unlessFile;
    std::uint64_t firstLine = 1;
    std::uint64_t lastLine = UINT64_MAX;
};

// The buffer after replacing every match on its selected lines (text, valid only when replacements
// is not 0) and how many matches were replaced. Matches on a line do not overlap; an empty match
// where the previous match ended is skipped. Lines are matched without their '\n' or '\r\n', and a
// leading UTF-8 byte-order mark is not part of line 1; every byte outside a replaced match, line
// endings and the mark included, is kept as it was.
struct GrepReplaceResult {
    std::string text;
    std::uint64_t replacements = 0;
};
GrepReplaceResult grepReplaceBuffer(std::string_view bytes, const GrepReplaceSpec& spec);

// One .gitignore line, parsed. segments: the pattern split at '/', a "**" segment meaning any
// number of directories. anchored: the pattern held a '/' (other than a trailing one), so it
// matches from the .gitignore's own directory; otherwise it matches a name at any depth.
struct GrepIgnoreRule {
    std::vector<std::string> segments;
    bool negate = false;
    bool dirOnly = false;
    bool anchored = false;
};

// Parses one .gitignore line, or nothing for a blank line or comment.
std::optional<GrepIgnoreRule> parseGrepIgnoreLine(std::string_view line);

// Parses a whole .gitignore (UTF-8 BOM and CRLF accepted) into its rules, in file order.
std::vector<GrepIgnoreRule> parseGrepIgnoreFile(std::string_view text);

// What rules (one .gitignore's, in file order) decide for relPath ('/'-separated, relative to that
// file's directory): true = ignored, false = re-included by a '!' rule, nothing = no rule matches.
// The last matching rule wins. isDirectory: whether the path is a directory (dirOnly rules need
// it).
std::optional<bool> grepIgnoreDecision(std::span<const GrepIgnoreRule> rules, std::string_view relPath, bool isDirectory);

// One file found by walkPaths: display is the '/'-separated UTF-8 path to show, osPath what mapFile
// opens.
struct WalkedFile {
    std::string display;
    std::string osPath;
};

// The files walkPaths found, sorted by display path without duplicates, and what the walk skipped.
struct WalkedFiles {
    std::vector<WalkedFile> files;
    std::size_t accessDenied = 0;
    std::size_t skippedIgnored = 0;
    std::size_t skippedLinks = 0;
};

// Expands paths as forge grep does (grep, file, lines): a directory is walked on up to threads
// workers, honouring every .gitignore from the enclosing repository's top down unless useIgnore is
// false, and always skipping .git and links; any other path is kept as named. paths: UTF-8, without
// "-". Returns the files, or "path not found: <path>".
std::expected<WalkedFiles, std::string> walkPaths(std::span<const std::string> paths, bool useIgnore, unsigned threads);

// Calls work(i) once for every i in [0, count) on up to threads workers, each taking the next i
// (grep, retro); work must write only state owned by i so the result never depends on scheduling.
template <class Work>
void forEachIndex(std::size_t count, unsigned threads, const Work& work)
{
    std::atomic<std::size_t> next{ 0 };
    auto worker = [&] {
        for (std::size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1))
            work(i);
    };
    unsigned workers = static_cast<unsigned>(std::min<std::size_t>(threads, count));
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < workers; ++t)
        pool.emplace_back(worker);
    worker();
    for (std::thread& t : pool)
        t.join();
}


// Runs `forge grep` with injectable stdin (JsonIo, shared with json); used by tests and
// grepCommand.
int runGrepWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io);

// Implements `forge grep`. args: arguments after "grep". Exit 0: a match (with --replace: something
// to replace); 1: none; 2: bad arguments (with --replace: also a file refused or not written).
int grepCommand(std::span<const std::string_view> args, Sink out, Sink err);

// --- forge plan: DAG validation, critical path, graph cuts, scheduling, and cost optimization ---

// Runs `forge plan` with injectable stdin I/O (used by tests and planCommand).
int runPlanWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io);

// Implements `forge plan`. args: arguments after "plan".
int planCommand(std::span<const std::string_view> args, Sink out, Sink err);

// --- forge deps & forge impact: polyglot dependency graph and blast-radius analyzer ---

// Runs `forge deps` with injectable stdin I/O (used by tests and depsCommand).
int runDepsWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io);

// Implements `forge deps`. args: arguments after "deps".
int depsCommand(std::span<const std::string_view> args, Sink out, Sink err);

// Runs `forge impact` with injectable stdin I/O (used by tests and impactCommand).
int runImpactWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io);

// Implements `forge impact`. args: arguments after "impact".
int impactCommand(std::span<const std::string_view> args, Sink out, Sink err);

// --- forge deps --dsm: dependency-structure matrix from the normalized Laplacian ---

// Lanczos accepts a Ritz pair (theta, v), ||v|| = 1, when ||L v - theta v|| <= this; an eigenvalue of
// the symmetric L then lies within it of theta (Weyl). ||L|| <= 2, so this is 5e-11 relative, about a
// thousand times the residual's rounding floor at a few thousand nodes (toolkit/README.md, forge deps).
inline constexpr double dsmResidualTolerance = 1e-10;

// Eigenvalues lambda_0..lambda_15 of each component: the eigengap picks k <= 15 blocks per
// component.
inline constexpr std::size_t dsmEigenvalueCount = 16;

// Lanczos vectors may take this many bytes (8 per node per vector); a component needing more is an
// error, never a truncated answer.
inline constexpr std::size_t dsmLanczosBytes = std::size_t{ 512 } << 20;

// One undirected edge of weight `weight` (> 0) between nodes a and b.
struct UndirectedEdge {
    std::size_t a;
    std::size_t b;
    double weight;
};

struct LaplacianEigenpair {
    double value;
    double residual; // ||L v - value v||, v the unit eigenvector
    std::vector<double> vector;
};

struct LaplacianSpectrum {
    std::vector<LaplacianEigenpair> pairs; // smallest first; pairs[0] is the null vector D^1/2 1
    std::size_t iterations = 0;           // Lanczos steps over all runs
    std::size_t runs = 0;                 // Lanczos runs (one start vector each)
    bool complete = false;                // the runs spanned the whole space: every eigenvalue found
};

// The smallest min(count, n) eigenpairs of the normalized Laplacian L = I - D^-1/2 A D^-1/2 of the
// connected graph on nodes 0..n-1 (n >= 1) with `edges` (parallel edges add), by Lanczos with full
// reorthogonalization and locking: each run starts from a pseudo-random vector built from `seeds`
// (one per node) orthogonal to the null vector and to the pairs locked so far; a run ends when its
// wanted Ritz pairs pass the dsmResidualTolerance test (checked on the explicit residual) or at
// breakdown, and its passing pairs below the count-th smallest locked value are locked. Runs repeat
// until one adds nothing, so a multiple eigenvalue gets all its copies up to count; one whose
// eigenvectors are orthogonal to every start vector would be missed (probability zero). Errors: a
// disconnected graph, a self-loop or a weight that is not positive and finite, the tridiagonal QL
// iteration not converging, more Lanczos vectors than dsmLanczosBytes allows.
std::expected<LaplacianSpectrum, std::string> smallestLaplacianEigenpairs(std::size_t n, std::span<const UndirectedEdge> edges,
                                                                          std::span<const std::uint64_t> seeds, std::size_t count);

// One dependency between DSM units: `from` depends on `to`, `count` times.
struct DsmArc {
    std::size_t from;
    std::size_t to;
    std::uint64_t count;
};

struct DsmComponent {
    std::vector<std::size_t> units;   // in DSM order
    std::vector<double> eigenvalues;  // the smallest min(dsmEigenvalueCount, units) of its Laplacian
    std::vector<double> residuals;    // ||L v - lambda v|| of each
    std::size_t k = 1;                // the eigengap's spectral blocks, before merging
    double gap = 0;                   // eigenvalues[k] - eigenvalues[k - 1]; 0 when k is the last index
    bool fiedlerUnique = true;        // lambda_1 is simple: lambda_2 - lambda_1 exceeds their residuals
    std::size_t iterations = 0;       // Lanczos steps
    std::size_t runs = 0;             // Lanczos runs
    bool complete = false;            // Lanczos spanned the space: every eigenvalue was found
};

struct DsmBlock {
    std::size_t component = 0;        // index into DsmResult::components
    std::vector<std::size_t> members; // in DSM order
    std::uint64_t internal = 0;       // dependencies with both ends in the block, self-loops included
    std::uint64_t external = 0;       // dependencies with exactly one end in the block
};

// A strongly connected set of two or more units, so any order puts some dependency among them
// upward. Its members are consecutive in the DSM order and lie in one block.
struct DsmCycle {
    std::vector<std::size_t> members; // in DSM order
    bool exact = true;                // its order has the fewest upward dependencies, else heuristic
    std::vector<DsmArc> upward;       // dependencies on a later unit, by `from` then `to` in DSM order
};

struct DsmResult {
    std::vector<std::size_t> order;       // every unit: components largest first, then isolated units
    std::vector<DsmComponent> components; // two or more units each, in DSM order
    std::vector<DsmBlock> blocks;         // in DSM order
    std::vector<DsmCycle> cycles;         // in DSM order
    std::vector<std::size_t> isolated;    // units with no dependency on or from another unit
};

// The eigengap's block count: the number of eigenvalues below the largest gap between consecutive
// `values` (ascending, at least two), where a gap within the four residual bounds of the largest
// ties with it and the smaller count wins, so rounding cannot pick k for a symmetric spectrum (the
// star's 0, 1, ..., 1, 2). residuals: one bound per value.
std::size_t dsmEigengapBlocks(std::span<const double> values, std::span<const double> residuals);

// The dependency-structure matrix of the units `labels` and their dependencies `arcs` (a self-loop
// counts as its block's internal dependency and is otherwise ignored). Each connected component of
// the undirected graph (edge weight: dependencies in either direction) has its Fiedler order cut
// into k contiguous blocks of least normalized cut, k from the eigengap; blocks that depend on each
// other in a cycle are merged, and the blocks, then each block's units, go in topological order,
// dependencies first, the Fiedler order breaking ties. So no dependency between two blocks points
// upward, every cycle lies in one block, and a dependency points upward only inside a cycle.
// labels: unit names (start-vector seeds, ties). Errors: an arc naming no unit, the eigensolver's.
std::expected<DsmResult, std::string> analyzeDsm(std::span<const std::string> labels, std::span<const DsmArc> arcs);

// --- forge tidy, opt, layout, bloat, buildtime, odr & traits ---

int tidyCommand(std::span<const std::string_view> args, Sink out, Sink err);
int optCommand(std::span<const std::string_view> args, Sink out, Sink err);
int layoutCommand(std::span<const std::string_view> args, Sink out, Sink err);
int bloatCommand(std::span<const std::string_view> args, Sink out, Sink err);
int buildtimeCommand(std::span<const std::string_view> args, Sink out, Sink err);
int odrCommand(std::span<const std::string_view> args, Sink out, Sink err);
// Implements `forge traits` (traits design, "forge traits"). args: the arguments after "traits".
int traitsCommand(std::span<const std::string_view> args, Sink out, Sink err);
int headersCommand(std::span<const std::string_view> args, Sink out, Sink err);
int trapsCommand(std::span<const std::string_view> args, Sink out, Sink err);
int runCommand(std::span<const std::string_view> args, Sink out, Sink err);
// The object file of C source compiled by forge run's compiler (the pinned clang) into forge run's
// per-user cache: compiled on the first call with these inputs, then reused. flags: compiler
// options ahead of the source, without the compile-only and output options. name: what messages
// call the source. The compiler's own output goes to err. Returns the object's absolute path, or a
// named error.
std::expected<std::string, std::string> cachedObject(std::string_view source, std::span<const std::string> flags,
                                                     std::string_view name, Sink err);
// Implements `forge cache` (README "forge cache"). args: the arguments after "cache".
int cacheCommand(std::span<const std::string_view> args, Sink out, Sink err);
int runTidyTests();
int runOptTests();
int runLayoutTests();
int runBloatTests();
int runBuildtimeTests();
int runOdrTests();
int runHeadersTests();
int runTrapsTests();
int runRunTests();

// --- forge table: streaming JSONL / CSV / TSV query and aggregation ---

// Where forge table's stdin comes from: real stdin in forge.exe, a string served in pieces in
// tests.
struct TableIo {
    // Reads up to buffer.size() bytes into buffer: the count, 0 at the end of input, or a named
    // error.
    std::function<std::expected<std::size_t, std::string>(std::span<char> buffer)> readStdin;
    std::function<bool()> stdinIsTty;
};

// Runs `forge table` with injectable stdin. args: the arguments after "table".
int runTableWithIo(std::span<const std::string_view> args, Sink out, Sink err, const TableIo& io);

// Implements `forge table`. args: arguments after "table".
int tableCommand(std::span<const std::string_view> args, Sink out, Sink err);
int runTableTests();

// Appends field to out as one RFC 4180 CSV field: as is, or in double quotes (inner quotes doubled)
// when it holds a comma, quote, CR or LF.
void appendCsvField(std::string& out, std::string_view field);

// Writes one compact JSON document as it is called ({"a":1,"b":[2]}: no spaces, no newlines).
// Every method throws std::logic_error naming the misuse: a value in an object without a key, a key
// outside an object or twice in a row, an end that does not match what is open or that leaves a key
// without a value, a second top-level value, a non-finite number, or text() with the document
// unfinished. The methods return the writer so calls chain.
class JsonWriter
{
public:
    JsonWriter& beginObject();
    JsonWriter& endObject();
    JsonWriter& beginArray();
    JsonWriter& endArray();

    // The next member's name; the next call must write its value. name: UTF-8, escaped as a string.
    JsonWriter& key(std::string_view name);

    // text as a string value: '"' and '\' escaped; U+0000-U+001F as \b \f \n \r \t or \u00xx
    // (lower-case hex); '/', U+007F and every other byte as is, so valid UTF-8 stays UTF-8 and
    // invalid bytes are neither checked nor changed. text: UTF-8.
    JsonWriter& string(std::string_view text);
    JsonWriter& boolean(bool value);
    JsonWriter& null();

    // value as an integer written with its own signedness, so a 64-bit unsigned value is not
    // wrapped; any integer type but bool.
    template <std::integral T>
        requires(!std::same_as<T, bool>)
    JsonWriter& integer(T value)
    {
        char digits[std::numeric_limits<T>::digits10 + 3];
        auto [end, error] = std::to_chars(digits, digits + sizeof(digits), value);
        if (error != std::errc())
            throw std::logic_error("JsonWriter: integer conversion failed");
        return numberText(std::string_view(digits, end));
    }

    // value in locale-independent fixed notation with decimals digits after the point. Negative
    // decimals means six, as printf("%.*f"). value: finite.
    JsonWriter& number(double value, int decimals);
    // A finite number in shortest round-trip notation, including scientific notation.
    JsonWriter& number(double value);

    // The finished document. Throws std::logic_error unless exactly one value is complete.
    const std::string& text() const;

    // Pre-allocates output storage when writing large documents.
    void reserve(std::size_t bytes) { text_.reserve(bytes); }

private:
    // Checks that a value may start here and writes the separator before it.
    void beginValue();
    // Marks the value just written as complete.
    void endValue();
    // Closes the innermost object or array. isObject: which one the caller ends.
    void end(bool isObject);
    // Opens an object or array. isObject: which.
    void begin(bool isObject);
    void appendString(std::string_view text);
    // Writes digits, an already formatted number, as the next value.
    JsonWriter& numberText(std::string_view digits);

    struct Frame {
        bool isObject;
        bool hasItems;
        bool keyPending;
    };
    std::string text_;
    std::vector<Frame> open_;
    bool done_ = false;
};

// Trims ASCII whitespace (space, tab, CR, LF) from both ends of text.
std::string_view trim(std::string_view text);

// Splits text into lines at LF; a final LF does not start another line ("a\nb\n" and "a\nb" both
// give the lines "a", "b"; design "Changed-lines mode"). A CR stays in its line. The views borrow
// text.
std::vector<std::string_view> splitLines(std::string_view text);

// path with every backslash turned into '/', the separator forge reports paths with.
std::string slashes(std::string path);

// Whether path ends in a supported C/C++ extension: .c .h .cc .cpp .hpp .cu.
bool hasFormatExtension(std::string_view path);

// The clang-format version forge formats with; a formatter upgrade changes this in the same commit
// as any golden-file changes it causes (design, "Style").
inline constexpr std::string_view clangFormatVersion = "23.1.1";

// The owner's style; this flow-style string gives byte-identical output to the same
// style written as a .clang-format file, on all 124 files of the four repos (design, "Style";
// checked again with clang-format 23.1.1). clang-format 23.1.1 reads "ReflowComments: false" as
// Never, which moves a block comment's first line without its continuation lines (8 misaligned block
// comments on those files, against 2 in the inputs and under 17.0.3); IndentOnly moves them together
// (2), and SpacesInLineCommentPrefix keeps "//x" as written, which IndentOnly alone rewrites. With that
// prefix minimum at 0, 23.1.1 writes the namespace end comments it adds as "//namespace", so
// FixNamespaceComments is off and clang-format adds no comment text of its own.
// Shared with the tests, which run the real clang-format CLI with this same string to check
// formatText's output against it, so it lives here rather than duplicated in format.cpp and formatTests.cpp.
inline constexpr std::string_view formatStyle =
    "{BasedOnStyle: LLVM, IndentWidth: 4, AccessModifierOffset: -4, ColumnLimit: 0, PointerAlignment: "
    "Left, BreakBeforeBraces: Custom, BraceWrapping: {AfterFunction: true, AfterClass: true, "
    "AfterControlStatement: MultiLine}, AllowShortIfStatementsOnASingleLine: AllIfsAndElse, "
    "AllowShortLoopsOnASingleLine: true, AllowShortCaseLabelsOnASingleLine: true, "
    "AlignConsecutiveShortCaseStatements: {Enabled: true}, AlignTrailingComments: {Kind: Leave}, "
    "Cpp11BracedListStyle: false, ReflowComments: IndentOnly, SpacesInLineCommentPrefix: {Minimum: 0, Maximum: -1}, "
    "FixNamespaceComments: false, SortIncludes: Never, MaxEmptyLinesToKeep: 2}";

// A clang-format executable and the version it reports ("23.1.1"; empty if unreadable).
struct ToolCandidate {
    std::string path;
    std::string version;
};

// The X.Y.Z after the first "version " in a tool's --version output, or empty if there is none.
std::string parseToolVersion(std::string_view output);

// The bin directory of the pinned LLVM in the per-user toolchain cache (inspect design, "LLVM
// 23.1.1"): <cacheRoot>\toolchains\llvm-<clangFormatVersion>\bin on Windows,
// <cacheRoot>/toolchains/llvm-<clangFormatVersion>/bin on POSIX, or empty when cacheRoot is empty.
// cacheRoot: %LOCALAPPDATA% on Windows; $XDG_CACHE_HOME or else $HOME/.cache on POSIX; UTF-8.
std::string toolchainDirectory(std::string_view cacheRoot);

// Every executable named tool found, in the design's search order, each with the version it
// reports. tool: the name without extension ("clang-format", "clang-cl", "clang++"). The order is
// the per-user toolchain cache, PATH, then on Windows C:\Program Files\LLVM and Visual Studio's
// LLVM.
std::vector<ToolCandidate> findToolCandidates(std::string_view tool);

// The path of the first candidate whose version equals clangFormatVersion, or a named error. tool:
// the name findToolCandidates searched for, used in the error. candidates: in search order, as
// findToolCandidates returns them.
std::expected<std::string, std::string> selectTool(std::string_view tool, std::span<const ToolCandidate> candidates);

// The whole contents of the file at path, or a named error. path: UTF-8.
std::expected<std::string, std::string> readFile(std::string_view path);

// A name part no other process or thread picks: 64 random bits as 16 hex digits.
std::string uniqueSuffix();

// Replaces the file at path with bytes atomically: writes a temporary file in the same directory,
// then replaces the target with it (ReplaceFileW on Windows, which keeps the original's attributes;
// fchmod to the original's mode then rename on POSIX, which keeps the temporary file's mode
// otherwise). On Windows a replace that another process's open handle blocks is retried, within a
// wait budget the whole process shares (`settleReplaceFailure`). path: an existing file, UTF-8.
// bytes: the new contents. Returns nothing, or a named error with the file untouched, except where
// `ReplaceFileW` itself took the file away (Windows errors 1176 and 1177) and moving the new contents
// onto it failed too: the error then names the temporary file that holds them.
std::expected<void, std::string> replaceFileContents(std::string_view path, std::string_view bytes);

// How long replaceFileContents may wait, in total over every replace in the process, for other
// processes to close the files it replaces. Reasoned, as the holder seen in the field was never
// caught: Windows error 1175 failed `forge plan run`'s write of its state twice, at the end of full
// builds on a 4-core i5-1035G4, and its cause was not reproduced in 26,000 probe writes (20,000 of
// a 50 KB to 4.5 MB file on a 16-core `Ryzen AI Max+ 395`, 6,000 of a 2.7 MB one on the i5,
// Defender real-time protection on and the indexer running on both). A guess, unconfirmed: an
// on-access scan of the files the build had just linked. 5 s is 13 times the i5's longest probe
// write (382 ms), 80 times the longest delay an on-access scan added to the first open of a new
// file on the `Ryzen` (62.7 ms over 600 files), and above a 1,609 ms hold made there on purpose,
// which gave error 32 and landed on retry. One budget per process, not per file: a lasting hold (an
// editor) would otherwise cost each of N files the whole bound, N times 5 s for `forge format` over
// N held files.
constexpr std::chrono::milliseconds replaceHoldBound{ 5000 };

// The due time of each wait between tries while the file is held, so a try comes every 1.5 ms
// (measured; 15.8 ms on the fallback timer): 1 ms is the finest a `createFineTimer` wait gives, and
// a failing try costs a twenty-fifth of that wait. On a 16-core `Ryzen AI MAX+ PRO 395` with 21 to
// 24% of the CPU busy, minimum over interleaved runs: a 1 ms wait of the high-resolution timer took
// median 1.54 ms (least 1.01, most 11.55, 3 runs of 1000 in each of 3 rounds), of the fallback
// timer median 15.81 ms (the system tick); a `ReplaceFileW` failing with 32 against a held target
// took median 61.9 us (least 51.4 us, 5 runs of 1000 in each of 3 rounds).
constexpr std::chrono::milliseconds replaceHoldStep{ 1 };

#ifdef _WIN32
// One replace's waiting, as `settleReplaceFailure` keeps it. start: before the first try. charged:
// how far this replace's time has been taken from the process's budget. timer: made at the first
// hold.
struct ReplaceHoldWait {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point charged = start;
    Handle timer;
};

// What replaceFileContents does after `ReplaceFileW(target, temp)` failed with error. Returns
// nothing to try again, after waiting `replaceHoldStep`; else the replace's result, with temp
// deleted where that loses nothing. The rules, and the measurements behind them, are in the comment
// at the definition. error: `GetLastError()` of the failed call. target, temp: the two paths given
// to `ReplaceFileW`. wait: this replace's, the same on every call.
std::optional<std::expected<void, std::string>> settleReplaceFailure(unsigned long error, const std::wstring& target,
                                                                     const std::wstring& temp, ReplaceHoldWait& wait);

// Gives the process its whole `replaceHoldBound` of waiting again. For tests only: one test process
// makes many replaces, and a test that holds a file must not find the budget spent.
void resetReplaceHoldBudget();
#endif

// Writes bytes to path atomically, creating the file first when it does not exist (opening for
// append never truncates one), then replacing it with replaceFileContents. path: UTF-8.
std::expected<void, std::string> writeFileAtomically(std::string_view path, std::string_view bytes);

// replaceFileContents, but only while the file still holds expected: it is read again and compared
// byte for byte just before the replace, and a difference is a named error with the file untouched
// (forge grep --apply: a file edited since it was read is never clobbered). A writer that changes
// the file between that comparison and the rename is not detected. path, bytes: as
// replaceFileContents. expected: the contents the new bytes were computed from.
std::expected<void, std::string> replaceFileContentsIfUnchanged(std::string_view path, std::string_view expected,
                                                                std::string_view bytes);

// A directory that is removed, with everything in it, when this goes out of scope. path: empty once
// moved from.
struct TempDirectory {
    std::filesystem::path path;

    TempDirectory() = default;
    explicit TempDirectory(std::filesystem::path p) : path(std::move(p)) {}
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
    TempDirectory(TempDirectory&& other) noexcept : path(std::exchange(other.path, {})) {}
    TempDirectory& operator=(TempDirectory&& other) noexcept
    {
        if (this != &other) {
            clearQuietly();
            path = std::exchange(other.path, {});
        }
        return *this;
    }
    ~TempDirectory() { clearQuietly(); }

private:
    void clearQuietly() noexcept
    {
        if (path.empty())
            return;
        try {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        } catch (...) {
        }
    }
};

// A new empty directory <prefix>-<clock>-<attempt> in the system's temporary directory, or a named
// error. prefix: names the command that owns it, such as "forge-opt".
std::expected<TempDirectory, std::string> createTempDirectory(std::string_view prefix);

// How a file ended its lines when read.
enum class LineEndings {
    lf,
    crlf,
    mixed
};

// How many of each line ending a byte stream holds, fed in pieces (format's decodeSource, forge
// file): LF with no CR before it, CR LF, and CR not followed by LF. A CR ending one piece waits for
// the next piece's first byte, so the counts do not depend on where the pieces are cut.
struct LineEndingCounts {
    std::uint64_t lf = 0;
    std::uint64_t crlf = 0;
    std::uint64_t cr = 0;
    bool pendingCr = false;

    // Counts the line endings in the next piece. bytes: the piece.
    void add(std::string_view bytes);
    // Ends the stream: a CR still waiting is a lone CR.
    void finish();
};

// A source file's text ready for formatting, and what is needed to write it back.
struct DecodedSource {
    std::string text;        // UTF-8 with LF line endings and no byte-order mark
    LineEndings lineEndings; // as read
    bool byteOrderMark;      // whether the file started with EF BB BF
};

// Checks that bytes are valid UTF-8, removes a leading byte-order mark and converts line endings to
// LF. bytes: the file's contents. Returns the decoded source or a named error.
std::expected<DecodedSource, std::string> decodeSource(std::string_view bytes);

// The bytes to write for text: its LF line endings restored to CRLF when the file used CRLF (mixed
// files are written as LF), and the byte-order mark put back if the file had one. text: formatted
// UTF-8 with LF line endings. lineEndings, byteOrderMark: from decodeSource.
std::string encodeSource(std::string_view text, LineEndings lineEndings, bool byteOrderMark);

// A run of lines, 1-based and inclusive: first <= last.
struct LineRange {
    int first;
    int last;
};

// The lines of current that a longest common subsequence of base's and current's lines leaves
// unmatched (design "Changed-lines mode"), as maximal ascending runs of consecutive 1-based line
// numbers; a line only in base (a deletion) gives no range. Lines are split at LF, and a final LF
// does not start another line ("a\nb\n" and "a\nb" both have the lines "a", "b"). Uses Myers'
// linear-space refinement (E. Myers, "An O(ND) Difference Algorithm and Its Variations", 1986,
// section 4b: find the middle snake, recurse on both halves); design "Linear-space diff" says why.
// base: the HEAD version, or empty for a whole file. current: the text now.
std::vector<LineRange> changedLines(std::string_view base, std::string_view current);

// Which elements of a and of b (as flags, in that order) a longest common subsequence of the two
// leaves unmatched: the diff under changedLines, for any two sequences of numbers.
std::pair<std::vector<bool>, std::vector<bool>> unmatchedElements(const std::vector<int>& a, const std::vector<int>& b);

// The unified diff (the hunk format of diff -u and git diff) that turns oldText into newText, or
// empty when they are equal. A line ends after each LF and lines compare byte for byte, line ending
// included, so CRLF against LF is a change and a CR is printed as is; a last line without an LF is
// followed by "\ No newline at end of file". The alignment is a minimal one from the same Myers
// diff as changedLines (git's heuristics can align ambiguous changes differently). Each hunk keeps
// context unchanged lines on either side; hunks with at most 2 * context unchanged lines between
// them merge, as in GNU diff and git. Output: "--- oldLabel", "+++ newLabel", then the hunks, each
// line ending in LF.
std::string unifiedDiff(std::string_view oldLabel, std::string_view newLabel, std::string_view oldText, std::string_view newText,
                        std::size_t context = 3);

// Which lexical form a comment took: `//` to end of line, or `/* */`.
enum class CommentKind {
    line,
    block
};

// A comment's bytes in the source: [begin, end). A block comment includes its /* and */;
// a line comment starts at // and ends before the newline that finishes it.
struct Comment {
    std::size_t begin;
    std::size_t end;
    CommentKind kind;
};

// Finds every comment in C or C++ source, in order. source: UTF-8 text with LF line endings.
// Returns a named error for input that cannot be lexed.
std::expected<std::vector<Comment>, std::string> findComments(std::string_view source);

// Why a comment paragraph is left as written. none: the reflow may fill it.
enum class Protection {
    none,
    directive,
    mixedPrefix,
    indented,
    table,
    banner,
    code,
    numbered,
    doxygen,
    intro,
    bullet,
    label,
    url
};

// One physical line of a comment unit.
struct UnitLine {
    std::size_t begin;     // offset of the line's first byte in the source
    std::size_t end;       // offset of the '\n' that ends it, or the source size
    std::string_view text; // comment text after the prefix, without trailing spaces or */; empty if none
    int textColumn;        // column where text starts
};

// Consecutive text lines of a unit, between lines with no text.
struct Paragraph {
    std::vector<UnitLine> lines;
    Protection protection = Protection::none;
    std::vector<bool> breakAfter; // breakAfter[i]: a hard break follows lines[i]; same size as lines
};

// A comment-only // run or /* */ block, the unit the reflow works on.
struct CommentUnit {
    CommentKind kind = CommentKind::line;
    std::string_view opener;   // "/*" or "/**" for a block; empty for a line run
    std::string_view prefix;   // "//", "///" or "//!" for a line run; "*" or "" for a block's continuation lines
    std::vector<Paragraph> paragraphs;
};

// Groups source's comments into reflow units and classifies their paragraphs.
// source: UTF-8 C or C++ text with LF line endings. Returns the units in order, or findComments'
// error.
std::expected<std::vector<CommentUnit>, std::string> findCommentUnits(std::string_view source);

// Comment reflow width when the style sets no limit (ColumnLimit 0, forge's own style): comments
// need some width, and 100 is the owner's choice.
inline constexpr int defaultCommentWidth = 100;

// Reflows every comment paragraph whose protection is none and at least one of whose lines (a
// 1-based line number in source) lies in one of ranges, to lines of at most width columns (design
// rule 6, "Changed-lines mode"). source: UTF-8 C or C++ text with LF line endings. ranges:
// ascending and non-overlapping; whole-file callers pass a range covering every line. Returns the
// new text, which differs from source only inside those paragraphs, or findCommentUnits' error.
// width: the column limit of a comment line.
std::expected<std::string, std::string> reflowComments(std::string_view source, std::span<const LineRange> ranges,
                                                       int width = defaultCommentWidth);

// The width comments reflow to under style for fileName: clang-format's effective ColumnLimit
// (`--dump-config`, so BasedOnStyle, nesting and per-language sections count), or
// defaultCommentWidth when that is 0; nothing when the style's ReflowComments is Never ("false"),
// which turns forge's reflow off. forge's own formatStyle answers without a process. Cached per
// (style, file extension), so a repository costs one clang-format run per extension. Returns the
// width or nothing, or a named error if clang-format rejects the style.
std::expected<std::optional<int>, std::string> commentReflowWidth(std::string_view clangFormat, std::string_view style,
                                                                  std::string_view fileName);

// Formats text: on each pass, the lines that differ from base get clang-format with one
// "--lines=<first>:<last>" per range (no line differing means clang-format is not run: without
// "--lines" it would format the whole file), then the comment reflow runs on the lines that then
// differ from base in its output (ranges are recomputed because clang-format and the reflow both
// move line numbers), repeated until a pass leaves its input unchanged, at most 3 passes (design
// "Per file", "Changed-lines mode"). clangFormat: path of the pinned clang-format. style: the
// --style= value, as in FormatTarget. fileName: the name clang-format uses to pick the language,
// and the name a clang-format failure is prefixed with. text: LF text from decodeSource. base: the
// HEAD version, LF text from decodeSource, or empty for a whole file. Returns the formatted text,
// or a named error.
std::expected<std::string, std::string> formatText(std::string_view clangFormat, std::string_view style,
                                                   std::string_view fileName, std::string_view text,
                                                   std::string_view base);

// One file for `forge format`: its path, the HEAD version to diff against (design "Changed-lines
// mode"), and clang-format's --style= value: "file:<top level>/.clang-format" when the file's
// repository has one, else forge's formatStyle (inspect design, "A repository's .clang-format").
struct FormatTarget {
    std::string path;                             // UTF-8
    std::string base;                             // the HEAD version's raw bytes, undecoded; empty for a whole file
    std::string style = std::string(formatStyle); // clang-format's --style= value
};

// The --style= value for files in the repository whose top level is root:
// "file:<root>/.clang-format" when that file exists, else forge's formatStyle. root: the top level
// as git gives it, UTF-8.
std::string styleForRoot(std::string_view root);

// The --style= value for a file in directory: styleForRoot of directory's repository, or forge's
// formatStyle when directory is in no repository. directory: UTF-8. Returns the style, or a named
// error if git cannot start.
std::expected<std::string, std::string> styleForDirectory(std::string_view directory);

// Every C/C++ file (design "Command line"'s six extensions) git tracks in the repository containing
// directory, as whole-file targets with absolute UTF-8 paths in git's order and the repository's
// style. directory: a directory inside the repository, UTF-8. wanted: which paths count, for a
// caller that reads other extensions. Returns the targets, or a named error.
std::expected<std::vector<FormatTarget>, std::string> listTrackedFiles(std::string_view directory,
                                                                       bool (*wanted)(std::string_view) = hasFormatExtension);

// Formats the file at target.path in place: decode the file and target.base with decodeSource (a
// base that does not decode is a named error saying it is the HEAD version), formatText, encode,
// and write only if the bytes changed (design "Per file", "Changed-lines mode"). clangFormat: path
// of the pinned clang-format. target: the file and its HEAD version.
// Returns whether the file changed (or would change in check mode), or a named error.
std::expected<bool, std::string> formatFile(std::string_view clangFormat, const FormatTarget& target, bool check = false);

// Formats every target in targets with formatFile, on workers threads, and writes the results in
// the order of targets: each changed file's path on out, one per line; each error on err as "forge
// format: <error>"; then "forge format: <C> changed, <U> unchanged, <E> errors" on err.
// clangFormat: path of the pinned clang-format. targets: the files. workers: how many are formatted
// at once, at least 1. Returns 1 on error or if check mode finds a change, 0 otherwise.
int formatFiles(std::string_view clangFormat, std::span<const FormatTarget> targets, int workers, Sink out, Sink err,
                bool check = false);

// The files that differ from HEAD (staged or unstaged), plus every untracked C/C++ file, each with
// the HEAD version to diff against (design "Changed-lines mode", "Files and HEAD versions"): a
// deleted file is skipped; a renamed file targets its new path with the old path's HEAD version;
// an added or untracked file has no HEAD version; an unmerged file is a named error saying to
// resolve the conflict first; every target has the repository's style. directory: a directory
// inside the repository, UTF-8. wanted: which paths count, as for listTrackedFiles. Returns the
// targets in git's order (changed files first, then untracked files), or a named error.
std::expected<std::vector<FormatTarget>, std::string> listChangedFiles(std::string_view directory,
                                                                       bool (*wanted)(std::string_view) = hasFormatExtension);

// The word lists compiled into forge, one word per line: english.txt, SCOWL's English Speller
// Database at size 85 with US, GB, CA and AU spellings (its header holds the licence), and
// words.txt, forge's own words. synonymWordsText is synonyms.txt, `forge similar --find`'s
// thesaurus, one group per line (`parseThesaurus`). cacheRuntimeText is cacheRuntime.c, the C
// source of the runtime `forge cache flags` compiles. predefinesText is predefines.txt, what clang
// predefines for each target, driver, language and standard, and unicodeText unicode.txt, the
// characters of identifiers and the characters' names (`forge tokens`). build.sh generates their
// definitions.
extern const char englishWordsText[];
extern const std::size_t englishWordsSize;
extern const char addedWordsText[];
extern const std::size_t addedWordsSize;
extern const char synonymWordsText[];
extern const std::size_t synonymWordsSize;
extern const char cacheRuntimeText[];
extern const std::size_t cacheRuntimeSize;
extern const char predefinesText[];
extern const std::size_t predefinesSize;
extern const char unicodeText[];
extern const std::size_t unicodeSize;

// Hashes std::string and std::string_view alike, so a set of strings can be searched with a view.
struct TextHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view text) const { return std::hash<std::string_view>{}(text); }
};

// A set of lower-case words.
using WordSet = std::unordered_set<std::string, TextHash, std::equal_to<>>;

// The words `forge spell` knows.
struct Dictionary {
    WordSet listed; // SCOWL's words; each has exactly the forms the list gives it
    WordSet added;  // forge's words and the code's identifiers; the English rules inflect those not also listed
};

// Adds a one-word-per-line list to set, lower-cased and trimmed, skipping empty lines, lines
// starting with '#', and a SCOWL header (everything up to a line "---"). text: the list. set: the
// words.
void addWordList(std::string_view text, WordSet& set);

// Adds every identifier in source's code (the text outside comments) to set, lower-cased: whole,
// for comments that write it in another case (`colmax` for `colMax`), and as its runs of 3 or more
// letters between digits, underscores and camelCase boundaries. source: UTF-8 C or C++ with LF line
// endings. set: the words. Returns nothing, or findComments' error.
std::expected<void, std::string> addIdentifiers(std::string_view source, WordSet& set);

// Whether word is spelled right: listed or added; a possessive ('s, s') or 'd of a known word; a
// regular inflection (-s -es -ies, -ed, -er, -est, -ing, -ers, -ings, -ly) of an added word that is
// not listed, spelled by the English rules for e, y, ie, o and a doubled consonant. dictionary: the
// words. word: lower case.
bool isKnownWord(const Dictionary& dictionary, std::string_view word);

// A comment word the dictionary does not know.
struct Misspelling {
    int line;         // 1-based
    int column;       // 1-based, in code points
    std::string word; // as written
};

// What checking comments looked at.
struct SpellCounts {
    int checked = 0; // words of 3 or more letters looked up
    int skipped = 0; // chunks left unchecked because they hold code: digits, _ . / \ ` @ and the like
};

// Checks the words in source's comments against dictionary and returns the unknown ones in order.
// Chunks between spaces lose surrounding punctuation; a chunk holding anything but letters,
// apostrophes and hyphens is code and skipped; a camelCase word not known whole is checked by part.
// dictionary: the words. source: UTF-8 C or C++ with LF line endings. counts: incremented.
// Returns the unknown words, or findComments' error.
std::expected<std::vector<Misspelling>, std::string> spellCheckSource(const Dictionary& dictionary, std::string_view source,
                                                                      SpellCounts& counts);

// Checks the comments of every target: SCOWL's list and forge's words, plus the identifiers of all
// targets, then each file's unknown words on the lines that differ from its base (all lines when
// the base is empty), written to out as "<path>:<line>:<column>: <word>"; errors and a summary go
// to err. targets: the files. Returns 0 if every word is known and every file was read, 1
// otherwise.
int spellFiles(std::span<const FormatTarget> targets, Sink out, Sink err);

enum class ClaimStatus {
    recognized,
    ambiguous,
    unsupported
};

// An opaque proposition; negation is explicit, not inferred from the meaning of its words.
struct ClaimProposition {
    std::string text;
    bool negated = false;
};

struct ClaimImplication {
    ClaimProposition antecedent;
    ClaimProposition consequent;
};

struct ClaimFinding {
    int line = 1;
    int column = 1;
    std::string sentence;
    ClaimStatus status = ClaimStatus::unsupported;
    std::string reason;
    std::string pattern;
    std::vector<ClaimImplication> implications;
};

// Input is decoded UTF-8 with LF endings. Locations are 1-based code-point columns. Recognizes
// bounded conditional syntax, not grammatical correctness or code behavior.
std::vector<ClaimFinding> inspectClaims(std::string_view text);
std::expected<std::vector<ClaimFinding>, std::string> inspectCommentClaims(std::string_view source);
int claimsCommand(std::span<const std::string_view> args, Sink out, Sink err);

enum class GrammarNumber {
    singular,
    plural
};

struct GrammarNoun {
    std::string text;
    GrammarNumber number;
};

struct GrammarParse {
    GrammarNoun subject;
    std::optional<GrammarNoun> ofObject;
    std::string finiteVerb;
    GrammarNumber verbNumber;
    std::string predicate;
    bool negated = false;
};

struct GrammarDiagnostic {
    std::string rule;
    std::string message;
};

// Shares the recognized/ambiguous/unsupported vocabulary with conditional analysis. Recognition
// means only that the sentence fits the bounded grammar, not that it is correct.
struct GrammarAnalysis {
    ClaimStatus status = ClaimStatus::unsupported;
    std::string reason;
    std::optional<GrammarParse> parse;
    std::vector<GrammarDiagnostic> diagnostics;
};

// One declarative sentence: determiner + known noun [+ of noun phrase] + be [+ not] + adjective.
// Fixed local vocabulary, no model or network. Unknown constructions produce no diagnostics.
GrammarAnalysis inspectGrammarSentence(std::string_view sentence);

// --- forge inspect: reading PE (and, later, ELF) binaries (inspect design, "5. forge inspect").
// ---

// A read-only mapping of a whole file's bytes, unmapped in the destructor (why: a vendor library
// can be 500 MB, and inspect touches only its headers and tables). Move-only, so the mapping is
// released exactly once.
class MappedFile
{
public:
    MappedFile() = default;
    MappedFile(MappedFile&& other) noexcept;
    MappedFile& operator=(MappedFile&& other) noexcept;
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    ~MappedFile();

    // The mapped file's bytes: empty for an empty file, otherwise valid until this object is
    // destroyed.
    std::string_view bytes() const
    {
        return data_ == nullptr ? std::string_view() : std::string_view(static_cast<const char*>(data_), size_);
    }

private:
    void* data_ = nullptr;
    std::size_t size_ = 0;

    // Releases data_ (UnmapViewOfFile on Windows, munmap on POSIX) if it holds a mapping; shared by
    // the destructor and move assignment so neither repeats the platform call.
    void unmap() noexcept;

    friend std::expected<MappedFile, std::string> mapFile(std::string_view path);
};

// Maps the whole file at path read-only: CreateFileW/CreateFileMappingW/MapViewOfFile on Windows,
// open/mmap on POSIX; an empty file maps to an empty view without calling the mapping functions
// (Windows refuses a zero-length mapping). path: UTF-8. Returns the mapping, or a named error
// worded as readFile's.
std::expected<MappedFile, std::string> mapFile(std::string_view path);

// File or stdin bytes loaded by a CLI command (json, plan).
struct LoadedCliInput {
    std::string sourceName;
    std::optional<MappedFile> mapped;
    std::string owned;
    bool fromStdin = false;
    std::string_view bytes() const { return mapped ? mapped->bytes() : std::string_view(owned); }
};

// Loads a file (mapped) or stdin (rejecting an interactive terminal when no file was given).
// toolPrefix: e.g. "forge json" or "forge plan". Returns LoadedCliInput or (exitCode, message).
std::expected<LoadedCliInput, std::pair<int, std::string>> loadCliInput(std::string_view toolPrefix,
                                                                        std::optional<std::string_view> fileArg,
                                                                        const JsonIo& io);

// Validates bytes as UTF-8 (RFC 3629): rejects a continuation byte where a lead byte is expected, a
// lead byte C0, C1 or F5-FF, a sequence cut short by a non-continuation byte or the end, an
// overlong 3- or 4-byte encoding, a surrogate, and a code point above U+10FFFF.
// bytes: text with any byte-order mark already removed. Returns nothing on success, or the error
// naming the offending sequence's own lead byte (or, for a stray continuation byte, that byte
// itself) at its 1-based line and in-line byte position.
std::expected<void, std::string> validateUtf8(std::string_view bytes);

// The 0-based offset of the first byte validateUtf8 rejects (the offending sequence's lead byte, or
// a stray continuation byte), or nothing when bytes are valid UTF-8. A sequence cut short by the
// end of bytes is rejected at its lead byte. bytes: the text to check.
std::optional<std::size_t> firstInvalidUtf8Offset(std::string_view bytes);

// One library a binary needs (inspect design, "Output").
struct NeededLibrary {
    std::string name;
    bool delayLoad = false;              // listed in the PE delay-load import directory
    bool apiSet = false;                 // name starts "api-ms-" or "ext-ms-", ASCII case ignored
    std::optional<std::string> resolved; // report path of the inspected file it loads, if any
    bool operator==(const NeededLibrary&) const = default;
};

// One symbol a binary defines for others.
struct ExportedSymbol {
    std::string name;                     // "#<ordinal>" for a PE export that has no name
    std::optional<std::string> kind;      // "function" or "data"; none for a PE forwarder
    std::optional<std::string> forwarder; // a PE forwarder's target as written, "kernel32.HeapAlloc"
    std::optional<std::string> version;   // ELF symbol version; none for PE
    bool operator==(const ExportedSymbol&) const = default;
};

// One symbol a binary takes from others.
struct ImportedSymbol {
    std::optional<std::string> library; // the PE DLL it comes from
    std::string name;                   // "#<ordinal>" for a PE import by ordinal
    std::optional<std::string> version; // ELF only
    bool operator==(const ImportedSymbol&) const = default;
};

// One ELF version requirement (.gnu.version_r); unused for PE.
struct RequiredVersion {
    std::string library;
    std::string version;
    bool operator==(const RequiredVersion&) const = default;
};

// What forge inspect reports for one file; the JSON fields in the same order.
struct BinaryReport {
    std::string path;                // the report path: see "Command" below
    std::string format;              // "pe"
    std::string machine;             // "x86-64" or "aarch64"
    std::string kind;                // "executable" or "library"
    std::optional<std::string> name; // the PE export directory's DLL name
    std::vector<NeededLibrary> needed;
    std::vector<std::string> runpath; // ELF only
    std::vector<std::string> rpath;   // ELF only
    std::vector<ExportedSymbol> exports;
    std::vector<ImportedSymbol> imports;
    std::vector<RequiredVersion> requiredVersions;
    bool operator==(const BinaryReport&) const = default;
};

// What a binary's header says, any machine and either byte order (inspect --resolve, forge file). A
// code the tables do not name is given as "0x" and its hex digits.
struct BinaryHeader {
    std::string format;  // "pe", "elf" or "macho"
    std::string machine; // "x86", "x86-64", "arm", "aarch64", ...; empty for a Mach-O universal binary
    std::string kind;    // pe: "executable" or "library" (IMAGE_FILE_DLL); elf: e_type ("relocatable",
                         // "executable", "shared" (a shared library or a PIE executable), "core");
                         // macho: filetype ("object", "executable", "dylib", "bundle", ...) or
                         // "universal"
    int bits = 0;        // 32 or 64 (PE: the optional header's magic); 0 when the header does not say
    bool bigEndian = false;
};

// Reads the header at the start of bytes as PE (MZ, then "PE\0\0" at e_lfanew: needs e_lfanew + 26
// bytes), ELF (20 bytes) or Mach-O (16 bytes; a universal binary 8). bytes: the file's first bytes
// or all of it. Returns the header, or nothing when bytes hold none of these (or too few bytes of
// one).
std::optional<BinaryHeader> peekBinaryHeader(std::string_view bytes);

// Reads bytes as a PE32+ file for x86-64 or AArch64 (inspect design, "5. forge inspect", "Reading a
// PE file"): the DOS and COFF headers, the optional header's data directories, the section table,
// exports, imports and delay-load imports. path: the report path stored in the result and named in
// every error; not read from bytes. bytes: the whole file (from mapFile, or a fixture in tests).
// Returns the report, or a named error naming path.
std::expected<BinaryReport, std::string> readPe(std::string_view path, std::string_view bytes);

// Reads bytes as a little-endian ELF64 file for x86-64 or AArch64 (inspect design, "5. forge
// inspect", ELF instructions): e_ident, the header, the section headers, and, when a SHT_DYNAMIC
// section is present, the dynamic section's needed libraries, soname, runpath/rpath and DT_FLAGS_1,
// and .dynsym's exports and imports with their .gnu.version/.gnu.version_d/.gnu.version_r versions.
// A file with no SHT_DYNAMIC section is statically linked: its report has no needed libraries,
// imports, exports, required versions or name. path: the report path stored in the result and named
// in every error; not read from bytes. bytes: the whole file (from mapFile, or a fixture in tests).
// Returns the report, or a named error naming path.
std::expected<BinaryReport, std::string> readElf(std::string_view path, std::string_view bytes);

// Fills in every report's needed[].resolved (inspect design, "Resolution"): for PE, the first
// report, in report order, that is a PE file in the needed entry's importer's own directory (its
// path up to the last "/", or empty) whose file name matches the needed name ignoring ASCII case;
// an API set is left unresolved, since Windows maps those names itself. For ELF, the importer's
// runpath if not empty else its rpath, each directory's $ORIGIN/${ORIGIN} expanded to the
// importer's own directory and normalised lexically, matched against every ELF report's path
// exactly; a needed name holding "/" is never searched. No file system access, and never PATH,
// LD_LIBRARY_PATH or a system directory. reports: every file read, updated in place.
void resolveNeeded(std::span<BinaryReport> reports);

// The JSON document for reports: {"files":[...]}, compact, one object per file with the
// BinaryReport fields in order and a trailing newline. reports: in the order to print them.
std::string inspectJson(std::span<const BinaryReport> reports);

// Implements `forge inspect <path>...` ("Command"): each path is read as a PE file (a file starting
// with the ELF magic is a named error; anything else is skipped when found by walking a directory,
// or a named error when named directly), or walked recursively if it names a directory, its regular
// files (including links to files, not links to directories) inspected in sorted report-path order;
// then every report is resolved and printed as one JSON document. paths: the arguments after
// "inspect", already checked for --help and non-emptiness by the caller. out: the JSON. err: each
// error as it is met, then "<R> read, <S> skipped, <E> errors". Returns 0 with no errors, else 2.
int inspectPaths(std::span<const std::string> paths, Sink out, Sink err);

// Injectable loader/environment configuration for `forge inspect --resolve` and `--path`.
struct InspectEnv {
    std::string pathEnv;
    char listSeparator =
#ifdef _WIN32
        ';';
#else
        ':';
#endif
    bool caseInsensitiveFs =
#ifdef _WIN32
        true;
#else
        false;
#endif
    std::string pathextEnv;
    std::string ldLibraryPath;
    std::vector<std::string> systemDirs;
};

int runInspectResolve(std::span<const std::string_view> args, Sink out, Sink err, const InspectEnv& env);
int runInspectPath(std::span<const std::string_view> args, Sink out, Sink err, const InspectEnv& env);
int inspectCommand(std::span<const std::string_view> args, Sink out, Sink err);

// One translation unit from compile_commands.json. top: the top of the repository the database was
// read for (`canonicalTop`, set by `readDatabaseUnits`), inside which none of the arguments may
// load code (`checkCodeLoads`); empty when none is known, and then none may load any.
struct CompileCommand {
    std::string directory;
    std::string file;
    std::vector<std::string> arguments;
    std::string top = {};
};

// Whether the database's compiler takes cl-style flags: the file name of the command's first
// argument is cl, cl.exe, clang-cl or clang-cl.exe (case-insensitive).
bool isClStyle(const CompileCommand& command);

// argument, but with clang-cl's -openmp, -openmp- and -openmp:experimental spelled /openmp,
// /openmp- and /openmp:experimental when clStyle (the compiler is cl-style). clang-cl reads both
// spellings alike, but whatever drops `-o<file>` by its prefix drops the dash spelling too: forge's
// own output stripping did, and clang-tidy's still does (LLVM 23.1.1), so the unit was parsed
// without _OPENMP.
// To clang, and behind /clang:, -openmp is -o with the file `penmp`, so other arguments are
// unchanged.
std::string slashedOpenMp(std::string_view argument, bool clStyle);

// directory and name joined with exactly one separator, or name alone when directory is empty.
std::string joinPath(std::string_view directory, std::string_view name);

// The same, made in into, whose memory a caller that joins in a loop keeps from one join to the
// next.
void joinInto(std::string& into, std::string_view directory, std::string_view name);

// Whether path starts with a separator or has a drive letter.
bool isAbsolutePath(std::string_view path);
// Whether argument names file, two paths of a compile command whose directory is directory: each
// taken under directory unless absolute, `\\` as `/`, and on Windows in either case.
bool namesFile(std::string_view argument, std::string_view file, std::string_view directory);

// path with "." and ".." resolved, '/' separators.
std::string lexicallyNormal(std::string_view path);

// path with each Windows 8.3 short name in it (`RUNNER~1`) spelled as the long name it stands for,
// which is how git names a repository's top: `std::filesystem::absolute` and `current_path` keep a
// short name as given, and a path so spelled is then not below that top. The longest part of path
// that exists is expanded and the rest kept as it is. A path without a `~` has no short name and is
// returned without a system call; off Windows path is returned. path: absolute, UTF-8, '/'
// separators, as the result is.
std::string longPath(std::string path);

// path in the form two spellings of one file compare equal in: / separators, and on Windows lower
// case.
std::string normalizedPath(std::string path);

// Puts path in normalizedPath's form in place.
void normalizePath(std::string& path);

// Whether path is root or below it, compared in normalizedPath's form. path, root: UTF-8.
bool isPathUnderRoot(std::string_view path, std::string_view root);

// root (a repository's top) as `compilerFile` spells a file in it, links followed and, on Windows,
// a short name long, so that whether a file is inside it can be told from the two spellings; root
// itself when it cannot be followed.
std::string canonicalTop(std::string_view root);

// The hash behind the cache keys of forge similar, forge keys and forge plan run: FNV-1a over 64
// bits. A cache key is not a security boundary and nobody forges inputs against it: a collision
// (two different input states with one key, chance about 2^-64 for each pair of states) only reuses
// a stale result, one unit's or one task's outputs, until its next edit, so a cryptographic hash
// would cost code for no gain.
struct Hasher {
    std::uint64_t value = 14695981039346656037ull;

    void add(std::string_view bytes)
    {
        for (unsigned char c : bytes) {
            value ^= c;
            value *= 1099511628211ull;
        }
        // The length keeps ("ab", "c") apart from ("a", "bc").
        add(static_cast<std::uint64_t>(bytes.size()));
    }

    void add(std::uint64_t number)
    {
        for (int shift = 0; shift < 64; shift += 8) {
            value ^= (number >> shift) & 0xff;
            value *= 1099511628211ull;
        }
    }

    std::string hex() const
    {
        char buffer[17];
        std::snprintf(buffer, sizeof buffer, "%016llx", static_cast<unsigned long long>(value));
        return buffer;
    }
};

// text with its ASCII capitals in lower case.
std::string lowered(std::string_view text);

// A path from UTF-8 text, correct on Windows where char paths are in the ANSI code page.
std::filesystem::path pathFromUtf8(std::string_view text);

// Adds a file to a cache key: its path, whether it could be read, and its contents. A file that
// appears or disappears therefore changes the key. hasher: the key being built. path: UTF-8.
// Returns the read error for a file that cannot be read, after hashing that fact.
std::expected<void, std::string> hashFile(Hasher& hasher, std::string_view path);

// The hash a cache key takes of a file's contents: Hasher over bytes. One function, so that the
// contents a parse used and the same contents read from disk later hash alike.
inline std::uint64_t contentHash(std::string_view bytes)
{
    Hasher hasher;
    hasher.add(bytes);
    return hasher.value;
}

// A regular file's size and last write time (FILETIME ticks on Windows, file_time_type ticks
// elsewhere); exists is false for a missing file or a directory.
struct FileStatMeta {
    bool exists = false;
    std::uint64_t size = 0;
    std::int64_t mtimeTicks = 0;
};

// The size and last write time of the file at path (UTF-8), in currentFileTimeTicks' units.
FileStatMeta statFileMeta(std::string_view path);

// Now, in statFileMeta's time units, from the clock file systems stamp writes with: the system time
// as of the last clock tick (GetSystemTimeAsFileTime, CLOCK_REALTIME_COARSE), so a file written
// after this returns never has an earlier last write time. On NTFS this held for 4000 of 4000
// writes, while 3067 of them were stamped before a precise reading taken just before the write (up
// to 15.5 ms; i5-1035G4, Windows 11). Linux stamps with the coarse clock or a finer one (reasoned
// from the kernel's current_time, not measured).
std::int64_t currentFileTimeTicks();

// The prerequisites of every rule in a Make-format dependency file, as clang's and gcc's -MD write
// it, each named once, in order of first appearance. A rule is its targets, a token ending in ':',
// then its prerequisites, up to a newline that no backslash continues; LF or CRLF. Within a name,
// 2N+1 backslashes before a space are N backslashes and a space, 2N are N backslashes that end the
// name; "\#" is '#', "$$" is '$', and any other backslash is itself, so a Windows path such as
// C:\a\b.h reads as written. text: the file's contents. Returns a named error for text with no rule
// or a rule with no ':' ending a token, such as "t:a" (a colon inside a token is part of a name, as
// in a drive letter).
std::expected<std::vector<std::string>, std::string> parseDependencyFile(std::string_view text);

// A directory's entry names, sorted; ok is false when it could not be listed.
struct CachedDirListing {
    bool ok = false;
    std::vector<std::string> names;
};

// What validating many cache keys in one run shares: each file is read and hashed once and each
// directory listed once, however many units name them. Thread-safe.
struct ValidationCache {
    // ok: the file could be read; contentsOrError: then its contents, else the read error.
    struct FileEntry {
        bool ok = false;
        std::string contentsOrError;
        FileStatMeta meta;
        std::uint64_t contentHash = 0;
    };

    // The file at path (UTF-8), read on the first call of the run.
    std::shared_ptr<FileEntry> getFile(const std::string& path);
    // The directory at path (UTF-8), listed on the first call of the run.
    std::shared_ptr<CachedDirListing> getDir(const std::string& path);

private:
    std::mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<FileEntry>> files;
    std::unordered_map<std::string, std::shared_ptr<CachedDirListing>> dirs;
};

// Adds to a cache key the sorted entry names of every include directory the command names (keys
// design, "The cache"), so that a new header that would shadow the one a unit read changes the key.
// The directories are the arguments of -I, -isystem, -iquote, -idirafter, /I, /imsvc, /external:I
// and -external:I, joined or as the next argument. hasher: the key being built. command: the
// database entry. relativeTo: what a relative directory is relative to: the command's directory for
// forge keys, whose libclang is told it; empty (forge's working directory) for forge similar, whose
// clang runs there. A directory that cannot be listed is hashed as such. cache: the run's listings,
// or null to list each directory.
void hashIncludeDirectories(Hasher& hasher, const CompileCommand& command, std::string_view relativeTo,
                            ValidationCache* cache = nullptr);

// Adds to a cache key the entry names of the directory of each of files (the files a unit read)
// that equal, case aside, a component of one of their paths. A quoted include is looked up beside
// the including file before any include directory, so a header that appears there and shadows the
// one read changes the key though the command names no new directory. hasher: the key being built.
// files: UTF-8 paths. cache: the run's listings, or null to list each directory.
void hashDirectoriesOf(Hasher& hasher, const std::vector<std::string>& files, ValidationCache* cache = nullptr);

// --- The per-unit result cache of forge keys, headers, layout, odr, traits and traps (README,
// "forge keys": the cache) ---

// A file a stored result was made from: its path (UTF-8), and the hash (contentHash) of the
// contents the result was made from, or nothing when the file could not be read.
struct KeyedFile {
    std::string path;
    std::optional<std::uint64_t> contentHash;
};

// The file at path as it is on disk now. cache: the run's reads, or null to read the file.
KeyedFile keyedFileOnDisk(const std::string& path, ValidationCache* cache);

// The key of one unit's stored result. context: what every unit of the run shares
// (resultCacheContext). command: the database entry, whose directory, file and arguments are keyed
// (what libclang is given is made from them by forge, whose identity the context keys), and whose
// /external:env: and -external:env: variables are keyed by value. files: the path and content hash
// of each file the parse read; extraFiles: those of each file the analysis read itself. Then the
// names in each include directory command names (hashIncludeDirectories, relative to its directory)
// and, beside each of files, the names that could shadow one (hashDirectoriesOf). Counts keep one
// list from running into the next. cache: the run's listings, or null to list each directory.
std::string resultKey(std::string_view context, const CompileCommand& command, std::span<const KeyedFile> files,
                      std::span<const KeyedFile> extraFiles, ValidationCache* cache);

// The environment variables clang's include search reads: they are keyed by name and value.
// clang-cl takes its system include directories from INCLUDE and EXTERNAL_INCLUDE, else finds a
// toolset from VCToolsInstallDir or VCINSTALLDIR and a Windows SDK from WindowsSdkDir,
// UniversalCRTSdkDir, WindowsSDKVersion and UCRTVersion; clang reads CPATH, C_INCLUDE_PATH and
// CPLUS_INCLUDE_PATH. A toolset clang finds by itself (through PATH, the Visual Studio setup API or
// the registry) is not keyed (README, "forge keys").
inline constexpr std::string_view resultCacheEnvironment[] = {
    "INCLUDE",
    "EXTERNAL_INCLUDE",
    "CPATH",
    "C_INCLUDE_PATH",
    "CPLUS_INCLUDE_PATH",
    "VCToolsInstallDir",
    "VCINSTALLDIR",
    "WindowsSdkDir",
    "UniversalCRTSdkDir",
    "WindowsSDKVersion",
    "UCRTVersion",
};

// The value of the environment variable name, empty when it is unset. On Windows it is read with
// GetEnvironmentVariableW, which sees what forge itself set (adoptFetchedMsvc) as libclang does.
std::string environmentValue(std::string_view name);

// The variables of the environment forge was started with that a compile command's MSVC is found by
// (`installedMsvc`): INCLUDE, EXTERNAL_INCLUDE, VCToolsInstallDir and VCINSTALLDIR, read before
// adoptFetchedMsvc sets INCLUDE, so a command never takes the fetched MSVC for one installed. PATH
// and ProgramFiles, which forge does not set, are read when used.
struct StartingEnvironment {
    std::string include;
    std::string externalInclude;
    std::string vcToolsInstallDir;
    std::string vcInstallDir;
};

// The StartingEnvironment, read from the environment by the first call: main's, before
// adoptFetchedMsvc. A test replaces it through the reference and puts it back after.
StartingEnvironment& startingEnvironment();

// The identity of the running forge: a hash (Hasher) of its executable's bytes, read once per
// process (GetModuleFileNameW on Windows, /proc/self/exe on Linux). A result stored by another
// build of forge never matches. A named error when the executable cannot be read.
std::expected<std::string, std::string> forgeIdentity();

// The key of what every unit of one run shares: identity (forgeIdentity), the command's name, the
// repository root, libclang (its path and the version it reports), options (keyedArguments) and the
// value of each variable of resultCacheEnvironment.
std::string resultCacheContext(std::string_view identity, std::string_view command, std::string_view root,
                               std::string_view libclang, std::span<const std::string> options);

// The arguments of one run that a unit's result can depend on: args less each unit path and less
// each option in unkeyed (with its value), which only select units or shape the output. A path is
// an argument not starting with '-' that no option takes as its value. valued: every option of the
// command that takes its value as the next argument; `--name=value` is one argument. paths: the
// paths the command's own parse found. A named error when the arguments taken for paths differ from
// paths: valued then misses an option, and a key would leave out its value.
std::expected<std::vector<std::string>, std::string> keyedArguments(std::span<const std::string_view> args,
                                                                    std::span<const std::string_view> valued,
                                                                    std::span<const std::string_view> unkeyed,
                                                                    std::span<const std::string> paths);

// The paragraph of a command's --help that says what its result cache keys and where it is kept.
// command: the command's name, also its folder under build/. keyedOptions: the options its results
// depend on, as the help names them ("--include-all"), or empty when none is.
std::string resultCacheHelp(std::string_view command, std::string_view keyedOptions);

// One command's stored per-unit results for one run: a slot file per database entry in
// <root>/build/<command>/, holding the key its result was stored under (resultKey), the files the
// key covers and the result. Deleting the folder clears it. Thread-safe.
class ResultCache
{
public:
    // root: the repository root. command: the folder's name. context: resultCacheContext's key.
    ResultCache(std::string_view root, std::string_view command, std::string context);

    // The slot of a database entry: a file named by a hash of its directory, file and arguments, so
    // that each entry of a source the database lists more than once has its own.
    std::string slotPath(const CompileCommand& command) const;

    // The result stored for command when the key of what is on disk now still matches the stored one;
    // nothing for a missing slot, one that does not parse or lacks a field, or a key that changed.
    std::optional<JsonValue> load(const CompileCommand& command);

    // Stores the result write writes for command under the key of files (each with the hash of the
    // contents the parse read) and extraFiles (read from disk now). Returns a named error, with the
    // slot's path, when the slot cannot be written.
    std::expected<void, std::string> store(const CompileCommand& command, std::span<const KeyedFile> files,
                                           std::span<const std::string> extraFiles, const std::function<void(JsonWriter&)>& write);

private:
    std::string directory_;
    std::string context_;
    ValidationCache validation_;
};

// Reads the fields of a stored result (ResultCache). A field that is missing, of another type, or a
// number out of its type's range sets ok to false and reads as empty, so that one check after a
// whole result is read decides whether it is trusted.
struct StoredReader {
    bool ok = true;

    // The string field key of object.
    std::string string(const JsonValue& object, std::string_view key)
    {
        const JsonValue* value = object.get(key);
        if (value == nullptr || !value->isString()) {
            ok = false;
            return {};
        }
        return value->strVal;
    }

    // The integer field key of object, as an Integer.
    template <std::integral Integer>
    Integer integer(const JsonValue& object, std::string_view key)
    {
        const JsonValue* value = object.get(key);
        if (value == nullptr || !value->isNumber() || !value->intVal || !std::in_range<Integer>(*value->intVal)) {
            ok = false;
            return 0;
        }
        return static_cast<Integer>(*value->intVal);
    }

    // The boolean field key of object.
    bool boolean(const JsonValue& object, std::string_view key)
    {
        const JsonValue* value = object.get(key);
        if (value == nullptr || !value->isBool()) {
            ok = false;
            return false;
        }
        return value->boolVal;
    }

    // The elements of the array field key of object.
    std::span<const JsonValue> array(const JsonValue& object, std::string_view key)
    {
        const JsonValue* value = object.get(key);
        if (value == nullptr || !value->isArray()) {
            ok = false;
            return {};
        }
        return value->arrVal;
    }

    // The strings of the array field key of object.
    std::vector<std::string> strings(const JsonValue& object, std::string_view key)
    {
        std::vector<std::string> out;
        for (const JsonValue& element : array(object, key)) {
            if (!element.isString())
                ok = false;
            out.push_back(element.strVal);
        }
        return out;
    }
};

// Entries of a compile database (similar design, "Input"). Supports both the "arguments" array form
// and the "command" string form, split by `tokenizeDatabaseCommand`. Missing required fields or empty commands
// return a named error. A relative "directory" is resolved against databaseDirectory, so every
// entry's directory is absolute when databaseDirectory is. json: the whole file. databaseDirectory:
// the directory holding the database file, absolute, UTF-8.
std::expected<std::vector<CompileCommand>, std::string> parseCompileCommands(std::string_view json,
                                                                             std::string_view databaseDirectory);

// The arguments of text as llvm 23.1.1's `TokenizeGNUCommandLine` splits it, the rule of a response
// file to clang outside clang-cl's mode: a backslash makes the next character literal, inside
// quotes too; single and double quotes both quote; space, tab, CR and LF separate.
std::vector<std::string> tokenizeGnuCommandLine(std::string_view text);

// The arguments of text as llvm 23.1.1's `TokenizeWindowsCommandLine` splits it, the rule of a
// response file to clang-cl and of a database's "command" on Windows: only double quotes quote, ""
// inside them is a quote, and backslashes are literal but before a double quote, where 2n of them
// are n and 2n+1 are n and a literal quote.
std::vector<std::string> tokenizeWindowsCommandLine(std::string_view text);

// The arguments of a database's "command" as clang tooling 23.1.1 splits it elsewhere than on
// Windows (`unescapeCommandLine`'s `CommandLineArgumentParser`): only a space separates; a
// backslash makes the next character literal outside single quotes; "" is an empty argument.
std::vector<std::string> tokenizeToolingGnuCommand(std::string_view text);

// A database's "command" split as clang tooling does on this host, which is how clang-tidy reads
// the same database: `tokenizeWindowsCommandLine` on Windows, `tokenizeToolingGnuCommand`
// elsewhere.
std::vector<std::string> tokenizeDatabaseCommand(std::string_view command);

// Who reads a command's response files, and so by which rule. driver: clang itself, run on the
// command (Windows quoting in clang-cl's mode or with --rsp-quoting=windows, else GNU, on any
// host). tooling: clang-tidy, which reads the database (the host's quoting,
// `tokenizeDatabaseCommand`).
enum class ResponseFileRule {
    driver,
    tooling
};

// command's arguments with each @file replaced by the arguments it holds, as rule's reader expands
// them: nested files too, a relative name under command.directory (relative as llvm takes it). A
// file that does not exist (clang would compile `@name` as a file), one already being expanded, a
// UTF-16 file, in clang-cl's mode a /link in a file (clang-cl ends it at the end of its line), and
// an argument holding a NUL (clang ends it there) are named errors.
std::expected<std::vector<std::string>, std::string> expandResponseFiles(const CompileCommand& command, ResponseFileRule rule);

// Where the working directory is in its git repository. root: the top level, '/' separators.
// prefix: the working directory's path below it, "" at the top and otherwise ending in '/'.
struct RepositoryPosition {
    std::string root;
    std::string prefix;
};

// The position of the working directory, or a named error (git missing, not in a repository). git
// is run once a process for each working directory: its answer is given again while no `.git` came
// or went between the directory and the top it named (the root of the file system when it named
// none), and never while a `GIT_` variable says where the repository is or how far to look.
std::expected<RepositoryPosition, std::string> repositoryPosition();

// How many times this process has run git for `repositoryPosition`.
std::size_t repositoryPositionRuns();

// path relative to root with '/' separators, or nothing when path is not under root. Windows
// compares case-insensitively.
std::optional<std::string> underRoot(const std::string& path, std::string_view root);

// Like underRoot, but also reconciles filesystem aliases (such as Windows junctions).
std::optional<std::string> compilePathUnderRoot(const std::string& path, std::string_view root);

// A compile database entry with its paths settled. absolute: the path the compiler is given, which
// the IR's DIFile records. file: relative to the repository root, '/' separators.
struct DatabaseUnit {
    CompileCommand command;
    std::string absolute;
    std::string file;
};

// The entries of root's compile_commands.json (auto-discovering cwd or build/ when explicitDb is
// empty, or reading explicitDb when given), or a named error.
std::expected<std::vector<DatabaseUnit>, std::string> readDatabaseUnits(std::string_view root, std::string_view explicitDb = {});

// Consumes `--compile-commands <path>` or `--compile-commands=<path>` at args[index].
std::expected<bool, std::string> parseCompileCommandsFlag(
    std::span<const std::string_view> args, std::size_t& index, std::string& compileCommands);

// The unit whose root-relative path is file (compared as paths are on this platform), or nullptr.
const DatabaseUnit* findUnit(std::span<const DatabaseUnit> units, const std::string& file);

// The unit for path as a user typed it: relative to the working directory, whose position in the
// repository is root and prefix (see RepositoryPosition), or absolute. A named error for a path
// outside the repository and for one the database lacks.
std::expected<const DatabaseUnit*, std::string> unitForPath(std::span<const DatabaseUnit> units, std::string_view root, std::string_view prefix, const std::string& path);

// Shared by tidy and opt. With no base, paths, or all, selects worktree changes plus untracked
// files.
struct CompileTargets {
    bool changed = false;
    bool all = false;
    std::optional<std::string> base;
    std::vector<std::string> paths;
    std::string compileCommands;

    bool conflicting() const { return changed + all + base.has_value() + !paths.empty() > 1; }
};

std::expected<RepositoryPosition, std::string> compileTargetPosition(const CompileTargets& targets);
std::expected<std::vector<const DatabaseUnit*>, std::string> selectCompileUnits(
    std::span<const DatabaseUnit> units, const RepositoryPosition& position, const CompileTargets& targets,
    std::string_view command, Sink err);

// The arguments, after the compiler itself, of one clang run that compiles a unit for forge similar.
// command: the database entry; its first argument is the compiler. inlined: false adds the
// -fno-inline pass of the design's "Input". irPath: where the run's output goes. depPath: where
// clang writes the make-style dependency file. stage: Whole compiles the unit to IR text in one run
// (compileUnitIr's, and the reference the tokens are tested against): unitCompileArguments at
// UnitFlags::analysisAtO2 with vectorisation and unrolling off, -fno-inline when !inlined, and
// depPath. forge similar's tokens come from the other two stages. FrontEnd is that run stopped
// before the optimiser (-Xclang -disable-llvm-passes), writing bitcode, the same for both passes;
// Optimise is irStageArguments' optimiser run over bitcodePath, at -O2 with vectorisation and
// unrolling off and no flag of the command, !inlined by -mllvm -force-attribute=noinline, which
// marks every function as -fno-inline does in the front end. A named error for a command
// unitCompileArguments rejects.
enum class IrStage { Whole,
                     FrontEnd,
                     Optimise };
std::expected<std::vector<std::string>, std::string> irArguments(const CompileCommand& command, bool inlined, std::string_view irPath,
                                                                 std::string_view depPath, IrStage stage = IrStage::Whole,
                                                                 std::string_view bitcodePath = {});

// The pinned clang driver that compiles command: clang-cl when the database's compiler is cl-style,
// else clang for a .c file and clang++ for the rest, found by the same search as clang-format and
// required to report clangFormatVersion. Returns its path, or a named error.
std::expected<std::string, std::string> findPinnedClang(const CompileCommand& command);

// The pinned clang drivers of one run over many units. find gives findPinnedClang's answer for
// command, searching once for each driver: a search runs every candidate it finds with --version.
class PinnedClangs
{
public:
    std::expected<std::string, std::string> find(const CompileCommand& command);

private:
    std::map<std::string, std::string> found; // driver name (clang-cl, clang, clang++) to its path
};

// Runs clang (a driver from findPinnedClang) with arguments in unit's directory. A failure is a
// named error that names unit.file and carries clang's first error line.
std::expected<void, std::string> runClang(std::string_view clang, const std::vector<std::string>& arguments, const CompileCommand& unit);

// Every `!N = ...` record of LLVM IR text by N: what follows `!N = ` and an optional `distinct `,
// empty where the IR defines none; the views point into ir. A named error for an implausibly large
// N.
std::expected<std::vector<std::string_view>, std::string> readMetadataRecords(std::string_view ir);
// The record !id of records (readMetadataRecords' table), or a named error when the IR defines
// none.
std::expected<std::string_view, std::string> metadataRecord(const std::vector<std::string_view>& records, long id);
// The path a `!DIFile(...)` record names: its filename, joined to its directory unless absolute.
std::string diFilePath(std::string_view record);
// The value of key in the field list of a record such as `!DILocation(line: 7, scope: !10)`, as
// written (a string keeps its quotes), or empty when absent. Fields are read in order, so a quoted
// string holding ", scope: " is not mistaken for a field.
std::string_view metadataField(std::string_view record, std::string_view key);
// The integer field key of a record such as `!DILocation(line: 7, column: 3, scope: !10)`: 0 when
// absent (LLVM leaves out a field that is 0), else the whole field as a decimal number up to
// INT_MAX, or a named error.
std::expected<int, std::string> metadataInteger(std::string_view record, std::string_view key);
// The file that scope !id of records (readMetadataRecords' table) is in, with forward slashes: the
// scope itself when it is a DIFile, else the DIFile of the first `file:` its chain of `scope:`
// records names; or a named error.
std::expected<std::string, std::string> scopeFile(const std::vector<std::string_view>& records, long id);
// The qualified name of a DISubprogram record subprogram: its name behind those of the classes and
// namespaces its chain of scopes in records (readMetadataRecords' table) passes through. CodeView
// debug information records them; DWARF line tables (`-gline-tables-only` off Windows) give a
// function its file as scope, so there it is the bare name.
std::string subprogramName(std::string_view subprogram, const std::vector<std::string_view>& records);
// N of the `!dbg !N` that a define line attaches to its function (the function's DISubprogram), -1
// without one. Read from the line's tokens, so that a quoted name holding " !dbg " is not taken for
// it.
long definitionSubprogram(std::string_view line);
// The global name at text[at] == '@', without the '@' and any quotes, and whether a '(' follows it,
// as for a function's name in a define or a call.
std::pair<std::string_view, bool> irGlobalName(std::string_view text, std::size_t at);
// N of `!N`, or -1 when text is not a metadata reference.
long parseReference(std::string_view text);
// A quoted metadata string without its quotes, with \\ and \XX (two hex digits) escapes decoded.
std::string unquote(std::string_view text);

// A compiled unit's IR. fromCache: true when no compiler ran.
struct UnitIr {
    std::string ir;
    bool fromCache;
};

// Compiles command to IR with the pinned clang in one run (irArguments' Whole stage), or reuses
// build/similar/ under cacheRoot. The cache key is a hash of the IR arguments (output paths
// excluded), of the contents of every file the previous compile's dependency file lists and of the
// file names in each include directory and in the directory of each listed file; any change to any
// of them is a miss. A unit that does not compile is a named error carrying clang's first error
// line. clang: the driver to run, from findPinnedClang. command: the database entry; a relative
// file argument is resolved against its directory, and other relative paths in its flags against
// forge's working directory. inlined:
// as for irArguments. cacheRoot: the repository root, UTF-8.
std::expected<UnitIr, std::string> compileUnitIr(std::string_view clang, const CompileCommand& command, bool inlined, std::string_view cacheRoot);

// One canonical token: the computation of one instruction (or one inlined foreign call), and the
// source line it came from in the unit (0 when it carries no location).
struct IrToken {
    std::string text;
    int line;
};

// One function of the unit, in canonical form. name: its linkage name.
struct IrFunction {
    std::string name;
    std::vector<IrToken> tokens;
};

// The unit's own functions in canonical form (similar design, "Canonical form", rules 1-5). ir:
// LLVM IR text from compileUnitIr. unitPath: the unit's source path as the IR's DIFile records it
// resolved against its directory; compared with / separators, and on Windows case-insensitively.
// Malformed IR, or a unitPath that no DIFile in it names, is a named error.
std::expected<std::vector<IrFunction>, std::string> readIrFunctions(std::string_view ir, std::string_view unitPath);

// --- Structural reader for textual LLVM IR (forge opt's loop analysis) ---

// A source position from debug metadata. file: the DIFile's filename, joined to its directory when
// relative, '/' separators. line, column: 1-based, 0 where the IR records none.
struct IrLocation {
    std::string file;
    int line = 0;
    int column = 0;
};

// One operand as written. type: its type, or for an operand written without one the type it shares
// (the second operand of `fadd float %a, %b`); empty where none applies. attributes: the words
// between the type and the value (parameters and call arguments). value: `%name` for an SSA value
// or parameter, `@name` for a global, otherwise the constant as written.
struct IrOperand {
    std::string type;
    std::string attributes;
    std::string value;
};

// One instruction. result: `%name`, empty when it has none. opcode: as written; `call` also for a
// tail, musttail or notail call. flags: the words between the opcode and the first operand: `nuw`,
// `inbounds`, fast-math flags, a compare's predicate. type: what it computes in: the operand type
// of arithmetic, compares, selects and phis, a call's return type, a load's result type, a store's
// value type, a cast's result type, a getelementptr's source element type; empty for a terminator
// other than invoke and callbr.
// operands: in order, typed; a call's arguments; a phi's incoming values; a branch's condition (its
// labels are in blocks). blocks: a phi's incoming block for each operand; a terminator's successors
// in operand order, an `unwind` successor last. callee: a call's or invoke's `@name`, or the
// `%value` of an indirect call. attributes: a call's function attributes as written, attribute
// groups replaced by their contents. location: where `!dbg` puts it. loop: N of `!llvm.loop !N`, -1
// when absent. irLine: the 0-based line of the IR text it starts on.
struct IrInstruction {
    std::string result;
    std::string opcode;
    std::vector<std::string> flags;
    std::string type;
    std::vector<IrOperand> operands;
    std::vector<std::string> blocks;
    std::string callee;
    std::string attributes;
    IrLocation location;
    long loop = -1;
    std::size_t irLine = 0;
};

// One basic block. label: without '%' or quotes; a block without one (the entry block, when the IR
// names none) gets the number LLVM implies for it.
struct IrBlock {
    std::string label;
    std::vector<IrInstruction> instructions;
};

// One function definition. name: its linkage name without '@'. parameters: type, attributes and
// `%name`. attributes: the function attributes as written after the parameters, attribute groups
// replaced by their contents. subprogram: the DISubprogram's name ("" without one); location: its
// file and line. irLine: the 0-based line of its `define`.
struct IrDefinition {
    std::string name;
    std::vector<IrOperand> parameters;
    std::string attributes;
    std::string subprogram;
    IrLocation location;
    std::vector<IrBlock> blocks;
    std::size_t irLine = 0;
};

// An `!llvm.loop` node. start: its first DILocation, the loop's position in the source (line 0 when
// the node has none). properties: the names of its property nodes, such as
// `llvm.loop.isvectorized`.
struct IrLoopMetadata {
    IrLocation start;
    std::vector<std::string> properties;
};

// A module: its definitions in order; for each declared function (by name without '@') its
// attributes, groups replaced by their contents; its `!llvm.loop` nodes by N.
struct IrModule {
    std::vector<IrDefinition> functions;
    std::unordered_map<std::string, std::string> declarations;
    std::unordered_map<long, IrLoopMetadata> loops;
};

// The structure of textual LLVM IR as clang writes it (`-S -emit-llvm`): functions, blocks and
// instructions, debug locations resolved through DILocation, its scopes and DIFile. Operand bundles
// are not read. ir: the module text. A function without its closing brace, an instruction or
// definition that cannot be split into its parts, or a reference to metadata the module does not
// define or of the wrong kind is a named error.
std::expected<IrModule, std::string> readIrModule(std::string_view ir);

// Whether opcode names one of LLVM's cast instructions (`zext`, `bitcast`, ...).
bool irCastOpcode(std::string_view opcode);

// The shortest repeat, in tokens, that is a finding (similar design, "Matching"). The probe chose 4
// and did not tune it ("Limits of this evidence"): the labelled fixtures pass with it, which shows
// that it works for them and not that it is the best value.
inline constexpr std::size_t similarMinTokens = 4;

// A string of tokens that occurs at least twice, cannot be extended left or right and keep all of
// its occurrences, and is at least the asked length. length: its tokens. positions: where each
// occurrence starts in the sequence, ascending.
struct TokenRepeat {
    std::size_t length;
    std::vector<std::size_t> positions;
};

// Every left-maximal repeat of at least minLength tokens, found with a suffix array and its LCP
// array (similar design, "Matching"): the LCP intervals of value >= minLength whose occurrences are
// not all preceded by the same token. A repeat is right-maximal by being an interval. The start of
// the sequence counts as a token no element equals. Ordered by length, then by first position.
// sequence: integer tokens; a value that occurs once can never be in a repeat, so a separator
// unique to each gap keeps repeats from crossing it. minLength: at least 1.
std::vector<TokenRepeat> leftMaximalRepeats(std::span<const int> sequence, std::size_t minLength);

// Where one occurrence of a group is. first, last: the smallest and largest source line of its
// tokens. lines: every distinct line its tokens carry, ascending.
struct SimilarOccurrence {
    std::string file;
    int first;
    int last;
    std::vector<int> lines;
};

// Code that occurs at least twice in different places (similar design, "Matching"). bits: the
// information in the repeated tokens. tokens: how many. occurrences: ascending by file, then first.
struct SimilarGroup {
    double bits;
    int tokens;
    std::vector<SimilarOccurrence> occurrences;
};

// One unit's own functions in one compile pass. file: the unit's path relative to the repository
// root, '/' separators.
struct SimilarUnit {
    std::string file;
    std::vector<IrFunction> functions;
};

// The groups of the repository: each pass's corpus is matched on its own (a token weighs -log2 of
// its share of that corpus), and groups with equal occurrence sets are one, keeping the higher
// bits. Ordered by bits descending. inlined, separate: the units of the pass compiled as built and
// of the pass compiled with -fno-inline. workers: the threads that score each pass's repeats, 0 for
// one per hardware thread; the two passes run at once, and the groups do not depend on workers.
std::vector<SimilarGroup> findSimilarGroups(std::span<const SimilarUnit> inlined, std::span<const SimilarUnit> separate,
                                            unsigned workers = 0);

// groups without any group all of whose occurrences lie inside occurrences of a group with more
// bits (same file, line range within), ordered by bits descending.
std::vector<SimilarGroup> dropNestedGroups(std::vector<SimilarGroup> groups);

// A group that covers a query range: here, its occurrences that cover the range (so a reader of a
// whole new file sees where in it the match is), and others, its occurrences that do not. Both keep
// the order of the group's occurrences.
struct SimilarMatch {
    double bits;
    int tokens;
    std::vector<SimilarOccurrence> here;
    std::vector<SimilarOccurrence> others;
};

// The groups with an occurrence in file that has one of its lines in [first, last] (the line set,
// not first..last), ordered by bits descending; each lists the occurrences that cover and those
// that do not. A group with none that do not cover is left out.
std::vector<SimilarMatch> coveringGroups(std::span<const SimilarGroup> groups, std::string_view file, int first, int last);

// A compiled unit's parsed canonical functions. fromCache: true when no compiler ran.
struct UnitTokens {
    std::vector<IrFunction> functions;
    bool fromCache;
};

// The canonical tokens of one pass of command: runs its front end to bitcode and the optimiser on
// that (irArguments' FrontEnd and Optimise stages), or reuses the compact binary token cache
// build/similar/<slot>.tok under cacheRoot. The bitcode and the intermediate .ll are removed.
std::expected<UnitTokens, std::string> compileUnitTokens(std::string_view clang, const CompileCommand& command, bool inlined,
                                                         std::string_view cacheRoot, std::string_view unitPath);

// Deterministic BPE idiom model over integer IR token IDs: a pair-merge loop on a max-heap of
// (count, pair), stale entries revalidated when popped, ties broken on the lower pair.
// Merges only pairs occurring at least minFreq times across the corpus so ubiquitous boilerplate
// collapses to low-weight idiom tokens while rare 2-3 copy clones stay intact.
struct IrBpeModel {
    int baseVocab = 0;
    std::vector<std::pair<int, int>> merges;
    std::vector<double> weight; // -log2(freq / total) per token ID (base + merged)
};

// Trains a deterministic IR-BPE merge table over sequence (negative values are function barriers).
IrBpeModel trainIrBpe(std::span<const int> sequence, int baseVocab, std::size_t minFreq = 8, std::size_t maxMerges = 1024);

// Applies model's merge rules greedily to tokens and returns compressed (tokenId, hasLine) pairs.
std::vector<std::pair<int, bool>> applyIrBpe(const IrBpeModel& model, std::span<const int> tokens, std::span<const int> lines);

// Where a C/C++ definition is declared, as `attachDeclarations` found it: the file and first line
// of the declaration, and the comment above it.
struct FunctionDeclaration {
    std::string file;
    int line = 0;
    std::string comment;
};

// One function/method/type extracted for proactive intent search (--find). declaration: a C/C++
// prototype ending in ';', not a definition (no calls). memberOf: C/C++, the class a declaration's
// body or a definition's `X::name` names, empty for a free function. declared: for a definition,
// the declaration `attachDeclarations` attached to it.
struct IndexedFunction {
    std::string file;
    int first = 0;
    int last = 0;
    std::string lang;
    std::string name;
    std::string signature;
    std::string comment;
    std::vector<std::string> calls;
    bool declaration = false;
    std::string memberOf;
    std::optional<FunctionDeclaration> declared;
};

// One ranked result from proactive intent search (--find). score: BM25 relevance, 0 when only the
// name matches. nameMatch: how the query, whitespace removed, matches the name: `scoreText`'s tiers
// 0 to 3, or tier 4 for a misspelling within `typoBound`, with gaps holding its edit distance.
// test: the function's file is test code by `isTestPath`. matched, missing: the query's concepts (a
// query word with its synonyms; a misspelled word as the word it was scored as; words of one
// concept joined by '/') that BM25 scored in the function, and those it did not, each in the order
// of the query's words sorted. coverage: the matched concepts' share of the sum of every concept's
// BM25 inverse document frequency, 0 to 1; 0 when the query has no concept.
struct SimilarFindHit {
    double score = 0.0;
    IndexedFunction fn;
    std::optional<TextScore> nameMatch;
    bool test = false;
    std::vector<std::string> matched;
    std::vector<std::string> missing;
    double coverage = 0.0;
};

// `forge similar --find`'s thesaurus. synonyms: each word of a group, mapped to the other words of
// every group holding it, sorted. filler: the words of a request that carry no intent.
struct Thesaurus {
    std::map<std::string, std::vector<std::string>, std::less<>> synonyms;
    std::set<std::string, std::less<>> filler;
};

// Reads a thesaurus in synonyms.txt's form: one group of words per line, a `filler:` line of filler
// words, `#` to the end of a line a comment. A word is two or more lowercase ASCII letters; a group
// has at least two words, and no word is both filler and in a group. Returns the thesaurus, or a
// named error giving the line.
std::expected<Thesaurus, std::string> parseThesaurus(std::string_view text);

// Whether the repository-relative path relPath is test code, by path convention: a directory named
// test, tests, __tests__, spec or specs; a file named test_*, *.test.*, *.spec.*, test.*, tests.*,
// *_test.*, *_tests.* or *_spec.*; or a match of one of extraTestGlobs.
bool isTestPath(std::string_view relPath, std::span<const GrepIgnoreRule> extraTestGlobs);

// What `searchFunctionsByIntent` did to the query's words, so that the caller can say it.
// corrected: each word no function has, nor begins, and the nearest words it was scored as, sorted.
// expanded: each word and those of its synonyms that some function has, sorted. dropped: the filler
// words left out of BM25, sorted. unmatched: the concepts no function matches, as
// `SimilarFindHit::missing` names them.
struct FindNotes {
    std::map<std::string, std::vector<std::string>> corrected;
    std::map<std::string, std::vector<std::string>> expanded;
    std::vector<std::string> dropped;
    std::vector<std::string> unmatched;
};

// Extracts function/method definitions with adjacent doc comments and called identifiers from one
// source file (C/C++ sources & headers, JS/TS, Python), and for C/C++ the function declarations
// that stand outside function bodies, with their comments.
std::vector<IndexedFunction> extractFileFunctions(std::string_view relPath, std::string_view text);

// What `attachDeclarations` did with each C/C++ declaration: attached to its definition; refused,
// because no one definition or no one declaration fits (several do, or the parameter types differ
// or cannot be read); or without a definition of its name and class.
struct DeclarationCounts {
    std::size_t declarations = 0;
    std::size_t attached = 0;
    std::size_t refused = 0;
    std::size_t undefined = 0;
};

// The definitions among functions, a C/C++ definition carrying in `declared` the declaration with
// its name, `memberOf` and parameter types (default arguments and parameter names left out) when it
// is the only definition with them and that declaration is the only one of them with a comment, or,
// when none has one, the only one. Declarations themselves are not returned. counts: when given,
// set.
std::vector<IndexedFunction> attachDeclarations(std::vector<IndexedFunction> functions, DeclarationCounts* counts = nullptr);

// The functions of a repository's source files, and how many files were listed and how many of them
// were read rather than taken from the function index. declarations: what `attachDeclarations` did.
struct RepoFunctions {
    std::vector<IndexedFunction> functions;
    std::size_t files = 0;
    std::size_t reread = 0;
    DeclarationCounts declarations;
};

// Every function `extractFileFunctions` finds in the source files of the working directory's
// repository (of the working directory itself outside one), honouring .gitignore, with
// `attachDeclarations` applied. Inside a repository, a file whose size and modification time match
// build/similar/functions.index, and whose time is older than the index's write by more than
// timestamps can blur, is not read; the index is rewritten when anything else was. exclusions:
// extra gitignore globs to skip. langFilter: "cpp", "js" or "py", or empty for all.
RepoFunctions indexRepoFunctions(std::span<const GrepIgnoreRule> exclusions, std::string_view langFilter);

// The directory indexRepoFunctions indexes: the working directory's repository root, or the working
// directory itself outside a repository. '/' separators.
std::string repoIndexRoot();

// The advice `forge nudge` gives an agent about one pending tool call, or an empty string for none.
// A shell call that starts a tool forge replaces is pointed at the forge command; an Edit or Write
// that defines a function its file did not have is shown up to three repository functions that rank
// highest for the new function's name and comment; a file outside repoRoot() gets none.
// hook: Claude Code's PreToolUse hook input (tool_name, tool_input, cwd). repoRoot: the directory
// whose functions repoFunctions lists (repoIndexRoot). repoFunctions: lists them. Both are called
// only when an edit defines a function.
std::string nudgeAdvice(const JsonValue& hook, const std::function<std::string()>& repoRoot,
                        const std::function<std::vector<IndexedFunction>()>& repoFunctions);
int nudgeCommand(std::span<const std::string_view> args, Sink out, Sink err);

// Ranks functions for a query: functions whose name the query, whitespace removed, matches (by
// `scoreText`, a subsequence only from three characters, else a misspelling within `typoBound`)
// first, best match first; then the rest by BM25 relevance over names, comments, signatures and
// calls, functions outside test code (`isTestPath`) first, then those a query word matched before
// those only its synonyms did. In BM25 the query's filler words are dropped while another word
// remains; a word and its synonyms are one concept, one term whose document frequency counts the
// functions having any member, scored by its best member; and a word no function has, nor begins,
// nor the thesaurus lists, is scored as the vocabulary words nearest to it within `typoBound`. Each
// hit carries the concepts it matched and missed and its coverage; ranking does not use them.
// limit: most results. notes: when given, set to what was done to the query's words.
std::vector<SimilarFindHit> searchFunctionsByIntent(std::span<const IndexedFunction> functions, std::string_view query,
                                                    std::size_t limit = 10, FindNotes* notes = nullptr);

// One function-level weighted IR-shingle similarity match (--like).
struct SimilarFunctionHit {
    double similarity = 0.0;
    int sharedShingles = 0;
    std::string hereFunction;
    int hereFirst = 0;
    int hereLast = 0;
    std::string file;
    std::string function;
    int first = 0;
    int last = 0;
};

// Ranks functions in units by IDF-weighted IR k-shingle set-overlap similarity against the
// function(s) in file overlapping [first, last].
std::vector<SimilarFunctionHit> findLikeFunctions(std::span<const SimilarUnit> units, std::string_view file, int first, int last,
                                                  std::size_t limit = 10);

struct SimilarQuery {
    std::string file;
    int first;
    int last;
};

std::expected<SimilarQuery, std::string> parseQuery(std::string_view argument);
int similarExplainCommand(std::span<const std::string_view> ranges, Sink out, Sink err);

// Implements `forge similar` (similar design, "Commands"). args: the arguments after "similar".
int similarCommand(std::span<const std::string_view> args, Sink out, Sink err);

// --- forge tokens: C and C++ source as tokens (source.cpp) ---

// Whether path is a C or C++ source, header or inline file by its extension, in either case: .c .cc
// .cpp .cxx .h .hh .hpp .hxx .inl.
bool hasSourceExtension(std::string_view path);

// Whether path names a C file: its extension is .c, in either case.
bool isCSource(std::string_view path);

// What a token is. A keyword is one of the dialect the text was read in; from C++20 the `import` or
// `module` that starts a directive is one (first on its line or after a line's first `export`, and
// followed there as a directive's is) and any other a name. A header is the name of a file,
// `<vector>` or `"forge.h"`, in an `#include` line, in a `__has_include` of a condition and after
// such an `import`; a pragma is a whole `#pragma` line, `_Pragma("...")` or `__pragma(...)` of a
// preprocessed unit, its spelling the pragma's text (`omp parallel for`); other is what starts no
// token: a character such as `@`, a universal character name no identifier can hold where it
// stands, and with `tokenFault` a literal or a comment without its end.
enum class TokenKind : std::uint8_t {
    name,
    keyword,
    literal,
    punctuator,
    header,
    pragma,
    other
};

// What a literal means, as far as its text says without a type: `nullptr` and `NULL` are null; an
// integer is zero, one or integer (its value is kept); a floating literal is floatZero, floatOne or
// floating; `'\0'` is nul and any other character literal character (its code is kept); a string,
// with any prefix, raw or not, is string. none: a literal the language does not take, such as `0x`,
// `1__x`, a character literal with an escape that is none or a value its type does not hold, and
// strings joined across two encoding prefixes or two suffixes.
enum class LiteralClass : std::uint8_t {
    none,
    null,
    zero,
    one,
    integer,
    floatZero,
    floatOne,
    floating,
    nul,
    character,
    trueValue,
    falseValue,
    string
};

// The operators and punctuators of C and C++. A digraph or an alternative token (`<:`, `and`) has
// the punctuator it stands for and keeps its own spelling. `>>` is one token, as translation phase
// 3 makes it: a parser that finds it at the end of two template argument lists splits it there.
enum class Punctuator : std::uint8_t {
    none,
    leftBrace,
    rightBrace,
    leftBracket,
    rightBracket,
    leftParen,
    rightParen,
    semicolon,
    colon,
    ellipsis,
    question,
    colonColon,
    dot,
    dotStar,
    arrow,
    arrowStar,
    tilde,
    exclaim,
    plus,
    minus,
    star,
    slash,
    percent,
    caret,
    amp,
    pipe,
    equal,
    plusEqual,
    minusEqual,
    starEqual,
    slashEqual,
    percentEqual,
    caretEqual,
    ampEqual,
    pipeEqual,
    equalEqual,
    exclaimEqual,
    less,
    greater,
    lessEqual,
    greaterEqual,
    spaceship,
    ampAmp,
    pipePipe,
    lessLess,
    lessLessEqual,
    greaterGreater,
    greaterGreaterEqual,
    plusPlus,
    minusMinus,
    comma,
    hash,
    hashHash
};

// Bits of SourceToken::flags.
inline constexpr std::uint8_t tokenSpaceBefore = 1; // white space or a comment stands before it
inline constexpr std::uint8_t tokenLineStart = 2;   // the first token of its line
inline constexpr std::uint8_t tokenWord = 4;        // spelled as an identifier, so a macro may have its name
inline constexpr std::uint8_t tokenSpliced = 8;     // a line splice stands inside it
inline constexpr std::uint8_t tokenBody = 16;       // written in a macro's definition or made by a macro, not written in the program's text
inline constexpr std::uint8_t tokenNoExpand = 32;   // names a macro that was being expanded where it stood: never expanded
inline constexpr std::uint8_t tokenInactive = 64;   // under a branch of an `#if` that is not part of the program
inline constexpr std::uint8_t tokenFault = 128;     // of kind other: a quote, a raw string or a block comment without its end, or `''`

// How a token's spelling came to be. written: it stands in a text, at the token's file and offset.
// pasted: `##` made it of two tokens, and it has the place of the left one. stringified: `#` made
// it of an argument, and it has the place of that `#` in the macro's definition. computed: the
// preprocessor put it for a name it computes (`__LINE__`, `__has_include(...)`, `_Pragma(...)`, a
// call of a macro named NULL, the header of an `import` that a macro names), and it has the place
// of that name.
enum class TokenOrigin : std::uint8_t {
    written,
    pasted,
    stringified,
    computed
};

// One preprocessing token. spelling: its text as written with line splices removed and, in an
// identifier, each universal character name as the character it names (`tokenSpliced` is set for
// either), as an id of SourceNames. file, offset: its spelling location, which text it is written
// in, as its reader numbers them, and the byte it starts at there; for a token of a macro's body
// that is in the macro's `#define`, and `origin` says what it is for a token no text holds. suffix:
// the user-defined suffix of a literal (`ms` of `100ms`, `sv` of `"x"sv`), which is part of what
// the literal is, as an id of SourceNames, or 0. value: an integer literal's value, a character
// literal's code, and for a string joined from several where its pieces are (`stringPieces`). The
// preprocessor adds: invocation, the innermost macro call the token went through, by its number in
// its SourceUnit, 0 for none: the call whose body it is from or whose `#` or `##` made it, or the
// last call that took it as an argument, and that call's `parent`s are every other call it went
// through (`SourceUnit::place` gives its expansion location); of an inactive token, the call whose
// arguments it stands among; tokenBody, which tells the text of macros from the text of the
// program, the user's code, whatever calls that went through; branch, the arm of an `#if` the token
// is under, by its number in the unit, 0 for none.
struct SourceToken {
    std::uint32_t spelling = 0;
    std::uint32_t file = 0;
    std::uint32_t offset = 0;
    std::uint32_t suffix = 0;
    std::uint32_t invocation = 0;
    std::uint32_t branch = 0;
    std::uint64_t value = 0;
    TokenKind kind = TokenKind::other;
    LiteralClass literal = LiteralClass::none;
    Punctuator punctuator = Punctuator::none;
    std::uint8_t flags = 0;
    TokenOrigin origin = TokenOrigin::written;
    bool operator==(const SourceToken&) const = default;
};

// A number for each distinct spelling, so that tokens compare and hash as integers. 0 is the empty
// spelling, and a punctuator's canonical spelling has the punctuator's own value as its id.
class SourceNames
{
public:
    SourceNames();

    // The id of spelling, new when no token had it before.
    std::uint32_t id(std::string_view spelling);

    // The spelling with this id; the view stays valid while this object lives.
    std::string_view text(std::uint32_t id) const { return texts[id]; }

private:
    // Open addressing over the ids, so that a new spelling costs its bytes and three numbers and no
    // allocation of its own. places: an id, or free, at the first place from its hash's that was
    // free when it came; a power of two long and at most half full. hashes: each spelling's, by id.
    std::vector<std::uint32_t> places;
    std::vector<std::uint32_t> hashes;
    std::vector<std::string_view> texts;
    std::vector<std::unique_ptr<char[]>> blocks; // the spellings' bytes
    std::size_t blockUsed = 0;                   // bytes used of the last block
};

// The C++ standard library a unit is compiled against: none for C, else GNU's libstdc++, LLVM's
// libc++ or Microsoft's.
enum class SourceLibrary : std::uint8_t { none,
                                          libstdcxx,
                                          libcxx,
                                          microsoftStl };

// The dialect a text is scanned in: what decides where its tokens end and which literals it has.
// c: C, else C++. standard: the value of `__STDC_VERSION__` or `__cplusplus` (0 for the C of 1990).
// gnu: with gcc's extensions, as -std=gnu17 has them and -std=c17 does not. microsoft: with
// Microsoft's, as clang has them for a Windows target. wideBits: the bits of `wchar_t`. library:
// the C++ standard library of the unit, which the scanner does not read: the one -stdlib= asks for,
// else Microsoft's for a cl-style command, else the target's (libc++ for Darwin, FreeBSD, Android
// and OpenBSD, Microsoft's for `*-windows-msvc`, libstdc++ for any other; the host's without a
// command). clang predefines no macro that names one (`_LIBCPP_VERSION`, `__GLIBCXX__` and
// `_MSVC_STL_VERSION` come from the library's own headers), so nothing of the text says it.
struct SourceMode {
    bool c = false;
    bool gnu = true;
    bool microsoft = false;
    std::uint8_t wideBits = 32;
    SourceLibrary library = SourceLibrary::none;
    std::uint32_t standard = 202302;

    bool operator==(const SourceMode&) const = default;
};

// The newest standard of C (c) or of C++ forge knows, with gcc's extensions: the dialect of a text
// no compile command is known for.
SourceMode newestMode(bool c);

// Appends the preprocessing tokens of text to tokens: translation phases 1 to 3 (line splices
// removed, comments dropped) as clang does them in the dialect mode, with each word made a keyword
// of the newest standard of mode's language, an alternative token or one of the literals `true`,
// `false`, `nullptr` and `NULL`. Nothing fails: what is no token of the language is a token of kind
// other, and a literal the language does not take has the class none. A quote that does not close
// on its line is one such token to the line's end, a raw string that never closes one to the text's
// end, and a block comment that never closes a last token `/*`, all with `tokenFault`. text: UTF-8
// with LF line ends, as `decodeSource` gives it. file: the number its tokens carry. names: where
// the spellings are numbered.
void lexSource(std::string_view text, std::uint32_t file, const SourceMode& mode, SourceNames& names, std::vector<SourceToken>& tokens);

// Makes each run of adjacent string literals in tokens one token, as translation phase 6 does: the
// first one's, with the spellings joined by a space and the first user-defined suffix among them.
// The strings it was joined from are appended to pieces, each as it was, and `stringPieces` finds
// them; strings with two different encoding prefixes or two different suffixes among them join to a
// token of class none, as no compiler takes them. The strings of the program are adjacent across
// the tokens of inactive branches, which a compiler does not see; those of one inactive branch join
// each other. marks: indices into tokens, ascending, each set to where its token went.
// joins: the strings it has open, kept by the caller from call to call (source.cpp).
struct StringJoins;
void mergeAdjacentStrings(std::vector<SourceToken>& tokens, SourceNames& names, std::vector<SourceToken>& pieces, StringJoins& joins,
                          std::span<std::uint32_t* const> marks = {});

// The strings token was joined from, of the pieces `mergeAdjacentStrings` filled; none for a token
// that is no joined string.
std::span<const SourceToken> stringPieces(const SourceToken& token, std::span<const SourceToken> pieces);

// Where the lines of a text start, so that the line and the column of an offset are found without
// reading the text again.
class SourceLines
{
public:
    SourceLines() = default;

    // text: the text the table is of; no view of it is kept.
    explicit SourceLines(std::string_view text);

    // How many lines the text has: one more than its line ends.
    std::uint32_t count() const { return static_cast<std::uint32_t>(starts.size()); }

    // The offset at which line, counted from 1, starts.
    std::uint32_t start(std::uint32_t line) const { return starts[line - 1]; }

    // The line, counted from 1, of the byte at offset. Constant time: one entry of a table that has
    // the line of every 64th byte, then at most the line starts of those 64 bytes.
    std::uint32_t line(std::uint32_t offset) const;

    // The column, counted from 1, of the byte at offset: in characters, not bytes, as an editor
    // shows it. Constant time on a line of ASCII; on another a search among that line's bytes that
    // continue a character, which the table holds. The line's text is not read.
    std::uint32_t column(std::uint32_t offset) const;

private:
    std::vector<std::uint32_t> starts;     // where each line starts
    std::vector<std::uint32_t> blocks;     // the line of each 64th byte
    std::vector<std::uint32_t> continued;  // the offsets of the bytes that continue a character, ascending
    std::vector<std::uint32_t> lineWidths; // by line, and one more: how many of `continued` stand before its start
};

// A stretch of a text. file: which text, as SourceToken::file. begin, end: the bytes it starts at
// and ends before.
struct SourcePlace {
    std::uint32_t file = 0;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
};

// A macro call of a unit, or with `copyOf` the record of one whose tokens another call took.
// macro: the macro's name, an id of SourceNames. file, begin: where the call's name is written, its
// spelling location: in a macro's `#define` for a call that a body makes. endFile, end: where the
// call's text ends, after its name or after the `)` of its arguments, which another text than the
// name's can hold (`#define F G` and `F(1)`: the name of the call of G is in the `#define`, its `)`
// in the program). parent: the call whose body or arguments hold this call's name, 0 for a call in
// a file's own text; a call is numbered after its parent. written: the nearest call, this one or
// one up its parents, whose name stands in the program's text; that call's file, begin and end are
// the text of the program this call's tokens replace, with end moved past any text that a call
// under it took as its arguments. outer: the call in a file's own text that this one is under, or
// itself. copyOf: 0 for a call; else this record stands for the call numbered so, whose tokens,
// after it was replaced, `parent` took as arguments: a token of such a call has this record as its
// invocation, so that its parents name every call the token went through. definitionFile,
// definition: where the macro's name stands in its `#define`; definitionFile is none32 for a name
// the preprocessor computes. firstArgument, argumentCount: its arguments in SourceUnit::arguments,
// one for each parameter of the macro. firstToken, endToken: for a call in a file's own text that is
// not in a directive, the tokens of the unit its replacement came to, none when the two are equal;
// 0 for any other call. A string the call made that was joined to a string before the call is a
// piece of that earlier token (`stringPieces`) and not in this range. inDirective: the call stands
// in a directive's line (the condition of an `#if`, the operand of an `#include`), not in the
// program.
struct SourceInvocation {
    std::uint32_t macro = 0;
    std::uint32_t file = 0;
    std::uint32_t begin = 0;
    std::uint32_t endFile = 0;
    std::uint32_t end = 0;
    std::uint32_t parent = 0;
    std::uint32_t written = 0;
    std::uint32_t outer = 0;
    std::uint32_t copyOf = 0;
    std::uint32_t definitionFile = 0xFFFFFFFFu;
    std::uint32_t definition = 0;
    std::uint32_t firstArgument = 0;
    std::uint32_t argumentCount = 0;
    std::uint32_t firstToken = 0;
    std::uint32_t endToken = 0;
    bool inDirective = false;
    bool operator==(const SourceInvocation&) const = default;
};

// One argument of a macro call as the call has it, before any expansion. file, begin: where its
// first token is written. endFile, end: where the `,` or `)` that ends it is written; an argument
// without tokens starts there too, and so do variable arguments that were left out. uses: how often
// the macro's replacement holds the argument, expanded or as an operand of `#` or `##`; 0 for one
// the macro does not use, of which the unit then has no token.
struct SourceArgument {
    std::uint32_t file = 0;
    std::uint32_t begin = 0;
    std::uint32_t endFile = 0;
    std::uint32_t end = 0;
    std::uint32_t uses = 0;
    bool operator==(const SourceArgument&) const = default;
};

// One arm of a conditional of a unit. parent: the branch it is inside, 0 for none. arm: 0 for the
// `#if`, then one more for each `#elif` and `#else` of the same conditional. group: the branch of
// that conditional's `#if`, the same for all its arms. file, begin: where its directive's `#` is.
// active: its tokens are part of the program.
struct SourceBranch {
    std::uint32_t parent = 0;
    std::uint32_t arm = 0;
    std::uint32_t group = 0;
    std::uint32_t file = 0;
    std::uint32_t begin = 0;
    bool active = false;
    bool operator==(const SourceBranch&) const = default;
};

// One reading of a file by a unit: the unit's own file, then each `#include` that was followed, in
// the order they start. file: the file read. firstToken, endToken: the unit's tokens from it and
// from the files it includes. parent: the reading that includes it, none32 for the first. at: where
// the `#` of that `#include` is in the parent's file. variant: with replay on (`SourceReplay`), a
// number two readings of the session have alike only when they are alike from firstToken to
// endToken: the same tokens, calls, arguments, branches, readings, `#line`s and problems, each in
// the same place among its kind (the numbers that count in the unit, such as `invocation`, `branch`
// and a joined string's pieces, from where the reading starts), in every unit of the session.
// none32 for the unit's own file, with replay off, and for a reading that cannot be said to be so:
// one that a limit stopped, that reads `__COUNTER__`, `__INCLUDE_LEVEL__` or `__BASE_FILE__`, pops
// a macro that no push of its own kept, leaves a push open or `#import`s, and one that includes
// such a reading; one that ends inside a call's arguments or whose records name a call, branch or
// token before it; and one whose first or last token is a string, which a string outside it joins.
struct SourceReading {
    std::uint32_t file = 0;
    std::uint32_t firstToken = 0;
    std::uint32_t endToken = 0;
    std::uint32_t parent = 0xFFFFFFFFu;
    std::uint32_t at = 0;
    std::uint32_t variant = 0xFFFFFFFFu;
    bool operator==(const SourceReading&) const = default;
};

// A `#line` a unit obeyed. file, begin: where its `#` is. delta: what it adds to the number of a
// line of file. name: the file name it or one before it gave, 0 for none. firstToken, endToken: the
// tokens of the unit read under it, which are those of them that are file's: until the next `#line`
// of the same reading of file, or that reading's end.
struct SourceLineChange {
    std::uint32_t file = 0;
    std::uint32_t begin = 0;
    std::int64_t delta = 0;
    std::uint32_t name = 0;
    std::uint32_t firstToken = 0;
    std::uint32_t endToken = 0xFFFFFFFFu;
    bool operator==(const SourceLineChange&) const = default;
};

// Something in a unit forge could not read as the language has it. file, offset: where, in the
// program's text. what: said in words, with name's spelling after it when name is not 0. otherFile,
// otherOffset: a second place the problem is about, said after that, none32 for none.
struct SourceProblem {
    std::uint32_t file = 0;
    std::uint32_t offset = 0;
    std::string_view what;
    std::uint32_t name = 0;
    std::uint32_t otherFile = 0xFFFFFFFFu;
    std::uint32_t otherOffset = 0;
    bool operator==(const SourceProblem&) const = default;
};

// A condition that asked for a macro the unit had not defined, once for each such macro. directive:
// of file's.
struct SourceUndefinedTest {
    std::uint32_t name = 0;
    std::uint32_t file = 0;
    std::uint32_t directive = 0;
    bool operator==(const SourceUndefinedTest&) const = default;
};

// One file preprocessed. mode: the dialect it was read in, that of its compile command. tokens: the
// expanded program in the order a compiler reads it, with the tokens of inactive branches where
// they stand, unexpanded; SourceToken says what each carries.
// pieces: the strings each joined string was made of (`stringPieces`). invocations, branches:
// numbered from 1, entry 0 unused. arguments: those of the calls. readings: the files read, the
// unit's own first. The text as it is written is derived from these: a token without an invocation
// is written where it stands, and a call in a file's own text (`parent` 0, not `inDirective`)
// replaced the text from its begin to its end, whose tokens `SourceSession::text` gives; such a
// call is recorded also when no token came of it, and each argument also when the macro does not
// use it. lineChanges: the `#line` directives obeyed, in the order they were met; a token's own
// place is always where it is written. problems, truncated: what could not be read, and which limit
// stopped the reading, empty when none did: tokens are then missing. unresolved: the header of each
// `#include` no file was found for; ambiguous: those of them several files could be. included: each
// `#include` that was followed, as the header's spelling and the file found for it.
// includesSkipped: how many of them were not read again, for a guard or a `#pragma once`. queries:
// the question of each call of a compiler query in a condition, by its name; unanswered: those of
// them predefines.txt has no answer for, as the call's text, each taken as 0. assumedHeaders: each
// header in angle brackets a `__has_include` asked for that forge did not find and took as there;
// absentHeaders: each one in quotes it asked for that forge did not find, which it took as not there.
// definedFromExpansion: how many `defined` in conditions came out of a macro. guesses: in the order
// met, each `#include` no file was found for (name 0) and each `#undef` of `NULL`, `true` or
// `false` (that name), with the token it stands before: after the first such `#include` and until
// the word's `#undef` the word may be what a header forge did not read defines. expansions: the calls, without the
// records that have `copyOf`. includedTokens: how many of the tokens stand (`place`) in another
// file than the unit's own.
struct SourceUnit {
    SourceMode mode;
    std::vector<SourceToken> tokens;
    std::vector<SourceToken> pieces;
    std::vector<SourceInvocation> invocations;
    std::vector<SourceArgument> arguments;
    std::vector<SourceBranch> branches;
    std::vector<SourceReading> readings;
    std::vector<SourceLineChange> lineChanges;
    std::vector<SourceProblem> problems;
    std::string_view truncated;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> guesses;
    std::vector<std::uint32_t> unresolved;
    std::vector<std::uint32_t> ambiguous;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> included;
    std::vector<SourceUndefinedTest> undefinedTests;
    std::vector<std::uint32_t> queries;
    std::vector<std::uint32_t> unanswered;
    std::vector<std::uint32_t> assumedHeaders;
    std::vector<std::uint32_t> absentHeaders;
    std::size_t macrosDefined = 0;
    std::size_t expansions = 0;
    std::size_t includesResolved = 0;
    std::size_t includesSkipped = 0;
    std::size_t conditions = 0;
    std::size_t definedFromExpansion = 0;
    std::size_t includedTokens = 0;

    // Equal units hold the same records and counts: a unit read with replay equals it read without.
    bool operator==(const SourceUnit&) const = default;

    // The expansion location of token: where it stands in the program's text. A token written
    // there, also as an argument of a call, stands where it is written, and end is begin: its
    // spelling says how long it is. Any other stands for the text of the call `written` of its
    // invocation, from that call's begin to its end. Constant time.
    SourcePlace place(const SourceToken& token) const;

    // The tokens of the unit that stand in the text of file from the offset begin up to end, in the
    // first reading of file by the unit: those written there, those of the calls that start there
    // (all of a call's, wherever its text ends), and those of the files included from there. Empty
    // for a file the unit did not read. A call whose arguments hold a directive is taken whole, at
    // its start, after the inactive tokens under that directive, which stand there too (their
    // `invocation` is the call). Time: the unit's readings to find the file's, then logarithmic in
    // the number of tokens, times the depth of includes.
    std::span<const SourceToken> slice(std::uint32_t file, std::uint32_t begin, std::uint32_t end) const;
};

// A file as a session read it. path: absolute with '/' separators, or a name in angle brackets for
// text forge made (the macros a unit starts with). text: UTF-8 with LF line ends; a token's offset
// is a byte of it. lines: of text. tokens: its tokens as written, as `lexSource` gives them: no
// directive obeyed, no macro expanded.
struct SourceText {
    std::string_view path;
    std::string_view text;
    const SourceLines* lines = nullptr;
    std::span<const SourceToken> tokens;
};

// The directories of a Windows compiler's installed headers, in the order they are searched, which
// a unit without a compile command is read with (README "forge tokens"). include: the INCLUDE
// variable's value when it is set, whose directories, separated by `;`, are then the answer. Else
// the include directory of the newest MSVC and the ucrt, um, shared and winrt directories of the
// newest SDK in any of programFiles, the Program Files directories, as `installedMsvc` scans them.
// Each one that exists.
std::vector<std::string> windowsHeaderDirectories(std::optional<std::string_view> include, std::span<const std::string> programFiles);

// What the machine says of where MSVC and the Windows SDK are, for a clang-cl command that names
// neither: the values of the environment variables INCLUDE (include), EXTERNAL_INCLUDE
// (externalInclude), VCToolsInstallDir (vcToolsInstallDir), VCINSTALLDIR (vcInstallDir), as forge
// was started with them (`startingEnvironment`), and PATH (path), each empty when unset, and
// programFiles: the Program Files directories (ProgramFiles, ProgramFiles(x86)) as the environment
// spells them.
struct MsvcEnvironment {
    std::string_view include = {};
    std::string_view externalInclude = {};
    std::string_view vcToolsInstallDir = {};
    std::string_view vcInstallDir = {};
    std::string_view path = {};
    std::span<const std::string> programFiles = {};
};

// What clang-cl 23.1.1 finds of MSVC and the Windows SDK in environment, found once a run, which
// `msvcHeaderDirectories` reads where no option names them. include: INCLUDE's directories, then
// EXTERNAL_INCLUDE's, each separated by `;`, as written but for one separator at the end, which
// clang drops (`clang-cl -v`). tools: MSVC's directory, as llvm/lib/WindowsDriver/MSVCPaths.cpp's
// `findVCToolChainViaEnvironment` finds it: VCToolsInstallDir, else VCINSTALLDIR, else derived from
// the first of PATH's directories with cl.exe and link.exe in it that is a toolchain's bin:
// `<tools>\bin\Host<arch>\<arch>`, `<tools>\bin` or `<tools>\bin\<arch>` where tools is a `VC`
// directory, or Microsoft's internal layout under an `x86ret`, `x86chk`, `amd64ret` or `amd64chk`
// directory, whose include directory is `inc` (toolsInclude, else `include`); empty for none. Then,
// in place of clang's query of the Visual Studio setup API and of the registry, which forge does
// not make, a scan of programFiles: scannedTools, scannedVersion: the directory
// `<year>\<edition>\VC\Tools\MSVC` under one's `Microsoft Visual Studio` that has the newest MSVC
// with an include directory, and that version; scannedKit: the `Windows Kits\10` directory that has
// the newest SDK under its Include with a ucrt directory; newest as clang's `VersionTuple` orders
// the versions' names, the first met of equal ones. Each spelled from programFiles with the host's
// separator, as clang spells what the setup API and the registry give it; empty for none.
struct InstalledMsvc {
    std::vector<std::string> include;
    std::string tools;
    std::string_view toolsInclude = "include";
    std::string scannedTools;
    std::string scannedVersion;
    std::string scannedKit;
};
InstalledMsvc installedMsvc(const MsvcEnvironment& environment);

// What a clang-cl command says of where MSVC, the Windows SDK and the DIA SDK are: the value of the
// last of each of its options `/winsysroot`, `/vctoolsdir`, `/vctoolsversion`, `/winsdkdir`,
// `/winsdkversion` and `/diasdkdir` (or spelled with `-`), empty for none. diaOfSysroot: the last
// of `/diasdkdir` and `/winsysroot` is `/winsysroot`. withoutLibraries: the command has `/X`, or
// `-nostdlibinc` through `/clang:`, which leave out all but the DIA SDK's directory. directory: the
// command's, which a relative path is under.
struct MsvcOptions {
    std::string_view winsysroot;
    std::string_view vctoolsdir;
    std::string_view vctoolsversion;
    std::string_view winsdkdir;
    std::string_view winsdkversion;
    std::string_view diasdkdir;
    bool diaOfSysroot = false;
    bool withoutLibraries = false;
    std::string_view directory;
    bool operator==(const MsvcOptions&) const = default;
};

// The directories of headers clang-cl 23.1.1 derives from options and installed, which it searches
// after those of `/imsvc`: spelled and ordered as `clang-cl -v` lists them, each one that exists.
// After the DIA SDK's, which `/X` keeps, INCLUDE's and EXTERNAL_INCLUDE's when they name any and no
// option names MSVC, the SDK or a version of either (`/winsysroot`, `/vctoolsdir`,
// `/vctoolsversion`, `/winsdkdir`, `/winsdkversion`); else MSVC's from `/winsysroot`, else
// `/vctoolsdir`, else installed's tools, else its scannedTools with `/vctoolsversion` or its
// scannedVersion; then the SDK's from `/winsysroot`, else `/winsdkdir`, else installed's scannedKit
// with `/winsdkversion` as written or the newest under it. problem: why one the options name is not
// there (the directory of `/winsysroot`, `/vctoolsdir`, `/winsdkdir` or `/diasdkdir`, or the MSVC
// or SDK version under it, also when it has none, and the directory of VCToolsInstallDir or the
// like), or that no MSVC or no SDK is found, or that INCLUDE's and EXTERNAL_INCLUDE's directories
// are none of them there; empty for none. missing: that directory as spelled, empty for the others.
// toolsScanned, kitScanned: MSVC's, the SDK's directory came from the scan, which stands in for
// clang's query and may differ from what it finds.
struct MsvcDirectories {
    std::vector<std::string> directories;
    std::string_view problem;
    std::string missing;
    bool toolsScanned = false;
    bool kitScanned = false;
};
MsvcDirectories msvcHeaderDirectories(const MsvcOptions& options, const InstalledMsvc& installed);

// The same on Linux found by a scan, in gcc's order, under root (`/` on the machine), for the
// target triple that names linux and starts with arch (`x86_64`), the first under usr/lib/gcc: for
// C++ the newest libstdc++ (usr/include/c++/<version>), its directory of the triple
// (usr/include/<triple>/c++/<version>, or <triple> inside it) and `backward`; then the include
// directory of the newest gcc of the triple, usr/local/include, usr/include/<triple> and
// usr/include. c: for a unit of C. Each one that exists. The newest is not always the gcc a build
// runs (Ubuntu 24.04: g++ is 13, 14 beside it), so forge asks that gcc instead and scans only for a
// unit without a compile command on a machine with no gcc on PATH outside the repository.
std::vector<std::string> linuxHeaderDirectories(std::string_view root, std::string_view arch, bool c);

// path in the form every file of a SourceSession's run has: absolute (from the working directory),
// "." and ".." resolved, '/' separators, short names long (`longPath`), and the part that is root
// spelled as root is. root: the repository's top.
std::string canonicalPath(std::string_view path, std::string_view root);

// Whether canonicalPath(path, root) is path itself, told from its text alone, which allocates
// nothing: path is root, byte for byte, then '/', then names that `absolute` and `lexically_normal`
// leave as they are on every platform. A name is not empty, `.` or `..`; does not end in `.` or ` `,
// which Windows drops; has no `\`, `:`, `*`, `?`, `"`, `<`, `>`, `|`, `$`, control character or byte
// beyond ASCII; and does not start with the stem of a Windows device name (`con`, `prn`, `aux`,
// `nul`, `com`, `lpt`, any case) unless a letter follows it. One rule for every platform, stricter
// than Linux needs; false only means canonicalPath must make the path. root must be one canonicalPath
// keeps (root, then a name, is itself) and not end with '/'.
bool isCanonicalUnder(std::string_view path, std::string_view root);

// clang's resource directory beside the binaries in bin, as clang's driver derives it from where it
// runs (`Driver::GetResourcesPath`): <bin>/../lib/clang/<major>, spelled with the host's
// separators. clang names its own major; forge, which does not run it, takes the newest of the
// numbered directories there that hold an include directory. Empty when there is none. bin: the
// directory of clang, or of libclang (bin on Windows, lib elsewhere).
std::string clangResourceDirectory(std::string_view bin);

// The directories `forge tokens` searches for a `<header>` of a unit of C (c) or C++ with command,
// in order, each spelled as the command or as the compiler's `-v` spells it; a gcc outside top
// (the repository's) is run to list its own, one inside is not. problem: the first of the command's
// MSVC directories and its compiler's own headers that is not there, in words with what is named;
// empty for none.
struct CommandSearch {
    std::vector<std::string> directories;
    std::string problem;
};
CommandSearch commandSearchList(const CompileCommand& command, bool c, std::string_view top);

// How a session reads the files a unit includes again: `SourceSession::replay`.
enum class SourceReplay { off,
                          on,
                          check,
                          resource,
                          checkResource };

// What units without a compile command were read without of the platform's installed headers, of
// one session (`SourceSession::missingHeaders`) or, added, of several. notes: why some were not
// found (clang's own on Windows, gcc's on Linux), each once, sorted. msvc: on Windows, why no MSVC
// or Windows SDK was found; empty when they were or none was looked for. msvcUnits: the units read
// without them, each once, sorted.
struct MissingHeaders {
    std::vector<std::string> notes;
    std::string msvc;
    std::vector<std::string> msvcUnits;

    // Takes in other's notes and units.
    void add(MissingHeaders other);
    // What a command says on stderr, each line once, after what it prints: each note, then that no
    // MSVC or Windows SDK was found, for how many units, and how to get them.
    std::vector<std::string> lines() const;
};

// One run over the C and C++ sources of a repository: its files, each read and scanned once for
// each dialect a unit reads it in, the compile_commands.json at its top, and the spellings of every
// token. What it returns stays valid while it lives.
class SourceSession
{
public:
    SourceSession();
    ~SourceSession();

    // Finds the repository of the working directory, or outside one takes that directory, and reads
    // the compile_commands.json at its top when there is one. To be called once, first. Returns
    // nothing, or why that could not be done.
    std::expected<void, std::string> start();

    // The spellings of the session's tokens: SourceToken::spelling and every other id of a name.
    SourceNames& names();

    // How preprocess reads a file a unit includes again (README "forge tokens", `--replay`). off:
    // every inclusion is read. on: one whose file, dialect, place of search and macros of the words
    // it reads are those of an earlier inclusion in the session is not read: the records that one
    // left are copied, numbered from where it stands, and its readings get their `variant`. check:
    // as on, and each unit is read again with replay off, a difference between the two being a
    // problem of the unit. resource, checkResource: as on and check for the readings of a header
    // found in the include directory of clang's resource directory and those within them alone, the
    // others read each time. Off until set.
    void replay(SourceReplay mode);

    // Preprocesses a file into unit: directives obeyed, macros expanded, the includes read in place
    // wherever they are found, in the dialect and with the macros and include directories of the
    // file's entry in compile_commands.json (README "forge tokens" says what a file without one
    // gets). path: the file, absolute or relative to the working directory. unit: filled anew; one
    // unit used for call after call keeps its memory. arm: none for the arms the macros give; else
    // every conditional of the file at path takes its arm number arm, counted from 0 at its `#if`,
    // or its last arm when it has fewer, whatever its condition says, for finding copies in the
    // arms a configuration does not take (README "Each unit read alone"); the files it includes
    // keep the arms their macros give. Returns the file's number, which is SourceToken::file of its
    // own tokens, or why the file cannot be read.
    std::expected<std::uint32_t, std::string> preprocess(std::string_view path, SourceUnit& unit, std::optional<std::uint32_t> arm = std::nullopt);

    // The file numbered file: any SourceToken::file, or a file of a SourceUnit's records.
    SourceText text(std::uint32_t file);

    // The path of that file, as text gives it, without the table of its lines that text makes.
    std::string_view path(std::uint32_t file);

    // The C and C++ files of the repository, those `forge tokens --all` reads and in its order:
    // every file git tracks, or outside git every file below the top that no .gitignore names, that
    // `hasSourceExtension`. Absolute, with '/' separators. Or why they cannot be listed.
    std::expected<std::span<const std::string>, std::string> sources();

    // path as `forge tokens` shows it: from the repository's top when it is below that, else as it
    // is. path: absolute with '/' separators, as `sources` and SourceText::path have it. The result
    // is a part of path.
    std::string_view shown(std::string_view path) const;

    // How often the session asked the file system whether a path names a file: once for each path
    // that no directory's listing answers for. For tests and measurement.
    std::size_t fileQueries() const;

    // When the files were listed by walking below the working directory, git not answering for it
    // (`sources`): why, and the walk; empty when git listed them, they were not listed, or the walk
    // failed (`sources` then says that and why git did not list them). A command says it once on
    // stderr, after what it prints.
    std::string walkNote() const;

    // What units without a compile command were read without of the platform's installed headers,
    // of each language such a unit was read in; empty when every one was found. A command says its
    // `MissingHeaders::lines` on stderr, after what it prints.
    MissingHeaders missingHeaders() const;

    struct State;
    std::unique_ptr<State> state; // source.cpp's
};

// Splits target, `<file>:<first>-<last>` as `forge tokens` takes it, into the file and the lines:
// a range when what follows the last colon is two numbers with a `-` between them, else all of
// target is the file, since a Windows path has a colon of its own. Or what is wrong with the range.
std::expected<std::pair<std::string, std::optional<LineRange>>, std::string> splitTarget(std::string_view target);

// Implements `forge tokens` (README "forge tokens"). args: the arguments after "tokens". Exit 0:
// done; 1: a file read with --expanded has a problem or reached a limit, or --reference found a
// difference or compared a unit with help; 2: bad arguments, a file that cannot be read or one
// --reference could not compare.
int tokensCommand(std::span<const std::string_view> args, Sink out, Sink err);

// --- KeyTable: a hash map for the parser and forge similar --source (parse.cpp, match.cpp) ---

// A map from 64-bit keys to 32-bit values by open addressing: one allocation as it grows, none per
// entry. A key is never all ones (that marks an empty slot).
class KeyTable
{
public:
    // What find and put return for a key with no value: all ones, the none32 of parse.cpp and
    // match.cpp.
    static constexpr std::uint32_t none = ~std::uint32_t{ 0 };

    std::uint32_t find(std::uint64_t key) const
    {
        if (slots.empty())
            return none;
        for (std::size_t at = slot(key);; at = (at + 1) & (slots.size() - 1)) {
            if (slots[at].first == key)
                return slots[at].second;
            if (slots[at].first == emptyKey)
                return none;
        }
    }

    // Gives key the value when it has none, in one probe; returns whether it did.
    bool add(std::uint64_t key, std::uint32_t value)
    {
        if ((count + 1) * 2 > slots.size())
            grow(slots.size() * 2);
        for (std::size_t at = slot(key);; at = (at + 1) & (slots.size() - 1)) {
            if (slots[at].first == key)
                return false;
            if (slots[at].first == emptyKey) {
                slots[at] = { key, value };
                ++count;
                return true;
            }
        }
    }

    // Empties the table, keeping all its slots: filling it again to no more keys than it held
    // allocates nothing. The parser empties its tables so for each unit (Index::clear).
    void clear()
    {
        std::ranges::fill(slots, std::pair{ emptyKey, std::uint32_t{ 0 } });
        count = 0;
    }

    // Empties the table, keeping as many slots as the keys it held needed (at least 64, within what
    // it has); growing past them allocates. match.cpp empties tables so for each pair of bodies:
    // kept at the largest pair's size (clear), each later clear and lookup cost as much, and
    // RocksDB's refining took 19.16 s against 16.12 (`similar --source --all --jobs 8`, fastest of
    // three interleaved runs, 2026-12-18).
    void clearToFit()
    {
        if (slots.empty())
            return;
        std::size_t size = 64;
        while (count * 2 > size)
            size *= 2;
        slots.assign(size, { emptyKey, 0 });
        count = 0;
    }

    // Sets key's value, returning the one it had or none.
    std::uint32_t put(std::uint64_t key, std::uint32_t value)
    {
        if ((count + 1) * 2 > slots.size())
            grow(slots.size() * 2);
        for (std::size_t at = slot(key);; at = (at + 1) & (slots.size() - 1)) {
            if (slots[at].first == key)
                return std::exchange(slots[at].second, value);
            if (slots[at].first == emptyKey) {
                slots[at] = { key, value };
                ++count;
                return none;
            }
        }
    }

private:
    static constexpr std::uint64_t emptyKey = ~std::uint64_t{ 0 };

    std::size_t slot(std::uint64_t key) const
    {
        // The 64-bit finalizer of MurmurHash3 (Austin Appleby): keys here differ in a few low bits.
        key ^= key >> 33;
        key *= 0xff51afd7ed558ccdull;
        key ^= key >> 33;
        key *= 0xc4ceb9fe1a85ec53ull;
        key ^= key >> 33;
        return static_cast<std::size_t>(key) & (slots.size() - 1);
    }

    // Rehashes into size slots (a power of two), at least 64.
    void grow(std::size_t size)
    {
        std::vector<std::pair<std::uint64_t, std::uint32_t>> old(std::max<std::size_t>(64, size), { emptyKey, 0 });
        old.swap(slots);
        count = 0;
        for (const auto& [key, value] : old)
            if (key != emptyKey)
                put(key, value);
    }

    std::vector<std::pair<std::uint64_t, std::uint32_t>> slots;
    std::size_t count = 0;
};

// --- forge tokens --resolved: declarations, function bodies and what each name is (parse.cpp) ---

// Whether args ask `forge tokens` for what parse.cpp answers: `--resolved` or `--facts`.
bool wantsResolvedTokens(std::span<const std::string_view> args);

// Implements `forge tokens --resolved` and `forge tokens --facts` (README "forge tokens
// --resolved"), reading each unit through a SourceSession. args: the arguments after "tokens". Exit
// 0: done; 1: a unit could not be read whole (unread declarations are counted, not failures); 2:
// bad arguments or a file that cannot be read.
int resolvedCommand(std::span<const std::string_view> args, Sink out, Sink err);

// A statement or function of a parsed body. first, last: the tokens it spans, both included.
// parent: the block it lies in (the function is block 0, its own parent). function: a function or a
// lambda. compound: a block in braces (and the function's body). label: a `case` or `default` label
// with the statement it labels. chained: an `if` that is the `else` of the `if` it lies in.
struct ParsedBlock {
    std::uint32_t first = 0;
    std::uint32_t last = 0;
    std::uint32_t parent = 0;
    bool function = false;
    bool compound = false;
    bool label = false;
    bool chained = false;
};

// One function definition as the parser read it. unit, session: where its tokens are and their
// texts. roles: the parser's role of each token of the unit (parse.cpp's Role as a number). blocks:
// block 0 the function, then its lambdas and statements in tree order. statements: statement 0 the
// function's body, then every statement in tree order, each parent an index into statements.
// number: the unit's place in the repository's file listing, from 0. worker: which of
// parseRepository's workers read it.
// declared: the unit's token where its declaration starts (its return type, its specifiers).
// pass: 0 for the reading of the arms the unit's macros give; k + 1 for the reading with every
// conditional of the repository's files in arm k (FunctionReader::read), whose unit is another.
struct ParsedFunction {
    const SourceUnit* unit = nullptr;
    SourceSession* session = nullptr;
    std::span<const std::uint8_t> roles;
    std::span<const ParsedBlock> blocks;
    std::span<const ParsedBlock> statements;
    std::uint32_t number = 0;
    std::uint32_t worker = 0;
    std::uint32_t declared = 0;
    std::uint32_t pass = 0;
};

// Reads the units of one SourceSession one after another, each as `forge tokens <file> --resolved`
// does, with an index and a parser of its own: what a unit gives (its functions, roles, blocks and
// statements) does not depend on the units read before it. One per thread; the session outlives it.
// The index and the parser are emptied for each unit, not made anew, so that their memory is kept:
// made anew, they took 19.4 million page faults against 3.7 on JarkViewer (`similar --source --all
// --jobs 8`), and allocating and freeing 8.1% of the CPU samples against 6.4, zeroing new arena
// blocks 2.2% more (--jobs 1; 2026-12-18). The parser's lists of a call (`Stretch`) and its tables
// are kept too: allocating and freeing then took 0.5% of the samples. Kept, each worker holds what
// its largest unit needed, its peak in README "Each unit read alone". A reader for each worker that
// replayed headers read in an earlier unit's state gave the same output, no parse time over this,
// and 1.4 to 6.3 times its peak (RocksDB, 8 workers: 15.5 GB against 2.5): README "Each unit read
// alone".
class FunctionReader
{
public:
    // A reader of session's units.
    static FunctionReader open(SourceSession& session);
    FunctionReader(FunctionReader&&) noexcept;
    FunctionReader& operator=(FunctionReader&&) noexcept;
    ~FunctionReader();

    // Reads unit, preprocessed by the session, and calls visit for each function definition it
    // holds, a header's too, in the order read. Then, unless FORGE_CONFIGURED_ARMS is set, the
    // functions in the arms of the unit's own file's conditionals that its configuration does not
    // take: for each arm number k up to the most arms one of them has, the unit's file is
    // preprocessed again with its conditionals in arm k (SourceSession::preprocess), and a function
    // is given from that reading when an arm around it was not taken, and not given before; a unit
    // whose own file holds no `{` or `#include` in such an arm is read once. number: the unit's
    // place in the session's file listing (`sources`), from 0, each read once, which names the file
    // read again. worker: what visit is given as ParsedFunction::worker. What visit is given holds
    // until the next call to visit or read.
    // Returns whether the parser's work limit cut the configuration's reading of unit short (its
    // functions after that place are missing).
    bool read(const SourceUnit& unit, std::uint32_t number, std::uint32_t worker, const std::function<void(const ParsedFunction&)>& visit);

    // The bytes its reading holds for the index (its arena's blocks, its lists of declarations and
    // entries) and the lists of what was not read, kept from one unit to the next. For tests and
    // measurement.
    std::size_t heldBytes() const;

    struct State;

private:
    explicit FunctionReader(std::unique_ptr<State> made);
    std::unique_ptr<State> state; // parse.cpp's
};

// Reads the units of one SourceSession one after another into the rows `forge tokens <file>
// --facts` prints, as `--all --facts` does: each unit with an index and a parser of its own, as
// FunctionReader. What it finds and prints the rows with is kept from one unit to the next, so a
// unit read again once warm allocates nothing. One per thread; the session outlives it.
class FactReader
{
public:
    // A reader of session's units.
    static FactReader open(SourceSession& session);
    FactReader(FactReader&&) noexcept;
    FactReader& operator=(FactReader&&) noexcept;
    ~FactReader();

    // Reads unit, which the session preprocessed from its file `file` (the id
    // SourceSession::preprocess returns), and appends its rows to out, one a line. number: from 1,
    // a new one for each unit. Returns whether the parser's work limit cut the reading short.
    bool read(const SourceUnit& unit, std::uint32_t file, std::uint32_t number, std::string& out);

    struct State;

private:
    explicit FactReader(std::unique_ptr<State> made);
    std::unique_ptr<State> state; // parse.cpp's
};

// What parseRepository read: the units read and unreadable, the functions. unresolvedUnits: units
// with an `#include` no file was found for (a word from that header may then be misread);
// truncatedUnits: units a limit stopped (the preprocessor's, or the parser's work limit), whose
// tokens or functions after it are missing. missingHeaders: the `MissingHeaders::lines` of all the
// workers' `SourceSession::missingHeaders` added, so that they do not depend on which worker read
// which unit. walk: the first worker's `SourceSession::walkNote`, which every
// worker's listing has the same.
struct ParsedRepository {
    std::size_t units = 0;
    std::size_t unreadable = 0;
    std::size_t functions = 0;
    std::size_t unresolvedUnits = 0;
    std::size_t truncatedUnits = 0;
    std::vector<std::string> missingHeaders;
    std::string walk;
};

// Reads and parses every C and C++ file of the working directory's repository as `forge tokens
// --all --resolved` does, on jobs workers (at least one), each unit with an index of its own, and
// calls visit for each function definition of each unit (a function a header defines comes once for
// each unit that reads it), from the worker that read it: calls from different workers run at once.
// Returns the counts, or why the files could not be listed.
std::expected<ParsedRepository, std::string> parseRepository(unsigned jobs, const std::function<void(const ParsedFunction&)>& visit);

// --- forge similar --source: duplicate code on the parser's trees (match.cpp) ---

// What `forge similar --source` asks of the engine. selected: with a range, --changed or --base,
// the lines an entry needs a copy on, by `normalizedPath` of a file's path below the repository's
// top; none with --all, which lists every entry. jobs: threads, at least one. top: the entries
// written, 0 for all. text: lines for a reader instead of JSON. noTests: leave out entries all in
// test files. candidates: with JSON, also every pair of whole bodies the search proposed.
struct SourceMatchRequest {
    std::optional<std::unordered_map<std::string, std::vector<LineRange>>> selected;
    unsigned jobs = 1;
    unsigned top = 20;
    bool text = false;
    bool noTests = false;
    bool candidates = false;
};

// Finds the groups of copies in the working directory's repository and writes them, best first, as
// `forge similar --source` documents (match.cpp). Returns 0, or 2 after a named error.
int sourceMatch(const SourceMatchRequest& request, Sink out, Sink err);

// --- forge keys: schema references, key paths, libclang and parsing a unit (keys design, "The
// contract" and "Command") ---

// A `forge.keys:<file>#<pointer>` annotation: file is relative to the declaration's directory.
struct KeysReference {
    std::string file;
    std::string pointer;
};

// One annotation forge reads (keys design, "The contract", "Objects and handles" and "Class key
// sets"): `forge.keys:`, `forge.keys.object:` and `forge.keys.class:` (on a class) carry a
// reference, `forge.keys.parameterOf:` the number of an argument, and `forge.keys.classKey`
// nothing.
struct KeysAnnotation {
    enum class Kind {
        keys,
        object,
        parameterOf,
        classSet,
        classKey
    };
    Kind kind;
    KeysReference reference; // keys, object and classSet
    std::size_t index = 0;   // parameterOf
};

// The annotation in an annotation attribute's text. text: the attribute as libclang gives it.
// Returns nothing when text starts with none of the five prefixes (another tool's annotation,
// ignored), or a named error for a reference with no '#', an empty file or an empty pointer, for an
// index that is empty, not decimal digits or longer than nine of them, and for text after
// `forge.keys.classKey`.
std::expected<std::optional<KeysAnnotation>, std::string> parseKeysAnnotation(std::string_view text);

// What a JSON Pointer (RFC 6901 string form) reaches in document, with an object holding a local
// `$ref` (a value starting with '#') replaced by what that pointer reaches, at the target and at
// every token. The result points into document. pointer: "" is the whole document; otherwise it
// starts with '/', and '~1' is decoded to '/' and then '~0' to '~'. A named error for a malformed
// pointer, a token that reaches nothing, a `$ref` cycle, and a `$ref` to another file.
std::expected<const JsonValue*, std::string> resolveJsonPointer(const JsonValue& document, std::string_view pointer);

// The names a key may take: key paths through nested `properties`, or whole values.
struct KeySet {
    bool paths = false;
    std::shared_ptr<const JsonValue> document;
    const JsonValue* properties = nullptr;
    std::vector<std::string> values;
};

// The key set reference reaches in document (keys design, "The contract"): a `properties` object
// (every member an object or boolean schema) gives key paths; an array of strings gives whole
// values. Named errors for everything else, for a property name containing '.' anywhere under a
// properties object (through nested `properties` and local `$ref`s), and for what
// resolveJsonPointer rejects. The messages begin with file#pointer.
std::expected<KeySet, std::string> keySetFromDocument(std::shared_ptr<const JsonValue> document, const KeysReference& reference);

// keySetFromDocument for the file reference names, read through readFile and parsed with parseJson.
// baseDirectory: what reference.file is relative to, UTF-8.
std::expected<KeySet, std::string> loadKeySet(const KeysReference& reference, std::string_view baseDirectory);

// How a key stands against a key set. detail: for notValid the first segment that did not resolve
// (the whole key for a set of values); for unchecked the construct the walk reached. member: for
// valid in a set of paths, the schema the last segment names, inside the set's document and before
// its `$ref` is followed; null for a set of values.
struct KeyVerdict {
    enum class Kind {
        valid,
        notValid,
        unchecked
    };
    Kind kind;
    std::string detail;
    const JsonValue* member = nullptr;
};

// Checks key against set (keys design, "The contract", "Key paths").
KeyVerdict checkKey(const KeySet& set, std::string_view key);

// Output/dependency/mode flags stripped from a compile_commands.json entry, its response files
// expanded, for unitCompileArguments and libClangArguments. tail: the arguments from "--" on, which
// name the input, or else the unit's file when it was the last argument, so that what forge adds
// goes before it and it stays an input (`ClangJobPlans`).
struct StrippedCompileArgs {
    std::vector<std::string> arguments;
    std::vector<std::string> tail;
    bool clStyle = false;
    bool hasOptLevel = false;
};

std::expected<StrippedCompileArgs, std::string> stripCompileOutputArgs(const CompileCommand& command,
                                                                       bool stripOptRemarks = false);

// Nothing, or the named problem of a command clang must not run: an argument of expanded, the
// command's arguments with their response files expanded (`expandResponseFiles`), before its "--",
// that loads code or names a place clang runs a program from (a plugin, -B, ...) inside command.top
// or on another machine, in any spelling clang 23.1.1 reads (through -Xclang, -Wp, /clang: and the
// other carriers), or that makes clang read arguments forge does not see (a configuration file, a
// response file passed on to -cc1). The one check of every place that gives a database's arguments
// to clang, clang-tidy or libclang: `stripCompileOutputArgs` makes it, and forge tidy, whose
// clang-tidy reads the database itself.
std::expected<void, std::string> checkCodeLoads(std::span<const std::string> expanded, const CompileCommand& command);

// Nothing, or the named problem of command's compiler (its first argument) for a reader that takes
// it as clang's own path, clang-tidy: clang's driver reads its default configuration files from
// that directory and runs `offload-arch` from it, so one with a directory inside command.top, or on
// another machine, is refused. forge's own clang runs name the pinned clang instead, and libclang
// is given none (`libClangArguments`).
std::expected<void, std::string> checkCompilerPath(const CompileCommand& command);

// What the help of each command that gives a database's arguments to clang, clang-tidy or libclang
// says of `checkCodeLoads` and `checkClangJobs`.
inline constexpr std::string_view codeLoadsHelp = "A unit whose arguments load code or run a program from inside the repository\n"
                                                  "(-fplugin=, -Xclang -load, -B, ...), name a configuration file, or make\n"
                                                  "clang run a program besides its own compiler (ptxas for a CUDA object) is\n"
                                                  "not compiled: that is the unit's problem. Response files are read as clang\n"
                                                  "reads them.\n";

// What unitCompileArguments compiles a unit to: an object file (-c), textual LLVM IR (-S
// -emit-llvm; with -c too, clang warns that -c is unused, an error under the unit's -Werror), or
// LLVM bitcode (-c -emit-llvm). none: no file, what clang prints being what forge reads (forge
// tokens --reference's -E and -fsyntax-only); `checkClangJobs` alone takes it.
enum class UnitOutput {
    object,
    textIr,
    bitcode,
    none
};

// What unitCompileArguments adds to the unit's own flags. asBuilt: nothing, and the unit's
// optimization-record flags stay (forge buildtime times the compile the build runs). analysis: -O2
// unless the unit names a level, and -gline-tables-only (forge opt, forge cache gaps).
// analysisAtO2: -O2 after the unit's flags, so whatever level they name, and -gline-tables-only
// (forge similar compares every unit at one level).
enum class UnitFlags {
    asBuilt,
    analysis,
    analysisAtO2
};

// command as a compile of its one unit to output, the one way forge opt, buildtime, cache gaps and
// similar compile a unit: its own arguments without output and dependency options (and without its
// optimization-record options unless flags is asBuilt), then -c, -S -emit-llvm or -c -emit-llvm as
// kind says, what flags adds, each of extra (clang flags, spelled /clang:<flag> for a clang-cl
// command), -MD -MF dependencyFile unless that is empty, the output option, and the arguments after
// its "--" or else its file, when that is its last argument (`StrippedCompileArgs`).
std::expected<std::vector<std::string>, std::string> unitCompileArguments(const CompileCommand& command, UnitOutput kind, UnitFlags flags,
                                                                          std::span<const std::string> extra, std::string_view output,
                                                                          std::string_view dependencyFile = {});

// The verdicts of `clang -###` on the compiles forge runs. A compile is accepted when every job its
// listing names is clang's own -cc1 or -cc1as, tried on its arguments as built and then with one
// flag added before forge's own arguments: -fintegrated-as, which turns an external assembler (a
// Linux target's gcc `as`, xcore's `xcc`) into clang's -cc1as and which an IR compile never needs;
// for IR alone, --cuda-host-only where the listing compiles CUDA or HIP device code, whose ptxas,
// fatbinary and bundlers are not the pinned LLVM's. Else it is refused: a CUDA object, a HIP or
// OpenMP offload compile, a target with no integrated assembler (`-###`, clang 23.1.1).
//
// A verdict is kept for the compile's key: the driver, the unit's directory, what it makes, and its
// arguments with the unit's file and paths each standing for any other of its extension, among
// forge's own arguments alone: they start at the first -c, -S, -E or -fsyntax-only
// (`stripCompileOutputArgs` leaves the unit's none), the file is last or after the command's "--",
// where clang reads nothing but an input, and each path is the value of forge's own option; a value
// clang-cl's mode could read as an option (`/`-led: the command's name, or its last --driver-mode=)
// stands for itself. Keys are compared whole, not by their hash alone, since a database is whatever
// was cloned. A listing that fails is the unit's (a missing input) and is not kept. A listing that
// fails or names another program, when the command's last argument takes a value, is that problem:
// clang would read forge's next argument as its value (`-I -c`, and then clang links).
class ClangJobPlans
{
public:
    // oneBucket: every key hashes alike, so that the comparison alone tells them apart (tests).
    explicit ClangJobPlans(bool oneBucket = false);
    ~ClangJobPlans();
    // Nothing, with arguments as the accepted listing had them, or the named problem. clang: the
    // pinned driver; arguments: unitCompileArguments' for unit, to kind; unitPaths: the paths forge
    // chose for this unit alone (its output, dependency and trace files).
    std::expected<void, std::string> check(std::string_view clang, std::vector<std::string>& arguments, const CompileCommand& unit, UnitOutput kind,
                                           std::span<const std::string_view> unitPaths);

private:
    struct Plan;
    std::mutex lock;
    std::unordered_multimap<std::uint64_t, std::unique_ptr<Plan>> plans;
    bool oneBucket;
};

// `ClangJobPlans::check` with the process's one set of verdicts: every compile forge runs on a
// database's arguments asks first. A preprocess or a syntax check schedules no other job, and
// libclang and clang-tidy run none of the jobs they build.
std::expected<void, std::string> checkClangJobs(std::string_view clang, std::vector<std::string>& arguments, const CompileCommand& unit, UnitOutput kind,
                                                std::span<const std::string_view> unitPaths);

// The arguments of a driver run over one IR file of a unit compiled in stages (forge opt, forge
// similar): no configuration file, flags (the optimizer's level and any unit flags that steer it),
// then the optimizer to IR text (-S -emit-llvm) or, when backEnd, the back end alone to assembly
// (-Xclang -disable-llvm-passes -S), each of extra (clang flags, spelled /clang:<flag> when
// clStyle), input, and the output option for output.
std::vector<std::string> irStageArguments(std::span<const std::string> flags, bool clStyle, bool backEnd,
                                          std::span<const std::string> extra, std::string_view input, std::string_view output);

// Dynamically loaded libclang module shared by keys, layout, odr, headers, and traits.
struct LibClangSymbolSlot {
    const char* name;
    void** target;
};

struct LibClangModule;
struct LibClangModuleDeleter {
    void operator()(LibClangModule* module) const;
};
using LibClangModuleHandle = std::unique_ptr<LibClangModule, LibClangModuleDeleter>;

// Opens libclang at path, computes resourceDirectory, checks clang_getClangVersion against version,
// and resolves every function in slots.
std::expected<LibClangModuleHandle, std::string> openLibClangModule(std::string_view path,
                                                                    std::string_view version,
                                                                    std::span<const LibClangSymbolSlot> slots);

// Returns the lib/clang/<major> resource directory derived for an opened LibClangModule.
std::string_view libClangResourceDirectory(const LibClangModule& module);

// One error or fatal diagnostic of a parse, at its spelling location. file: as libclang names it,
// which for the unit's own file is source as given to the parse.
struct LibClangError {
    std::string file;
    unsigned line = 0;
    unsigned column = 0;
    bool fatal = false;
    std::string message;
};

// "<file>:<line>:<col>: [fatal ]error: <message>".
std::string formatLibClangError(const LibClangError& error);

// Parses source with libclang using index (CXIndex) and arguments and returns every error and fatal
// diagnostic, leaving the caller to judge them. mainContents: when not null, the parse reads it as
// source's contents (an unsaved file) instead of the file on disk. A unit libclang cannot produce
// at all is a named error. Caller disposes *tuOut.
std::expected<std::vector<LibClangError>, std::string> parseLibClangTuErrors(
    const LibClangModule& module, void* index, std::string_view source, std::span<const std::string> arguments,
    void*& tuOut, unsigned parseOptions = 0, const std::string* mainContents = nullptr);

// Parses source with libclang using index (CXIndex) and arguments, returning any error/fatal
// diagnostics formatted by formatLibClangError, one per line. Caller disposes *tuOut.
std::expected<void, std::string> parseLibClangTu(const LibClangModule& module, void* index,
                                                 std::string_view source,
                                                 std::span<const std::string> arguments,
                                                 void*& tuOut, unsigned parseOptions = 0);

// libclang, loaded at run time so that forge itself does not link it (keys design, "Decisions").
struct LibClang;
struct LibClangDeleter {
    void operator()(LibClang* library) const;
};
using LibClangHandle = std::unique_ptr<LibClang, LibClangDeleter>;

// Where the pinned LLVM keeps libclang under cacheRoot (as toolchainDirectory's): libclang.dll
// beside clang-cl on Windows, lib/libclang.so.<clangFormatVersion> on POSIX; empty when cacheRoot
// is empty.
std::string libClangPath(std::string_view cacheRoot);

// The per-user toolchain cache's root: %LOCALAPPDATA% on Windows; $XDG_CACHE_HOME or else
// $HOME/.cache on POSIX; UTF-8, empty when unset.
std::string toolchainCacheRoot();

#ifdef _WIN32
// The MSVC toolset and Windows SDK versions fetchMsvc.sh unpacks on a Windows machine with no
// Visual Studio (README "Prerequisites"); a change here changes that script's pinned downloads in
// the same commit.
inline constexpr std::string_view msvcToolsVersion = "14.44.35207";
inline constexpr std::string_view windowsSdkVersion = "10.0.26100.0";

// The fetched MSVC and Windows SDK headers and libraries under cacheRoot (as toolchainDirectory's):
// root is laid out as clang's /winsysroot expects; include and lib are the INCLUDE and LIB lists
// that point clang and lld-link at it. All empty when cacheRoot is empty.
struct MsvcSysroot {
    std::string root;
    std::string include;
    std::string lib;
};
MsvcSysroot msvcSysroot(std::string_view cacheRoot);

// The path of the running forge's executable (GetModuleFileNameW), UTF-8, read by the first call;
// empty when Windows does not give it. A release ships clang's own headers beside it, read when
// the pinned LLVM is not in the toolchain cache (`installedHeaderDirectories`). A test replaces it
// through the reference and puts it back after.
std::string& forgeExecutable();

// Sets INCLUDE and LIB for this process and its children to the fetched sysroot when that directory
// exists and INCLUDE is not already set, so clang, libclang and lld-link find the standard headers
// and libraries without Visual Studio. Otherwise clang's own search for an install is left as it
// is.
void adoptFetchedMsvc();
#endif

// A named error unless reported, clang_getClangVersion's text ("clang version 23.1.1 (...)"), names
// the version expected.
std::expected<void, std::string> checkLibClangVersion(std::string_view reported, std::string_view expected);

// Loads the library at path, resolves every function forge uses, and checks it reports version.
// Named errors: the library missing (saying to run fetchLlvm.sh), a function missing (naming it), a
// different version.
std::expected<LibClangHandle, std::string> loadLibClang(std::string_view path, std::string_view version);

// What clang_getClangVersion reports.
std::string libClangVersion(const LibClang& library);

// libclang's arguments for command (keys design, "Command"): what stripCompileOutputArgs keeps,
// less the argument naming the unit's source file and those that make warnings errors; first
// --driver-mode=cl for a cl-style compiler, last -DFORGE_KEYS and `-working-directory <directory>`
// (`/clang:-working-directory=<directory>` in cl mode, which ignores the bare form) so that
// relative paths resolve against the database's directory, not forge's. A command
// stripCompileOutputArgs rejects is its named error.
std::expected<std::vector<std::string>, std::string> libClangArguments(const CompileCommand& command);

// One parsed translation unit, released on destruction; it must not outlive its library.
struct ParsedUnit;
struct ParsedUnitDeleter {
    void operator()(ParsedUnit* unit) const;
};
using ParsedUnitHandle = std::unique_ptr<ParsedUnit, ParsedUnitDeleter>;

// Parses command's unit with library. A unit with an error or fatal diagnostic is a named error:
// one line `<file>:<line>:<column>: error: <text>` for each, joined with newlines.
std::expected<ParsedUnitHandle, std::string> parseUnit(const LibClang& library, const CompileCommand& command);

// A place in a source file, as libclang reports it.
struct KeysLocation {
    std::string file;
    unsigned line = 0;
    unsigned column = 0;

    bool operator==(const KeysLocation&) const = default;
};

// One result of checking a unit (keys design, "Command"). location: the expansion location, which
// is the call and not a `#define`. message: what the output line says after "error: " or
// "unchecked: ". spelling: where the key is written, when that differs from location (the key is
// inside a macro).
struct KeysFinding {
    enum class Kind {
        notValid,
        unchecked,
        error
    };
    Kind kind;
    KeysLocation location;
    std::string message;
    std::optional<KeysLocation> spelling;
};

// What checkUnit found. annotatedParameters: the identity of each parameter carrying a well-formed
// `forge.keys` annotation, once however many declarations repeat it: its function's `USR` (after
// override grouping: the smallest `USR` of the annotated declarations of the group) and the
// parameter's index, so that a header read by several units names the same parameter in each.
// callsChecked: the expansion file, line and column of each call with at least one key that was
// compared with its set. schemaFiles: the path of every schema file the annotations reached,
// whether it loaded or not. The run counts the distinct identities (keys design, "Command").
struct KeysUnitResult {
    std::vector<KeysFinding> findings;
    std::set<std::string> annotatedParameters;
    std::set<std::string> callsChecked;
    std::set<std::string> schemaFiles;
};

// The schema files and key sets read so far in a run, keyed by absolute path (and pointer), so that
// a file named by many annotations is read once. A failed read is kept too, and reported by each
// annotation that reaches it. Owned by the caller; map nodes are stable, so a KeySet pointer lives
// as long as the cache.
struct KeysSchemaCache {
    std::map<std::string, std::expected<std::shared_ptr<const JsonValue>, std::string>> documents;
    std::map<std::string, std::expected<KeySet, std::string>> sets;
};

// Checks one parsed unit (keys design, "The check"): pass 1 reads the rules, pass 2 the calls.
// Findings are ordered by file, line and column. Schema files are resolved relative to the
// directory of the file holding the annotated declaration and read through cache.
KeysUnitResult checkUnit(const ParsedUnit& unit, KeysSchemaCache& cache);

// The cache key of a unit (keys design, "The cache") from the files on disk now: resultKey with
// version as its context, libClangArguments of command, the files in inclusions (those the parse
// read) and the files in schemaFiles (the schema files the annotations reached; one that cannot be
// read is hashed as missing). forge keys itself keys the run's context (resultCacheContext) and the
// contents each parse used. A command libClangArguments rejects has no key: its named error.
std::expected<std::string, std::string> unitKey(std::string_view version, const CompileCommand& command,
                                                const std::vector<std::string>& inclusions, const std::set<std::string>& schemaFiles);

// A finding as forge keys prints it (keys design, "Command"):`<path>:<line>:<column>: error:
// <message>` for a key outside its set and for an error, `<path>:<line>:<column>: unchecked:
// <message>` for a place that could not be checked, and for a key written inside a macro a second
// line `<path>:<line>:<column>: note: the key is written here` at its spelling. Each line ends with
// '\n'. root: the repository root; a path under it is printed relative to it, with '/' separators.
std::string formatKeysFinding(const KeysFinding& finding, std::string_view root);

// Implements `forge keys` (keys design, "Command"). args: the arguments after "keys".
int keysCommand(std::span<const std::string_view> args, Sink out, Sink err);

// One TCP listening or UDP bound socket owned by a process.
struct PsPort {
    std::string proto; // "tcp4", "tcp6", "udp4", "udp6"
    std::string state; // "listen", "bound"
    std::string localAddr;
    std::uint16_t localPort = 0;
    bool operator==(const PsPort&) const = default;
};

// One process in a `forge ps` snapshot. Handle-only fields are std::nullopt when accessDenied is
// true, --fast is set, or (for cwd) --cwd is not requested or the target is WOW64.
struct PsProcess {
    std::optional<std::string> priorityClass;
    std::optional<std::string> exe;
    std::optional<std::string> commandLine;
    std::optional<std::string> cwd;
    std::optional<std::string> user;
    std::optional<std::string> integrity;
    std::string name;
    std::string state = "running"; // "running" or "suspended"
    std::vector<PsPort> ports;
    std::vector<std::uint32_t> children;
    std::optional<double> cpuPercent;
    std::optional<double> ioReadBytesPerSec;
    std::optional<double> ioWriteBytesPerSec;
    std::uint64_t createTime = 0; // Windows FILETIME 100-ns ticks since 1601-01-01
    std::int64_t startUnixMs = 0;
    std::uint64_t cpuKernelNs = 0;
    std::uint64_t cpuUserNs = 0;
    std::uint64_t cycleTime = 0;
    std::uint64_t workingSetBytes = 0;
    std::uint64_t privateWorkingSetBytes = 0;
    std::uint64_t commitBytes = 0;
    std::uint64_t virtualBytes = 0;
    std::uint64_t pageFaults = 0;
    std::uint64_t ioReadOps = 0;
    std::uint64_t ioWriteOps = 0;
    std::uint64_t ioReadBytes = 0;
    std::uint64_t ioWriteBytes = 0;
    std::uint32_t pid = 0;
    std::uint32_t ppid = 0;
    std::uint32_t sessionId = 0;
    std::int32_t basePriority = 0;
    std::uint32_t threads = 0;
    std::uint32_t handles = 0;
    std::uint32_t establishedTcpCount = 0;
    std::uint32_t treeDepth = 0;
    std::optional<bool> elevated;
    bool accessDenied = false;
};

// One system-wide process snapshot.
struct PsSnapshot {
    std::int64_t capturedAtUnixMs = 0;
    std::uint64_t sampleMs = 0;
    std::uint32_t logicalProcessors = 1;
    std::uint64_t systemMemoryBytes = 0;
    std::uint64_t availableMemoryBytes = 0;
    std::optional<double> systemCpuPercent;
    std::optional<double> systemCpuUserPercent;
    std::optional<double> systemCpuKernelPercent;
    // Monotonic system counters in nanoseconds; systemKernelNs includes systemIdleNs (Windows
    // GetSystemTimes convention).
    std::uint64_t systemIdleNs = 0;
    std::uint64_t systemKernelNs = 0;
    std::uint64_t systemUserNs = 0;
    std::vector<PsProcess> processes;
};

struct PsSnapshotRequest {
    bool fast = false;
    bool includeCwd = false;
};

// Outcome of one action on one target process.
struct PsActionResult {
    std::uint32_t pid = 0;
    std::uint32_t ppid = 0;
    std::string name;
    std::uint64_t createTime = 0;
    std::string status; // ok, would_act, already_exited, not_found,
                        // access_denied, pid_reused, timed_out, no_window, refused, error
    std::string detail;
};

// Outcome of waiting on one target process.
struct PsWaitResult {
    std::uint32_t pid = 0;
    std::uint64_t createTime = 0;
    std::string status; // exited, already_exited, timed_out, pid_reused, access_denied, error
    std::optional<std::uint32_t> exitCode;
    std::uint64_t elapsedMs = 0;
    std::string detail;
};

// OS boundary for `forge ps` so the pure CLI, filter, tree, delta, action safety, wait, and `top`
// rendering logic run under deterministic tests on every platform.
struct PsBackend {
    std::function<std::uint32_t()> selfPid;
    std::function<std::expected<PsSnapshot, std::string>(const PsSnapshotRequest&)> snapshot;
    std::function<void(std::uint64_t ms)> sleepMs;
    std::function<PsActionResult(const PsProcess& target, bool graceful, bool force, std::uint64_t timeoutMs,
                                 std::optional<std::uint64_t> expectedCreateTime)>
        kill;
    std::function<PsActionResult(const PsProcess& target, std::optional<std::uint64_t> expectedCreateTime)> suspend;
    std::function<PsActionResult(const PsProcess& target, std::optional<std::uint64_t> expectedCreateTime)> resume;
    std::function<PsActionResult(const PsProcess& target, std::string_view priorityClass,
                                 std::optional<std::uint64_t> expectedCreateTime)>
        setPriority;
    std::function<PsWaitResult(std::uint32_t pid, std::optional<std::uint64_t> timeoutMs,
                               std::optional<std::uint64_t> expectedCreateTime)>
        wait;
};

// Computes per-process cpuPercent and I/O byte rates, and system CPU percentages, on `after`
// relative to `before` over `elapsedWallNs`. Processes are matched by (pid, createTime) so a
// recycled PID gets null rates instead of a spurious delta.
void applyPsDelta(PsSnapshot& after, const PsSnapshot& before, std::uint64_t elapsedWallNs);

// Pure interactive state for `forge ps top`, exposed so tests can drive key actions directly.
struct PsTopState {
    std::string sortField = "cpu";
    std::string filter;
    std::string promptMode; // "", "kill", "suspend", "priority"
    std::string statusMessage;
    std::uint64_t intervalMs = 1000;
    std::size_t scrollOffset = 0;
    std::uint32_t selectedPid = 0;
    std::optional<std::uint16_t> portFilter;
    bool ascending = false;
    bool treeMode = false;
    bool filterEditing = false;
    bool paused = false;
    bool showDetail = false;
};

// Renders one `forge ps top` frame for `snapshot` and `state` into a width x height viewport. ansi:
// true emits VT escape sequences; false emits plain text for tests or non-color sinks.
std::string renderPsTopFrame(const PsSnapshot& snapshot, PsTopState& state, int width, int height, bool ansi);

// Applies one key event (e.g. "q", "j", "k", "Up", "Down", "PgUp", "PgDn", "Home", "End", "Enter",
// "Esc", "Backspace", "/", "c", "m", "i", "p", "n", "r", "t", "Space", "+", "-", "K", "S", "P", or
// typed characters) to `state`. Returns false when the user requests exit.
bool handlePsTopKey(PsTopState& state, const PsSnapshot& snapshot, std::string_view key, const PsBackend& backend,
                    int pageRows = 20, bool* triggerRefresh = nullptr);

// Runs `forge ps` using the supplied backend. args: the arguments after "ps".
int runPsWithBackend(std::span<const std::string_view> args, Sink out, Sink err, const PsBackend& backend);

// Implements `forge ps` using the native OS backend. args: the arguments after "ps".
int psCommand(std::span<const std::string_view> args, Sink out, Sink err);

// --- forge locks: cross-platform file and directory lock inspector + safe kill ---

struct RawLockHit {
    std::uint32_t pid = 0;
    std::uint64_t createTime = 0;
    std::string name;
    std::string reason;     // "handle", "image", "cwd", "mapped"
    std::string lockedPath; // '/' normalized
};

struct LocksProbeResult {
    std::string targetPath;
    bool isDirectory = false;
    std::vector<RawLockHit> hits;
};

struct LocksBackend {
    PsBackend ps;
    std::function<std::expected<LocksProbeResult, std::string>(std::string_view path, const PsSnapshot& snap)> probePath;
};

int runLocksWithBackend(std::span<const std::string_view> args, Sink out, Sink err, const LocksBackend& backend);
int locksCommand(std::span<const std::string_view> args, Sink out, Sink err);

// --- forge eval, forge shrink, and forge shake ---

int runEvalWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io);
int evalCommand(std::span<const std::string_view> args, Sink out, Sink err);
int shrinkCommand(std::span<const std::string_view> args, Sink out, Sink err);
int shakeCommand(std::span<const std::string_view> args, Sink out, Sink err);


// --- forge file: magic bytes, encoding, byte-order mark and line endings ---

// Implements `forge file`. args: arguments after "file". Exit 0: every path read; 2: bad arguments
// or a path that could not be read.
int fileCommand(std::span<const std::string_view> args, Sink out, Sink err);
int runFileTests();

// <toolkit>/fixtures/ with a trailing '/', found from the running tests binary's own path
// (tests.cpp). Defined in the test build only; declared unguarded because a header naming the test
// macro makes build.sh compile every source that includes it twice.
std::string fixturesDirectory();

// Checks a command's result cache (ResultCache) on the fixture in the working directory
// (tests.cpp; defined in the test build only, declared unguarded like fixturesDirectory). command:
// the command's function; args: its arguments; keyed: an option the key covers, with its value if
// it takes one, or none; slots: its slot folder; header: a file units include; includers: the units
// that include header, as progress names them; units: how many units the summary counts;
// check(ok, what): records one check.
void checkResultCache(int (*command)(std::span<const std::string_view>, Sink, Sink), std::vector<std::string_view> args,
                      std::vector<std::string_view> keyed, const std::filesystem::path& slots, const std::filesystem::path& header,
                      const std::set<std::string>& includers, std::size_t units, const std::function<void(bool, const char*)>& check);

// --- forge lines: line ranges, head, tail and counts ---

// Bytes searched for a NUL to call a file binary (grep, lines --count), forge grep's value since it
// was written; git sniffs the first 8000 bytes by the same rule.
inline constexpr std::size_t binarySniffBytes = 8192;

// Runs `forge lines` with injectable stdin (JsonIo, shared with json); used by tests and
// linesCommand. Exit 0: done; 1: a range reached past the end of its input; 2: bad arguments or
// unreadable input.
int runLinesWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io);
int linesCommand(std::span<const std::string_view> args, Sink out, Sink err);
int runLinesTests();

// --- graph algorithms ---

using i128 = __int128;

// Strongly connected components of the directed graph `adj` (adj[u] lists u's successors; cycles,
// self-loops and multi-edges allowed), by iterative Tarjan so a 100k-node chain cannot overflow the
// stack. O(V + E). Every node is in exactly one component, singletons included. Components come in
// Tarjan's completion order (a component before any component that reaches it); members ascend.
std::vector<std::vector<std::size_t>> stronglyConnectedComponents(const std::vector<std::vector<std::size_t>>& adj);

// Exact s-t maximum flow (Dinic) with 128-bit capacities and arcs of unlimited capacity. O(V^2 E)
// worst case. Build with addEdge, test hasUnlimitedPath (maxFlow's precondition is that there is
// none), run maxFlow, then read the minimum cut's source side with residualReachable.
struct Dinic {
    struct Arc {
        std::size_t to;
        std::size_t rev;
        i128 cap;
        bool unlimited;
    };

    std::size_t n;
    std::vector<std::vector<Arc>> adj;
    std::vector<int> level;
    std::vector<std::size_t> ptr;

    // nodes: node count; nodes are 0..nodes-1.
    explicit Dinic(std::size_t nodes);
    // Arc u->v of capacity cap (ignored when unlimited) plus its zero-capacity reverse arc.
    void addEdge(std::size_t u, std::size_t v, i128 cap, bool unlimited);
    // Whether t is reachable from s through unlimited arcs alone (then the flow is infinite).
    bool hasUnlimitedPath(std::size_t s, std::size_t t) const;
    bool bfs(std::size_t s, std::size_t t);
    i128 pushFlow(std::size_t s, std::size_t t);
    // Precondition: !hasUnlimitedPath(s, t). Returns the maximum flow; the residual graph is left
    // in place.
    i128 maxFlow(std::size_t s, std::size_t t);
    // Nodes reachable from s through arcs with residual capacity: the source side of a minimum cut
    // after maxFlow.
    std::vector<bool> residualReachable(std::size_t s) const;
};

// A topological order of the acyclic graph `succs` (succs[u] lists the nodes that must come after u;
// multi-edges allowed) by Kahn's algorithm: of the nodes whose predecessors are all placed, the one
// with the smallest rank (then the smallest index) comes next. rank: one key per node. O((V + E) log V).
// Throws std::invalid_argument when succs has a cycle or rank's size differs from the node count.
std::vector<std::size_t> topologicalOrder(const std::vector<std::vector<std::size_t>>& succs, std::span<const std::size_t> rank);

// immediateDominators' value for a node the root does not reach.
inline constexpr std::size_t dominatorUnreachable = std::numeric_limits<std::size_t>::max();

// The immediate dominator of every node of the flow graph `succs` (succs[u] lists u's successors;
// cycles, self-loops and multi-edges allowed) from `root`, by Cooper, Harvey and Kennedy, "A Simple,
// Fast Dominance Algorithm" (2001): iterate in reverse finishing order of an iterative depth-first
// search (so a 100k-node chain cannot overflow the stack), intersecting predecessors' dominators
// along the finishing order numbering. O(V + E) per pass; passes until nothing changes. result[root] is
// root, result[v] is dominatorUnreachable when the root does not reach v. A root outside the graph
// throws std::out_of_range.
std::vector<std::size_t> immediateDominators(const std::vector<std::vector<std::size_t>>& succs, std::size_t root);

// --- GPU adapters and counters (forge watch --gpu, forge hardware) ---

// One adapter DXGI listed; described is false when GetDesc1 failed, leaving the rest unset.
struct DxgiAdapter {
    std::uint32_t index;
    bool described;
    std::string name;
    bool software; // dxgiAdapterIsSoftware
    std::uint32_t vendorId;
    std::uint32_t deviceId;
    std::uint64_t dedicatedVideoMemoryBytes;
    std::uint64_t sharedSystemMemoryBytes;
    std::optional<std::uint64_t> localMemoryBudgetBytes;
    std::optional<std::uint64_t> localMemoryUsageBytes;
    std::optional<std::uint64_t> nonLocalMemoryBudgetBytes;
    std::optional<std::uint64_t> nonLocalMemoryUsageBytes;
    std::string luid; // luidText of the adapter's LUID
};

struct DxgiAdapters {
    std::vector<DxgiAdapter> rows;
    std::vector<std::pair<std::string, std::uint32_t>> luids;
    std::string status = "available";
};

// PCI vendor ID of NVIDIA, whose GPUs forge watch reads through nvidia-smi.
inline constexpr std::uint32_t pciVendorNvidia = 0x10DE;

// Whether a DXGI adapter is a software renderer: DXGI flags it (DXGI_ADAPTER_FLAG_SOFTWARE, 2), or
// it has the IDs of Microsoft's Basic Render Driver (vendor 0x1414, device 0x008C). Where no GPU
// driver is installed Windows lists that driver twice, once without the flag: a GitHub windows-2025
// runner listed it with flags 0, the adapter a D3D11 hardware device was created on, and with flags
// 2, the one its GPU performance counters name. flags: DXGI_ADAPTER_DESC1's Flags; vendorId,
// deviceId: the adapter's PCI IDs.
constexpr bool dxgiAdapterIsSoftware(std::uint32_t flags, std::uint32_t vendorId, std::uint32_t deviceId)
{
    return (flags & 2u) != 0 || (vendorId == 0x1414 && deviceId == 0x008C);
}

// The adapters forge watch reads through Windows' GPU performance counters: hardware (not
// dxgiAdapterIsSoftware), described, and not NVIDIA. dxgi: the adapters DXGI listed.
std::vector<const DxgiAdapter*> gpuCounterAdapters(const DxgiAdapters& dxgi);

// One instance of a GPU performance counter set, parsed from its name: "GPU Engine" instances are
// `pid_<PID>_luid_0x<hi>_0x<lo>_phys_<n>_eng_<n>_engtype_<type>`, "GPU Process Memory" ones end
// after `phys_<n>`, "GPU Adapter Memory" ones also lack the `pid_<PID>_` prefix. Hex parts are
// 32-bit.
struct GpuInstance {
    std::optional<std::uint64_t> pid;
    std::uint32_t luidHigh = 0;
    std::uint32_t luidLow = 0;
    std::uint32_t phys = 0;
    std::optional<std::uint32_t> engine;
    std::string engineType;
};

// Parses a counter instance name; the error names the part that does not parse.
std::expected<GpuInstance, std::string> parseGpuInstance(std::string_view name);

// One counter instance and its value (percent for utilization, bytes for memory).
struct GpuCounterRow {
    std::string instance;
    double value;
};

// Utilization of the adapter with the LUID (high, low): each engine's percentage summed over the
// processes using it, then the busiest engine, the figure Task Manager shows for a GPU. An adapter
// with no rows is idle: 0. A row whose instance name does not parse is an error.
std::expected<double, std::string> gpuBusiestEngine(std::span<const GpuCounterRow> engines, std::uint32_t luidHigh,
                                                    std::uint32_t luidLow);

// Each engine of the adapter with the LUID (high, low) as (phys, eng) -> percent summed over the
// processes using it, uncapped. A row whose instance name does not parse is an error.
using GpuEngineSums = std::map<std::pair<std::uint32_t, std::uint32_t>, double>;
std::expected<GpuEngineSums, std::string> gpuEngineSums(std::span<const GpuCounterRow> engines, std::uint32_t luidHigh,
                                                        std::uint32_t luidLow);

// Busy time of every engine over a run, summed from uncapped per-interval readings. The counters
// move an engine's running time between intervals (a packet is accounted when it completes) but
// conserve the total, so busy time over elapsed time is exact where a per-interval percentage is
// not.
struct GpuBusy {
    // (luid high, luid low, phys, eng) -> seconds the engine was busy.
    std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>, double> engineSeconds;
    double seconds = 0.0; // elapsed time of the intervals added; the caller adds each interval's length once
    std::uint64_t cappedSamples = 0; // intervals in which some engine read above 100%
};

// Adds one interval's readings of one adapter to busy. sums: its engines' percentages for the
// interval. intervalSeconds: the interval's length. Returns whether an engine read above 100%.
bool gpuAddInterval(GpuBusy& busy, std::uint32_t luidHigh, std::uint32_t luidLow, const GpuEngineSums& sums,
                    double intervalSeconds);

// The busiest engine's busy time over the elapsed time, in percent; empty before any interval.
std::optional<double> gpuMeanBusyPct(const GpuBusy& busy);

// When the next sample of a watch with period intervalMs is due, in ms since it started: the next
// multiple of the period after elapsedMs, so a late sample does not move later ones and a missed
// deadline is skipped, never made up with samples back to back.
std::uint64_t watchNextDeadlineMs(std::uint64_t elapsedMs, std::uint64_t intervalMs);

// Bytes of the adapter with the LUID (high, low), summed over its physical adapters; empty when no
// row names it (it is then unmeasured, not 0).
std::expected<std::optional<double>, std::string> gpuAdapterBytes(std::span<const GpuCounterRow> rows,
                                                                  std::uint32_t luidHigh, std::uint32_t luidLow);

// Bytes of the processes `pids`, summed over every adapter and physical adapter. 0 when none of
// them has a row: a process holding no GPU memory has no instance.
std::expected<double, std::string> gpuProcessBytes(std::span<const GpuCounterRow> rows,
                                                   std::span<const std::uint64_t> pids);

// One GPU as `nvidia-smi
// --query-gpu=index,utilization.gpu,memory.used,memory.total,temperature.gpu,name
// --format=csv,noheader,nounits` prints it: used and total in MiB. Lines that do not parse are
// skipped.
struct NvidiaSmiGpu {
    int index;
    double utilizationPct, memoryUsedMb, memoryTotalMb, temperatureC;
    std::string name;
};
std::vector<NvidiaSmiGpu> parseNvidiaSmi(std::string_view text);

#ifdef _WIN32
// The 16 hex digits of a LUID, high part first: the form DxgiAdapter::luid takes.
std::string luidText(std::uint32_t high, std::uint32_t low);

// Lists the DXGI adapters (dxgi.dll loaded at run time). status says why the list is short or
// empty.
DxgiAdapters readDxgi();
#endif
