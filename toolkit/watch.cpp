// forge watch: deterministic, zero-dependency HPC, training, and solver run monitor.
#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

std::string watchUsage()
{
    return "usage: forge watch [options] [-- <cmd...>]\n"
           "       forge watch --help | -h\n"
           "\n"
           "targets (at least one required):\n"
           "  --pid <pid>                 monitor an existing process\n"
           "  --log <path>                tail a training/solver log file\n"
           "                              (standalone or with --pid/--)\n"
           "  -- <cmd...>                 launch and monitor a child process\n"
           "\n"
           "options:\n"
           "  --tree                      aggregate CPU/memory across child processes\n"
           "                              (with --pid or --)\n"
           "  --once                      single-shot snapshot/parse and exit\n"
           "  --interval-ms <ms>          sampling period (default: 2000, min: 50)\n"
           "  --gpu                       nvidia-smi, plus Windows counters for other GPUs\n"
           "  --slurm <jobid>             probe Slurm job state via squeue if available\n"
           "  --metric <name>=<pattern>   extract custom numeric metric (repeatable)\n"
           "  --total-steps <N>           total expected steps for progress rate and ETA\n"
           "  --spike-factor <f>          alert if metric > f * rolling_median after 5\n"
           "                              samples (default: 5.0, 0=off)\n"
           "  --stall-timeout-ms <ms>     alert if log bytes and step stall for <ms>\n"
           "                              while alive (default: 0=off)\n"
           "  --mem-warn-mb <mb>          alert if RSS exceeds <mb> (default: 0=off)\n"
           "  --mem-leak-window <n>       sliding window size for RSS slope leak\n"
           "                              detection (default: 0=off)\n"
           "  --fail-pattern <pattern>    alert on matching log line (repeatable)\n"
           "  --detect-oom                enable built-in OOM/NCCL/segfault log patterns\n"
           "  --out <path>                append JSONL events to <path>\n"
           "  --json                      emit JSONL events (or single summary JSON\n"
           "                              with --once) to stdout\n"
           "  --strict                    exit 3 if any critical alert was raised\n"
           "  --on-alert <cmd>            run shell command when an alert fires\n"
           "                              (FORGE_ALERT_KIND, FORGE_ALERT_MSG)\n"
           "\n"
           "The final summary keeps each metric's peak and when it occurred (OS peak for\n"
           "memory, else sampled).\n"
           "\n"
           "Exit codes: 0 success, 1 runtime/IO error, 2 invalid arguments, 3 critical\n"
           "alert (--strict).\n";
}

std::string toLowerAscii(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool containsIgnoreCase(std::string_view haystack, std::string_view needle)
{
    if (needle.empty())
        return true;
    if (needle.size() > haystack.size())
        return false;
    std::string h = toLowerAscii(haystack);
    std::string n = toLowerAscii(needle);
    return h.find(n) != std::string::npos;
}

std::optional<std::uint64_t> parseUint64Arg(std::string_view text)
{
    return parseUnsignedInt64(text);
}

std::optional<double> parseFiniteDoubleArg(std::string_view text)
{
    if (text.empty())
        return std::nullopt;
    double value = 0.0;
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || !std::isfinite(value))
        return std::nullopt;
    return value;
}

bool hasRegexMeta(std::string_view pattern)
{
    for (char c : pattern) {
        switch (c) {
        case '^':
        case '$':
        case '.':
        case '*':
        case '+':
        case '?':
        case '(':
        case ')':
        case '[':
        case ']':
        case '{':
        case '}':
        case '|':
        case '\\':
            return true;
        default:
            break;
        }
    }
    return false;
}

struct CustomMetricRule {
    std::string name;
    std::string patternText;
    bool useRegex = false;
    std::optional<std::regex> compiled;
};

struct FailPatternRule {
    std::string patternText;
    bool useRegex = false;
    std::optional<std::regex> compiled;
};

struct WatchOptions {
    std::optional<std::string> logPath;
    std::optional<std::string> slurmJobId;
    std::optional<std::string> outPath;
    std::optional<std::string> onAlertCmd;
    std::vector<std::string> childCmd;
    std::vector<CustomMetricRule> customMetrics;
    std::vector<FailPatternRule> failPatterns;
    std::optional<std::uint64_t> pid;
    std::optional<std::uint64_t> totalSteps;
    std::uint64_t intervalMs = 2000;
    double spikeFactor = 5.0;
    std::uint64_t stallTimeoutMs = 0;
    double memWarnMb = 0.0;
    std::size_t memLeakWindow = 0;
    bool help = false;
    bool tree = false;
    bool once = false;
    bool gpu = false;
    bool detectOom = false;
    bool json = false;
    bool strict = false;
};

std::expected<WatchOptions, std::string> parseWatchArgs(std::span<const std::string_view> args)
{
    WatchOptions opts;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "--help" || arg == "-h") {
            opts.help = true;
            return opts;
        }
        if (arg == "--") {
            if (i + 1 >= args.size())
                return std::unexpected(std::string("missing command after '--'"));
            for (std::size_t j = i + 1; j < args.size(); ++j)
                opts.childCmd.emplace_back(args[j]);
            break;
        }
        auto needValue = [&](std::string_view flag) -> std::expected<std::string_view, std::string> {
            if (i + 1 >= args.size())
                return std::unexpected(std::string("missing value for ") + std::string(flag));
            return args[++i];
        };
        if (arg == "--pid") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            auto parsed = parseUint64Arg(*v);
            if (!parsed || *parsed == 0)
                return std::unexpected(std::string("invalid --pid value: ") + std::string(*v));
            opts.pid = *parsed;
        } else if (arg == "--log") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            if (v->empty())
                return std::unexpected(std::string("--log path cannot be empty"));
            opts.logPath = std::string(*v);
        } else if (arg == "--tree") {
            opts.tree = true;
        } else if (arg == "--once") {
            opts.once = true;
        } else if (arg == "--interval-ms") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            auto parsed = parseUint64Arg(*v);
            if (!parsed || *parsed < 50)
                return std::unexpected(std::string("invalid --interval-ms (must be integer >= 50): ") + std::string(*v));
            opts.intervalMs = *parsed;
        } else if (arg == "--gpu") {
            opts.gpu = true;
        } else if (arg == "--slurm") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            if (v->empty())
                return std::unexpected(std::string("--slurm jobid cannot be empty"));
            opts.slurmJobId = std::string(*v);
        } else if (arg == "--metric") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            std::size_t eq = v->find('=');
            if (eq == std::string_view::npos || eq == 0 || eq + 1 >= v->size())
                return std::unexpected(std::string("invalid --metric (expected <name>=<pattern>): ") + std::string(*v));
            CustomMetricRule rule;
            rule.name = std::string(v->substr(0, eq));
            rule.patternText = std::string(v->substr(eq + 1));
            if (hasRegexMeta(rule.patternText)) {
                try {
                    rule.compiled.emplace(rule.patternText, std::regex::ECMAScript);
                    rule.useRegex = true;
                } catch (const std::regex_error& e) {
                    return std::unexpected(std::string("invalid --metric regex: ") + e.what());
                }
            }
            opts.customMetrics.push_back(std::move(rule));
        } else if (arg == "--total-steps") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            auto parsed = parseUint64Arg(*v);
            if (!parsed || *parsed == 0)
                return std::unexpected(std::string("invalid --total-steps value: ") + std::string(*v));
            opts.totalSteps = *parsed;
        } else if (arg == "--spike-factor") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            auto parsed = parseFiniteDoubleArg(*v);
            if (!parsed || *parsed < 0.0)
                return std::unexpected(std::string("invalid --spike-factor value: ") + std::string(*v));
            opts.spikeFactor = *parsed;
        } else if (arg == "--stall-timeout-ms") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            auto parsed = parseUint64Arg(*v);
            if (!parsed)
                return std::unexpected(std::string("invalid --stall-timeout-ms (must be integer >= 0): ") + std::string(*v));
            opts.stallTimeoutMs = *parsed;
        } else if (arg == "--mem-warn-mb") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            auto parsed = parseFiniteDoubleArg(*v);
            if (!parsed || *parsed < 0.0)
                return std::unexpected(std::string("invalid --mem-warn-mb value: ") + std::string(*v));
            opts.memWarnMb = *parsed;
        } else if (arg == "--mem-leak-window") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            auto parsed = parseUint64Arg(*v);
            if (!parsed)
                return std::unexpected(std::string("invalid --mem-leak-window value: ") + std::string(*v));
            opts.memLeakWindow = static_cast<std::size_t>(*parsed);
        } else if (arg == "--fail-pattern") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            if (v->empty())
                return std::unexpected(std::string("--fail-pattern cannot be empty"));
            FailPatternRule rule;
            rule.patternText = std::string(*v);
            if (hasRegexMeta(rule.patternText)) {
                try {
                    rule.compiled.emplace(rule.patternText, std::regex::ECMAScript);
                    rule.useRegex = true;
                } catch (const std::regex_error& e) {
                    return std::unexpected(std::string("invalid --fail-pattern regex: ") + e.what());
                }
            }
            opts.failPatterns.push_back(std::move(rule));
        } else if (arg == "--detect-oom") {
            opts.detectOom = true;
        } else if (arg == "--out") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            if (v->empty())
                return std::unexpected(std::string("--out path cannot be empty"));
            opts.outPath = std::string(*v);
        } else if (arg == "--json") {
            opts.json = true;
        } else if (arg == "--strict") {
            opts.strict = true;
        } else if (arg == "--on-alert") {
            auto v = needValue(arg);
            if (!v)
                return std::unexpected(v.error());
            if (v->empty())
                return std::unexpected(std::string("--on-alert command cannot be empty"));
            opts.onAlertCmd = std::string(*v);
        } else if (auto retired = retiredOption("watch", arg)) {
            return std::unexpected(*retired);
        } else {
            return std::unexpected(std::string("unknown option: ") + std::string(arg));
        }
    }

    if (opts.pid && !opts.childCmd.empty())
        return std::unexpected(std::string("cannot combine --pid with '-- <cmd...>'"));
    if (!opts.pid && !opts.logPath && opts.childCmd.empty())
        return std::unexpected(std::string("specify at least one target: --pid, --log, or '-- <cmd...>'"));
    return opts;
}

// --- Process Telemetry ---

struct ProcessTelemetry {
    bool queried = false;
    bool alive = false;
    std::uint64_t pid = 0;
    std::size_t processCount = 0;
    double cpuSeconds = 0.0;
    double rssMb = 0.0;
    double privateMb = 0.0;
    // The OS's own peak for the single watched process, which also catches spikes between samples.
    // 0 when the OS gives none (a `--tree` sum, or `private` on Linux).
    double osPeakRssMb = 0.0;
    double osPeakPrivateMb = 0.0;
    std::vector<std::uint64_t> pids; // the live processes counted, for the GPU memory counters (Windows only)
};

#ifdef _WIN32
double fileTimeToSeconds(const FILETIME& ft)
{
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return static_cast<double>(u.QuadPart) * 1e-7;
}

std::vector<std::uint64_t> collectProcessTreeWin32(std::uint64_t rootPid)
{
    std::vector<std::uint64_t> result;
    result.push_back(rootPid);
    Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap)
        return result;

    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> children;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap.value, &pe)) {
        do {
            if (pe.th32ParentProcessID != 0 && pe.th32ParentProcessID != pe.th32ProcessID)
                children[pe.th32ParentProcessID].push_back(pe.th32ProcessID);
        } while (Process32NextW(snap.value, &pe));
    }

    std::unordered_set<std::uint64_t> seen;
    seen.insert(rootPid);
    for (std::size_t idx = 0; idx < result.size(); ++idx) {
        auto it = children.find(result[idx]);
        if (it == children.end())
            continue;
        for (std::uint64_t child : it->second) {
            if (seen.insert(child).second)
                result.push_back(child);
        }
    }
    return result;
}

bool querySingleProcessWin32(std::uint64_t pid, bool& alive, double& cpuSec, double& rssMb, double& privateMb,
                              double& peakRssMb, double& peakPrivateMb)
{
    Handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, static_cast<DWORD>(pid)));
    if (!proc) {
        alive = false;
        return false;
    }
    alive = WaitForSingleObject(proc.value, 0) == WAIT_TIMEOUT;

    FILETIME creation{}, exitTime{}, kernel{}, user{};
    if (GetProcessTimes(proc.value, &creation, &exitTime, &kernel, &user))
        cpuSec = fileTimeToSeconds(kernel) + fileTimeToSeconds(user);

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(proc.value, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        constexpr double mib = 1024.0 * 1024.0;
        rssMb = static_cast<double>(pmc.WorkingSetSize) / mib;
        privateMb = static_cast<double>(pmc.PrivateUsage) / mib;
        peakRssMb = static_cast<double>(pmc.PeakWorkingSetSize) / mib;
        peakPrivateMb = static_cast<double>(pmc.PeakPagefileUsage) / mib;
    }
    return true;
}
#else
struct LinuxProcStat {
    std::uint64_t pid = 0;
    std::uint64_t ppid = 0;
    char state = '?';
    double cpuSec = 0.0;
};

std::optional<LinuxProcStat> readLinuxProcStat(std::uint64_t pid)
{
    std::string path = "/proc/" + std::to_string(pid) + "/stat";
    auto content = readFile(path);
    if (!content)
        return std::nullopt;
    std::size_t rparen = content->rfind(')');
    if (rparen == std::string::npos || rparen + 2 >= content->size())
        return std::nullopt;
    std::string_view rest(*content);
    rest = rest.substr(rparen + 2);

    std::vector<std::string_view> fields;
    std::size_t pos = 0;
    while (pos < rest.size()) {
        while (pos < rest.size() && (rest[pos] == ' ' || rest[pos] == '\n'))
            ++pos;
        if (pos >= rest.size())
            break;
        std::size_t end = rest.find_first_of(" \n", pos);
        if (end == std::string_view::npos)
            end = rest.size();
        fields.push_back(rest.substr(pos, end - pos));
        pos = end;
    }
    // fields[0] is state (field 3), [1] is ppid (field 4), [11] is utime (field 14), [12] is stime
    // (field 15).
    if (fields.size() <= 12)
        return std::nullopt;
    LinuxProcStat st;
    st.pid = pid;
    st.state = fields[0].empty() ? '?' : fields[0][0];
    if (auto ppid = parseUint64Arg(fields[1]))
        st.ppid = *ppid;
    auto utime = parseUint64Arg(fields[11]).value_or(0);
    auto stime = parseUint64Arg(fields[12]).value_or(0);
    long ticksPerSec = sysconf(_SC_CLK_TCK);
    if (ticksPerSec <= 0)
        ticksPerSec = 100;
    st.cpuSec = static_cast<double>(utime + stime) / static_cast<double>(ticksPerSec);
    return st;
}

void readLinuxProcMem(std::uint64_t pid, double& rssMb, double& privateMb, double& peakRssMb)
{
    std::string path = "/proc/" + std::to_string(pid) + "/status";
    auto content = readFile(path);
    if (!content)
        return;
    std::uint64_t rssKb = 0;
    std::uint64_t hwmKb = 0;
    std::uint64_t anonKb = 0;
    std::uint64_t dataKb = 0;
    bool hasAnon = false;
    for (std::string_view line : splitLines(*content)) {
        auto parseKb = [&](std::string_view prefix, std::uint64_t& outKb) -> bool {
            if (!line.starts_with(prefix))
                return false;
            std::string_view v = trim(line.substr(prefix.size()));
            std::size_t sp = v.find(' ');
            if (sp != std::string_view::npos)
                v = v.substr(0, sp);
            if (auto parsed = parseUint64Arg(v)) {
                outKb = *parsed;
                return true;
            }
            return false;
        };
        parseKb("VmRSS:", rssKb);
        parseKb("VmHWM:", hwmKb);
        if (parseKb("RssAnon:", anonKb))
            hasAnon = true;
        parseKb("VmData:", dataKb);
    }
    rssMb = static_cast<double>(rssKb) / 1024.0;
    peakRssMb = static_cast<double>(hwmKb) / 1024.0;
    privateMb = static_cast<double>(hasAnon ? anonKb : dataKb) / 1024.0;
}

std::vector<std::uint64_t> collectProcessTreeLinux(std::uint64_t rootPid)
{
    std::vector<std::uint64_t> result;
    result.push_back(rootPid);
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> children;
    DIR* dir = opendir("/proc");
    if (!dir)
        return result;
    while (dirent* ent = readdir(dir)) {
        auto pid = parseUint64Arg(ent->d_name);
        if (!pid || *pid == 0)
            continue;
        if (auto st = readLinuxProcStat(*pid)) {
            if (st->ppid != 0 && st->ppid != *pid)
                children[st->ppid].push_back(*pid);
        }
    }
    closedir(dir);

    std::unordered_set<std::uint64_t> seen;
    seen.insert(rootPid);
    for (std::size_t idx = 0; idx < result.size(); ++idx) {
        auto it = children.find(result[idx]);
        if (it == children.end())
            continue;
        for (std::uint64_t child : it->second) {
            if (seen.insert(child).second)
                result.push_back(child);
        }
    }
    return result;
}
#endif

ProcessTelemetry queryProcessTelemetry(std::uint64_t rootPid, bool tree)
{
    ProcessTelemetry out;
    out.queried = true;
    out.pid = rootPid;
#ifdef _WIN32
    bool rootAlive = false;
    double rootCpu = 0.0, rootRss = 0.0, rootPriv = 0.0, rootPeakRss = 0.0, rootPeakPriv = 0.0;
    querySingleProcessWin32(rootPid, rootAlive, rootCpu, rootRss, rootPriv, rootPeakRss, rootPeakPriv);
    out.alive = rootAlive;
    if (!rootAlive)
        return out;
    if (!tree) {
        out.pids.push_back(rootPid);
        out.processCount = 1;
        out.cpuSeconds = rootCpu;
        out.rssMb = rootRss;
        out.privateMb = rootPriv;
        out.osPeakRssMb = rootPeakRss;
        out.osPeakPrivateMb = rootPeakPriv;
        return out;
    }
    auto pids = collectProcessTreeWin32(rootPid);
    for (std::uint64_t p : pids) {
        bool a = false;
        double c = 0.0, r = 0.0, pr = 0.0, peakR = 0.0, peakPr = 0.0;
        if (querySingleProcessWin32(p, a, c, r, pr, peakR, peakPr) && a) {
            out.pids.push_back(p);
            ++out.processCount;
            out.cpuSeconds += c;
            out.rssMb += r;
            out.privateMb += pr;
        }
    }
#else
    auto rootStat = readLinuxProcStat(rootPid);
    if (!rootStat || rootStat->state == 'Z') {
        out.alive = false;
        return out;
    }
    out.alive = true;
    if (!tree) {
        out.processCount = 1;
        out.cpuSeconds = rootStat->cpuSec;
        readLinuxProcMem(rootPid, out.rssMb, out.privateMb, out.osPeakRssMb);
        return out;
    }
    auto pids = collectProcessTreeLinux(rootPid);
    for (std::uint64_t p : pids) {
        if (auto st = readLinuxProcStat(p)) {
            if (st->state != 'Z') {
                ++out.processCount;
                out.cpuSeconds += st->cpuSec;
                double r = 0.0, pr = 0.0, peakR = 0.0;
                readLinuxProcMem(p, r, pr, peakR);
                out.rssMb += r;
                out.privateMb += pr;
            }
        }
    }
#endif
    return out;
}

// --- Optional GPU & Slurm Probes ---

struct GpuStat {
    int index = 0; // nvidia-smi's index, or DXGI's adapter index
    std::string name;
    std::string source; // "nvidia-smi" or "pdh"
    // Absent when the source cannot measure it: never 0 for unknown.
    std::optional<double> utilizationPct;
    std::optional<double> memoryUsedMb;
    double memoryTotalMb = 0.0;
    std::optional<double> sharedUsedMb;
    std::optional<double> sharedTotalMb;
    std::optional<double> temperatureC;
};

struct GpuSnapshot {
    bool probed = false;
    bool available = false;
    std::string reason; // why no GPU was found; empty when one was
    std::vector<GpuStat> gpus;
    // GPU memory of the watched processes over every adapter; absent without a watched process or
    // counters.
    std::optional<double> processDedicatedMb;
    std::optional<double> processSharedMb;
    std::string processMemoryReason; // why processDedicatedMb is absent although a process is watched
    // Over the run so far, from the counters: the busiest engine's mean (see GpuBusy) and the
    // samples in which an engine was capped; absent without counters or before a second collection.
    std::optional<double> utilizationMeanPct;
    std::uint64_t cappedSamples = 0;
};

// Appends the GPUs nvidia-smi lists to snap; returns why there are none, or empty.
std::string probeNvidiaSmi(GpuSnapshot& snap)
{
    std::vector<std::string> args = {
        "--query-gpu=index,utilization.gpu,memory.used,memory.total,temperature.gpu,name",
        "--format=csv,noheader,nounits"
    };
    auto res = runProcess("nvidia-smi", args, "");
    if (!res)
        return "nvidia-smi not found";
    if (res->exitCode != 0)
        return "nvidia-smi exited " + std::to_string(res->exitCode);
    for (const NvidiaSmiGpu& g : parseNvidiaSmi(res->out))
        snap.gpus.push_back(GpuStat{ g.index, g.name, "nvidia-smi", g.utilizationPct, g.memoryUsedMb,
                                     g.memoryTotalMb, std::nullopt, std::nullopt, g.temperatureC });
    return snap.gpus.empty() ? "nvidia-smi listed no GPU" : std::string();
}

#ifdef _WIN32
constexpr double bytesPerMb = 1024.0 * 1024.0;

// Windows' GPU performance counters through pdh.dll, loaded at run time so forge loads it only for
// `--gpu`. One query stays open for the whole watch: utilization is a rate between two collections.
class GpuCounters
{
public:
    enum Counter { engineUtilization,
                   adapterDedicated,
                   adapterShared,
                   processDedicated,
                   processShared,
                   counterCount };

    GpuCounters() = default;
    GpuCounters(const GpuCounters&) = delete;
    GpuCounters& operator=(const GpuCounters&) = delete;
    ~GpuCounters()
    {
        if (query_)
            closeQuery_(query_);
        if (library_)
            FreeLibrary(library_);
    }

    // Opens the query; returns the error, or empty.
    std::string open()
    {
        library_ = LoadLibraryW(L"pdh.dll");
        if (!library_)
            return "pdh.dll unavailable";
        auto load = [&](const char* name) { return GetProcAddress(library_, name); };
        auto openQuery = reinterpret_cast<PDH_STATUS(WINAPI*)(LPCWSTR, DWORD_PTR, PDH_HQUERY*)>(load("PdhOpenQueryW"));
        addCounter_ = reinterpret_cast<PDH_STATUS(WINAPI*)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*)>(
            load("PdhAddEnglishCounterW"));
        collect_ = reinterpret_cast<PDH_STATUS(WINAPI*)(PDH_HQUERY)>(load("PdhCollectQueryData"));
        getArray_ = reinterpret_cast<PDH_STATUS(WINAPI*)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD,
                                                         PPDH_FMT_COUNTERVALUE_ITEM_W)>(
            load("PdhGetFormattedCounterArrayW"));
        closeQuery_ = reinterpret_cast<PDH_STATUS(WINAPI*)(PDH_HQUERY)>(load("PdhCloseQuery"));
        if (!openQuery || !addCounter_ || !collect_ || !getArray_ || !closeQuery_)
            return "pdh.dll lacks a function";
        if (PDH_STATUS status = openQuery(nullptr, 0, &query_); status != ERROR_SUCCESS) {
            query_ = nullptr;
            return "PdhOpenQuery failed: " + statusText(status);
        }
        static constexpr const wchar_t* paths[counterCount] = {
            L"\\GPU Engine(*)\\Utilization Percentage",
            L"\\GPU Adapter Memory(*)\\Dedicated Usage",
            L"\\GPU Adapter Memory(*)\\Shared Usage",
            L"\\GPU Process Memory(*)\\Dedicated Usage",
            L"\\GPU Process Memory(*)\\Shared Usage",
        };
        for (int i = 0; i < counterCount; ++i)
            if (PDH_STATUS status = addCounter_(query_, paths[i], 0, &counters_[i]); status != ERROR_SUCCESS)
                return "GPU performance counters unavailable: " + utf16ToUtf8(paths[i]) + " " + statusText(status);
        return {};
    }

    // Takes one reading of every counter; returns the error, or empty.
    std::string collect()
    {
        if (PDH_STATUS status = collect_(query_); status != ERROR_SUCCESS)
            return "PdhCollectQueryData failed: " + statusText(status);
        ++collections_;
        return {};
    }

    // Rate counters (utilization) need two collections.
    bool hasRates() const { return collections_ >= 2; }

    // The instances of one counter as of the last collection; no instance (nothing uses the GPU) is
    // an empty list.
    std::expected<std::vector<GpuCounterRow>, std::string> rows(Counter which)
    {
        std::vector<char> buffer;
        for (int attempt = 0; attempt < 4; ++attempt) {
            DWORD size = static_cast<DWORD>(buffer.size()), count = 0;
            auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
            PDH_STATUS status = getArray_(counters_[which], PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count,
                                          buffer.empty() ? nullptr : items);
            if (status == static_cast<PDH_STATUS>(PDH_MORE_DATA)) {
                buffer.resize(size);
                continue;
            }
            if (status == static_cast<PDH_STATUS>(PDH_CSTATUS_NO_INSTANCE) || status == static_cast<PDH_STATUS>(PDH_NO_DATA))
                return std::vector<GpuCounterRow>{};
            if (status != ERROR_SUCCESS)
                return std::unexpected("PdhGetFormattedCounterArray failed: " + statusText(status));
            std::vector<GpuCounterRow> result;
            for (DWORD i = 0; i < count; ++i)
                if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
                    result.push_back(GpuCounterRow{ utf16ToUtf8(items[i].szName), items[i].FmtValue.doubleValue });
            return result;
        }
        return std::unexpected("PdhGetFormattedCounterArray: the instance list kept growing");
    }

private:
    static std::string statusText(PDH_STATUS status)
    {
        char text[16];
        std::snprintf(text, sizeof text, "0x%08lx", static_cast<unsigned long>(status));
        return text;
    }

    HMODULE library_ = nullptr;
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER counters_[counterCount] = {};
    PDH_STATUS(WINAPI* addCounter_)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*) = nullptr;
    PDH_STATUS(WINAPI* collect_)(PDH_HQUERY) = nullptr;
    PDH_STATUS(WINAPI* getArray_)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W) = nullptr;
    PDH_STATUS(WINAPI* closeQuery_)(PDH_HQUERY) = nullptr;
    int collections_ = 0;
};

// What `--gpu` keeps between samples: the DXGI list, read once, and the open counter query.
struct GpuProbeState {
    bool started = false;
    DxgiAdapters dxgi;
    bool opened = false;
    std::string openError; // why the counters did not open; empty when they did
    GpuCounters counters;
    GpuBusy busy; // uncapped engine readings over the run
    std::chrono::steady_clock::time_point lastCollect;
};

// Fills snap from the counters: the non-NVIDIA hardware adapters and the memory of the watched
// processes. Returns why there is no adapter, or empty. pids: the watched processes.
std::string probeWddm(GpuProbeState& state, std::span<const std::uint64_t> pids, GpuSnapshot& snap)
{
    if (!state.started) {
        state.started = true;
        state.dxgi = readDxgi();
    }
    std::vector<const DxgiAdapter*> adapters = gpuCounterAdapters(state.dxgi);
    std::string noAdapter;
    if (adapters.empty()) {
        bool hardware = std::any_of(state.dxgi.rows.begin(), state.dxgi.rows.end(),
                                    [](const DxgiAdapter& a) { return a.described && !a.software; });
        noAdapter = state.dxgi.status != "available" ? state.dxgi.status
                    : hardware                       ? "no non-NVIDIA hardware WDDM adapter"
                                                     : "no hardware WDDM adapter";
        if (pids.empty())
            return noAdapter;
    }
    // The first sample opens the query; a rate needs a second collection, so its utilization is
    // absent.
    auto fail = [&](const std::string& error) {
        snap.processMemoryReason = error;
        return adapters.empty() ? noAdapter : error;
    };
    if (!state.opened) {
        state.opened = true;
        state.openError = state.counters.open();
    }
    if (!state.openError.empty())
        return fail(state.openError);
    if (std::string error = state.counters.collect(); !error.empty())
        return fail(error);

    // The interval each rate covers is between two collections: forge's own clock at each.
    const auto collectedAt = std::chrono::steady_clock::now();
    const double intervalSeconds = std::chrono::duration<double>(collectedAt - state.lastCollect).count();
    state.lastCollect = collectedAt;
    auto rowsOf = [&](GpuCounters::Counter which) { return state.counters.rows(which); };
    auto engines = state.counters.hasRates() ? rowsOf(GpuCounters::engineUtilization)
                                             : std::expected<std::vector<GpuCounterRow>, std::string>(std::vector<GpuCounterRow>{});
    auto adapterDedicated = rowsOf(GpuCounters::adapterDedicated);
    auto adapterShared = rowsOf(GpuCounters::adapterShared);
    auto processDedicated = rowsOf(GpuCounters::processDedicated);
    auto processShared = rowsOf(GpuCounters::processShared);
    for (const auto* rows : { &engines, &adapterDedicated, &adapterShared, &processDedicated, &processShared })
        if (!*rows)
            return fail(rows->error());

    if (!pids.empty()) {
        auto dedicated = gpuProcessBytes(*processDedicated, pids);
        auto shared = gpuProcessBytes(*processShared, pids);
        if (!dedicated || !shared)
            snap.processMemoryReason = dedicated ? shared.error() : dedicated.error();
        else {
            snap.processDedicatedMb = *dedicated / bytesPerMb;
            snap.processSharedMb = *shared / bytesPerMb;
        }
    }
    bool anyCapped = false;
    for (const DxgiAdapter* adapter : adapters) {
        std::uint32_t high = 0, low = 0;
        std::from_chars(adapter->luid.data(), adapter->luid.data() + 8, high, 16);
        std::from_chars(adapter->luid.data() + 8, adapter->luid.data() + 16, low, 16);
        GpuStat stat;
        stat.index = static_cast<int>(adapter->index);
        stat.name = adapter->name;
        stat.source = "pdh";
        stat.memoryTotalMb = static_cast<double>(adapter->dedicatedVideoMemoryBytes) / bytesPerMb;
        stat.sharedTotalMb = static_cast<double>(adapter->sharedSystemMemoryBytes) / bytesPerMb;
        auto dedicated = gpuAdapterBytes(*adapterDedicated, high, low);
        auto shared = gpuAdapterBytes(*adapterShared, high, low);
        auto busiest = gpuBusiestEngine(*engines, high, low);
        if (!dedicated || !shared || !busiest)
            return fail(!dedicated ? dedicated.error() : !shared ? shared.error()
                                                                 : busiest.error());
        if (*dedicated)
            stat.memoryUsedMb = **dedicated / bytesPerMb;
        if (*shared)
            stat.sharedUsedMb = **shared / bytesPerMb;
        if (state.counters.hasRates()) {
            stat.utilizationPct = *busiest;
            // The sums were checked by gpuBusiestEngine, so this parse cannot fail.
            anyCapped = gpuAddInterval(state.busy, high, low, *gpuEngineSums(*engines, high, low), intervalSeconds) || anyCapped;
        }
        snap.gpus.push_back(std::move(stat));
    }
    if (state.counters.hasRates() && !adapters.empty()) {
        state.busy.seconds += intervalSeconds;
        state.busy.cappedSamples += anyCapped ? 1 : 0;
        snap.utilizationMeanPct = gpuMeanBusyPct(state.busy);
        snap.cappedSamples = state.busy.cappedSamples;
    }
    return noAdapter;
}
#endif

// One sample of every GPU source. pids: the watched processes (Windows only).
GpuSnapshot probeGpus(
#ifdef _WIN32
    GpuProbeState& state, std::span<const std::uint64_t> pids
#endif
)
{
    GpuSnapshot snap;
    snap.probed = true;
    std::string reason = probeNvidiaSmi(snap);
#ifdef _WIN32
    reason += "; " + probeWddm(state, pids, snap);
#endif
    snap.available = !snap.gpus.empty();
    if (!snap.available)
        snap.reason = reason;
    return snap;
}

struct SlurmSnapshot {
    bool probed = false;
    bool available = false;
    std::string jobId;
    std::string state;
    std::string nodes;
    std::string elapsed;
};

SlurmSnapshot probeSlurmJob(std::string_view jobId)
{
    SlurmSnapshot snap;
    snap.probed = true;
    snap.jobId = std::string(jobId);
    std::vector<std::string> args = { "-j", snap.jobId, "-h", "-o", "%T|%N|%M" };
    auto res = runProcess("squeue", args, "");
    if (!res || res->exitCode != 0)
        return snap;
    std::string_view firstLine = trim(res->out);
    if (auto nl = firstLine.find('\n'); nl != std::string_view::npos)
        firstLine = trim(firstLine.substr(0, nl));
    if (firstLine.empty())
        return snap;
    std::size_t p1 = firstLine.find('|');
    std::size_t p2 = p1 == std::string_view::npos ? std::string_view::npos : firstLine.find('|', p1 + 1);
    if (p1 == std::string_view::npos || p2 == std::string_view::npos)
        return snap;
    snap.available = true;
    snap.state = std::string(trim(firstLine.substr(0, p1)));
    snap.nodes = std::string(trim(firstLine.substr(p1 + 1, p2 - p1 - 1)));
    snap.elapsed = std::string(trim(firstLine.substr(p2 + 1)));
    return snap;
}

// --- Metric Parsing & Numerical Health ---

struct ParsedMetric {
    std::string name;
    double value = 0.0; // may be NaN or +/-Inf
};

// Parses a number starting at s[0..], advancing consumed on success.
// Supports finite floats (with scientific notation) and nan/inf/-inf/+inf/infinity.
std::optional<double> parseMetricNumber(std::string_view s, std::size_t& consumed)
{
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
        ++i;
    if (i >= s.size())
        return std::nullopt;

    std::string_view rem = s.substr(i);
    auto isWordBoundary = [](std::string_view tail, std::size_t len) {
        if (len >= tail.size())
            return true;
        char next = tail[len];
        return !(std::isalnum(static_cast<unsigned char>(next)) || next == '_');
    };

    std::string lowerPrefix = toLowerAscii(rem.substr(0, std::min<std::size_t>(9, rem.size())));
    if (lowerPrefix.starts_with("nan") && isWordBoundary(rem, 3)) {
        consumed = i + 3;
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (lowerPrefix.starts_with("-nan") && isWordBoundary(rem, 4)) {
        consumed = i + 4;
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (lowerPrefix.starts_with("infinity") && isWordBoundary(rem, 8)) {
        consumed = i + 8;
        return std::numeric_limits<double>::infinity();
    }
    if (lowerPrefix.starts_with("+infinity") && isWordBoundary(rem, 9)) {
        consumed = i + 9;
        return std::numeric_limits<double>::infinity();
    }
    if (lowerPrefix.starts_with("-infinity") && isWordBoundary(rem, 9)) {
        consumed = i + 9;
        return -std::numeric_limits<double>::infinity();
    }
    if (lowerPrefix.starts_with("inf") && isWordBoundary(rem, 3)) {
        consumed = i + 3;
        return std::numeric_limits<double>::infinity();
    }
    if (lowerPrefix.starts_with("+inf") && isWordBoundary(rem, 4)) {
        consumed = i + 4;
        return std::numeric_limits<double>::infinity();
    }
    if (lowerPrefix.starts_with("-inf") && isWordBoundary(rem, 4)) {
        consumed = i + 4;
        return -std::numeric_limits<double>::infinity();
    }

    double val = 0.0;
    const char* begin = rem.data();
    const char* end = rem.data() + rem.size();
    auto [ptr, ec] = std::from_chars(begin, end, val);
    if (ec == std::errc::result_out_of_range) {
        // Overflow to +/-inf
        consumed = i + static_cast<std::size_t>(ptr - begin);
        return (!rem.empty() && rem[0] == '-') ? -std::numeric_limits<double>::infinity()
                                               : std::numeric_limits<double>::infinity();
    }
    if (ec != std::errc{})
        return std::nullopt;
    std::size_t len = static_cast<std::size_t>(ptr - begin);
    if (!isWordBoundary(rem, len))
        return std::nullopt;
    consumed = i + len;
    return val;
}

std::string canonicalBuiltinKey(std::string_view lowerKey)
{
    if (lowerKey == "step" || lowerKey == "steps")
        return "step";
    if (lowerKey == "iter" || lowerKey == "iteration")
        return "iter";
    if (lowerKey == "epoch")
        return "epoch";
    if (lowerKey == "loss" || lowerKey == "train_loss")
        return std::string(lowerKey);
    if (lowerKey == "val_loss" || lowerKey == "eval_loss")
        return std::string(lowerKey);
    if (lowerKey == "lr" || lowerKey == "learning_rate")
        return std::string(lowerKey);
    if (lowerKey == "grad_norm" || lowerKey == "gnorm")
        return std::string(lowerKey);
    if (lowerKey == "tok/s" || lowerKey == "tokens/s" || lowerKey == "tps")
        return std::string(lowerKey);
    if (lowerKey == "samples/s" || lowerKey == "throughput" || lowerKey == "residual" || lowerKey == "res" ||
        lowerKey == "elapsed")
        return std::string(lowerKey);
    return {};
}

bool isKeyChar(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '/';
}

// Parses optional leading ISO-8601 timestamp (YYYY-MM-DD[T ]HH:MM:SS[.fff]) or HH:MM:SS into
// seconds.
std::optional<double> parseLeadingLogTimestampSeconds(std::string_view line)
{
    std::size_t i = 0;
    while (i < line.size() && (line[i] == '[' || line[i] == ' '))
        ++i;
    std::string_view s = line.substr(i);
    auto parse2 = [](std::string_view sv, int& out) -> bool {
        if (sv.size() < 2)
            return false;
        auto [p, ec] = std::from_chars(sv.data(), sv.data() + 2, out);
        return ec == std::errc{} && p == sv.data() + 2;
    };
    auto parse4 = [](std::string_view sv, int& out) -> bool {
        if (sv.size() < 4)
            return false;
        auto [p, ec] = std::from_chars(sv.data(), sv.data() + 4, out);
        return ec == std::errc{} && p == sv.data() + 4;
    };

    // Check YYYY-MM-DD[T ]HH:MM:SS
    if (s.size() >= 19 && s[4] == '-' && s[7] == '-' && (s[10] == 'T' || s[10] == ' ') && s[13] == ':' &&
        s[16] == ':') {
        int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
        if (parse4(s.substr(0, 4), yr) && parse2(s.substr(5, 2), mo) && parse2(s.substr(8, 2), dy) &&
            parse2(s.substr(11, 2), hr) && parse2(s.substr(14, 2), mn) && parse2(s.substr(17, 2), sc)) {
            std::tm tm{};
            tm.tm_year = yr - 1900;
            tm.tm_mon = mo - 1;
            tm.tm_mday = dy;
            tm.tm_hour = hr;
            tm.tm_min = mn;
            tm.tm_sec = sc;
            tm.tm_isdst = -1;
            std::time_t t = std::mktime(&tm);
            if (t != static_cast<std::time_t>(-1)) {
                double frac = 0.0;
                if (s.size() > 19 && s[19] == '.') {
                    std::size_t endFrac = 20;
                    while (endFrac < s.size() && std::isdigit(static_cast<unsigned char>(s[endFrac])))
                        ++endFrac;
                    if (endFrac > 20)
                        std::from_chars(s.data() + 19, s.data() + endFrac, frac);
                }
                return static_cast<double>(t) + frac;
            }
        }
    }
    // Check HH:MM:SS
    if (s.size() >= 8 && s[2] == ':' && s[5] == ':') {
        int hr = 0, mn = 0, sc = 0;
        if (parse2(s.substr(0, 2), hr) && parse2(s.substr(3, 2), mn) && parse2(s.substr(6, 2), sc)) {
            return static_cast<double>(hr * 3600 + mn * 60 + sc);
        }
    }
    return std::nullopt;
}

std::vector<ParsedMetric> parseLogLineMetrics(std::string_view line, std::span<const CustomMetricRule> customRules)
{
    std::vector<ParsedMetric> metrics;
    std::unordered_set<std::string> seenKeys;

    // 1. Custom metric rules first
    std::string lineStr;
    for (const auto& rule : customRules) {
        if (rule.useRegex && rule.compiled) {
            if (lineStr.empty())
                lineStr = std::string(line);
            std::smatch m;
            if (std::regex_search(lineStr, m, *rule.compiled)) {
                std::string_view target;
                if (m.size() >= 2 && m[1].matched) {
                    target = std::string_view(lineStr).substr(static_cast<std::size_t>(m.position(1)),
                                                              static_cast<std::size_t>(m.length(1)));
                } else {
                    std::size_t after = static_cast<std::size_t>(m.position(0) + m.length(0));
                    target = std::string_view(lineStr).substr(after);
                    while (!target.empty() && (target[0] == ' ' || target[0] == '\t' || target[0] == '=' || target[0] == ':'))
                        target.remove_prefix(1);
                }
                std::size_t consumed = 0;
                if (auto val = parseMetricNumber(target, consumed)) {
                    metrics.push_back(ParsedMetric{ rule.name, *val });
                    seenKeys.insert(rule.name);
                }
            }
        } else {
            std::size_t pos = line.find(rule.patternText);
            if (pos != std::string_view::npos) {
                std::string_view target = line.substr(pos + rule.patternText.size());
                while (!target.empty() && (target[0] == ' ' || target[0] == '\t' || target[0] == '=' || target[0] == ':'))
                    target.remove_prefix(1);
                std::size_t consumed = 0;
                if (auto val = parseMetricNumber(target, consumed)) {
                    metrics.push_back(ParsedMetric{ rule.name, *val });
                    seenKeys.insert(rule.name);
                }
            }
        }
    }

    // 2. Built-in key=value / key: value scanner
    std::size_t i = 0;
    while (i < line.size()) {
        if (!isKeyChar(line[i])) {
            ++i;
            continue;
        }
        std::size_t keyStart = i;
        while (i < line.size() && isKeyChar(line[i]))
            ++i;
        std::string_view rawKey = line.substr(keyStart, i - keyStart);
        std::size_t afterKey = i;
        while (afterKey < line.size() && (line[afterKey] == ' ' || line[afterKey] == '\t'))
            ++afterKey;
        if (afterKey >= line.size() || (line[afterKey] != '=' && line[afterKey] != ':'))
            continue;
        std::string canonical = canonicalBuiltinKey(toLowerAscii(rawKey));
        if (canonical.empty())
            continue;
        std::size_t valStart = afterKey + 1;
        std::size_t consumed = 0;
        if (auto val = parseMetricNumber(line.substr(valStart), consumed)) {
            if (seenKeys.insert(canonical).second)
                metrics.push_back(ParsedMetric{ std::move(canonical), *val });
            i = valStart + consumed;
        }
    }
    return metrics;
}

double computeMedian(std::vector<double> values)
{
    if (values.empty())
        return 0.0;
    std::size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid), values.end());
    double hi = values[mid];
    if (values.size() % 2 == 1)
        return hi;
    double lo = *std::max_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid));
    return 0.5 * (lo + hi);
}

bool isCounterMetric(std::string_view name)
{
    return name == "step" || name == "iter" || name == "epoch" || name == "elapsed";
}

// --- Alerts & Events ---

struct WatchAlert {
    std::string severity; // "warn" or "critical"
    std::string kind;
    std::string message;
};

void invokeOnAlertHook(const std::string& cmd, const WatchAlert& alert)
{
#ifdef _WIN32
    auto getEnv = [](const char* name, std::string& out) -> bool {
        DWORD needed = GetEnvironmentVariableA(name, nullptr, 0);
        if (needed == 0)
            return false;
        out.assign(needed, '\0');
        DWORD written = GetEnvironmentVariableA(name, out.data(), needed);
        if (written > 0 && written < needed)
            out.resize(written);
        else
            out.clear();
        return written > 0;
    };
    std::string oldKind;
    bool hadKind = getEnv("FORGE_ALERT_KIND", oldKind);
    std::string oldMsg;
    bool hadMsg = getEnv("FORGE_ALERT_MSG", oldMsg);
    SetEnvironmentVariableA("FORGE_ALERT_KIND", alert.kind.c_str());
    SetEnvironmentVariableA("FORGE_ALERT_MSG", alert.message.c_str());
    std::vector<std::string> args = { "/c", cmd };
    (void)runProcess("cmd.exe", args, "");
    SetEnvironmentVariableA("FORGE_ALERT_KIND", hadKind ? oldKind.c_str() : nullptr);
    SetEnvironmentVariableA("FORGE_ALERT_MSG", hadMsg ? oldMsg.c_str() : nullptr);
#else
    std::string oldKind;
    bool hadKind = false;
    if (const char* p = std::getenv("FORGE_ALERT_KIND")) {
        hadKind = true;
        oldKind = p;
    }
    std::string oldMsg;
    bool hadMsg = false;
    if (const char* p = std::getenv("FORGE_ALERT_MSG")) {
        hadMsg = true;
        oldMsg = p;
    }
    setenv("FORGE_ALERT_KIND", alert.kind.c_str(), 1);
    setenv("FORGE_ALERT_MSG", alert.message.c_str(), 1);
    std::vector<std::string> args = { "-c", cmd };
    (void)runProcess("/bin/sh", args, "");
    if (hadKind)
        setenv("FORGE_ALERT_KIND", oldKind.c_str(), 1);
    else
        unsetenv("FORGE_ALERT_KIND");
    if (hadMsg)
        setenv("FORGE_ALERT_MSG", oldMsg.c_str(), 1);
    else
        unsetenv("FORGE_ALERT_MSG");
#endif
}

// --- Child Process Launcher (for `-- <cmd...>`) ---

struct ChildHandle {
    std::uint64_t pid = 0;
    bool running = false;
    int exitCode = 0;
#ifdef _WIN32
    Handle process;
    Handle readPipe;
#else
    pid_t posixPid = -1;
    int readFd = -1;
#endif
};

std::expected<ChildHandle, std::string> launchChildProcess(std::span<const std::string> cmd)
{
    ChildHandle ch;
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE pipeRead = nullptr;
    HANDLE pipeWrite = nullptr;
    if (!CreatePipe(&pipeRead, &pipeWrite, &sa, 0))
        return std::unexpected(std::string("failed to create pipe for child process"));
    SetHandleInformation(pipeRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmdLine;
    auto appendArg = [&](std::wstring_view arg) {
        bool needsQuote = arg.empty() || arg.find_first_of(L" \t\"") != std::wstring_view::npos;
        if (needsQuote)
            cmdLine.append(quoteWindowsArg(arg));
        else
            cmdLine.append(arg);
    };

    auto module = programModulePath(cmd[0]);
    if (!module) {
        CloseHandle(pipeRead);
        CloseHandle(pipeWrite);
        return std::unexpected(module.error());
    }
    appendArg(*module);
    for (std::size_t i = 1; i < cmd.size(); ++i) {
        cmdLine.push_back(L' ');
        appendArg(utf8ToUtf16(cmd[i]));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = pipeWrite;
    si.hStdError = pipeWrite;

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    CloseHandle(pipeWrite);
    if (!ok) {
        CloseHandle(pipeRead);
        return std::unexpected(std::string("failed to launch command: ") + cmd[0]);
    }
    CloseHandle(pi.hThread);
    ch.pid = pi.dwProcessId;
    ch.running = true;
    ch.process.reset(pi.hProcess);
    ch.readPipe.reset(pipeRead);
    return ch;
#else
    int fds[2]{ -1, -1 };
    if (pipe2(fds, O_CLOEXEC) != 0)
        return std::unexpected(std::string("failed to create pipe for child process"));
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return std::unexpected(std::string("fork failed for child process"));
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[1]);
        std::vector<char*> argv;
        argv.reserve(cmd.size() + 1);
        for (const auto& s : cmd)
            argv.push_back(const_cast<char*>(s.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(fds[1]);
    int flags = fcntl(fds[0], F_GETFL, 0);
    if (flags >= 0)
        fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
    ch.pid = static_cast<std::uint64_t>(pid);
    ch.posixPid = pid;
    ch.readFd = fds[0];
    ch.running = true;
    return ch;
#endif
}

std::string drainChildOutput(ChildHandle& ch)
{
    std::string out;
#ifdef _WIN32
    if (!ch.readPipe)
        return out;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(ch.readPipe.value, nullptr, 0, nullptr, &avail, nullptr) || avail == 0)
            break;
        char buf[4096];
        DWORD toRead = avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf));
        DWORD got = 0;
        if (!ReadFile(ch.readPipe.value, buf, toRead, &got, nullptr) || got == 0)
            break;
        out.append(buf, got);
    }
#else
    if (ch.readFd < 0)
        return out;
    char buf[4096];
    for (;;) {
        ssize_t n = read(ch.readFd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
        } else {
            break;
        }
    }
#endif
    return out;
}

void pollChildExit(ChildHandle& ch)
{
    if (!ch.running)
        return;
#ifdef _WIN32
    if (WaitForSingleObject(ch.process.value, 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (GetExitCodeProcess(ch.process.value, &code))
            ch.exitCode = static_cast<int>(code);
        ch.running = false;
    }
#else
    int status = 0;
    pid_t r = waitpid(ch.posixPid, &status, WNOHANG);
    if (r == ch.posixPid) {
        if (WIFEXITED(status))
            ch.exitCode = WEXITSTATUS(status);
        else if (WIFSIGNALED(status))
            ch.exitCode = 128 + WTERMSIG(status);
        ch.running = false;
    }
#endif
}

void closeChildHandles(ChildHandle& ch)
{
#ifdef _WIN32
    ch.readPipe.reset();
    ch.process.reset();
#else
    if (ch.readFd >= 0) {
        close(ch.readFd);
        ch.readFd = -1;
    }
#endif
}

// --- JSON Serialization Helpers ---

void writeJsonDoubleOrString(JsonWriter& w, double v)
{
    if (std::isfinite(v)) {
        w.number(v);
    } else if (std::isnan(v)) {
        w.string("NaN");
    } else if (v > 0) {
        w.string("Inf");
    } else {
        w.string("-Inf");
    }
}

std::string serializeAlertJson(const WatchAlert& a)
{
    JsonWriter w;
    w.beginObject();
    w.key("type").string("alert");
    w.key("severity").string(a.severity);
    w.key("kind").string(a.kind);
    w.key("message").string(a.message);
    w.endObject();
    return w.text();
}

// Writes the GPU keys of a sample or summary: gpuAvailable, then the GPUs (or why there are none)
// and the watched processes' GPU memory. An unmeasured value is left out, never written as 0.
void writeGpuJson(JsonWriter& w, const GpuSnapshot& gpu, bool summary)
{
    if (!gpu.probed)
        return;
    w.key("gpuAvailable").boolean(gpu.available);
    if (!gpu.available)
        w.key("gpuReason").string(gpu.reason);
    if (gpu.available) {
        w.key("gpus").beginArray();
        for (const auto& g : gpu.gpus) {
            w.beginObject();
            w.key("index").integer(g.index);
            w.key("name").string(g.name);
            w.key("source").string(g.source);
            if (g.utilizationPct)
                w.key("utilizationPct").number(*g.utilizationPct, 1);
            if (g.memoryUsedMb)
                w.key("memoryUsedMb").number(*g.memoryUsedMb, 1);
            w.key("memoryTotalMb").number(g.memoryTotalMb, 1);
            if (g.sharedUsedMb)
                w.key("sharedUsedMb").number(*g.sharedUsedMb, 1);
            if (g.sharedTotalMb)
                w.key("sharedTotalMb").number(*g.sharedTotalMb, 1);
            if (g.temperatureC)
                w.key("temperatureC").number(*g.temperatureC, 1);
            w.endObject();
        }
        w.endArray();
    }
    if (summary && gpu.utilizationMeanPct) {
        w.key("gpuUtilizationMeanPct").number(*gpu.utilizationMeanPct, 1);
        w.key("gpuCappedSamples").integer(gpu.cappedSamples);
    }
    if (gpu.processDedicatedMb)
        w.key("gpuDedicatedMb").number(*gpu.processDedicatedMb, 3);
    if (gpu.processSharedMb)
        w.key("gpuSharedMb").number(*gpu.processSharedMb, 3);
    if (!gpu.processMemoryReason.empty())
        w.key("gpuProcessMemoryReason").string(gpu.processMemoryReason);
}

std::string serializeSampleJson(const ProcessTelemetry& proc, const GpuSnapshot& gpu, const SlurmSnapshot& slurm,
                                std::uint64_t logBytes, double atSec)
{
    JsonWriter w;
    w.beginObject();
    w.key("type").string("sample");
    w.key("atSec").number(atSec, 2);
    if (proc.queried) {
        w.key("pid").integer(proc.pid);
        w.key("alive").boolean(proc.alive);
        w.key("processCount").integer(proc.processCount);
        w.key("cpuSeconds").number(proc.cpuSeconds, 4);
        w.key("rssMb").number(proc.rssMb, 3);
        w.key("privateMb").number(proc.privateMb, 3);
    }
    w.key("logBytes").integer(logBytes);
    writeGpuJson(w, gpu, false);
    if (slurm.probed) {
        w.key("slurmAvailable").boolean(slurm.available);
        if (slurm.available) {
            w.key("slurm").beginObject();
            w.key("jobId").string(slurm.jobId);
            w.key("state").string(slurm.state);
            w.key("nodes").string(slurm.nodes);
            w.key("elapsed").string(slurm.elapsed);
            w.endObject();
        }
    }
    w.endObject();
    return w.text();
}

std::string serializeMetricJson(const ParsedMetric& m)
{
    JsonWriter w;
    w.beginObject();
    w.key("type").string("metric");
    w.key("name").string(m.name);
    w.key("value");
    writeJsonDoubleOrString(w, m.value);
    w.endObject();
    return w.text();
}

// Peak of one metric as (value, seconds since the watch started); empty until a sample is seen.
using WatchPeak = std::optional<std::pair<double, double>>;

struct WatchPeaks {
    WatchPeak rssMb, privateMb, processCount, cpuPct, gpuUtilizationPct, gpuMemoryUsedMb, gpuTemperatureC,
        gpuDedicatedMb, gpuSharedMb;
    bool rssFromOs = false;
    bool privateFromOs = false;
};

struct WatchState {
    WatchPeaks peaks;
    std::uint64_t samples = 0; // process samples taken while the watched process was alive
    std::optional<std::pair<double, double>> prevCpu; // (cpuSeconds, wall seconds) of the previous sample
    std::uint64_t logReadOffset = 0;
    std::uint64_t logLinesParsed = 0;
    std::string partialLine;
    std::map<std::string, double> latestMetrics;
    std::map<std::string, std::vector<double>> metricHistory;
    std::vector<WatchAlert> alerts;
    bool hasCriticalAlert = false;

    std::optional<double> firstStep;
    std::optional<double> lastStep;
    std::optional<double> firstStepTimeSec;
    std::optional<double> lastStepTimeSec;
    std::optional<double> lastElapsedMetricSec;

    std::chrono::steady_clock::time_point startWall = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point lastProgressWall = std::chrono::steady_clock::now();
    bool stallAlerted = false;
    bool memThresholdAlerted = false;
    bool memLeakAlerted = false;
    std::vector<std::pair<double, double>> rssSamples; // (minutesSinceStart, rssMb)

    std::optional<int> childExitCode;
};

void writeWatchPeak(JsonWriter& w, std::string_view name, const WatchPeak& peak, int decimals, std::string_view source)
{
    if (!peak)
        return;
    w.key(name).beginObject();
    w.key("value").number(peak->first, decimals);
    w.key("atSec").number(peak->second, 2);
    w.key("source").string(source);
    w.endObject();
}

// One-line text form of the peaks for the non-JSON summary.
std::string formatWatchPeaks(const WatchState& state, bool processWatched)
{
    if (processWatched && state.samples == 0)
        return "process exited before the first sample; no peaks recorded";
    std::string text;
    auto add = [&](const char* name, const WatchPeak& peak, const char* unit, const char* source) {
        if (!peak)
            return;
        char buf[128];
        std::snprintf(buf, sizeof buf, "%s%s=%.*f%s@%.1fs%s", text.empty() ? "" : " ", name, *unit ? 1 : 0,
                      peak->first, unit, peak->second, source);
        text += buf;
    };
    const WatchPeaks& p = state.peaks;
    add("peak rss", p.rssMb, "MB", p.rssFromOs ? "(os)" : "");
    add("private", p.privateMb, "MB", p.privateFromOs ? "(os)" : "");
    add("procs", p.processCount, "", "");
    add("cpu", p.cpuPct, "%", "");
    add("gpu-util", p.gpuUtilizationPct, "%", "");
    add("gpu-mem", p.gpuMemoryUsedMb, "MB", "");
    add("gpu-temp", p.gpuTemperatureC, "C", "");
    add("gpu-dedicated", p.gpuDedicatedMb, "MB", "");
    add("gpu-shared", p.gpuSharedMb, "MB", "");
    return text;
}

std::string serializeSummaryJson(const WatchState& state, const ProcessTelemetry& proc, const GpuSnapshot& gpu,
                                 const SlurmSnapshot& slurm, std::optional<double> stepsPerSec,
                                 std::optional<double> etaSeconds)
{
    JsonWriter w;
    w.beginObject();
    w.key("type").string("summary");
    w.key("linesParsed").integer(state.logLinesParsed);
    w.key("logBytes").integer(state.logReadOffset);
    if (state.childExitCode)
        w.key("exitCode").integer(*state.childExitCode);
    if (proc.queried) {
        w.key("pid").integer(proc.pid);
        w.key("alive").boolean(proc.alive);
        w.key("processCount").integer(proc.processCount);
        w.key("cpuSeconds").number(proc.cpuSeconds, 4);
        w.key("rssMb").number(proc.rssMb, 3);
        w.key("privateMb").number(proc.privateMb, 3);
    }
    if (proc.queried) {
        w.key("samples").integer(state.samples);
        if (state.samples == 0)
            w.key("note").string("process exited before the first sample; no peaks recorded");
    }
    const WatchPeaks& p = state.peaks;
    if (p.rssMb || p.privateMb || p.processCount || p.cpuPct || p.gpuUtilizationPct || p.gpuMemoryUsedMb ||
        p.gpuTemperatureC || p.gpuDedicatedMb || p.gpuSharedMb) {
        w.key("peak").beginObject();
        writeWatchPeak(w, "rssMb", p.rssMb, 3, p.rssFromOs ? "os" : "sampled");
        writeWatchPeak(w, "privateMb", p.privateMb, 3, p.privateFromOs ? "os" : "sampled");
        writeWatchPeak(w, "processCount", p.processCount, 0, "sampled");
        writeWatchPeak(w, "cpuPct", p.cpuPct, 1, "sampled");
        writeWatchPeak(w, "gpuUtilizationPct", p.gpuUtilizationPct, 1, "sampled");
        writeWatchPeak(w, "gpuMemoryUsedMb", p.gpuMemoryUsedMb, 1, "sampled");
        writeWatchPeak(w, "gpuTemperatureC", p.gpuTemperatureC, 1, "sampled");
        writeWatchPeak(w, "gpuDedicatedMb", p.gpuDedicatedMb, 3, "sampled");
        writeWatchPeak(w, "gpuSharedMb", p.gpuSharedMb, 3, "sampled");
        w.endObject();
    }
    w.key("metrics").beginObject();
    for (const auto& [k, v] : state.latestMetrics) {

        w.key(k);
        writeJsonDoubleOrString(w, v);
    }
    w.endObject();
    if (stepsPerSec)
        w.key("stepsPerSec").number(*stepsPerSec, 4);
    if (etaSeconds)
        w.key("etaSeconds").number(*etaSeconds, 2);
    writeGpuJson(w, gpu, true);
    if (slurm.probed) {
        w.key("slurmAvailable").boolean(slurm.available);
        if (slurm.available) {
            w.key("slurm").beginObject();
            w.key("jobId").string(slurm.jobId);
            w.key("state").string(slurm.state);
            w.key("nodes").string(slurm.nodes);
            w.key("elapsed").string(slurm.elapsed);
            w.endObject();
        }
    }
    w.key("alerts").beginArray();
    for (const auto& a : state.alerts) {
        w.beginObject();
        w.key("severity").string(a.severity);
        w.key("kind").string(a.kind);
        w.key("message").string(a.message);
        w.endObject();
    }
    w.endArray();
    w.key("criticalAlerts").boolean(state.hasCriticalAlert);
    w.endObject();
    return w.text();
}

} // namespace


std::vector<const DxgiAdapter*> gpuCounterAdapters(const DxgiAdapters& dxgi)
{
    std::vector<const DxgiAdapter*> adapters;
    for (const DxgiAdapter& adapter : dxgi.rows)
        if (adapter.described && !adapter.software && adapter.vendorId != pciVendorNvidia)
            adapters.push_back(&adapter);
    return adapters;
}

std::expected<GpuInstance, std::string> parseGpuInstance(std::string_view name)
{
    std::string_view rest = name;
    auto fail = [&](std::string_view part) {
        return std::unexpected("GPU counter instance \"" + std::string(name) + "\": bad " + std::string(part));
    };
    // Consumes `literal`, then the digits (base 10 or 16) after it up to the next '_' or the end.
    auto field = [&](std::string_view literal, int base, std::uint64_t& value) {
        if (!rest.starts_with(literal))
            return false;
        rest.remove_prefix(literal.size());
        std::size_t end = rest.find('_');
        std::string_view digits = rest.substr(0, end);
        if (digits.empty() || digits.size() > (base == 16 ? 8u : 19u))
            return false;
        auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, base);
        if (ec != std::errc() || ptr != digits.data() + digits.size())
            return false;
        rest.remove_prefix(digits.size());
        return true;
    };
    GpuInstance instance;
    std::uint64_t value = 0;
    if (rest.starts_with("pid_")) {
        if (!field("pid_", 10, value))
            return fail("pid");
        instance.pid = value;
        if (!rest.starts_with("_"))
            return fail("pid");
        rest.remove_prefix(1);
    }
    if (!field("luid_0x", 16, value) || !rest.starts_with("_"))
        return fail("luid high part");
    instance.luidHigh = static_cast<std::uint32_t>(value);
    rest.remove_prefix(1);
    if (!field("0x", 16, value))
        return fail("luid low part");
    instance.luidLow = static_cast<std::uint32_t>(value);
    if (!rest.starts_with("_"))
        return fail("phys");
    rest.remove_prefix(1);
    if (!field("phys_", 10, value) || value > 0xFFFFFFFFu)
        return fail("phys");
    instance.phys = static_cast<std::uint32_t>(value);
    if (rest.empty())
        return instance;
    if (!rest.starts_with("_") || !(rest.remove_prefix(1), field("eng_", 10, value)) || value > 0xFFFFFFFFu)
        return fail("eng");
    instance.engine = static_cast<std::uint32_t>(value);
    if (!rest.starts_with("_engtype_")) // the type may be empty: a real engine has been seen with none
        return fail("engtype");
    instance.engineType = std::string(rest.substr(9));
    return instance;
}

std::expected<GpuEngineSums, std::string> gpuEngineSums(std::span<const GpuCounterRow> engines, std::uint32_t luidHigh,
                                                        std::uint32_t luidLow)
{
    GpuEngineSums perEngine;
    for (const GpuCounterRow& row : engines) {
        auto instance = parseGpuInstance(row.instance);
        if (!instance)
            return std::unexpected(instance.error());
        if (!instance->engine)
            return std::unexpected("GPU Engine instance \"" + row.instance + "\" has no engine");
        if (instance->luidHigh == luidHigh && instance->luidLow == luidLow)
            perEngine[{ instance->phys, *instance->engine }] += row.value;
    }
    return perEngine;
}

std::expected<double, std::string> gpuBusiestEngine(std::span<const GpuCounterRow> engines, std::uint32_t luidHigh,
                                                    std::uint32_t luidLow)
{
    auto perEngine = gpuEngineSums(engines, luidHigh, luidLow);
    if (!perEngine)
        return std::unexpected(perEngine.error());
    // The counters can exceed 100 for one engine: it is the running time of work packets that
    // finished in the interval divided by the interval, so a short interval can receive a long
    // packet whole. Measured on an AMD laptop: one engine at 115.1% in PDH alone, samples of 184.6
    // at 50 ms and 40 to 111 at 1000 ms. An engine cannot run more than all of the time: cap its
    // sum at 100. GpuBusy keeps the uncapped readings for the run's exact mean.
    double busiest = 0.0;
    for (const auto& [engine, percent] : *perEngine)
        busiest = std::max(busiest, std::min(percent, 100.0));
    return busiest;
}

bool gpuAddInterval(GpuBusy& busy, std::uint32_t luidHigh, std::uint32_t luidLow, const GpuEngineSums& sums,
                    double intervalSeconds)
{
    bool capped = false;
    for (const auto& [engine, percent] : sums) {
        busy.engineSeconds[{ luidHigh, luidLow, engine.first, engine.second }] += percent / 100.0 * intervalSeconds;
        capped = capped || percent > 100.0;
    }
    return capped;
}

std::optional<double> gpuMeanBusyPct(const GpuBusy& busy)
{
    if (busy.seconds <= 0.0)
        return std::nullopt;
    double busiest = 0.0;
    for (const auto& [engine, seconds] : busy.engineSeconds)
        busiest = std::max(busiest, seconds);
    return 100.0 * busiest / busy.seconds;
}

std::uint64_t watchNextDeadlineMs(std::uint64_t elapsedMs, std::uint64_t intervalMs)
{
    return (elapsedMs / intervalMs + 1) * intervalMs;
}

std::expected<std::optional<double>, std::string> gpuAdapterBytes(std::span<const GpuCounterRow> rows,
                                                                  std::uint32_t luidHigh, std::uint32_t luidLow)
{
    std::optional<double> bytes;
    for (const GpuCounterRow& row : rows) {
        auto instance = parseGpuInstance(row.instance);
        if (!instance)
            return std::unexpected(instance.error());
        if (instance->luidHigh == luidHigh && instance->luidLow == luidLow)
            bytes = bytes.value_or(0.0) + row.value;
    }
    return bytes;
}

std::expected<double, std::string> gpuProcessBytes(std::span<const GpuCounterRow> rows,
                                                   std::span<const std::uint64_t> pids)
{
    double bytes = 0.0;
    for (const GpuCounterRow& row : rows) {
        auto instance = parseGpuInstance(row.instance);
        if (!instance)
            return std::unexpected(instance.error());
        if (!instance->pid)
            return std::unexpected("GPU Process Memory instance \"" + row.instance + "\" has no pid");
        if (std::find(pids.begin(), pids.end(), *instance->pid) != pids.end())
            bytes += row.value;
    }
    return bytes;
}

std::vector<NvidiaSmiGpu> parseNvidiaSmi(std::string_view text)
{
    std::vector<NvidiaSmiGpu> gpus;
    for (std::string_view line : splitLines(text)) {
        line = trim(line);
        if (line.empty())
            continue;
        std::vector<std::string_view> parts;
        std::size_t pos = 0;
        while (parts.size() < 5) { // the sixth column, the name, is the rest of the line
            std::size_t comma = line.find(',', pos);
            if (comma == std::string_view::npos)
                break;
            parts.push_back(trim(line.substr(pos, comma - pos)));
            pos = comma + 1;
        }
        if (parts.size() < 5)
            continue;
        auto index = parseUint64Arg(parts[0]);
        auto util = parseFiniteDoubleArg(parts[1]);
        auto used = parseFiniteDoubleArg(parts[2]);
        auto total = parseFiniteDoubleArg(parts[3]);
        auto temp = parseFiniteDoubleArg(parts[4]);
        if (!index || !util || !used || !total || !temp)
            continue;
        gpus.push_back(NvidiaSmiGpu{ static_cast<int>(*index), *util, *used, *total, *temp,
                                     std::string(trim(line.substr(pos))) });
    }
    return gpus;
}
// Records `value` seen at `atSec` if it exceeds the stored peak; a tie keeps the earlier time.
void watchUpdatePeak(std::optional<std::pair<double, double>>& peak, double value, double atSec)
{
    if (!peak || value > peak->first)
        peak = std::make_pair(value, atSec);
}

// Computes ordinary least-squares slope in MB/min over (timeMinutes, rssMb) samples. Returns 0.0
// when fewer than 2 samples or zero time variance.
double watchLinearSlopeMbPerMin(std::span<const std::pair<double, double>> samples)
{
    if (samples.size() < 2)
        return 0.0;
    double sumX = 0.0;
    double sumY = 0.0;
    for (const auto& [x, y] : samples) {
        sumX += x;
        sumY += y;
    }
    double n = static_cast<double>(samples.size());
    double meanX = sumX / n;
    double meanY = sumY / n;
    double num = 0.0;
    double den = 0.0;
    for (const auto& [x, y] : samples) {
        double dx = x - meanX;
        double dy = y - meanY;
        num += dx * dy;
        den += dx * dx;
    }
    if (den <= 1e-12)
        return 0.0;
    return num / den;
}

// Reads newly appended complete lines from a log file, handling not-yet-created files, partial
// lines across polls, and log rotation/truncation (file size < offset).
std::vector<std::string> watchReadLogChunk(std::string_view logPath, std::uint64_t& readOffset, std::string& partialLine,
                                           bool flushPartial, std::uint64_t& bytesAdded)
{
    std::vector<std::string> lines;
    bytesAdded = 0;
    fs::path p = pathFromUtf8(logPath);
    std::error_code ec;
    if (!fs::exists(p, ec)) {
        readOffset = 0;
        partialLine.clear();
        return lines;
    }
    std::uint64_t fileSize = fs::file_size(p, ec);
    if (ec)
        return lines;
    if (fileSize < readOffset) {
        readOffset = 0;
        partialLine.clear();
    }
    if (fileSize > readOffset) {
        std::ifstream in(p, std::ios::binary);
        if (!in)
            return lines;
        in.seekg(static_cast<std::streamoff>(readOffset));
        std::uint64_t toRead = fileSize - readOffset;
        std::string buf(static_cast<std::size_t>(toRead), '\0');
        in.read(buf.data(), static_cast<std::streamsize>(toRead));
        std::streamsize got = in.gcount();
        if (got > 0) {
            readOffset += static_cast<std::uint64_t>(got);
            bytesAdded = static_cast<std::uint64_t>(got);
            partialLine.append(buf.data(), static_cast<std::size_t>(got));
        }
    }
    std::size_t lineStart = 0;
    for (;;) {
        std::size_t nl = partialLine.find('\n', lineStart);
        if (nl == std::string::npos)
            break;
        std::string_view line(partialLine.data() + lineStart, nl - lineStart);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        lines.emplace_back(line);
        lineStart = nl + 1;
    }
    if (lineStart > 0)
        partialLine.erase(0, lineStart);
    if (flushPartial && !partialLine.empty()) {
        std::string_view line(partialLine);
        if (line.back() == '\r')
            line.remove_suffix(1);
        lines.emplace_back(line);
        partialLine.clear();
    }
    return lines;
}

int watchCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto parsed = parseWatchArgs(args);
    if (!parsed) {
        say(err, "forge watch: " + parsed.error() + "\n");
        sayHelp(err, watchUsage());
        return 2;
    }
    WatchOptions opts = std::move(*parsed);
    if (opts.help) {
        sayHelp(out, watchUsage());
        return 0;
    }

    std::ofstream outFile;
    if (opts.outPath) {
        outFile.open(pathFromUtf8(*opts.outPath), std::ios::app | std::ios::binary);
        if (!outFile) {
            say(err, "forge watch: cannot open --out file: " + *opts.outPath + "\n");
            return 1;
        }
    }

    auto emitJsonLine = [&](std::string_view jsonLine, bool toStdout) {
        if (outFile.is_open()) {
            outFile.write(jsonLine.data(), static_cast<std::streamsize>(jsonLine.size()));
            outFile.put('\n');
            outFile.flush();
        }
        if (toStdout) {
            say(out, jsonLine);
            say(out, "\n");
            flushSink(out);
        }
    };

    WatchState state;
    auto raiseAlert = [&](std::string severity, std::string kind, std::string message) {
        WatchAlert alert{ std::move(severity), std::move(kind), std::move(message) };
        if (alert.severity == "critical")
            state.hasCriticalAlert = true;
        state.alerts.push_back(alert);
        emitJsonLine(serializeAlertJson(alert), opts.json && !opts.once);
        if (!opts.json)
            say(err, "forge watch [" + alert.severity + "] " + alert.kind + ": " + alert.message + "\n");
        if (opts.onAlertCmd)
            invokeOnAlertHook(*opts.onAlertCmd, alert);
    };

    auto processLogLine = [&](std::string_view line) {
        ++state.logLinesParsed;
        auto lineTimeSec = parseLeadingLogTimestampSeconds(line);

        // Built-in OOM/fatal patterns
        if (opts.detectOom) {
            static constexpr std::string_view oomPatterns[] = {
                "CUDA out of memory",
                "OutOfMemoryError",
                "NCCL timeout",
                "Segmentation fault",
            };
            for (std::string_view pat : oomPatterns) {
                if (containsIgnoreCase(line, pat)) {
                    raiseAlert("critical", "fatal_pattern", std::string("matched built-in pattern: ") + std::string(pat));
                }
            }
        }
        // User --fail-pattern rules
        std::string lineStr;
        for (const auto& rule : opts.failPatterns) {
            bool matched = false;
            if (rule.useRegex && rule.compiled) {
                if (lineStr.empty())
                    lineStr = std::string(line);
                matched = std::regex_search(lineStr, *rule.compiled);
            } else {
                matched = line.find(rule.patternText) != std::string_view::npos;
            }
            if (matched)
                raiseAlert("critical", "fatal_pattern", "matched fail pattern: " + rule.patternText);
        }

        auto metrics = parseLogLineMetrics(line, opts.customMetrics);
        for (const auto& m : metrics) {
            state.latestMetrics[m.name] = m.value;
            emitJsonLine(serializeMetricJson(m), opts.json && !opts.once);

            if (m.name == "elapsed" && std::isfinite(m.value))
                state.lastElapsedMetricSec = m.value;

            if (m.name == "step" && std::isfinite(m.value)) {
                double nowWallSec =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - state.startWall).count();
                double ts = lineTimeSec.value_or(state.lastElapsedMetricSec.value_or(nowWallSec));
                if (!state.firstStep) {
                    state.firstStep = m.value;
                    state.firstStepTimeSec = ts;
                }
                if (!state.lastStep || m.value > *state.lastStep) {
                    state.lastProgressWall = std::chrono::steady_clock::now();
                    state.stallAlerted = false;
                }
                state.lastStep = m.value;
                state.lastStepTimeSec = ts;
            }

            if (!std::isfinite(m.value)) {
                raiseAlert("critical", "nan_inf", "non-finite value detected for metric '" + m.name + "'");
                continue;
            }

            if (!isCounterMetric(m.name) && opts.spikeFactor > 0.0) {
                auto& hist = state.metricHistory[m.name];
                if (hist.size() >= 5) {
                    double med = computeMedian(hist);
                    if (med > 0.0 && m.value > opts.spikeFactor * med) {
                        raiseAlert("warn", "metric_spike",
                                   "metric '" + m.name + "' spiked to " + std::to_string(m.value) +
                                       " (median " + std::to_string(med) + ")");
                    }
                }
                hist.push_back(m.value);
                if (hist.size() > 64)
                    hist.erase(hist.begin());
            }
        }
    };

    auto ingestTextChunk = [&](std::string_view chunk, bool flushPartial) {
        if (!chunk.empty()) {
            state.lastProgressWall = std::chrono::steady_clock::now();
            state.stallAlerted = false;
            state.partialLine.append(chunk);
        }
        std::size_t lineStart = 0;
        for (;;) {
            std::size_t nl = state.partialLine.find('\n', lineStart);
            if (nl == std::string::npos)
                break;
            std::string_view line(state.partialLine.data() + lineStart, nl - lineStart);
            if (!line.empty() && line.back() == '\r')
                line.remove_suffix(1);
            processLogLine(line);
            lineStart = nl + 1;
        }
        if (lineStart > 0)
            state.partialLine.erase(0, lineStart);
        if (flushPartial && !state.partialLine.empty()) {
            std::string_view line(state.partialLine);
            if (line.back() == '\r')
                line.remove_suffix(1);
            processLogLine(line);
            state.partialLine.clear();
        }
    };

    auto pollLogFile = [&](bool flushPartial) -> void {
        if (!opts.logPath)
            return;
        std::uint64_t bytesAdded = 0;
        auto lines = watchReadLogChunk(*opts.logPath, state.logReadOffset, state.partialLine, flushPartial, bytesAdded);
        if (bytesAdded > 0) {
            state.lastProgressWall = std::chrono::steady_clock::now();
            state.stallAlerted = false;
        }
        for (const auto& line : lines)
            processLogLine(line);
    };

    // Standalone `--log <path> --once` requires the file to exist.
    if (opts.once && opts.logPath && !opts.pid && opts.childCmd.empty()) {
        std::error_code ec;
        if (!fs::exists(pathFromUtf8(*opts.logPath), ec)) {
            say(err, "forge watch: log file not found: " + *opts.logPath + "\n");
            return 1;
        }
    }

    std::optional<ChildHandle> child;
    if (!opts.childCmd.empty()) {
        auto launched = launchChildProcess(opts.childCmd);
        if (!launched) {
            say(err, "forge watch: " + launched.error() + "\n");
            return 1;
        }
        child = std::move(*launched);
    }

    std::uint64_t watchPid = opts.pid ? *opts.pid : (child ? child->pid : 0);

    ProcessTelemetry lastProc;
    GpuSnapshot lastGpu;
#ifdef _WIN32
    GpuProbeState gpuState;
#endif
    SlurmSnapshot lastSlurm;

    for (;;) {
        if (child) {
            std::string chunk = drainChildOutput(*child);
            if (!chunk.empty()) {
                if (!opts.json)
                    say(out, chunk);
                if (!opts.logPath)
                    ingestTextChunk(chunk, false);
            }
            pollChildExit(*child);
            if (!child->running) {
                std::string tailChunk = drainChildOutput(*child);
                if (!tailChunk.empty()) {
                    if (!opts.json)
                        say(out, tailChunk);
                    if (!opts.logPath)
                        ingestTextChunk(tailChunk, true);
                } else if (!opts.logPath && !state.partialLine.empty()) {
                    ingestTextChunk("", true);
                }
                state.childExitCode = child->exitCode;
            }
        }

        pollLogFile(opts.once || (child && !child->running));

        if (watchPid != 0) {
            lastProc = queryProcessTelemetry(watchPid, opts.tree);
            if (lastProc.alive) {
                double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - state.startWall).count();
                double mins = sec / 60.0;
                ++state.samples;
                // The OS peak catches spikes between samples; its time is the first sample that saw it.
                state.peaks.rssFromOs = lastProc.osPeakRssMb > 0.0;
                state.peaks.privateFromOs = lastProc.osPeakPrivateMb > 0.0;
                watchUpdatePeak(state.peaks.rssMb, std::max(lastProc.rssMb, lastProc.osPeakRssMb), sec);
                watchUpdatePeak(state.peaks.privateMb, std::max(lastProc.privateMb, lastProc.osPeakPrivateMb), sec);
                watchUpdatePeak(state.peaks.processCount, static_cast<double>(lastProc.processCount), sec);
                // CPU percent over the interval since the previous sample (100 = one core); with `--tree` a
                // process leaving can lower the summed CPU time, so a negative step is skipped.
                if (state.prevCpu && sec > state.prevCpu->second && lastProc.cpuSeconds >= state.prevCpu->first)
                    watchUpdatePeak(state.peaks.cpuPct,
                                    100.0 * (lastProc.cpuSeconds - state.prevCpu->first) / (sec - state.prevCpu->second),
                                    sec);
                state.prevCpu = std::make_pair(lastProc.cpuSeconds, sec);
                state.rssSamples.emplace_back(mins, lastProc.rssMb);
                if (opts.memWarnMb > 0.0 && lastProc.rssMb > opts.memWarnMb && !state.memThresholdAlerted) {
                    state.memThresholdAlerted = true;
                    raiseAlert("critical", "memory_threshold",
                               "RSS " + std::to_string(lastProc.rssMb) + " MB exceeded threshold " +
                                   std::to_string(opts.memWarnMb) + " MB");
                }
                if (opts.memLeakWindow >= 2) {
                    if (state.rssSamples.size() > opts.memLeakWindow)
                        state.rssSamples.erase(state.rssSamples.begin());
                    if (state.rssSamples.size() == opts.memLeakWindow) {
                        double slope = watchLinearSlopeMbPerMin(state.rssSamples);
                        double deltaMb = state.rssSamples.back().second - state.rssSamples.front().second;
                        if (slope > 1.0 && deltaMb > 1.0 && !state.memLeakAlerted) {
                            state.memLeakAlerted = true;
                            raiseAlert("warn", "memory_leak",
                                       "sustained RSS growth slope " + std::to_string(slope) + " MB/min");
                        }
                    }
                }
                if (opts.stallTimeoutMs > 0 && !state.stallAlerted) {
                    double idleSec =
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - state.lastProgressWall).count();
                    if (idleSec * 1000.0 >= static_cast<double>(opts.stallTimeoutMs)) {
                        state.stallAlerted = true;
                        raiseAlert("critical", "stall_detected",
                                   "no log bytes or step progress for " + std::to_string(idleSec) + "s");
                    }
                }
            }
        }

        if (opts.gpu) {
#ifdef _WIN32
            lastGpu = probeGpus(gpuState, lastProc.alive ? std::span<const std::uint64_t>(lastProc.pids) : std::span<const std::uint64_t>());
#else
            lastGpu = probeGpus();
#endif
            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - state.startWall).count();
            auto peak = [&](WatchPeak& slot, const std::optional<double>& value) {
                if (value)
                    watchUpdatePeak(slot, *value, sec);
            };
            for (const auto& g : lastGpu.gpus) {
                peak(state.peaks.gpuUtilizationPct, g.utilizationPct);
                peak(state.peaks.gpuMemoryUsedMb, g.memoryUsedMb);
                peak(state.peaks.gpuTemperatureC, g.temperatureC);
            }
            peak(state.peaks.gpuDedicatedMb, lastGpu.processDedicatedMb);
            peak(state.peaks.gpuSharedMb, lastGpu.processSharedMb);
        }
        if (opts.slurmJobId)
            lastSlurm = probeSlurmJob(*opts.slurmJobId);

        emitJsonLine(serializeSampleJson(lastProc, lastGpu, lastSlurm, state.logReadOffset,
                                         std::chrono::duration<double>(std::chrono::steady_clock::now() - state.startWall).count()),
                     opts.json && !opts.once);

        if (opts.once)
            break;
        if (child && !child->running)
            break;
        if (opts.pid && !lastProc.alive)
            break;
        if (!opts.pid && !child && opts.logPath) {
            // Standalone log tailing runs until interrupted unless --once is set.
        }

        // A period, not a pause: the next sample is due at the next multiple of the interval since
        // the start, so work in a sample does not stretch the spacing and a late one skips a
        // deadline.
        const auto sinceStart = std::chrono::steady_clock::now() - state.startWall;
        const auto elapsedMs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(sinceStart).count());
        std::this_thread::sleep_until(state.startWall + std::chrono::milliseconds(watchNextDeadlineMs(elapsedMs, opts.intervalMs)));
    }

    if (child)
        closeChildHandles(*child);

    std::optional<double> stepsPerSec;
    std::optional<double> etaSeconds;
    if (opts.totalSteps && state.lastStep) {
        double total = static_cast<double>(*opts.totalSteps);
        if (*state.lastStep >= total) {
            etaSeconds = 0.0;
        } else if (state.firstStep && state.firstStepTimeSec && state.lastStepTimeSec) {
            double ds = *state.lastStep - *state.firstStep;
            double dt = *state.lastStepTimeSec - *state.firstStepTimeSec;
            if (ds > 0.0 && dt > 0.0) {
                stepsPerSec = ds / dt;
                etaSeconds = (total - *state.lastStep) / *stepsPerSec;
            }
        }
    }

    std::string summary = serializeSummaryJson(state, lastProc, lastGpu, lastSlurm, stepsPerSec, etaSeconds);
    emitJsonLine(summary, opts.json);

    if (!opts.json && !child) {
        say(out, "forge watch: lines=" + std::to_string(state.logLinesParsed) +
                     " bytes=" + std::to_string(state.logReadOffset) +
                     " alerts=" + std::to_string(state.alerts.size()) + "\n");
    }
    if (!opts.json) {
        std::string peaks = formatWatchPeaks(state, lastProc.queried);
        if (!peaks.empty())
            say(child ? err : out, "forge watch: " + peaks + "\n");
    }

    if (opts.strict && state.hasCriticalAlert)
        return 3;
    if (state.childExitCode && *state.childExitCode != 0)
        return *state.childExitCode;
    return 0;
}
