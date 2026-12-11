#include "forge.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <evntrace.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winternl.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
std::mutex& forgeDbgHelpMutex();
#elif defined(__linux__)
#include <cerrno>
#include <csignal>
#include <cxxabi.h>
#include <fcntl.h>
#include <filesystem>
#include <linux/perf_event.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#endif

namespace {
constexpr std::size_t reportLimit = 16 * 1024 * 1024;
constexpr std::size_t callPathLimit = 10000;
constexpr std::size_t reportFunctionRowLimit = 100000;
constexpr std::size_t threadCallPathLimit = 50000;
constexpr std::uint64_t safeInteger = 9007199254740991ULL;
constexpr std::size_t threadLimit = 128;
constexpr std::size_t maxCpuTextLength = 4096;

std::uint64_t number(std::string_view text)
{
    text = trim(text);
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || value > safeInteger)
        throw std::runtime_error("invalid or oversized CPU count");
    return value;
}

std::string cellText(std::string text)
{
    // Xperf leaves C++ template brackets unescaped; strip only its known anchor markup.
    for (std::size_t start = 0; (start = text.find("<a ", start)) != std::string::npos;) {
        if (text.compare(start + 3, 5, "href=") != 0 && text.compare(start + 3, 3, "id=") != 0) {
            start += 3;
            continue;
        }
        const auto end = text.find('>', start);
        const auto closing = text.find("</a>", end);
        if (end == std::string::npos || closing == std::string::npos) throw std::runtime_error("truncated xperf anchor");
        text.erase(closing, 4);
        text.erase(start, end - start + 1);
    }
    if (text.starts_with("<p>") && text.ends_with("</p>")) text = text.substr(3, text.size() - 7);
    const std::array<std::pair<std::string_view, std::string_view>, 6> entities{ { { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" }, { "&#39;", "'" }, { "&nbsp;", " " }, { "&amp;", "&" } } };
    for (const auto& [entity, replacement] : entities)
        for (std::size_t start = 0; (start = text.find(entity, start)) != std::string::npos; start += replacement.size())
            text.replace(start, entity.size(), replacement);
    text = std::string(trim(text));
    if (text.size() > 4096 || text.find('\0') != std::string::npos)
        throw std::runtime_error("invalid xperf CPU text field");
    return text;
}

std::vector<std::vector<std::string>> table(std::string_view html, std::string_view id,
                                            std::size_t rowLimit = 10000)
{
    const auto anchor = html.find("id='" + std::string(id) + "'");
    if (anchor == std::string_view::npos) throw std::runtime_error("unsupported xperf stack report: missing " + std::string(id));
    const auto start = html.find("<table", anchor), end = html.find("</table>", start);
    if (start == std::string_view::npos || end == std::string_view::npos) throw std::runtime_error("truncated xperf table");
    html = html.substr(start, end - start);
    std::vector<std::vector<std::string>> rows;
    std::size_t position = 0;
    while ((position = html.find("<tr", position)) != std::string_view::npos) {
        const auto rowEnd = html.find("</tr>", position);
        if (rowEnd == std::string_view::npos) throw std::runtime_error("truncated xperf row");
        const auto row = html.substr(position, rowEnd - position);
        std::vector<std::string> cells;
        std::size_t field = 0;
        while ((field = row.find("<td", field)) != std::string_view::npos) {
            const auto begin = row.find('>', field), finish = row.find("</td>", begin);
            if (begin == std::string_view::npos || finish == std::string_view::npos) throw std::runtime_error("truncated xperf cell");
            cells.push_back(cellText(std::string(row.substr(begin + 1, finish - begin - 1))));
            field = finish + 5;
        }
        if (!cells.empty()) rows.push_back(std::move(cells));
        if (rows.size() > rowLimit) throw std::runtime_error("CPU report row count exceeds its configured limit");
        position = rowEnd + 5;
    }
    return rows;
}

std::vector<std::string> csvRow(std::string_view line)
{
    std::vector<std::string> fields;
    std::string field;
    bool quoted = false;
    for (std::size_t index = 0; index < line.size(); ++index) {
        const char ch = line[index];
        if (ch == '"') {
            if (quoted && index + 1 < line.size() && line[index + 1] == '"') {
                field.push_back('"');
                ++index;
            } else {
                quoted = !quoted;
            }
        } else if (ch == ',' && !quoted) {
            fields.emplace_back(trim(field));
            field.clear();
        } else {
            field.push_back(ch);
        }
    }
    if (quoted) throw std::runtime_error("invalid quoted xperf process report");
    fields.emplace_back(trim(field));
    return fields;
}

std::vector<std::uint32_t> parseThreadIds(std::string_view report, std::uint64_t pid)
{
    const auto lines = splitLines(report);
    if (lines.size() < 2) throw std::runtime_error("missing xperf process/thread report");
    const auto header = csvRow(lines[1]);
    auto column = [&](std::string_view name) {
        const auto found = std::find(header.begin(), header.end(), name);
        if (found == header.end()) throw std::runtime_error("unsupported xperf process/thread report columns");
        return static_cast<std::size_t>(found - header.begin());
    };
    const auto kindColumn = column("Thread");
    const auto processColumn = column("Process Name ( PID)");
    const auto threadColumn = column("ThreadID");
    std::set<std::uint32_t> unique;
    for (std::size_t index = 2; index < lines.size(); ++index) {
        if (trim(lines[index]).empty()) continue;
        const auto row = csvRow(lines[index]);
        if (row.size() <= kindColumn) throw std::runtime_error("unsupported xperf process/thread row shape");
        if (row[kindColumn] != "Thread") continue;
        if (row.size() != header.size()) throw std::runtime_error("unsupported xperf thread row shape");
        const auto open = row[processColumn].rfind('(');
        const auto close = row[processColumn].rfind(')');
        if (open == std::string::npos || close != row[processColumn].size() - 1 || close <= open + 1)
            throw std::runtime_error("invalid process identity in xperf thread report");
        if (number(std::string_view(row[processColumn]).substr(open + 1, close - open - 1)) != pid) continue;
        const auto tid = number(row[threadColumn]);
        if (tid == 0 || tid > std::numeric_limits<std::uint32_t>::max())
            throw std::runtime_error("invalid thread ID in xperf process report");
        unique.insert(static_cast<std::uint32_t>(tid));
        if (unique.size() > threadLimit) throw std::runtime_error("target thread count exceeds the CPU profile limit of 128");
    }
    if (unique.empty()) throw std::runtime_error("xperf process report contains no threads for the target PID");
    return { unique.begin(), unique.end() };
}

std::uint64_t counter(std::string_view text, std::string_view key)
{
    const auto begin = text.find(key);
    if (begin == std::string_view::npos || text.find(key, begin + key.size()) != std::string_view::npos)
        throw std::runtime_error("missing or repeated xperf loss counter");
    const auto colon = text.find(':', begin + key.size());
    if (colon == std::string_view::npos) throw std::runtime_error("invalid xperf loss counter");
    const auto end = text.find('\n', colon);
    return number(text.substr(colon + 1, end == std::string_view::npos ? end : end - colon - 1));
}

double samplePeriod(std::string_view text)
{
    std::optional<std::string_view> selected;
    for (std::string_view raw : splitLines(text)) {
        const auto line = trim(raw);
        if (line.starts_with("FreqZone,") && !trim(line.substr(9)).starts_with("StartTime,")) {
            if (selected) throw std::runtime_error("expected one measured CPU sampling period");
            selected = line.substr(9);
        }
    }
    if (!selected) throw std::runtime_error("missing measured CPU sampling period");
    auto row = *selected;
    for (int column = 0; column < 2; ++column) {
        const auto comma = row.find(',');
        if (comma == std::string_view::npos) throw std::runtime_error("invalid sampling-period row");
        row.remove_prefix(comma + 1);
    }
    row = trim(row.substr(0, row.find('\n')));
    double period = 0;
    const auto parsed = std::from_chars(row.data(), row.data() + row.size(), period);
    if (parsed.ec != std::errc{} || parsed.ptr != row.data() + row.size() || !std::isfinite(period) || period <= 0)
        throw std::runtime_error("invalid measured sampling period");
    return period;
}

struct CallEdge {
    std::string name;
    std::uint64_t hits = 0;
};

struct Function {
    std::string name, address;
    std::uint64_t self = 0, inclusive = 0;
    std::vector<CallEdge> callers, callees;
    std::optional<std::string> sourcePath;
    std::optional<std::uint64_t> sourceLine;
};

struct ThreadProfile {
    std::uint32_t id = 0;
    std::uint64_t hits = 0;
    std::vector<Function> functions;
};

struct LogicalProcessor {
    std::uint16_t group = 0;
    std::uint16_t number = 0;
};

struct NumaNode {
    std::uint32_t id = 0;
    std::vector<LogicalProcessor> processors;
    std::optional<std::uint64_t> availableMemoryBytes;
};

struct NumaTopology {
    bool complete = false;
    std::vector<NumaNode> nodes;
    std::string error;
};

struct CpuData {
    std::uint64_t hits = 0;
    std::vector<Function> functions;
    std::vector<ThreadProfile> threads;
    std::size_t callPathEdges = 0;
    bool callPathsComplete = false;
    std::string sourceError;
};

void writeFunction(JsonWriter& json, const Function& function)
{
    auto edges = [&](std::string_view key, const std::vector<CallEdge>& list) {
        json.key(key).beginArray();
        for (const CallEdge& edge : list)
            json.beginObject().key("name").string(edge.name).key("multiInclusiveHits").integer(edge.hits).endObject();
        json.endArray();
    };
    json.beginObject().key("name").string(function.name).key("address").string(function.address);
    json.key("selfHits").integer(function.self).key("inclusiveHits").integer(function.inclusive);
    edges("callers", function.callers);
    edges("callees", function.callees);
    json.key("sourcePath");
    if (function.sourcePath)
        json.string(*function.sourcePath);
    else
        json.null();
    json.key("sourceLine");
    if (function.sourceLine)
        json.integer(*function.sourceLine);
    else
        json.null();
    json.endObject();
}

// The profile document, one line. targetPath: UTF-8. targetExit: read only when targetComplete.
// failure: only its first 4096 bytes are kept. period: sampling period in microseconds, written to
// six decimals as before.
std::string reportJson(std::string_view targetPath, std::uint64_t targetPid, bool targetComplete, bool runningAtStop,
                       std::uint64_t targetExit, std::string_view reason, bool captureComplete, bool analysisComplete,
                       bool threadBreakdownComplete, bool callPathAnalysisComplete,
                       std::optional<std::uint64_t> eventsLost, std::optional<std::uint64_t> buffersLost,
                       std::optional<double> period, const CpuData& data, const NumaTopology& numa,
                       std::string_view failure)
{
    auto optionalCount = [](JsonWriter& json, std::optional<std::uint64_t> count) {
        if (count)
            json.integer(*count);
        else
            json.null();
    };
    JsonWriter json;
    json.beginObject().key("schemaVersion").integer(3).key("mode").string("cpu").key("targetPath").string(targetPath);
    json.key("targetPid").integer(targetPid).key("targetComplete").boolean(targetComplete);
    json.key("targetRunningAtTraceStop").boolean(runningAtStop).key("targetExitCode");
    if (targetComplete)
        json.integer(targetExit);
    else
        json.null();
    json.key("stopReason").string(reason).key("captureComplete").boolean(captureComplete);
    json.key("analysisComplete").boolean(analysisComplete).key("threadBreakdownComplete").boolean(threadBreakdownComplete);
    json.key("callPathAnalysisComplete").boolean(callPathAnalysisComplete).key("sourceLocationBasis").string("function-start");
    json.key("sourceError");
    if (data.sourceError.empty())
        json.null();
    else
        json.string(data.sourceError.substr(0, 4096));
    json.key("numaTopologyComplete").boolean(numa.complete).key("numaError");
    if (numa.error.empty())
        json.null();
    else
        json.string(numa.error.substr(0, 4096));
    json.key("numaNodes").beginArray();
    for (const NumaNode& node : numa.nodes) {
        json.beginObject().key("id").integer(node.id).key("processors").beginArray();
        for (const LogicalProcessor& processor : node.processors)
            json.beginObject().key("group").integer(processor.group).key("number").integer(processor.number).endObject();
        json.endArray().key("availableMemoryBytes");
        if (node.availableMemoryBytes)
            json.integer(*node.availableMemoryBytes);
        else
            json.null();
        json.endObject();
    }
    json.endArray();
    json.key("eventsLost");
    optionalCount(json, eventsLost);
    json.key("buffersLost");
    optionalCount(json, buffersLost);
    json.key("samplePeriodUs");
    if (period)
        json.number(*period, 6);
    else
        json.null();
    json.key("stackHits").integer(data.hits).key("error");
    if (failure.empty())
        json.null();
    else
        json.string(failure.substr(0, 4096));
    json.key("functions").beginArray();
    for (const Function& function : data.functions)
        writeFunction(json, function);
    json.endArray().key("threads").beginArray();
    for (const ThreadProfile& thread : data.threads) {
        json.beginObject().key("threadId").integer(thread.id).key("stackHits").integer(thread.hits).key("functions").beginArray();
        for (const Function& function : thread.functions)
            writeFunction(json, function);
        json.endArray().endObject();
    }
    json.endArray().endObject();
    return json.text() + "\n";
}

CpuData parseStacks(std::string_view html, std::uint64_t pid, std::optional<std::uint32_t> tid = std::nullopt)
{
    if (html.size() > reportLimit) throw std::runtime_error("xperf stack report exceeds 16 MiB");
    CpuData data;
    unsigned int matches = 0;
    for (const auto& row : table(html, "TblP"))
        if (row.size() == 4 && row[1] == std::to_string(pid)) {
            ++matches;
            data.hits = number(row[2]);
        }
    if (matches == 0 && tid) return data;
    if (matches != 1) throw std::runtime_error("no unique target PID with sampled CPU stacks");
    if (data.hits == 0 && tid) return data;
    if (data.hits == 0) throw std::runtime_error("no unique target PID with sampled CPU stacks");
    std::uint64_t total = 0;
    std::set<std::pair<std::string, std::string>> identities;
    for (const auto& row : table(html, "TblSI")) {
        if (row.size() != 7 || row[0].empty() || row[4].empty()) throw std::runtime_error("unsupported xperf function row shape");
        Function function;
        function.name = row[0];
        function.address = row[4];
        function.self = number(row[3]);
        function.inclusive = number(row[1]);
        if (function.self > function.inclusive || function.inclusive > data.hits ||
            function.self > safeInteger - total || !identities.emplace(function.name, function.address).second)
            throw std::runtime_error("inconsistent or duplicated CPU function weights");
        total += function.self;
        data.functions.push_back(std::move(function));
    }
    if (total != data.hits) throw std::runtime_error("CPU self weights do not match sampled-stack total");
    auto canonical = [](std::string value) {
        for (std::size_t offset = 0; (offset = value.find(" !", offset)) != std::string::npos;)
            value.erase(offset, 1);
        for (std::size_t offset = 0; (offset = value.find("! ", offset)) != std::string::npos;)
            value.erase(offset + 1, 1);
        return value;
    };
    std::map<std::pair<std::string, std::string>, std::size_t> canonicalIndex;
    for (std::size_t index = 0; index < data.functions.size(); ++index) {
        const auto& function = data.functions[index];
        canonicalIndex.emplace(std::make_pair(canonical(function.name), function.address), index);
    }
    std::optional<std::size_t> currentFunction;
    std::size_t functionGroups = 0;
    const auto butterflyRows = table(html, "TblSN", 50000);
    for (const auto& row : butterflyRows) {
        if (row.size() == 8) {
            const auto found = canonicalIndex.find({ canonical(row[0]), row[5] });
            if (found == canonicalIndex.end())
                throw std::runtime_error("xperf butterfly function is missing from the inclusive function table");
            currentFunction = found->second;
            ++functionGroups;
            continue;
        }
        if (row.size() != 4) throw std::runtime_error("unsupported xperf butterfly call-path row shape");
        if (row[0] == "***itself***") {
            if (!currentFunction) throw std::runtime_error("xperf butterfly self row has no function group");
            continue;
        }
        const bool caller = row[0].starts_with("<--");
        const bool callee = row[0].starts_with("-->");
        if (!caller && !callee) throw std::runtime_error("unsupported xperf butterfly edge direction");
        if (!currentFunction) throw std::runtime_error("xperf butterfly edge has no function group");
        std::string name = std::string(trim(std::string_view(row[0]).substr(3)));
        const auto hits = number(row[1]);
        if (name.empty() || data.callPathEdges >= callPathLimit)
            throw std::runtime_error("invalid or excessive xperf butterfly call-path edge");
        auto& edges = caller ? data.functions[*currentFunction].callers : data.functions[*currentFunction].callees;
        edges.push_back({ std::move(name), hits });
        ++data.callPathEdges;
    }
    if (functionGroups == 0) throw std::runtime_error("xperf butterfly report contains no function groups");
    data.callPathsComplete = true;
    return data;
}

struct SampledFrame {
    std::string name;
    std::string address;
    std::optional<std::string> sourcePath;
    std::optional<std::uint64_t> sourceLine;
};

struct RawStackSample {
    std::uint32_t threadId = 0;
    std::vector<SampledFrame> frames; // index 0 = leaf (self), index N-1 = root
};

// The hardware counters `--counter` samples: the option's name, the Windows profile source that
// counts it (by the name TraceQueryInformation lists; only sources seen to deliver samples, so an
// AMD `Ryzen AI MAX+ PRO 395`, whose CacheMisses and DcacheMisses gave none, has no source for
// llc-misses), and the Linux PERF_TYPE_HARDWARE event, by the perf tool's name and its
// PERF_COUNT_HW_* number (checked against linux/perf_event.h there).
// windowsBias: the report's note on how far Windows counts of the kind read from the code's own
// events on an i5-1035G4 (README "Hardware counters"); empty for rare events, whose samples come
// too seldom for their handling to add much (reasoned; mispredictions read within 0.4%).
// linuxVendor: the CPUID vendor on whose processors linuxEvent counts the kind; empty for every
// vendor. Linux's cache-misses is Intel's last-level miss event, but an L2 miss event on every AMD
// Zen (README "Hardware counters").
struct CounterKind {
    std::string_view name;
    std::string_view windowsSource;
    std::string_view windowsFallback; // counted instead where windowsSource is not listed; empty for none
    std::string_view linuxEvent;
    std::uint64_t linuxConfig;
    std::string_view windowsBias;
    std::string_view linuxVendor = {};
};
constexpr std::array<CounterKind, 4> counterKinds{ {
    { "llc-misses", "LLCMisses", "", "cache-misses", 3, "", "GenuineIntel" },
    { "branch-mispredictions", "BranchMispredictions", "", "branch-misses", 5, "" },
    { "cycles", "UnhaltedCoreCycles", "TotalCycles", "cycles", 0,
      "cycles include the kernel's handling of each sample and are not exact: on an i5-1035G4 a dot product read up to about "
      "15% low or high and a chain of dependent adds 0 to 13% high, varying run to run, higher when the machine was busy; not "
      "corrected" },
    { "instructions", "InstructionRetired", "", "instructions", 1,
      "instructions include the kernel's handling of each sample: on an i5-1035G4 they read 0.1 to 1.2% high (a dot product "
      "and a chain of dependent adds); not corrected" },
} };

// The end of an error refusing one --counter: "; use --counter a, b or c", naming the --counter
// names in usable, or ", nor for any other --counter" when usable is empty.
std::string useInstead(const std::vector<std::string_view>& usable)
{
    if (usable.empty()) return ", nor for any other --counter";
    std::string text = "; use --counter ";
    for (std::size_t i = 0; i < usable.size(); ++i) {
        if (i != 0) text += i + 1 == usable.size() ? " or " : ", ";
        text += usable[i];
    }
    return text;
}

// The error refusing --counter kind on Linux, on a processor whose CPUID vendor is vendor (empty
// off x86-64), naming the --counter names it has events for; empty when it has one for kind.
std::string linuxCounterRefusal(const CounterKind& kind, std::string_view vendor)
{
    const auto counts = [&](const CounterKind& k) { return k.linuxVendor.empty() || k.linuxVendor == vendor; };
    if (counts(kind)) return "";
    std::vector<std::string_view> usable;
    for (const CounterKind& other : counterKinds)
        if (counts(other)) usable.push_back(other.name);
    return "this " + std::string(vendor.empty() ? "non-x86-64" : vendor) + " machine has no perf event for --counter " +
           std::string(kind.name) + ": perf's " + std::string(kind.linuxEvent) + " event counts them on " +
           std::string(kind.linuxVendor) + " processors" + useInstead(usable);
}

struct SampleChildOptions {
    std::uint64_t intervalMs = 2;
    std::uint64_t durationMs = 10000;
    std::size_t top = 25;
    std::size_t maxDepth = 64;
    bool text = false;
    bool wall = false;
    bool keepRunning = false;
    bool cancelStdin = false;
    std::optional<std::string> outPath;
    std::optional<std::string> childLogPath;
    std::vector<std::string> symbolDirs;
    std::optional<std::size_t> counter; // index in counterKinds: sample this counter instead of stacks
    std::string executable;
    std::vector<std::string> arguments;
};

std::string boundCpuText(std::string value)
{
    for (char& ch : value)
        if (ch == '\0') ch = '?';
    if (value.size() > maxCpuTextLength) value.resize(maxCpuTextLength);
    if (value.empty()) value = "unknown";
    return value;
}

std::string formatHexAddress(std::uint64_t value)
{
    std::ostringstream stream;
    stream << "0x" << std::hex << value;
    return stream.str();
}

SampleChildOptions parseSampleChildArgs(std::span<const std::string_view> args)
{
    if (args.empty() || args[0] != "--sample-child")
        throw std::runtime_error("expected --sample-child [options] -- executable [args...]");
    SampleChildOptions options;
    bool intervalSeen = false, durationSeen = false, topSeen = false, maxDepthSeen = false;
    std::size_t index = 1;
    for (; index < args.size() && args[index] != "--"; ++index) {
        const std::string_view arg = args[index];
        auto needValue = [&](std::string_view flag) -> std::string_view {
            if (index + 1 >= args.size() || args[index + 1] == "--")
                throw std::runtime_error("missing value for " + std::string(flag));
            return args[++index];
        };
        if (arg == "--interval-ms" && !intervalSeen) {
            const auto value = number(needValue(arg));
            if (value < 1 || value > 1000) throw std::runtime_error("--interval-ms must be 1..1000");
            options.intervalMs = value;
            intervalSeen = true;
        } else if (arg == "--duration-ms" && !durationSeen) {
            const auto value = number(needValue(arg));
            if (value < 10 || value > 600000) throw std::runtime_error("--duration-ms must be 10..600000");
            options.durationMs = value;
            durationSeen = true;
        } else if (arg == "--top" && !topSeen) {
            const auto value = number(needValue(arg));
            if (value < 1 || value > 1000) throw std::runtime_error("--top must be 1..1000");
            options.top = static_cast<std::size_t>(value);
            topSeen = true;
        } else if (arg == "--max-depth" && !maxDepthSeen) {
            const auto value = number(needValue(arg));
            if (value < 4 || value > 256) throw std::runtime_error("--max-depth must be 4..256");
            options.maxDepth = static_cast<std::size_t>(value);
            maxDepthSeen = true;
        } else if (arg == "--text" && !options.text) {
            options.text = true;
        } else if (arg == "--wall" && !options.wall) {
            options.wall = true;
        } else if (arg == "--keep-running" && !options.keepRunning) {
            options.keepRunning = true;
        } else if (arg == "--cancel-stdin" && !options.cancelStdin) {
            options.cancelStdin = true;
        } else if (arg == "--out" && !options.outPath) {
            const auto value = needValue(arg);
            if (value.empty()) throw std::runtime_error("--out path must not be empty");
            options.outPath = std::string(value);
        } else if (arg == "--child-log" && !options.childLogPath) {
            const auto value = needValue(arg);
            if (value.empty()) throw std::runtime_error("--child-log path must not be empty");
            options.childLogPath = std::string(value);
        } else if (arg == "--symbols") {
            const auto value = needValue(arg);
            if (value.empty()) throw std::runtime_error("--symbols directory must not be empty");
            options.symbolDirs.emplace_back(value);
        } else if (arg == "--counter") {
            // Two counters at once count each other's interrupt handling: see the README.
            if (options.counter)
                throw std::runtime_error("one --counter per run: two counters sampled together count each other's interrupts");
            const std::string_view name = needValue(arg);
            const auto kind = std::ranges::find(counterKinds, name, &CounterKind::name);
            if (kind == counterKinds.end())
                throw std::runtime_error("unknown --counter " + std::string(name) +
                                         "; use llc-misses, branch-mispredictions, cycles or instructions");
            options.counter = static_cast<std::size_t>(kind - counterKinds.begin());
        } else {
            throw std::runtime_error("unknown or repeated --sample-child option: " + std::string(arg));
        }
    }
    if (options.counter && (intervalSeen || maxDepthSeen || options.wall || !options.symbolDirs.empty()))
        throw std::runtime_error("--interval-ms, --max-depth, --wall and --symbols are for stack sampling, not --counter");
    if (index >= args.size() || args[index] != "--" || index + 1 >= args.size())
        throw std::runtime_error("--sample-child requires -- executable [arguments...]");
    options.executable = std::string(args[index + 1]);
    if (options.executable.empty()) throw std::runtime_error("--sample-child executable must not be empty");
    for (std::size_t argIndex = index + 2; argIndex < args.size(); ++argIndex)
        options.arguments.emplace_back(args[argIndex]);
    return options;
}

CpuData aggregateSamples(const std::vector<RawStackSample>& samples)
{
    struct FunctionAccum {
        std::uint64_t self = 0;
        std::uint64_t inclusive = 0;
        std::map<std::string, std::uint64_t> callers;
        std::map<std::string, std::uint64_t> callees;
        std::optional<std::string> sourcePath;
        std::optional<std::uint64_t> sourceLine;
    };
    using FunctionKey = std::pair<std::string, std::string>;
    struct ThreadAccum {
        std::uint64_t hits = 0;
        std::map<FunctionKey, FunctionAccum> functions;
    };

    std::map<std::uint32_t, ThreadAccum> byThread;
    for (const RawStackSample& sample : samples) {
        if (sample.threadId == 0 || sample.frames.empty()) continue;
        auto it = byThread.find(sample.threadId);
        if (it == byThread.end()) {
            if (byThread.size() >= threadLimit) continue;
            it = byThread.try_emplace(sample.threadId).first;
        }
        ThreadAccum& thread = it->second;
        ++thread.hits;

        std::vector<FunctionKey> keys;
        keys.reserve(sample.frames.size());
        for (const SampledFrame& frame : sample.frames) {
            keys.emplace_back(boundCpuText(frame.name), boundCpuText(frame.address));
        }

        // Self hit goes strictly to the leaf frame (index 0).
        auto& leaf = thread.functions[keys[0]];
        ++leaf.self;

        // Inclusive hit counts once per unique (name, address) in the stack so recursion never
        // causes inclusiveHits > stackHits.
        std::set<FunctionKey> seenInSample;
        for (std::size_t i = 0; i < sample.frames.size(); ++i) {
            const FunctionKey& key = keys[i];
            auto& entry = thread.functions[key];
            if (!entry.sourcePath && sample.frames[i].sourcePath && sample.frames[i].sourceLine &&
                *sample.frames[i].sourceLine > 0) {
                entry.sourcePath = boundCpuText(*sample.frames[i].sourcePath);
                entry.sourceLine = sample.frames[i].sourceLine;
            }
            if (seenInSample.insert(key).second) {
                ++entry.inclusive;
            }
            if (i + 1 < sample.frames.size()) {
                ++entry.callers[keys[i + 1].first];
                ++thread.functions[keys[i + 1]].callees[key.first];
            }
        }
    }

    auto buildEdges = [](const std::map<std::string, std::uint64_t>& map, std::size_t& remainingBudget) {
        std::vector<CallEdge> list;
        list.reserve(map.size());
        for (const auto& [name, hits] : map) list.push_back({ name, hits });
        std::sort(list.begin(), list.end(), [](const CallEdge& left, const CallEdge& right) {
            if (left.hits != right.hits) return left.hits > right.hits;
            return left.name < right.name;
        });
        if (list.size() > remainingBudget) list.resize(remainingBudget);
        remainingBudget -= list.size();
        return list;
    };

    auto buildFunctions = [&](const std::map<FunctionKey, FunctionAccum>& map, std::size_t& edgeBudget) {
        std::vector<Function> list;
        list.reserve(map.size());
        for (const auto& [key, acc] : map) {
            Function fn;
            fn.name = key.first;
            fn.address = key.second;
            fn.self = acc.self;
            fn.inclusive = acc.inclusive;
            fn.sourcePath = acc.sourcePath;
            fn.sourceLine = acc.sourceLine;
            fn.callers = buildEdges(acc.callers, edgeBudget);
            fn.callees = buildEdges(acc.callees, edgeBudget);
            list.push_back(std::move(fn));
        }
        std::sort(list.begin(), list.end(), [](const Function& left, const Function& right) {
            if (left.self != right.self) return left.self > right.self;
            if (left.inclusive != right.inclusive) return left.inclusive > right.inclusive;
            if (left.name != right.name) return left.name < right.name;
            return left.address < right.address;
        });
        return list;
    };

    // Derive process totals strictly by summing per-thread tables so process and thread totals
    // agree exactly on every (name, address) identity.
    std::map<FunctionKey, FunctionAccum> processFunctions;
    CpuData data;
    for (const auto& [tid, thread] : byThread) {
        data.hits += thread.hits;
        for (const auto& [key, acc] : thread.functions) {
            auto& total = processFunctions[key];
            total.self += acc.self;
            total.inclusive += acc.inclusive;
            if (!total.sourcePath && acc.sourcePath && acc.sourceLine) {
                total.sourcePath = acc.sourcePath;
                total.sourceLine = acc.sourceLine;
            }
            for (const auto& [caller, hits] : acc.callers) total.callers[caller] += hits;
            for (const auto& [callee, hits] : acc.callees) total.callees[callee] += hits;
        }
    }

    if (processFunctions.size() > callPathLimit)
        throw std::runtime_error("sampled CPU functions exceed the 10000-function report limit");

    std::size_t edgeBudget = threadCallPathLimit;
    data.functions = buildFunctions(processFunctions, edgeBudget);

    std::size_t totalRows = data.functions.size();
    for (const auto& [tid, thread] : byThread) {
        if (thread.functions.size() > callPathLimit || thread.functions.size() > reportFunctionRowLimit - totalRows)
            throw std::runtime_error("sampled CPU per-thread functions exceed report limits");
        totalRows += thread.functions.size();
        ThreadProfile profile;
        profile.id = tid;
        profile.hits = thread.hits;
        profile.functions = buildFunctions(thread.functions, edgeBudget);
        data.threads.push_back(std::move(profile));
    }
    std::sort(data.threads.begin(), data.threads.end(), [](const ThreadProfile& left, const ThreadProfile& right) {
        if (left.hits != right.hits) return left.hits > right.hits;
        return left.id < right.id;
    });

    bool anySource = false;
    for (const Function& fn : data.functions) {
        if (fn.sourcePath) {
            anySource = true;
            break;
        }
    }
    if (data.hits > 0 && !anySource)
        data.sourceError = "No local debug symbols provided source lines for sampled functions.";

    data.callPathEdges = threadCallPathLimit - edgeBudget;
    data.callPathsComplete = data.hits > 0;
    return data;
}

// The last component of a Windows or POSIX path.
std::string fileNameOf(std::string_view path)
{
    const auto slash = path.find_last_of("\\/");
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

std::string shortSourceTag(const Function& fn)
{
    if (!fn.sourcePath || !fn.sourceLine) return {};
    return "  [" + fileNameOf(*fn.sourcePath) + ":" + std::to_string(*fn.sourceLine) + "]";
}

std::string formatSampledCpuText(std::string_view targetPath, std::uint64_t targetPid, bool targetComplete,
                                 std::uint64_t targetExit, std::string_view stopReason, std::optional<double> periodUs,
                                 double elapsedMs, bool wallMode, std::size_t topN, const CpuData& data,
                                 std::string_view failure)
{
    std::ostringstream out;
    out << "Target: " << targetPath << " (PID " << targetPid << ") — ";
    if (targetComplete)
        out << "exited (code " << targetExit << ")\n";
    else
        out << "stopped (" << stopReason << ")\n";

    out << "Samples: " << data.hits << " across " << data.threads.size() << " thread"
        << (data.threads.size() == 1 ? "" : "s");
    if (periodUs) {
        out << " (avg period " << std::fixed << std::setprecision(2) << (*periodUs / 1000.0) << " ms";
        out << ", elapsed " << std::fixed << std::setprecision(0) << elapsedMs << " ms, mode: "
            << (wallMode ? "wall" : "cpu") << ")\n";
    } else {
        out << " (elapsed " << std::fixed << std::setprecision(0) << elapsedMs << " ms, mode: "
            << (wallMode ? "wall" : "cpu") << ")\n";
    }
    if (!failure.empty()) out << "Error: " << failure << "\n";
    if (data.hits == 0) {
        out << "No stack samples were collected.\n";
        return out.str();
    }

    const double total = static_cast<double>(data.hits);
    auto pct = [&](std::uint64_t hits) {
        std::ostringstream s;
        s << std::fixed << std::setprecision(1) << std::setw(5) << (100.0 * static_cast<double>(hits) / total) << "%";
        return s.str();
    };

    out << "\nTop functions (by self hits):\n";
    out << "   Self%    Self   Incl%    Incl  Function\n";
    std::size_t shownSelf = 0;
    for (const Function& fn : data.functions) {
        if (fn.self == 0) continue;
        if (shownSelf++ >= topN) break;
        out << "  " << pct(fn.self) << "  " << std::setw(6) << fn.self << "  "
            << pct(fn.inclusive) << "  " << std::setw(6) << fn.inclusive << "  "
            << fn.name << shortSourceTag(fn) << "\n";
    }

    std::vector<const Function*> byInclusive;
    byInclusive.reserve(data.functions.size());
    for (const Function& fn : data.functions) byInclusive.push_back(&fn);
    std::sort(byInclusive.begin(), byInclusive.end(), [](const Function* left, const Function* right) {
        if (left->inclusive != right->inclusive) return left->inclusive > right->inclusive;
        if (left->self != right->self) return left->self > right->self;
        return left->name < right->name;
    });

    out << "\nTop functions (by inclusive hits):\n";
    out << "   Incl%    Incl   Self%    Self  Function\n";
    const std::size_t inclLimit = std::min(topN, byInclusive.size());
    for (std::size_t i = 0; i < inclLimit; ++i) {
        const Function& fn = *byInclusive[i];
        out << "  " << pct(fn.inclusive) << "  " << std::setw(6) << fn.inclusive << "  "
            << pct(fn.self) << "  " << std::setw(6) << fn.self << "  "
            << fn.name << shortSourceTag(fn) << "\n";
        if (!fn.callers.empty()) {
            out << "    callers: ";
            const std::size_t count = std::min<std::size_t>(3, fn.callers.size());
            for (std::size_t j = 0; j < count; ++j) {
                if (j) out << ", ";
                out << fn.callers[j].name << " (" << fn.callers[j].hits << ")";
            }
            out << "\n";
        }
        if (!fn.callees.empty()) {
            out << "    callees: ";
            const std::size_t count = std::min<std::size_t>(3, fn.callees.size());
            for (std::size_t j = 0; j < count; ++j) {
                if (j) out << ", ";
                out << fn.callees[j].name << " (" << fn.callees[j].hits << ")";
            }
            out << "\n";
        }
    }

    out << "\nThreads (" << data.threads.size() << "):\n";
    for (const ThreadProfile& thread : data.threads) {
        out << "  TID " << thread.id << ": " << thread.hits << " samples ("
            << std::fixed << std::setprecision(1) << (100.0 * static_cast<double>(thread.hits) / total) << "%)";
        for (const Function& fn : thread.functions) {
            if (fn.self > 0) {
                out << " — top: " << fn.name << " (" << fn.self << ")";
                break;
            }
        }
        out << "\n";
    }
    if (!data.sourceError.empty()) out << "\nNote: " << data.sourceError << "\n";
    return out.str();
}

// --- Hardware counters (--counter) ---

// The number of 2^shift-byte buckets that cover bytes bytes. A Windows profile's bucket b counts
// the samples taken at addresses from base + b * 2^shift up to the next bucket's.
std::size_t bucketCount(std::uint64_t bytes, unsigned shift)
{
    return static_cast<std::size_t>((bytes >> shift) + ((bytes & ((std::uint64_t{ 1 } << shift) - 1)) != 0));
}

// Each sampled bucket of buckets, by its first byte's offset from the profile's base, with its
// samples; ascending.
std::vector<std::pair<std::uint64_t, std::uint64_t>> sampledBuckets(std::span<const std::uint32_t> buckets, unsigned shift)
{
    std::vector<std::pair<std::uint64_t, std::uint64_t>> sampled;
    for (std::size_t b = 0; b < buckets.size(); ++b)
        if (buckets[b] != 0) sampled.emplace_back(static_cast<std::uint64_t>(b) << shift, buckets[b]);
    return sampled;
}

// The samples a counter run took in one module, and where they are. counts: each sampled offset (an
// address minus the module's load address on Windows, an ELF virtual address on Linux) with its
// samples, ascending. where: locateCode's location of each, empty when error says why the symbols
// could not be read. starts: the location of the first byte of each function holding a sample, by
// its offset.
struct ModuleSamples {
    std::string path; // UTF-8
    std::vector<std::pair<std::uint64_t, std::uint64_t>> counts;
    std::vector<CodeLocation> where;
    std::map<std::uint64_t, CodeLocation> starts;
    std::string error;
};

// One row of a counter profile and the samples taken in it: a function, at the offset and first
// line of its code, or a source line, with the function its code comes from (the inlined one, for
// inlined code). function: module!name, or the module alone where its symbols name nothing.
struct CounterRow {
    std::string function;
    std::optional<std::uint64_t> offset; // a function's first byte in its module; none for lines
    std::string file;                    // empty when the symbols give no line
    std::uint32_t line = 0;
    std::uint64_t samples = 0;
};

struct CounterTables {
    std::uint64_t samples = 0;                // in the modules; each table's rows add up to it
    std::vector<CounterRow> functions, lines; // most samples first
};

// Sums each module's samples per function (the function whose machine code was running, so code
// inlined into it counts as its own, as in the stack sampler) and per source line (the innermost
// inlined frame's).
CounterTables tabulate(std::span<const ModuleSamples> modules)
{
    using Key = std::tuple<std::string, std::optional<std::uint64_t>, std::string, std::uint32_t>;
    std::map<Key, std::uint64_t> functions, lines;
    CounterTables tables;
    for (const ModuleSamples& module : modules) {
        const std::string name = fileNameOf(module.path);
        for (std::size_t i = 0; i < module.counts.size(); ++i) {
            const std::uint64_t samples = module.counts[i].second;
            tables.samples += samples;
            const CodeLocation* where = i < module.where.size() ? &module.where[i] : nullptr;
            if (where == nullptr || where->outer.empty()) {
                functions[{ name, std::nullopt, "", 0 }] += samples;
            } else {
                const auto start = module.starts.find(where->outerOffset);
                const bool known = start != module.starts.end();
                functions[{ name + "!" + where->outer, where->outerOffset, known ? start->second.file : "",
                            known ? start->second.line : 0 }] += samples;
            }
            if (where == nullptr || where->function.empty())
                lines[{ name, std::nullopt, where != nullptr ? where->file : "", where != nullptr ? where->line : 0 }] += samples;
            else
                lines[{ name + "!" + where->function, std::nullopt, where->file, where->line }] += samples;
        }
    }
    auto rows = [](const std::map<Key, std::uint64_t>& sums) {
        std::vector<CounterRow> list;
        for (const auto& [key, samples] : sums)
            list.push_back({ std::get<0>(key), std::get<1>(key), std::get<2>(key), std::get<3>(key), samples });
        std::ranges::stable_sort(list, std::greater{}, &CounterRow::samples);
        return list;
    };
    tables.functions = rows(functions);
    tables.lines = rows(lines);
    return tables;
}

// Fills each sampled module's locations from its symbols through locateCode: where for its sampled
// offsets and starts for the functions holding them; or error, the reason they could not be read.
void locateModules(std::vector<ModuleSamples>& modules)
{
    for (ModuleSamples& module : modules) {
        if (module.counts.empty()) continue;
        std::vector<std::uint64_t> offsets;
        for (const auto& [offset, samples] : module.counts) offsets.push_back(offset);
        auto located = locateCode(module.path, offsets);
        if (!located) {
            module.error = located.error();
            continue;
        }
        module.where = std::move(*located);
        std::vector<std::uint64_t> starts;
        for (const CodeLocation& where : module.where)
            if (!where.outer.empty()) starts.push_back(where.outerOffset);
        std::ranges::sort(starts);
        starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
        if (const auto first = locateCode(module.path, starts))
            for (std::size_t i = 0; i < starts.size(); ++i) module.starts.emplace(starts[i], (*first)[i]);
    }
}

// How often a counter run looks at its target: on Windows to profile the modules it loaded since,
// whose samples until then count only outside the modules; on Linux to empty the ring buffers.
constexpr unsigned counterPollMs = 10;

// The records perf_event_open's ring buffers hold, as a counter run reads them (linux/perf_event.h;
// the numbers and layouts are the kernel's ABI, checked against its header on Linux). Each sample
// carries PERF_SAMPLE_IP then PERF_SAMPLE_TID: its address, then its process and thread.
constexpr std::uint32_t perfRecordMmap = 1, perfRecordLost = 2, perfRecordThrottle = 5, perfRecordSample = 9;

// An executable mapping of a file, from a PERF_RECORD_MMAP: process pid maps length bytes of path,
// from fileOffset on, at address.
struct PerfMapping {
    std::uint32_t pid = 0;
    std::uint64_t address = 0, length = 0, fileOffset = 0;
    std::string path;
};

struct PerfRecords {
    std::map<std::pair<std::uint32_t, std::uint64_t>, std::uint64_t> samples; // by process and address
    std::vector<PerfMapping> mappings;                                         // in the order read
    std::uint64_t lost = 0;      // samples the kernel dropped, its ring buffer full
    std::uint64_t throttled = 0; // times the kernel stopped sampling for a while, too many interrupts
};

// Adds the records in a ring buffer's data area, from position tail up to head, to records.
// Positions count the bytes written since the ring began, so a record that runs past the area's end
// continues at its start. data: the data area, whose size is a power of two. Throws a named error
// for a record too short for its kind or running past head.
void readPerfRecords(std::span<const unsigned char> data, std::uint64_t tail, std::uint64_t head, PerfRecords& records)
{
    std::vector<unsigned char> record;
    auto copy = [&](std::uint64_t at, std::size_t bytes) {
        record.resize(bytes);
        for (std::size_t i = 0; i < bytes; ++i) record[i] = data[static_cast<std::size_t>((at + i) & (data.size() - 1))];
    };
    auto u64 = [&](std::size_t at) {
        std::uint64_t value = 0;
        std::memcpy(&value, record.data() + at, sizeof(value));
        return value;
    };
    auto u32 = [&](std::size_t at) {
        std::uint32_t value = 0;
        std::memcpy(&value, record.data() + at, sizeof(value));
        return value;
    };
    while (tail < head) {
        copy(tail, 8);
        const std::uint32_t type = u32(0);
        const std::uint32_t size = u32(4) >> 16; // the header's misc and size fields, 16 bits each
        if (size < 8 || size > head - tail)
            throw std::runtime_error("perf ring buffer: a record of " + std::to_string(size) + " bytes at position " +
                                     std::to_string(tail) + " does not fit the data written");
        copy(tail, size);
        auto need = [&](std::size_t bytes, std::string_view kind) {
            if (size < 8 + bytes)
                throw std::runtime_error("perf ring buffer: a " + std::string(kind) + " record of " + std::to_string(size) + " bytes");
        };
        if (type == perfRecordSample) {
            need(16, "sample");
            ++records.samples[{ u32(16), u64(8) }];
        } else if (type == perfRecordMmap) {
            need(33, "mapping");
            PerfMapping mapping{ u32(8), u64(16), u64(24), u64(32), "" };
            const auto* name = reinterpret_cast<const char*>(record.data() + 40);
            mapping.path.assign(name, strnlen(name, size - 40));
            records.mappings.push_back(std::move(mapping));
        } else if (type == perfRecordLost) {
            need(16, "lost");
            records.lost += u64(16);
        } else if (type == perfRecordThrottle) {
            ++records.throttled;
        }
        tail += size;
    }
}

// The samples of process pid in records, counted per mapped file and offset in it. The mapping that
// holds a sample's address (the last read, when several do) gives the file, and the offset
// fileOffset + (address - mapping address). Samples in no file mapping (anonymous code, the vDSO)
// are counted in outside; other processes' samples are left out.
std::map<std::string, std::map<std::uint64_t, std::uint64_t>> samplesByFile(const PerfRecords& records, std::uint32_t pid,
                                                                            std::uint64_t& outside)
{
    std::map<std::string, std::map<std::uint64_t, std::uint64_t>> files;
    for (const auto& [where, samples] : records.samples) {
        const auto [process, address] = where;
        if (process != pid) continue;
        const PerfMapping* found = nullptr;
        for (auto it = records.mappings.rbegin(); it != records.mappings.rend() && found == nullptr; ++it)
            if (it->pid == pid && address >= it->address && address - it->address < it->length) found = &*it;
        // perf names anonymous executable memory "//anon"; a file is an absolute path.
        if (found == nullptr || !found->path.starts_with('/') || found->path.starts_with("//")) {
            outside += samples;
            continue;
        }
        files[found->path][found->fileOffset + (address - found->address)] += samples;
    }
    return files;
}

// Whether virtualization-based security runs, and memory integrity (hypervisor-enforced code
// integrity, HVCI) with it, as Windows tells an unelevated process. Both none off Windows, and when
// Windows does not say, error then saying why.
struct VirtualizationState {
    std::optional<bool> running, memoryIntegrity;
    std::string error;
};

// A counter run as the report gives it.
struct CounterRun {
    std::string target; // UTF-8
    std::uint64_t pid = 0;
    bool complete = false;      // the target exited; exitCode is its code
    bool runningAtStop = false; // the target still ran when sampling stopped
    std::uint64_t exitCode = 0;
    std::string reason = "error"; // why sampling stopped: exited, duration, cancelled or error
    double elapsedMs = 0;
    std::size_t kind = 0;      // index in counterKinds
    std::string source;        // the platform's name for the counter
    std::uint64_t interval = 0; // events per sample
    unsigned bucketBytes = 1;   // a sample's address is known to within this many bytes
    std::uint64_t samples = 0;  // every user-mode sample of the target, in a profiled module or not
    std::uint64_t outside = 0;  // of samples, those in no profiled module
    std::uint64_t lost = 0;     // samples the kernel dropped
    std::string bias;           // how far the counts may be from the target's own events; empty if no gap is known
    std::optional<double> userCpuMs; // the target's user-mode CPU time, from its process times; none if not read
    double userCpuTickMs = 0;        // the unit Windows' process times count in, its clock tick; 0 on Linux
    std::optional<double> clockHz;   // the processor's nominal clock as the OS reports it; none where it gives none
    VirtualizationState virtualization;
    std::vector<ModuleSamples> modules;
    CounterTables tables;
    std::string failure;
};

// The samples counterKinds[run.kind] should give from userCpuMs of the target's user CPU time at
// clockShare of the nominal clock: for `cycles` alone, the one count time bounds (cycles are time
// times clock); none for the others, and without a clock.
std::optional<double> samplesFor(const CounterRun& run, double userCpuMs, double clockShare)
{
    if (counterKinds[run.kind].name != "cycles" || !run.clockHz || run.interval == 0) return std::nullopt;
    return userCpuMs / 1000 * *run.clockHz * clockShare / static_cast<double>(run.interval);
}

// The fewest samples a run's facts allow, none where samplesFor has none: from a tick less user CPU
// time (Windows charges a thread a whole tick at each clock interrupt that finds it running, so a
// thread that runs once without pause reads at most a tick high: reasoned), at a tenth of the
// nominal clock. `cycles` samples per sample expected at the nominal clock were 0.435 to 1.645 in 9
// runs on an i5-1035G4 sampling `forge spell --all` while other builds ran; an AMD `Ryzen AI MAX+
// PRO 395` ran at 0.64 to 1.70 of its nominal clock and lost 21% of its events to sampling, so
// about 0.51 to 1.34 there (reasoned; README "Hardware counters"). A tenth costs nothing at
// Windows' 15.625 ms ticks: two ticks still expect 36 samples at 1.5 GHz, so runs are judged from
// two ticks, as at half.
std::optional<double> fewestSamples(const CounterRun& run)
{
    if (!run.userCpuMs) return std::nullopt;
    return samplesFor(run, std::max(0.0, *run.userCpuMs - run.userCpuTickMs), 0.1);
}

// events as people read them: 167.7M, 98.3K, 512.
std::string eventsText(std::uint64_t events)
{
    const double value = static_cast<double>(events);
    char text[32];
    if (value >= 1e9)
        std::snprintf(text, sizeof text, "%.2fG", value / 1e9);
    else if (value >= 1e6)
        std::snprintf(text, sizeof text, "%.1fM", value / 1e6);
    else if (value >= 1e3)
        std::snprintf(text, sizeof text, "%.1fK", value / 1e3);
    else
        std::snprintf(text, sizeof text, "%llu", static_cast<unsigned long long>(events));
    return text;
}

// A count of samples expected, as eventsText writes counts, with a tenth below 10: 0.4, 357, 9.2K.
std::string samplesText(double samples)
{
    if (samples >= 10) return eventsText(static_cast<std::uint64_t>(std::llround(samples)));
    char text[16];
    std::snprintf(text, sizeof text, "%.1f", samples);
    return text;
}

// The error of a run without samples whose facts show its source delivered none: they allow at
// least 10, and a working source gives none of 10 with probability at most e^-10, 4.5e-5 (reasoned:
// a stretch of c cycles on one processor meets an overflow of its counter with probability
// c/interval, and surely from c = interval up, whatever else runs there setting the counter's
// phase; so the target's stretches, C cycles in all, all miss with probability at most
// e^-(C/interval)). Empty otherwise. No run shows too few events: only `cycles` counts what time
// bounds, and one 15.625 ms tick of user CPU time is 357 samples at 1.498 GHz.
std::string noSampleFailure(const CounterRun& run)
{
    const auto fewest = fewestSamples(run);
    if (run.samples != 0 || !fewest || *fewest < 10) return "";
    return "the " + run.source + " source delivered no samples, where the target's user CPU time expects at least " + samplesText(*fewest);
}

// The counter profile document, one line. Its function rows carry the stack sampler's names
// (selfHits, sourcePath, sourceLine at the function's first line) for `forge opt --profile`.
std::string counterReportJson(const CounterRun& run)
{
    JsonWriter json;
    auto text = [&](std::string_view value) {
        if (value.empty())
            json.null();
        else
            json.string(value);
    };
    auto line = [&](std::uint32_t value) {
        if (value == 0)
            json.null();
        else
            json.integer(value);
    };
    json.beginObject().key("mode").string("counter").key("counter").string(counterKinds[run.kind].name);
    json.key("source").string(run.source).key("interval").integer(run.interval).key("bucketBytes").integer(run.bucketBytes);
    json.key("targetPath").string(run.target).key("targetPid").integer(run.pid).key("targetComplete").boolean(run.complete);
    json.key("targetRunningAtStop").boolean(run.runningAtStop).key("targetExitCode");
    if (run.complete)
        json.integer(run.exitCode);
    else
        json.null();
    json.key("stopReason").string(run.reason).key("elapsedMs").number(run.elapsedMs, 1);
    json.key("samples").integer(run.samples).key("estimatedEvents").integer(run.samples * run.interval).key("bias");
    text(run.bias);
    json.key("outsideModules").integer(run.outside).key("lost").integer(run.lost);
    auto number = [&](std::optional<double> value, int decimals) {
        if (value)
            json.number(*value, decimals);
        else
            json.null();
    };
    auto boolean = [&](std::optional<bool> value) {
        if (value)
            json.boolean(*value);
        else
            json.null();
    };
    // Windows' process times count 100 ns units, four decimals of a millisecond.
    json.key("userCpuMs");
    number(run.userCpuMs, 4);
    json.key("userCpuTickMs").number(run.userCpuTickMs, 4).key("nominalClockHz");
    number(run.clockHz, 0);
    json.key("expectedSamples");
    number(run.userCpuMs ? samplesFor(run, *run.userCpuMs, 1) : std::nullopt, 1);
    json.key("virtualizationBasedSecurity");
    boolean(run.virtualization.running);
    json.key("memoryIntegrity");
    boolean(run.virtualization.memoryIntegrity);
    json.key("error");
    text(run.failure.substr(0, 4096));
    json.key("modules").beginArray();
    for (const ModuleSamples& module : run.modules) {
        std::uint64_t samples = 0;
        for (const auto& count : module.counts) samples += count.second;
        if (samples == 0 && module.error.empty()) continue;
        json.beginObject().key("path").string(module.path).key("samples").integer(samples).key("error");
        text(module.error);
        json.endObject();
    }
    json.endArray().key("functions").beginArray();
    for (const CounterRow& row : run.tables.functions) {
        json.beginObject().key("name").string(row.function).key("address");
        if (row.offset)
            json.string(formatHexAddress(*row.offset));
        else
            json.null();
        json.key("selfHits").integer(row.samples).key("sourcePath");
        text(row.file);
        json.key("sourceLine");
        line(row.line);
        json.endObject();
    }
    json.endArray().key("lines").beginArray();
    for (const CounterRow& row : run.tables.lines) {
        json.beginObject().key("sourcePath");
        text(row.file);
        json.key("sourceLine");
        line(row.line);
        json.key("function").string(row.function).key("hits").integer(row.samples).endObject();
    }
    json.endArray().endObject();
    return json.text() + "\n";
}

// The counter profile for people: the run, then the top functions and lines.
std::string counterText(const CounterRun& run, std::size_t top)
{
    const CounterKind& kind = counterKinds[run.kind];
    std::ostringstream out;
    out << "Target: " << run.target << " (PID " << run.pid << ") — ";
    if (run.complete)
        out << "exited (code " << run.exitCode << ")\n";
    else
        out << "stopped (" << run.reason << ")\n";
    out << "Counter: " << kind.name << " (" << run.source << "), one sample per " << run.interval << " events\n";
    out << "Samples: " << run.samples << " in user mode, so about " << eventsText(run.samples * run.interval) << " events; "
        << run.outside << " outside the profiled modules, " << run.lost << " lost; " << std::fixed << std::setprecision(0)
        << run.elapsedMs << " ms\n";
    if (!run.failure.empty()) out << "Error: " << run.failure << "\n";
    if (run.samples == 0) {
        // The run's facts, and the cause only where they show it (noSampleFailure).
        if (noSampleFailure(run).empty())
            out << "No samples, and this run does not show why: the target may have made fewer than " << run.interval << " " << kind.name
                << " events in user mode, or the " << run.source << " source delivered none:\n";
        else
            out << "No samples:\n";
        char cells[160];
        if (run.userCpuMs) {
            std::snprintf(cells, sizeof cells, "  user CPU time %.3f ms", *run.userCpuMs);
            out << cells;
            if (run.userCpuTickMs > 0) {
                std::snprintf(cells, sizeof cells, ", from Windows' process times, which count whole %.3f ms clock ticks", run.userCpuTickMs);
                out << cells;
            }
            out << "\n";
        } else {
            out << "  user CPU time not read\n";
        }
        if (const auto expected = run.userCpuMs ? samplesFor(run, *run.userCpuMs, 1) : std::nullopt) {
            const double fewest = fewestSamples(run).value_or(0);
            std::snprintf(cells, sizeof cells, " samples at the %.2f GHz nominal clock; ", *run.clockHz / 1e9);
            out << "  expected about " << samplesText(*expected) << cells << (fewest > 0 ? "at least " + samplesText(fewest) : "none")
                << " with " << (run.userCpuTickMs > 0 ? "a tick less user CPU time at " : "") << "a tenth of that clock\n";
        } else if (kind.name != "cycles") {
            out << "  expected samples not known: " << kind.name << " events are not bounded by run time\n";
        } else if (!run.userCpuMs) {
            out << "  expected samples not known: the user CPU time was not read\n";
        } else {
            out << "  expected samples not known: no nominal clock was read\n";
        }
        const VirtualizationState& vbs = run.virtualization;
        if (vbs.running)
            out << "  virtualization-based security "
                << (*vbs.running ? std::string("running, memory integrity (HVCI) ") + (vbs.memoryIntegrity.value_or(false) ? "on" : "off") : "off")
                << "\n";
        else if (!vbs.error.empty())
            out << "  virtualization-based security not known: " << vbs.error << "\n";
        return out.str();
    }
    auto table = [&](std::string_view title, const std::vector<CounterRow>& rows, bool lines) {
        out << "\n"
            << title << "\n   Share  Samples    Events  " << (lines ? "Line" : "Function") << "\n";
        for (std::size_t i = 0; i < rows.size() && i < top; ++i) {
            const CounterRow& row = rows[i];
            char cells[64];
            std::snprintf(cells, sizeof cells, "  %5.1f%%  %7llu  %8s  ", 100.0 * static_cast<double>(row.samples) / static_cast<double>(run.samples),
                          static_cast<unsigned long long>(row.samples), eventsText(row.samples * run.interval).c_str());
            out << cells;
            const std::string place = row.file.empty() ? "" : fileNameOf(row.file) + ":" + std::to_string(row.line);
            if (lines)
                out << (place.empty() ? "(no line)" : place) << "  " << row.function << "\n";
            else
                out << row.function << (place.empty() ? "" : "  [" + place + "]") << "\n";
        }
    };
    table("Top functions (by samples):", run.tables.functions, false);
    // ELF symbols name functions only: without a line, the lines repeat the functions.
    if (std::ranges::any_of(run.tables.lines, [](const CounterRow& row) { return !row.file.empty(); }))
        table("Top lines (by samples):", run.tables.lines, true);
    if (!run.bias.empty()) out << "\nNote: " << run.bias << "\n";
    for (const ModuleSamples& module : run.modules)
        if (!module.error.empty()) out << "\nNote: " << fileNameOf(module.path) << ": " << module.error << "\n";
    if (run.bucketBytes > 1)
        out << "\nNote: samples are counted per " << run.bucketBytes << "-byte bucket of code, each given to the line of its first "
            << "byte, so a line with less code than that can show a neighbour's samples.\n";
    return out.str();
}

const char* cpuUsage()
{
    return "usage: forge cpu --sample-child [options] -- executable [args...]\n"
           "       forge cpu --capture new-report-directory [--duration-ms 10000]\n"
           "                 [--elevate-recorder] [--cancel-stdin] --\n"
           "                 absolute-local.exe [args...]\n"
           "       forge cpu --self-test | --help\n"
           "\n"
           "--sample-child (Windows & Linux, unelevated user-mode child stack sampler):\n"
           "  Launches an owned child process and periodically samples its threads from\n"
           "  user mode (SuspendThread + GetThreadContext + StackWalk64/dbghelp on Windows;\n"
           "  ptrace + ELF symbols on Linux).\n"
           "  Options:\n"
           "    --interval-ms N     Sampling interval in ms (1..1000, default 2).\n"
           "    --duration-ms N     Max sampling duration in ms (10..600000, default 10000).\n"
           "    --text              Print a concise hotspot table instead of JSON.\n"
           "    --top N             Max functions per table in --text output\n"
           "                        (1..1000, default 25).\n"
           "    --max-depth N       Max stack frames unwound per sample\n"
           "                        (4..256, default 64).\n"
           "    --wall              Sample sleeping/blocked threads too\n"
           "                        (default: CPU-active threads only).\n"
           "    --keep-running      Leave the child running when --duration-ms or\n"
           "                        cancellation stops sampling.\n"
           "    --out PATH          Write schemaVersion 3 profile JSON to PATH\n"
           "                        (works with --text).\n"
           "    --child-log PATH    Redirect child stdout and stderr to PATH\n"
           "                        (default: discarded).\n"
           "    --symbols DIR       Add a local symbol search directory\n"
           "                        (repeatable, offline only).\n"
           "    --cancel-stdin      Stop sampling when stdin pipe receives a byte or EOF.\n"
           "    --counter NAME      Sample a hardware counter instead of stacks (below).\n"
           "  Emits schemaVersion 3 CPU profile JSON (compatible with Forge\n"
           "  Process Metrics) unless --text is set.\n"
           "  Stack sampling cannot see kernel stacks or other processes.\n"
           "\n"
           "--sample-child --counter NAME (Windows & Linux, unelevated):\n"
           "  Samples one hardware counter of the child: llc-misses,\n"
           "  branch-mispredictions, cycles or instructions. One counter per run, and\n"
           "  not with --interval-ms, --max-depth, --wall or --symbols. A counter this\n"
           "  machine has no source for is refused, naming those it has: llc-misses\n"
           "  has none on an AMD Ryzen under Windows, nor under Linux on any processor\n"
           "  but Intel's. Every 65536 events, the user-mode instruction running is\n"
           "  sampled (kernel profile objects on Windows, perf_event_open on Linux), so\n"
           "  events are about samples x 65536, including some the sampling causes (see\n"
           "  the README).\n"
           "  Reports samples per function and per source line: on Windows to a 16-byte\n"
           "  bucket of code; on Linux functions only. The JSON's functions feed\n"
           "  forge opt --profile.\n"
           "  With no samples it gives the target's user CPU time, for cycles the\n"
           "  samples that time expects at the nominal clock, and on Windows whether\n"
           "  virtualization-based security runs; it says the source delivered none,\n"
           "  and fails, only when even a tick less time at a tenth of that clock\n"
           "  expects 10.\n"
           "\n"
           "--capture (Windows WPR/xperf system ETW capture):\n"
           "  Windows CPU sampling through installed WPR and Windows Performance Toolkit\n"
           "  xperf.\n"
           "  Explicit --elevate-recorder permits UAC for the recorder helper only,\n"
           "  never the target.\n"
           "  Recording stops on process exit, cancellation, or duration (100..60000 ms). A\n"
           "  resumed target continues running.\n"
           "  A matching adjacent local target PDB is required. No symbol downloads,\n"
           "  registry edits, or automatic installation.\n"
           "  A new local directory is required. Saves profile.json, cpu.etl, target.log\n"
           "  and tool diagnostics; JSON also goes to stdout.\n"
           "  Do not redirect stdout to the report's profile.json. Only the launched PID is\n"
           "  analyzed, not descendants.\n"
           "  Thread hotspots include every target thread recorded in the trace, including\n"
           "  threads created after launch; reports are limited to 128 target threads.\n"
           "  --cancel-stdin requires a redirected readable pipe; any byte or EOF requests\n"
           "  recording cleanup.\n"
           "  Self counts are additive; inclusive counts overlap. Neither is exact elapsed\n"
           "  function timing.\n"
           "  Reports include butterfly caller/callee edges and optional PDB function-entry\n"
           "  source locations, not hot instruction lines.\n"
           "  NUMA output is Windows system topology only; thread processor residency and\n"
           "  local/remote memory traffic are not measured.\n"
           "  Exit 0 requires zero transport loss, valid target stacks and local executable\n"
           "  attribution; it does not certify target completion.\n";
}

#ifdef _WIN32
// Target memory as one stack walk reads it. The walk runs after the sampled thread is resumed, so
// that thread's stack is read from `stack`, copied while the thread was held. Every other read
// (unwind tables and code of loaded images) is served from whole pages read live once per walk:
// `StackWalk64` makes 30 to 60 small reads per frame, each live one a cross-process system call
// (measured: a 60-frame walk took 12.6 ms reading live, about 0.5 ms through this cache).
struct WalkMemory {
    static constexpr DWORD64 pageSize = 4096; // x64 Windows page: the unit in which memory is readable
    HANDLE process = nullptr;                 // the sampled process
    DWORD64 stackLow = 0;                     // target address of stack[0]
    std::vector<unsigned char> stack;
    std::unordered_map<DWORD64, std::vector<unsigned char>> pages; // page address -> bytes, empty if unreadable

    // Starts a walk: copies the target's memory from low (the held thread's stack pointer) to the
    // end of the committed region holding it, which for a thread stack is the stack's base. False
    // if unreadable.
    bool copyStack(DWORD64 low)
    {
        pages.clear();
        stack.clear();
        stackLow = low;
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQueryEx(process, reinterpret_cast<LPCVOID>(low), &region, sizeof(region))) return false;
        stack.resize(static_cast<std::size_t>(reinterpret_cast<DWORD64>(region.BaseAddress) + region.RegionSize - low));
        // `ReadProcessMemory` fails unless every byte was read.
        if (ReadProcessMemory(process, reinterpret_cast<LPCVOID>(low), stack.data(), stack.size(), nullptr)) return true;
        stack.clear();
        return false;
    }

    // Reads size bytes at target address into buffer. False if any of them is unreadable.
    bool read(DWORD64 address, void* buffer, std::size_t size)
    {
        auto* out = static_cast<unsigned char*>(buffer);
        if (address >= stackLow && address - stackLow <= stack.size() && size <= stack.size() - (address - stackLow)) {
            std::memcpy(out, stack.data() + (address - stackLow), size);
            return true;
        }
        while (size > 0) {
            const DWORD64 page = address & ~(pageSize - 1);
            auto it = pages.find(page);
            if (it == pages.end()) {
                std::vector<unsigned char> bytes(pageSize);
                if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(page), bytes.data(), pageSize, nullptr)) bytes.clear();
                it = pages.emplace(page, std::move(bytes)).first;
            }
            if (it->second.empty()) return false;
            const std::size_t offset = static_cast<std::size_t>(address - page);
            const std::size_t chunk = std::min<std::size_t>(size, pageSize - offset);
            std::memcpy(out, it->second.data() + offset, chunk);
            out += chunk;
            address += chunk;
            size -= chunk;
        }
        return true;
    }
};

// The number of frames of a resolved walk, leaf first, that are the thread's stack: the leaf (the
// thread's instruction pointer), then each frame before the first that lies in no module (named
// `unknown!`), stopping after a leaf in no module or a thread's bottom frame. A walk that loses its
// way takes a stray value from the stack as a return address and goes on from there. Measured on
// `loader-spin` children (spinning before main): frames in no module under DLL loading at process
// start in 8 of 40 profiles, a caller of `LdrInitializeThunk` inside ntdll in 1 of 40, and a leaf
// in no module in 1 of 60. The kernel starts every user thread in `LdrInitializeThunk`, which goes
// on to `RtlUserThreadStart`; nothing calls either, so nothing below them is the stack. Above code
// in no module (just-in-time compiled code, too) the walk is cut: without unwind tables for it,
// dbghelp takes the value at the stack pointer as the return address.
std::size_t framesOfWalk(const std::vector<SampledFrame>& frames)
{
    std::size_t kept = 0;
    for (const SampledFrame& frame : frames) {
        const bool inNoModule = frame.name.starts_with("unknown!");
        if (kept > 0 && inNoModule) break;
        ++kept;
        if (inNoModule || frame.name == "ntdll.dll!LdrInitializeThunk" || frame.name == "ntdll.dll!RtlUserThreadStart")
            break;
    }
    return kept;
}

// The memory the current stack walk reads: `StackWalk64` gives its read callback no context, and
// only one walk runs at a time because the sampler holds `forgeDbgHelpMutex()`.
WalkMemory* activeWalkMemory = nullptr;

BOOL CALLBACK readWalkMemory(HANDLE, DWORD64 address, PVOID buffer, DWORD size, LPDWORD read)
{
    const bool ok = activeWalkMemory->read(address, buffer, size);
    if (read) *read = ok ? size : 0;
    return ok;
}

// The profile sources a machine lists, each by id and name in listed order, from the
// PROFILE_SOURCE_INFO records TraceQueryInformation(TraceProfileSourceListInfo) wrote; or a named
// error for a malformed list.
std::expected<std::vector<std::pair<ULONG, std::string>>, std::string> listedProfileSources(std::span<const unsigned char> records)
{
    constexpr std::size_t descriptionAt = offsetof(PROFILE_SOURCE_INFO, Description);
    std::vector<std::pair<ULONG, std::string>> listed;
    for (std::size_t at = 0; at < records.size();) {
        if (records.size() - at < descriptionAt) return std::unexpected("the profile source list ends inside a record");
        PROFILE_SOURCE_INFO info{};
        std::memcpy(&info, records.data() + at, descriptionAt);
        if (info.NextEntryOffset != 0 && (info.NextEntryOffset < descriptionAt || info.NextEntryOffset > records.size() - at))
            return std::unexpected("the profile source list has a record that points outside it");
        const std::size_t end = info.NextEntryOffset != 0 ? at + info.NextEntryOffset : records.size();
        std::wstring description;
        for (std::size_t c = at + descriptionAt; c + sizeof(wchar_t) <= end; c += sizeof(wchar_t)) {
            wchar_t character = 0;
            std::memcpy(&character, records.data() + c, sizeof(wchar_t));
            if (character == 0) break;
            description += character;
        }
        listed.emplace_back(info.Source, utf16ToUtf8(description));
        if (info.NextEntryOffset == 0) break;
        at += info.NextEntryOffset;
    }
    return listed;
}

// The source kind counts among those listed, by id and name: its windowsSource, else its
// windowsFallback (`cycles` takes TotalCycles on the AMD, which lists no UnhaltedCoreCycles); none
// when neither is listed.
std::optional<std::pair<ULONG, std::string_view>> listedSourceOf(const std::vector<std::pair<ULONG, std::string>>& listed,
                                                                 const CounterKind& kind)
{
    for (const std::string_view name : { kind.windowsSource, kind.windowsFallback })
        for (const auto& [id, listedName] : listed)
            if (!name.empty() && listedName == name) return std::pair{ id, name };
    return std::nullopt;
}

// The profile source --counter kind samples on a machine whose source list is records, by id and
// name; or a named error: the list's own, or one naming the --counter and the --counter names this
// machine has a source for, never a source's own name, which nobody types (README "Hardware
// counters").
std::expected<std::pair<ULONG, std::string_view>, std::string> profileSourceFor(std::span<const unsigned char> records,
                                                                                const CounterKind& kind)
{
    const auto listed = listedProfileSources(records);
    if (!listed) return std::unexpected(listed.error());
    if (const auto found = listedSourceOf(*listed, kind)) return *found;
    std::vector<std::string_view> usable;
    for (const CounterKind& other : counterKinds)
        if (listedSourceOf(*listed, other)) usable.push_back(other.name);
    return std::unexpected("this machine has no profile source for --counter " + std::string(kind.name) + useInstead(usable));
}

// Virtualization-based security and memory integrity from info, the 16 bytes of
// NtQuerySystemInformation's SystemIsolatedUserModeInformation: bit 0 of the first byte is
// SecureKernelRunning (the secure kernel, which virtualization-based security is, runs), bit 1
// HvciEnabled, as System Informer's `phnt` headers declare the structure; Windows' own headers do
// not.
VirtualizationState virtualizationFrom(const std::array<unsigned char, 16>& info)
{
    VirtualizationState state;
    state.running = (info[0] & 1) != 0;
    state.memoryIntegrity = (info[0] & 2) != 0;
    return state;
}
#elif defined(__linux__)
// The target's exit code when `status`, which waitpid returned for `waited`, is the exit of the
// target process `childPid`: its exit status, or 128 + the signal that killed it. nullopt for a
// stop or for another thread. The sampler's own waitpid on the main thread (whose tid is the
// process id) can return the process's exit instead of the interrupt stop; that status is then
// consumed, and a later waitpid(childPid) gets only `ECHILD`, so the exit has to be recorded there.
// Missing it made a 180 ms child run to the 5 s `--duration-ms` limit on CI (stopReason "duration",
// reasoned from the report's fields; not reproduced).
std::optional<std::uint64_t> linuxTargetExit(pid_t waited, int status, pid_t childPid)
{
    if (waited != childPid) return std::nullopt;
    if (WIFEXITED(status)) return static_cast<std::uint64_t>(WEXITSTATUS(status));
    if (WIFSIGNALED(status)) return static_cast<std::uint64_t>(128 + WTERMSIG(status));
    return std::nullopt;
}
#endif

void writeOutFile(const std::string& path, std::string_view bytes)
{
    std::ofstream file(pathFromUtf8(path), std::ios::binary | std::ios::trunc);
    if (!file) throw std::runtime_error("cannot open --out file for writing: " + path);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.flush();
    if (!file) throw std::runtime_error("failed writing --out file: " + path);
}

// Writes a sampler's report (JSON) to --out when asked, and to out as text with --text or else as
// it is; then failure, if any, to err. Returns the exit code: 0 when complete and nothing failed.
int emitReport(const SampleChildOptions& options, const std::string& report, const std::function<std::string()>& text,
               std::string_view failure, bool complete, Sink out, Sink err)
{
    if (report.size() > reportLimit) throw std::runtime_error("normalized CPU report exceeds 16 MiB");
    if (options.outPath) writeOutFile(*options.outPath, report);
    say(out, options.text ? text() : report);
    if (!failure.empty()) say(err, "forge cpu: " + std::string(failure) + "\n");
    return complete && failure.empty() ? 0 : 1;
}

// Writes a counter run's report as emitReport does, failing a run nothing else failed where its
// facts show the source delivered no samples (noSampleFailure). Returns the exit code.
int emitCounterReport(const SampleChildOptions& options, CounterRun run, Sink out, Sink err)
{
    if (run.failure.empty()) run.failure = noSampleFailure(run);
    return emitReport(options, counterReportJson(run), [&] { return counterText(run, options.top); }, run.failure, run.failure.empty(), out, err);
}

int cpuSelfTest(Sink err)
{
    int passed = 0, failed = 0;
    const std::string fixture =
        "<a id='TblP'><table><tr><td>x.exe</td><td>42</td><td>10</td><td>100%</td></tr>"
        "<tr><td>ntdll.dll!***unknown***</td><td></td><td>10</td><td>100%</td></tr></table>"
        "<a id='TblSI'><table>"
        "<tr><td>x.exe!main</td><td>10</td><td>100%</td><td>0</td><td>0x1</td><td>0x2</td><td>1</td></tr>"
        "<tr><td><a href='#x'>x.exe</a>!std::vector<double>::resize</td><td>10</td><td>100%</td><td>10</td><td>0x2</td><td>0x3</td><td>1</td></tr>"
        "</table><a id='TblSN'><table>"
        "<tr><td>x.exe!main</td><td>10</td><td>100%</td><td></td><td>0</td><td>0x1</td><td>0x2</td><td>1</td></tr>"
        "<tr><td>***itself***</td><td>0</td><td>0.00%</td><td>0.00%</td></tr>"
        "<tr><td>--&gt; x.exe ! std::vector&lt;double&gt;::resize</td><td>10</td><td>100%</td><td>100%</td></tr>"
        "<tr><td>x.exe ! std::vector&lt;double&gt;::resize</td><td>10</td><td>100%</td><td></td><td>10</td><td>0x2</td><td>0x3</td><td>1</td></tr>"
        "<tr><td>***itself***</td><td>10</td><td>100.00%</td><td>100.00%</td></tr>"
        "<tr><td>&lt;-- x.exe!main</td><td>10</td><td>100%</td><td>100%</td></tr></table>";
    const std::string threadFixture =
        "Start Time, End Time, Process, DataPtr, Process Name ( PID), ParentPID, SessionID, UniqueKey\n"
        "Start Time, End Time, Thread, DataPtr, Process Name ( PID), ThreadID, StackBase, StackLimit, UsrStkBase, UsrStkLmt, TebBase, StartAddr\n"
        "0, 100, Process, 0x0, \"x.exe ( 42)\", 0, 0, 0\n"
        "0, 100, Thread, 0x1, \"x.exe ( 42)\", 101, 0, 0, 0, 0, 0, 0\n"
        "0, 100, Thread, 0x2, \"x.exe ( 43)\", 201, 0, 0, 0, 0, 0, 0\n"
        "0, 100, Thread, 0x3, \"x.exe ( 42)\", 102, 0, 0, 0, 0, 0, 0\n";
    auto test = [&](std::string_view name, const std::function<bool()>& check) {
        try {
            if (check()) {
                ++passed;
                return;
            }
        } catch (const std::exception& error) {
            say(err, std::string(name) + ": " + error.what() + "\n");
        }
        ++failed;
        say(err, "FAIL: " + std::string(name) + "\n");
    };
    auto rejects = [](const std::function<void()>& check) {
        try {
            check();
        } catch (const std::runtime_error&) {
            return true;
        }
        return false;
    };
    test("self additive inclusive overlapping", [&] {
        const auto data = parseStacks(fixture, 42);
        return data.hits == 10 && data.functions[0].self == 0 && data.functions[1].self == 10 &&
               data.functions[0].inclusive + data.functions[1].inclusive == 20 && data.callPathsComplete;
    });
    test("butterfly callers and callees are attached by function identity", [&] {
        const auto data = parseStacks(fixture, 42);
        return data.functions[0].callees.size() == 1 && data.functions[0].callees[0].name == "x.exe ! std::vector<double>::resize" &&
               data.functions[0].callees[0].hits == 10 && data.functions[1].callers.size() == 1 &&
               data.functions[1].callers[0].hits == 10;
    });
    test("butterfly groups missing a sampled-function identity are rejected", [&] {
        auto broken = fixture;
        const auto address = broken.find("<td>0x1</td>", broken.find("<a id='TblSN'"));
        if (address == std::string::npos) return false;
        broken.replace(address, 12, "<td>0x9</td>");
        return rejects([&] { parseStacks(broken, 42); });
    });
    test("template names preserved", [&] { return parseStacks(fixture, 42).functions[1].name == "x.exe!std::vector<double>::resize"; });
    test("target thread IDs are deduplicated and other process threads are excluded", [&] {
        return parseThreadIds(threadFixture, 42) == std::vector<std::uint32_t>{ 101, 102 };
    });
    test("thread inventory rejects unsupported columns", [&] {
        return rejects([&] { parseThreadIds("header\nnot a WPT report\n", 42); });
    });
    test("template type a is not an HTML anchor", [&] { return cellText("x.exe!work<a const>") == "x.exe!work<a const>"; });
    test("blank PID stack rows are not processes", [&] { return table(fixture, "TblP").size() == 2 && parseStacks(fixture, 42).hits == 10; });
    test("target PID required", [&] { return rejects([&] { parseStacks(fixture, 43); }); });
    test("truncated report refused", [&] { return rejects([&] { parseStacks("<a id='TblP'><table>", 42); }); });
    test("count signs refused", [&] { return rejects([&] { number("-1"); }); });
    test("fractional counts refused", [&] { return rejects([&] { number("1.5"); }); });
    test("unsafe counts refused", [&] { return rejects([&] { number("9007199254740992"); }); });
    test("counter required", [&] { return rejects([&] { counter("other: 0", "Total # Lost Events"); }); });
    test("loss is not defaulted", [&] { return counter("Total # Lost Events : 1\n", "Total # Lost Events") == 1; });
    test("one measured period", [&] { return samplePeriod("FreqZone,  StartTime, EndTime, Period\nFreqZone, 0, 100, 1000.0\n") == 1000; });
    test("multiple periods refused", [&] { return rejects([&] { samplePeriod("FreqZone,0,1,1000\nFreqZone,1,2,1000\n"); }); });
    test("zero period refused", [&] { return rejects([&] { samplePeriod("FreqZone,0,1,0"); }); });
    test("report is one compact line and escapes untrusted text", [&] {
        CpuData sample;
        sample.hits = 5;
        Function function;
        function.name = "a.exe!f";
        function.address = "0x1";
        function.self = 2;
        function.inclusive = 3;
        sample.functions.push_back(std::move(function));
        NumaTopology topology;
        topology.error = "NUMA unavailable";
        return reportJson("C:\\t.exe", 7, true, false, 0, "exited", true, true, false, false,
                          0, 1, 1000.5, sample, topology, "bad \"x\"\\\n") ==
               "{\"schemaVersion\":3,\"mode\":\"cpu\",\"targetPath\":\"C:\\\\t.exe\",\"targetPid\":7,\"targetComplete\":true,"
               "\"targetRunningAtTraceStop\":false,\"targetExitCode\":0,\"stopReason\":\"exited\",\"captureComplete\":true,"
               "\"analysisComplete\":true,\"threadBreakdownComplete\":false,\"callPathAnalysisComplete\":false,"
               "\"sourceLocationBasis\":\"function-start\",\"sourceError\":null,\"numaTopologyComplete\":false,"
               "\"numaError\":\"NUMA unavailable\",\"numaNodes\":[],\"eventsLost\":0,\"buffersLost\":1,"
               "\"samplePeriodUs\":1000.500000,\"stackHits\":5,\"error\":\"bad \\\"x\\\"\\\\\\n\","
               "\"functions\":[{\"name\":\"a.exe!f\",\"address\":\"0x1\",\"selfHits\":2,\"inclusiveHits\":3,"
               "\"callers\":[],\"callees\":[],\"sourcePath\":null,\"sourceLine\":null}],\"threads\":[]}\n";
    });
    test("report writes null for what was not measured", [&] {
        NumaTopology topology;
        topology.error = "NUMA unavailable";
        const auto report = reportJson("t", 0, false, true, 9, "error", false, false, false, false,
                                       std::nullopt, std::nullopt, std::nullopt, CpuData{}, topology, "");
        return report.find("\"targetExitCode\":null") != std::string::npos &&
               report.find("\"eventsLost\":null") != std::string::npos &&
               report.find("\"sourceError\":null") != std::string::npos &&
               report.find("\"numaError\":\"NUMA unavailable\"") != std::string::npos;
    });
    test("report keeps the first 4096 bytes of an error", [&] {
        NumaTopology topology;
        topology.error = "NUMA unavailable";
        const auto report = reportJson("t", 0, false, false, 0, "error", false, false, false, false,
                                       std::nullopt, std::nullopt, std::nullopt, CpuData{}, topology, std::string(5000, 'x'));
        return report.find("\"error\":\"" + std::string(4096, 'x') + "\",\"functions\"") != std::string::npos;
    });
    test("markup stripping leaves literal input", [&] { return cellText("<a href='#x'>A&lt;T&gt;</a>") == "A<T>"; });
    test("self mismatch refused", [&] {
        auto broken = fixture;
        const auto at = broken.find("<td>10</td><td>0x2");
        broken.replace(at, 10, "<td>9</td>");
        return rejects([&] { parseStacks(broken, 42); });
    });
    test("sample-child args parse options and command cleanly", [&] {
        const std::array<std::string_view, 14> argv{
            "--sample-child", "--interval-ms", "5", "--duration-ms", "2000", "--top", "15",
            "--max-depth", "32", "--text", "--wall", "--", "app.exe", "--flag"
        };
        const auto opts = parseSampleChildArgs(argv);
        return opts.intervalMs == 5 && opts.durationMs == 2000 && opts.top == 15 && opts.maxDepth == 32 &&
               opts.text && opts.wall && !opts.keepRunning && opts.executable == "app.exe" &&
               opts.arguments == std::vector<std::string>{ "--flag" };
    });
    test("sample-child args reject missing separator, bad ranges, and unknown flags", [&] {
        const std::array<std::string_view, 2> noSep{ "--sample-child", "app.exe" };
        const std::array<std::string_view, 5> badInterval{ "--sample-child", "--interval-ms", "0", "--", "app.exe" };
        const std::array<std::string_view, 5> badDuration{ "--sample-child", "--duration-ms", "5", "--", "app.exe" };
        const std::array<std::string_view, 4> unknownFlag{ "--sample-child", "--bogus", "--", "app.exe" };
        return rejects([&] { parseSampleChildArgs(noSep); }) &&
               rejects([&] { parseSampleChildArgs(badInterval); }) &&
               rejects([&] { parseSampleChildArgs(badDuration); }) &&
               rejects([&] { parseSampleChildArgs(unknownFlag); });
    });
    test("--counter takes one of the four counters, once, and none of the stack sampler's options", [&] {
        auto parse = [](std::initializer_list<std::string_view> options) {
            std::vector<std::string_view> argv{ "--sample-child" };
            argv.insert(argv.end(), options);
            argv.insert(argv.end(), { "--", "app.exe" });
            return parseSampleChildArgs(argv);
        };
        bool named = !parse({}).counter;
        for (std::size_t i = 0; i < counterKinds.size(); ++i) named = named && parse({ "--counter", counterKinds[i].name }).counter == i;
        return named && rejects([&] { parse({ "--counter", "cache-misses" }); }) &&
               rejects([&] { parse({ "--counter", "cycles", "--counter", "instructions" }); }) &&
               rejects([&] { parse({ "--counter", "cycles", "--interval-ms", "5" }); }) &&
               rejects([&] { parse({ "--counter", "cycles", "--max-depth", "8" }); }) &&
               rejects([&] { parse({ "--counter", "cycles", "--wall" }); }) &&
               rejects([&] { parse({ "--counter", "cycles", "--symbols", "C:\\pdb" }); });
    });
    test("a profile's buckets cover its range, and a sampled bucket is found by its first byte", [&] {
        const std::array<std::uint32_t, 4> buckets{ 0, 3, 0, 1 };
        return bucketCount(64, 4) == 4 && bucketCount(65, 4) == 5 && bucketCount(0x7FFFFFFE0000, 31) == 65536 &&
               sampledBuckets(buckets, 4) == std::vector<std::pair<std::uint64_t, std::uint64_t>>{ { 16, 3 }, { 48, 1 } };
    });
    test("counter samples sum per function holding the code and per line of the innermost frame", [&] {
        ModuleSamples module;
        module.path = "C:\\app\\app.exe";
        module.counts = { { 0x100, 5 }, { 0x110, 2 }, { 0x200, 1 }, { 0x300, 4 } };
        module.where = { { "dot", "k.c", 7, "main", 0x80 }, // dot inlined into main
                         { "main", "k.c", 20, "main", 0x80 },
                         {},
                         { "work", "w.c", 3, "work", 0x2f0 } };
        module.starts = { { 0x80, { "main", "k.c", 15, "main", 0x80 } } };
        const CounterTables tables = tabulate(std::span(&module, 1));
        const std::vector<CounterRow>& f = tables.functions;
        const std::vector<CounterRow>& l = tables.lines;
        return tables.samples == 12 && f.size() == 3 && f[0].function == "app.exe!main" && f[0].offset == 0x80u &&
               f[0].file == "k.c" && f[0].line == 15 && f[0].samples == 7 && f[1].function == "app.exe!work" &&
               f[1].offset == 0x2f0u && f[1].line == 0 && f[1].samples == 4 && f[2].function == "app.exe" && !f[2].offset &&
               f[2].samples == 1 && l.size() == 4 && l[0].function == "app.exe!dot" && l[0].line == 7 && l[0].samples == 5 &&
               l[1].function == "app.exe!work" && l[1].samples == 4 && l[2].function == "app.exe!main" && l[2].line == 20 &&
               l[2].samples == 2 && l[3].function == "app.exe" && l[3].samples == 1;
    });
    test("a counter report estimates events as samples times interval, in rows forge opt --profile reads", [&] {
        CounterRun run;
        run.target = "C:\\app\\app.exe";
        run.kind = 1;
        run.source = "BranchMispredictions";
        run.interval = 65536;
        run.samples = 10;
        run.outside = 2;
        run.tables.samples = 8;
        run.tables.functions = { { "app.exe!main", 0x80, "k.c", 15, 8 } };
        run.tables.lines = { { "app.exe!main", std::nullopt, "k.c", 20, 8 } };
        const auto json = parseJson(counterReportJson(run));
        // A missing field reads as null, so a renamed one fails the check rather than crashing it.
        const JsonValue none;
        auto field = [&](const JsonValue* object, std::string_view key) -> const JsonValue& {
            const JsonValue* value = object != nullptr ? object->get(key) : nullptr;
            return value != nullptr ? *value : none;
        };
        const JsonValue* report = json ? &*json : nullptr;
        const JsonValue &functions = field(report, "functions"), &lines = field(report, "lines");
        if (functions.arrVal.size() != 1 || lines.arrVal.size() != 1) return false;
        const JsonValue *main = &functions.arrVal[0], *line = &lines.arrVal[0];
        return field(report, "counter").strVal == "branch-mispredictions" && field(report, "interval").intVal == 65536 &&
               field(report, "estimatedEvents").intVal == 655360 && field(report, "outsideModules").intVal == 2 &&
               field(main, "name").strVal == "app.exe!main" && field(main, "selfHits").intVal == 8 &&
               field(main, "sourcePath").strVal == "k.c" && field(main, "sourceLine").intVal == 15 &&
               field(line, "function").strVal == "app.exe!main" && field(line, "sourceLine").intVal == 20 &&
               field(line, "hits").intVal == 8;
    });
    // A run without samples as a sampler fills it: TotalCycles for `cycles`, its target's user CPU
    // time in Windows' 15.625 ms ticks.
    auto zeroRun = [](std::string_view counter, std::string_view source, double userCpuMs, double clockHz) {
        CounterRun run;
        run.target = "C:\\app\\app.exe";
        run.pid = 77;
        run.complete = true;
        run.reason = "exited";
        run.elapsedMs = 2114;
        run.kind = static_cast<std::size_t>(std::ranges::find(counterKinds, counter, &CounterKind::name) - counterKinds.begin());
        run.source = source;
        run.interval = 65536;
        run.userCpuMs = userCpuMs;
        run.userCpuTickMs = 15.625;
        run.clockHz = clockHz;
        return run;
    };
    // A counter run's report as the samplers emit it: its exit code, and what it wrote to out (text
    // with --text, else the JSON) and to err.
    struct CounterReport {
        int code = 0;
        std::string out, err;
    };
    auto report = [](const CounterRun& run, bool text) {
        SampleChildOptions options;
        options.text = text;
        CounterReport written;
        auto append = [](void* context, std::string_view part) { static_cast<std::string*>(context)->append(part); };
        written.code = emitCounterReport(options, run, Sink{ &written.out, append }, Sink{ &written.err, append });
        return written;
    };
    test("no samples where even a tick less user CPU time at a tenth of the nominal clock expects 10: the source delivered none, "
         "the run fails saying so, and its facts show virtualization-based security on",
         [&] {
             CounterRun run = zeroRun("cycles", "TotalCycles", 2031.25, 3e9);
             run.virtualization.running = true;
             run.virtualization.memoryIntegrity = true;
             const std::string failure = "the TotalCycles source delivered no samples, where the target's user CPU time expects at least 9.2K";
             const CounterReport text = report(run, true), json = report(run, false);
             const auto parsed = parseJson(json.out);
             const JsonValue none;
             auto field = [&](std::string_view key) -> const JsonValue& {
                 const JsonValue* value = parsed ? parsed->get(key) : nullptr;
                 return value != nullptr ? *value : none;
             };
             // 2031.25 ms at 3 GHz: 92983.25 samples; a tick less at 0.3 GHz: 9226.8.
             return text.code == 1 && text.err == "forge cpu: " + failure + "\n" &&
                    text.out.find("Error: " + failure + "\nNo samples:\n  user CPU time 2031.250 ms, from Windows' process times, which count "
                                                        "whole 15.625 ms clock ticks\n  expected about 93.0K samples at the 3.00 GHz nominal "
                                                        "clock; at least 9.2K with a tick less user CPU time at a tenth of that clock\n  "
                                                        "virtualization-based security running, memory integrity (HVCI) on\n") !=
                        std::string::npos &&
                    text.out.find("fewer than") == std::string::npos && json.code == 1 && field("error").strVal == failure &&
                    field("userCpuMs").numVal == 2031.25 && field("userCpuTickMs").numVal == 15.625 &&
                    field("nominalClockHz").numVal == 3e9 && std::abs(field("expectedSamples").numVal - 92983.2) < 0.01 &&
                    field("virtualizationBasedSecurity").isBool() && field("virtualizationBasedSecurity").boolVal &&
                    field("memoryIntegrity").isBool() && field("memoryIntegrity").boolVal;
         });
    test("no samples from one tick of user CPU time: the run shows neither cause and fails nothing, and its facts show "
         "virtualization-based security off",
         [&] {
             CounterRun run = zeroRun("cycles", "TotalCycles", 15.625, 1.498e9);
             run.virtualization.running = false;
             run.virtualization.memoryIntegrity = false;
             const CounterReport text = report(run, true);
             const auto json = parseJson(report(run, false).out);
             const JsonValue* vbs = json ? json->get("virtualizationBasedSecurity") : nullptr;
             return text.code == 0 && text.err.empty() &&
                    text.out.ends_with(
                        "No samples, and this run does not show why: the target may have made fewer than 65536 cycles events in user mode, "
                        "or the TotalCycles source delivered none:\n  user CPU time 15.625 ms, from Windows' process times, which count "
                        "whole 15.625 ms clock ticks\n  expected about 357 samples at the 1.50 GHz nominal clock; none with a tick less "
                        "user CPU time at a tenth of that clock\n  virtualization-based security off\n") &&
                    vbs != nullptr && vbs->isBool() && !vbs->boolVal;
         });
    test("no samples of a counter run time does not bound: no samples are expected and nothing fails; a virtualization state "
         "Windows did not give says why",
         [&] {
             CounterRun run = zeroRun("llc-misses", "LLCMisses", 2031.25, 1.498e9);
             run.virtualization.error = "NtQuerySystemInformation(SystemIsolatedUserModeInformation) returned NTSTATUS 0xc0000003";
             const CounterReport text = report(run, true);
             const auto json = parseJson(report(run, false).out);
             const JsonValue* expected = json ? json->get("expectedSamples") : nullptr;
             const JsonValue* vbs = json ? json->get("virtualizationBasedSecurity") : nullptr;
             return text.code == 0 && text.err.empty() &&
                    text.out.ends_with(
                        "No samples, and this run does not show why: the target may have made fewer than 65536 llc-misses events in user "
                        "mode, or the LLCMisses source delivered none:\n  user CPU time 2031.250 ms, from Windows' process times, which "
                        "count whole 15.625 ms clock ticks\n  expected samples not known: llc-misses events are not bounded by run time\n  "
                        "virtualization-based security not known: NtQuerySystemInformation(SystemIsolatedUserModeInformation) returned "
                        "NTSTATUS 0xc0000003\n") &&
                    expected != nullptr && expected->isNull() && vbs != nullptr && vbs->isNull();
         });
    // Exact times (Linux's are not counted in ticks): at 1.5 GHz, 4 ms is 91.6 samples, 9.2 at a
    // tenth of the clock, and 4.5 ms 10.3 at a tenth.
    test("a source is judged to have delivered none from 10 samples, not 9; without a clock or a user CPU time, never", [&] {
        auto exact = [&](double userCpuMs, std::optional<double> clockHz) {
            CounterRun run = zeroRun("cycles", "cycles", userCpuMs, clockHz.value_or(0));
            run.userCpuTickMs = 0;
            run.clockHz = clockHz;
            return run;
        };
        CounterRun unread = exact(2000, 1.5e9);
        unread.userCpuMs.reset();
        const std::string noClock = counterText(exact(2000, std::nullopt), 10), noTime = counterText(unread, 10);
        return counterText(exact(4, 1.5e9), 10).find("\n  expected about 92 samples at the 1.50 GHz nominal clock; at least 9.2 with a "
                                                     "tenth of that clock\n") != std::string::npos &&
               noSampleFailure(exact(4, 1.5e9)).empty() && !noSampleFailure(exact(4.5, 1.5e9)).empty() &&
               noSampleFailure(exact(2000, std::nullopt)).empty() && noSampleFailure(unread).empty() &&
               noClock.find("\n  user CPU time 2000.000 ms\n  expected samples not known: no nominal clock was read\n") != std::string::npos &&
               noTime.find("\n  user CPU time not read\n  expected samples not known: the user CPU time was not read\n") != std::string::npos;
    });
    test("perf ring records are read across the ring's end, and one past the data written is refused", [&] {
        std::vector<unsigned char> stream;
        auto put = [&](auto value) {
            const auto* bytes = reinterpret_cast<const unsigned char*>(&value);
            stream.insert(stream.end(), bytes, bytes + sizeof(value));
        };
        auto header = [&](std::uint32_t type, std::uint16_t size) {
            put(type);
            put(std::uint16_t{ 0 });
            put(size);
        };
        header(perfRecordMmap, 56);
        for (const std::uint64_t field : { 0x700000007ull, 0x400000ull, 0x2000ull, 0x1000ull }) put(field); // pid and tid 7
        const char path[16] = "/bin/app";
        stream.insert(stream.end(), path, path + sizeof(path));
        for (const std::uint32_t thread : { 7u, 8u }) {
            header(perfRecordSample, 24);
            put(std::uint64_t{ 0x400123 });
            put(std::uint32_t{ 7 });
            put(thread);
        }
        header(perfRecordLost, 24);
        put(std::uint64_t{ 1 });
        put(std::uint64_t{ 3 });
        header(perfRecordThrottle, 32);
        for (int field = 0; field < 3; ++field) put(std::uint64_t{ 0 });
        // 160 bytes of records in a 256-byte ring from position 230: the first wraps at 256.
        std::array<unsigned char, 256> ring{};
        for (std::size_t i = 0; i < stream.size(); ++i) ring[(230 + i) % ring.size()] = stream[i];
        PerfRecords records;
        readPerfRecords(ring, 230, 230 + stream.size(), records);
        const std::map<std::pair<std::uint32_t, std::uint64_t>, std::uint64_t> samples{ { { 7, 0x400123 }, 2 } };
        return records.mappings.size() == 1 && records.mappings[0].pid == 7 && records.mappings[0].address == 0x400000 &&
               records.mappings[0].length == 0x2000 && records.mappings[0].fileOffset == 0x1000 &&
               records.mappings[0].path == "/bin/app" && records.samples == samples && records.lost == 3 &&
               records.throttled == 1 && rejects([&] {
                   PerfRecords partial;
                   readPerfRecords(ring, 230, 230 + 100, partial);
               }) &&
               rejects([&] {
                   // A sample record of 16 bytes: too short for the address, process and thread.
                   const std::array<unsigned char, 16> shortSample{ 9, 0, 0, 0, 0, 0, 16, 0 };
                   PerfRecords partial;
                   readPerfRecords(shortSample, 0, shortSample.size(), partial);
               });
    });
    test("perf samples count per file offset of the target's last mapping holding them", [&] {
        PerfRecords records;
        records.mappings = { { 7, 0x400000, 0x2000, 0x1000, "/bin/app" },
                             { 7, 0x400000, 0x1000, 0, "/lib/b.so" },
                             { 7, 0x500000, 0x1000, 0, "//anon" },
                             { 8, 0x600000, 0x1000, 0, "/bin/other" } };
        // 0x401000 is the first byte past /lib/b.so, so /bin/app holds it.
        records.samples = { { { 7, 0x400010 }, 2 }, { { 7, 0x401000 }, 6 }, { { 7, 0x401010 }, 3 }, { { 7, 0x500000 }, 1 }, { { 7, 0x600000 }, 4 }, { { 8, 0x600000 }, 5 } };
        std::uint64_t outside = 0;
        const auto files = samplesByFile(records, 7, outside);
        using Offsets = std::map<std::uint64_t, std::uint64_t>;
        return outside == 5 && files.size() == 2 && files.at("/lib/b.so") == Offsets{ { 0x10, 2 } } &&
               files.at("/bin/app") == Offsets{ { 0x2000, 6 }, { 0x2010, 3 } };
    });
    test("aggregateSamples handles recursion, multi-thread totals, and butterfly edges", [&] {
        // Thread 10: recursive leaf->mid->leaf->main (2 samples) Thread 20: leaf->main (1 sample)
        const SampledFrame leaf{ "app.exe!leaf", "0x200", std::string("a.cpp"), 42 };
        const SampledFrame mid{ "app.exe!mid", "0x150", std::string("a.cpp"), 20 };
        const SampledFrame mainFn{ "app.exe!main", "0x100", std::string("a.cpp"), 10 };
        std::vector<RawStackSample> samples{
            { 10, { leaf, mid, leaf, mainFn } },
            { 10, { leaf, mid, leaf, mainFn } },
            { 20, { leaf, mainFn } },
        };
        const CpuData agg = aggregateSamples(samples);
        if (agg.hits != 3 || !agg.callPathsComplete || agg.threads.size() != 2) return false;
        // Self sums must equal total hits; recursive leaf inclusive must stay <= stackHits (3, not
        // 5).
        std::uint64_t selfSum = 0;
        const Function* leafFn = nullptr;
        for (const Function& fn : agg.functions) {
            selfSum += fn.self;
            if (fn.self > fn.inclusive || fn.inclusive > agg.hits) return false;
            if (fn.name == "app.exe!leaf") leafFn = &fn;
        }
        if (selfSum != agg.hits || !leafFn || leafFn->self != 3 || leafFn->inclusive != 3) return false;
        if (!leafFn->sourcePath || *leafFn->sourcePath != "a.cpp" || leafFn->sourceLine != 42) return false;
        // Check butterfly callers of leaf: mid (2) and main (3: twice from outer leaf on tid 10,
        // once on tid 20).
        bool sawMidCaller = false, sawMainCaller = false;
        for (const CallEdge& e : leafFn->callers) {
            if (e.name == "app.exe!mid" && e.hits == 2) sawMidCaller = true;
            if (e.name == "app.exe!main" && e.hits == 3) sawMainCaller = true;
        }
        if (!sawMidCaller || !sawMainCaller) return false;
        // Verify per-thread weights sum strictly to process weights.
        std::map<std::pair<std::string, std::string>, std::pair<std::uint64_t, std::uint64_t>> sums;
        std::uint64_t threadHits = 0;
        for (const ThreadProfile& t : agg.threads) {
            threadHits += t.hits;
            for (const Function& fn : t.functions) {
                auto& s = sums[{ fn.name, fn.address }];
                s.first += fn.self;
                s.second += fn.inclusive;
            }
        }
        if (threadHits != agg.hits || sums.size() != agg.functions.size()) return false;
        for (const Function& fn : agg.functions) {
            const auto& s = sums[{ fn.name, fn.address }];
            if (s.first != fn.self || s.second != fn.inclusive) return false;
        }
        const std::string text = formatSampledCpuText("app.exe", 99, true, 0, "exited", 2000.0, 12.0, false, 10, agg, "");
        return text.find("app.exe!leaf") != std::string::npos &&
               text.find("[a.cpp:42]") != std::string::npos &&
               text.find("TID 10") != std::string::npos &&
               text.find("callers:") != std::string::npos;
    });
    test("on Linux llc-misses is refused on every processor but Intel's, naming the --counter names it has; the others "
         "are taken on every processor",
         [&] {
             const CounterKind& llc = *std::ranges::find(counterKinds, "llc-misses", &CounterKind::name);
             bool othersTaken = true;
             for (const CounterKind& kind : counterKinds)
                 for (const std::string_view vendor : { "GenuineIntel", "AuthenticAMD", "" })
                     if (&kind != &llc) othersTaken = othersTaken && linuxCounterRefusal(kind, vendor).empty();
             return othersTaken && linuxCounterRefusal(llc, "GenuineIntel").empty() &&
                    linuxCounterRefusal(llc, "AuthenticAMD") ==
                        "this AuthenticAMD machine has no perf event for --counter llc-misses: perf's cache-misses event counts them "
                        "on GenuineIntel processors; use --counter branch-mispredictions, cycles or instructions" &&
                    linuxCounterRefusal(llc, "").starts_with("this non-x86-64 machine has no perf event for --counter llc-misses: ");
         });
#ifdef _WIN32
    // Three committed pages stand in for a stack: the copy starts 100 bytes into the first page and
    // runs to the end of the region, so later writes to it must not show through.
    test("stack walk reads the stack as copied, not as later written", [&] {
        auto* region = static_cast<unsigned char*>(VirtualAlloc(nullptr, 3 * 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!region) return false;
        std::memset(region, 0x11, 3 * 4096);
        WalkMemory memory;
        memory.process = GetCurrentProcess();
        const auto low = reinterpret_cast<DWORD64>(region) + 100;
        const bool copied = memory.copyStack(low);
        std::memset(region, 0x22, 3 * 4096);
        unsigned char bytes[8]{};
        const bool read = memory.read(low + 3 * 4096 - 108, bytes, sizeof(bytes));
        VirtualFree(region, 0, MEM_RELEASE);
        return copied && memory.stack.size() == 3 * 4096 - 100 && read && bytes[0] == 0x11 && bytes[7] == 0x11;
    });
    test("stack walk reads other memory live, across pages, and fails on unreadable pages", [&] {
        auto* region = static_cast<unsigned char*>(VirtualAlloc(nullptr, 3 * 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!region) return false;
        for (int i = 0; i < 3 * 4096; ++i) region[i] = static_cast<unsigned char>(i * 7);
        DWORD old = 0;
        VirtualProtect(region + 2 * 4096, 4096, PAGE_NOACCESS, &old);
        WalkMemory memory;
        memory.process = GetCurrentProcess();
        const auto base = reinterpret_cast<DWORD64>(region);
        unsigned char across[16]{}, blocked[16]{};
        const bool readAcross = memory.read(base + 4096 - 8, across, sizeof(across));
        const bool readBlocked = memory.read(base + 2 * 4096 - 8, blocked, sizeof(blocked));
        VirtualFree(region, 0, MEM_RELEASE);
        return readAcross && across[0] == static_cast<unsigned char>((4096 - 8) * 7) &&
               across[15] == static_cast<unsigned char>((4096 + 7) * 7) && !readBlocked;
    });
    test("a walk ends before a frame in no module and after a thread's bottom frame", [&] {
        const auto walk = [](std::initializer_list<const char*> names) {
            std::vector<SampledFrame> frames;
            for (const char* name : names) frames.push_back({ name, "", std::nullopt, std::nullopt });
            return framesOfWalk(frames);
        };
        return walk({ "a.exe!leaf", "a.exe!main", "unknown!0x5", "a.exe!stray" }) == 2 &&
               walk({ "unknown!0x9000", "a.exe!main" }) == 1 &&
               walk({ "a.exe!leaf", "ntdll.dll!LdrInitializeThunk", "ntdll.dll+0x14b8f" }) == 2 &&
               walk({ "a.exe!main", "ntdll.dll!RtlUserThreadStart", "a.exe!stray" }) == 2 &&
               walk({ "a.exe!leaf", "a.exe!main" }) == 2 && walk({}) == 0;
    });
    constexpr std::size_t descriptionAt = offsetof(PROFILE_SOURCE_INFO, Description);
    // The records TraceQueryInformation(TraceProfileSourceListInfo) writes for these (id, name)
    // pairs.
    auto sourceList = [&](std::initializer_list<std::pair<ULONG, std::wstring_view>> sources) {
        std::vector<unsigned char> list;
        std::size_t remaining = sources.size();
        for (const auto& [source, name] : sources) {
            const std::size_t at = list.size(), bytes = (descriptionAt + (name.size() + 1) * sizeof(wchar_t) + 7) / 8 * 8;
            list.resize(at + bytes);
            PROFILE_SOURCE_INFO info{};
            info.NextEntryOffset = --remaining == 0 ? 0 : static_cast<ULONG>(bytes);
            info.Source = source;
            std::memcpy(list.data() + at, &info, descriptionAt);
            std::memcpy(list.data() + at + descriptionAt, name.data(), name.size() * sizeof(wchar_t));
        }
        return list;
    };
    // This i5-1035G4's list as TraceQueryInformation gave it. The AMD `Ryzen AI MAX+ PRO 395`'s
    // names in its order; of its ids only TotalCycles 19, CacheMisses 10 and InstructionRetired 25
    // were recorded there. Its other generic sources take the KPROFILE_SOURCE values the i5's list
    // and those two agree with (reasoned), and its own sources stand-in ids from 100.
    const auto intel = sourceList({ { 0, L"Timer" },
                                    { 2, L"TotalIssues" },
                                    { 6, L"BranchInstructions" },
                                    { 10, L"CacheMisses" },
                                    { 11, L"BranchMispredictions" },
                                    { 19, L"TotalCycles" },
                                    { 25, L"UnhaltedCoreCycles" },
                                    { 26, L"InstructionRetired" },
                                    { 27, L"UnhaltedReferenceCycles" },
                                    { 28, L"LLCReference" },
                                    { 29, L"LLCMisses" },
                                    { 30, L"BranchInstructionRetired" },
                                    { 31, L"BranchMispredictsRetired" },
                                    { 32, L"LbrInserts" },
                                    { 33, L"InstructionsRetiredFixed" },
                                    { 34, L"UnhaltedCoreCyclesFixed" },
                                    { 35, L"UnhaltedReferenceCyclesFixed" },
                                    { 36, L"TimerFixed" } });
    const auto amd = sourceList({ { 0, L"Timer" },
                                  { 2, L"TotalIssues" },
                                  { 6, L"BranchInstructions" },
                                  { 8, L"DcacheMisses" },
                                  { 9, L"IcacheMisses" },
                                  { 11, L"BranchMispredictions" },
                                  { 20, L"IcacheIssues" },
                                  { 21, L"DcacheAccesses" },
                                  { 19, L"TotalCycles" },
                                  { 10, L"CacheMisses" },
                                  { 25, L"InstructionRetired" },
                                  { 100, L"ICFetch" },
                                  { 101, L"ICMiss" },
                                  { 102, L"FRRetiredx86Instructions" },
                                  { 103, L"FRRetiredBranches" },
                                  { 104, L"FRRetiredBranchesMispredicted" },
                                  { 105, L"DCAccess" } });
    test("each --counter takes its source on the i5's and the AMD's lists; a --counter without one is refused naming those the "
         "machine has",
         [&] {
             auto source = [&](const std::vector<unsigned char>& list, std::string_view counter) {
                 return profileSourceFor(list, *std::ranges::find(counterKinds, counter, &CounterKind::name));
             };
             auto is = [](const auto& found, ULONG id, std::string_view name) { return found && found->first == id && found->second == name; };
             const auto llcOnAmd = source(amd, "llc-misses");
             const auto timerOnly = source(sourceList({ { 0, L"Timer" } }), "cycles");
             return is(source(intel, "llc-misses"), 29, "LLCMisses") && is(source(intel, "branch-mispredictions"), 11, "BranchMispredictions") &&
                    is(source(intel, "cycles"), 25, "UnhaltedCoreCycles") && is(source(intel, "instructions"), 26, "InstructionRetired") &&
                    is(source(amd, "branch-mispredictions"), 11, "BranchMispredictions") && is(source(amd, "cycles"), 19, "TotalCycles") &&
                    is(source(amd, "instructions"), 25, "InstructionRetired") && !llcOnAmd &&
                    llcOnAmd.error() == "this machine has no profile source for --counter llc-misses; use --counter branch-mispredictions, cycles or instructions" &&
                    !timerOnly && timerOnly.error() == "this machine has no profile source for --counter cycles, nor for any other --counter";
         });
    test("a profile source list is read record by record, and a malformed one is refused by name", [&] {
        const auto list = sourceList({ { 0, L"Timer" }, { 11, L"BranchMispredictions" } });
        std::vector<unsigned char> overrun = list;
        overrun[0] = 0xff; // the first record's NextEntryOffset, past the list's end
        const std::vector<unsigned char> truncated(list.begin(), list.begin() + 50);
        const auto read = listedProfileSources(list), outside = listedProfileSources(overrun);
        const auto cycles = profileSourceFor(truncated, *std::ranges::find(counterKinds, "cycles", &CounterKind::name));
        return read && *read == std::vector<std::pair<ULONG, std::string>>{ { 0, "Timer" }, { 11, "BranchMispredictions" } } &&
               !outside && outside.error() == "the profile source list has a record that points outside it" && !cycles &&
               cycles.error() == "the profile source list ends inside a record";
    });
    // SystemIsolatedUserModeInformation as this i5-1035G4 with memory integrity on gave it (37 10
    // 01, then zeros); a first byte of 0x03 or 0x01 has virtualization-based security running with
    // and without memory integrity.
    test("virtualization-based security runs at bit 0 of the isolated user mode information's first byte and memory "
         "integrity at bit 1",
         [&] {
             auto is = [](std::array<unsigned char, 16> info, bool running, bool memoryIntegrity) {
                 const VirtualizationState state = virtualizationFrom(info);
                 return state.running == running && state.memoryIntegrity == memoryIntegrity && state.error.empty();
             };
             return is({ 0x37, 0x10, 0x01 }, true, true) && is({ 0x03 }, true, true) && is({ 0x01 }, true, false) &&
                    is({ 0x00, 0x10, 0x01 }, false, false);
         });
#elif defined(__linux__)
    // Wait statuses as glibc encodes them: exit code << 8, the signal number, or 0x7f | signal << 8
    // for a stop.
    test("the target's exit seen by the sampler's own waitpid is recorded", [&] {
        const pid_t child = 1234;
        return linuxTargetExit(child, 3 << 8, child) == 3u && linuxTargetExit(child, SIGKILL, child) == 137u &&
               !linuxTargetExit(child, 0x7f | (SIGTRAP << 8), child) && !linuxTargetExit(child + 1, 3 << 8, child);
    });
#endif
    say(err, std::to_string(passed) + " CPU checks passed, " + std::to_string(failed) + " failed\n");
    return failed == 0 ? 0 : 1;
}

#ifdef _WIN32

std::runtime_error winError(std::string_view action)
{
    return std::runtime_error(std::string(action) + ": Windows error " + std::to_string(GetLastError()));
}

std::wstring local(std::wstring path)
{
    auto result = localProfilePath(std::move(path));
    if (!result) throw std::runtime_error(result.error());
    return std::move(*result);
}

std::wstring commandLine(std::wstring_view program, const std::vector<std::wstring>& args)
{
    std::wstring command = quoteWindowsArg(program);
    for (const auto& arg : args) command += L' ' + quoteWindowsArg(arg);
    if (command.size() >= 32767) throw std::runtime_error("CPU command line exceeds Windows limit");
    return command;
}

void writeNew(const std::wstring& path, std::string_view bytes)
{
    Handle file(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.value == INVALID_HANDLE_VALUE) throw winError("create new CPU evidence file");
    DWORD written = 0;
    if (bytes.size() > std::numeric_limits<DWORD>::max() ||
        !WriteFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) || written != bytes.size())
        throw winError("write CPU evidence");
}

std::string boundedRead(const std::wstring& path)
{
    Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    if (file.value == INVALID_HANDLE_VALUE) throw winError("open CPU evidence");
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.value, &size) || size.QuadPart < 0 || static_cast<ULONGLONG>(size.QuadPart) > reportLimit)
        throw std::runtime_error("CPU evidence exceeds 16 MiB or cannot be sized");
    std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    if (!ReadFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size())
        throw winError("read CPU evidence");
    return bytes;
}

struct Child {
    Handle process, thread;
    DWORD pid = 0;
    DWORD tid = 0;
};

Child startChild(const std::wstring& executable, const std::vector<std::wstring>& arguments,
                 const std::optional<std::wstring>& log, DWORD flags, DWORD logDisposition = CREATE_NEW)
{
    SECURITY_ATTRIBUTES security{ sizeof(security), nullptr, TRUE };
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0, nullptr));
    Handle output;
    if (log) {
        const DWORD share = logDisposition == CREATE_ALWAYS ? (FILE_SHARE_READ | FILE_SHARE_WRITE) : FILE_SHARE_READ;
        output.reset(CreateFileW(log->c_str(), GENERIC_WRITE, share, &security, logDisposition, FILE_ATTRIBUTE_NORMAL, nullptr));
    } else {
        output.reset(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0, nullptr));
    }
    if (input.value == INVALID_HANDLE_VALUE || output.value == INVALID_HANDLE_VALUE) throw winError("open CPU child I/O");
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    auto* attributes = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) throw winError("initialize CPU child handles");
    struct Cleanup {
        PPROC_THREAD_ATTRIBUTE_LIST value;
        ~Cleanup() { DeleteProcThreadAttributeList(value); }
    } cleanup{ attributes };
    HANDLE handles[]{ input.value, output.value };
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, static_cast<void*>(handles),
                                   sizeof(handles), nullptr, nullptr))
        throw winError("restrict CPU child handles");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input.value;
    startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = output.value;
    startup.lpAttributeList = attributes;
    auto command = commandLine(executable, arguments);
    PROCESS_INFORMATION information{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                        flags | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &information))
        throw winError("start CPU child");
    return { Handle(information.hProcess), Handle(information.hThread), information.dwProcessId, information.dwThreadId };
}

DWORD runTool(const std::wstring& executable, const std::vector<std::wstring>& arguments,
              const std::wstring& log, DWORD timeout = 120000)
{
    auto child = startChild(executable, arguments, log, CREATE_NO_WINDOW);
    const auto wait = WaitForSingleObject(child.process.value, timeout);
    if (wait != WAIT_OBJECT_0) {
        if (wait == WAIT_TIMEOUT) {
            TerminateProcess(child.process.value, ERROR_TIMEOUT);
            WaitForSingleObject(child.process.value, 15000);
            throw std::runtime_error("CPU recording/analysis tool timed out; inspect preserved tool logs");
        }
        throw winError("wait for CPU tool");
    }
    DWORD code = 0;
    if (!GetExitCodeProcess(child.process.value, &code)) throw winError("read CPU tool exit code");
    return code;
}

std::wstring systemWpr()
{
    std::array<wchar_t, 32768> directory{};
    const auto length = GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size()));
    if (!length || length >= directory.size()) throw winError("find Windows system directory");
    return local(std::wstring(directory.data(), length) + L"\\wpr.exe");
}

std::wstring xperfPath()
{
    std::array<wchar_t, 32768> found{};
    const auto length = SearchPathW(nullptr, L"xperf.exe", nullptr, static_cast<DWORD>(found.size()), found.data(), nullptr);
    if (length && length < found.size()) return local(std::wstring(found.data(), length));
    const auto size = GetEnvironmentVariableW(L"ProgramFiles(x86)", found.data(), static_cast<DWORD>(found.size()));
    if (size && size < found.size()) {
        const auto candidate = std::wstring(found.data(), size) + L"\\Windows Kits\\10\\Windows Performance Toolkit\\xperf.exe";
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) return local(candidate);
    }
    throw std::runtime_error("xperf.exe is unavailable; install Windows Performance Toolkit explicitly (no automatic download)");
}

NumaTopology readNumaTopology()
{
    NumaTopology topology;
    DWORD bytes = 0;
    if (GetLogicalProcessorInformationEx(RelationAll, nullptr, &bytes) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        topology.error = "GetLogicalProcessorInformationEx(RelationAll) failed: " +
                         std::to_string(GetLastError());
        return topology;
    }
    std::vector<unsigned char> data(bytes);
    if (!GetLogicalProcessorInformationEx(RelationAll,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data.data()), &bytes)) {
        topology.error = "GetLogicalProcessorInformationEx(RelationAll) failed: " +
                         std::to_string(GetLastError());
        return topology;
    }
    for (DWORD offset = 0; offset < bytes;) {
        if (bytes - offset < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor)) {
            topology.error = "Invalid NUMA topology record";
            topology.nodes.clear();
            return topology;
        }
        const auto* entry = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(data.data() + offset);
        if (entry->Size < offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor) ||
            entry->Size > bytes - offset) {
            topology.error = "Invalid NUMA topology record size";
            topology.nodes.clear();
            return topology;
        }
        if (entry->Relationship == RelationNumaNode || entry->Relationship == RelationNumaNodeEx) {
            constexpr auto masksOffset = offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, NumaNode.GroupMasks);
            if (entry->Size < masksOffset) {
                topology.error = "Truncated NUMA processor masks";
                topology.nodes.clear();
                return topology;
            }
            const WORD count = entry->NumaNode.GroupCount ? entry->NumaNode.GroupCount : 1;
            if (count > (entry->Size - masksOffset) / sizeof(GROUP_AFFINITY)) {
                topology.error = "Invalid NUMA processor-mask count";
                topology.nodes.clear();
                return topology;
            }
            NumaNode node;
            node.id = entry->NumaNode.NodeNumber;
            for (WORD groupIndex = 0; groupIndex < count; ++groupIndex) {
                const GROUP_AFFINITY& affinity = entry->NumaNode.GroupMasks[groupIndex];
                for (unsigned int processor = 0; processor < sizeof(KAFFINITY) * 8; ++processor)
                    if (affinity.Mask & (static_cast<KAFFINITY>(1) << processor))
                        node.processors.push_back({ affinity.Group, static_cast<std::uint16_t>(processor) });
            }
            ULONGLONG available = 0;
            if (node.id <= std::numeric_limits<USHORT>::max() &&
                GetNumaAvailableMemoryNodeEx(static_cast<USHORT>(node.id), &available))
                node.availableMemoryBytes = available;
            if (node.processors.empty()) {
                topology.error = "NUMA node has no active logical processors";
                topology.nodes.clear();
                return topology;
            }
            topology.nodes.push_back(std::move(node));
        }
        offset += entry->Size;
    }
    if (topology.nodes.empty()) {
        topology.error = "Windows reported no NUMA node topology";
        return topology;
    }
    std::sort(topology.nodes.begin(), topology.nodes.end(), [](const NumaNode& left, const NumaNode& right) {
        return left.id < right.id;
    });
    topology.complete = true;
    return topology;
}

std::optional<std::uint64_t> relativeAddress(std::string_view text)
{
    if (!text.starts_with("0x") || text.size() < 3) return std::nullopt;
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data() + 2, text.data() + text.size(), value, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return std::nullopt;
    return value;
}

void resolveSourceLocations(CpuData& data, const std::wstring& target)
{
    std::vector<Function*> functions;
    std::vector<std::uint64_t> offsets;
    auto collect = [&](std::vector<Function>& list) {
        for (Function& function : list) {
            if (const auto rva = relativeAddress(function.address)) {
                functions.push_back(&function);
                offsets.push_back(*rva);
            }
        }
    };
    collect(data.functions);
    for (ThreadProfile& thread : data.threads) collect(thread.functions);
    if (offsets.empty()) {
        data.sourceError = "No sampled function-entry addresses could be mapped.";
        return;
    }
    const auto located = locateCode(utf16ToUtf8(target), offsets);
    if (!located) {
        data.sourceError = located.error();
        return;
    }
    std::size_t foundLines = 0;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const CodeLocation& location = (*located)[i];
        if (location.file.empty()) continue;
        functions[i]->sourcePath = location.file;
        functions[i]->sourceLine = location.line;
        ++foundLines;
    }
    if (!foundLines)
        data.sourceError = "The matching PDB did not provide source lines for sampled function entries.";
}

constexpr std::string_view wprProfile =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?><WindowsPerformanceRecorder Version=\"1.0\"><Profiles>"
    "<SystemCollector Id=\"CpuCollector\" Name=\"Forge CPU sampling\"><BufferSize Value=\"64\"/><Buffers Value=\"128\"/></SystemCollector>"
    "<SystemProvider Id=\"CpuProvider\"><Keywords><Keyword Value=\"ProcessThread\"/><Keyword Value=\"Loader\"/>"
    "<Keyword Value=\"SampledProfile\"/></Keywords><Stacks><Stack Value=\"SampledProfile\"/></Stacks></SystemProvider>"
    "<Profile Id=\"ForgeCpu.Verbose.File\" Name=\"ForgeCpu\" Description=\"Forge sampled CPU capture\" LoggingMode=\"File\" DetailLevel=\"Verbose\">"
    "<Collectors><SystemCollectorId Value=\"CpuCollector\"><SystemProviderId Value=\"CpuProvider\"/></SystemCollectorId></Collectors>"
    "</Profile></Profiles></WindowsPerformanceRecorder>";

bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::uint64_t evidenceBytes(const std::wstring& directory, unsigned int depth = 0)
{
    if (depth > 8) throw std::runtime_error("CPU evidence directory nesting limit exceeded");
    WIN32_FIND_DATAW entry{};
    const HANDLE search = FindFirstFileW((directory + L"\\*").c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) throw winError("inspect CPU evidence size");
    struct SearchCleanup {
        HANDLE handle;
        ~SearchCleanup() { FindClose(handle); }
    } cleanup{ search };
    std::uint64_t total = 0;
    do {
        if (std::wcscmp(entry.cFileName, L".") == 0 || std::wcscmp(entry.cFileName, L"..") == 0) continue;
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) throw std::runtime_error("CPU evidence contains an unsupported reparse path");
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            total += evidenceBytes(directory + L"\\" + entry.cFileName, depth + 1);
        else total += (static_cast<std::uint64_t>(entry.nFileSizeHigh) << 32) | entry.nFileSizeLow;
        if (total > 256 * 1024 * 1024) throw std::runtime_error("CPU evidence exceeded sampled 256 MiB recording guard; target continues");
    } while (FindNextFileW(search, &entry));
    if (GetLastError() != ERROR_NO_MORE_FILES) throw winError("enumerate CPU evidence size");
    return total;
}

void waitForRecorderStop(const std::wstring& root, DWORD duration)
{
    const auto started = GetTickCount64();
    auto checked = started;
    while (!exists(root + L"\\stop")) {
        if (GetTickCount64() - started > static_cast<ULONGLONG>(duration) + 15000)
            throw std::runtime_error("CPU recorder safety deadline reached");
        if (GetTickCount64() - checked >= 250) {
            evidenceBytes(root);
            checked = GetTickCount64();
        }
        Sleep(25);
    }
}

int recorder(const std::wstring& directory, DWORD duration)
{
    const auto root = local(directory);
    const auto leaf = root.substr(root.find_last_of(L"\\/") + 1);
    if (leaf.size() > 128 || leaf.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::wstring::npos)
        throw std::runtime_error("CPU report directory name must contain only letters, digits, dash or underscore");
    const auto instance = L"ForgeCpu-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    const auto wpr = systemWpr();
    bool owned = false, attempted = false;
    int result = 1;
    std::string failure;
    try {
        writeNew(root + L"\\cpu.wprp", wprProfile);
        Handle profileLock(CreateFileW((root + L"\\cpu.wprp").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                       OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (profileLock.value == INVALID_HANDLE_VALUE) throw winError("lock fixed CPU recording profile");
        BY_HANDLE_FILE_INFORMATION profileInfo{};
        if (!GetFileInformationByHandle(profileLock.value, &profileInfo) ||
            (profileInfo.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            boundedRead(root + L"\\cpu.wprp") != wprProfile)
            throw std::runtime_error("CPU recording profile changed before it could be locked");
        attempted = true;
        if (runTool(wpr, { L"-start", root + L"\\cpu.wprp!ForgeCpu", L"-filemode", L"-recordtempto", root, L"-instancename", instance }, root + L"\\recorder-start.log") != 0)
            throw std::runtime_error("WPR start failed; inspect recorder-start.log (system profiling privilege may be unavailable)");
        owned = true;
        writeNew(root + L"\\ready", utf16ToUtf8(instance));
        waitForRecorderStop(root, duration);
        result = 0;
    } catch (const std::exception& error) {
        failure = error.what();
    }
    if (!owned && attempted) {
        try {
            owned = runTool(wpr, { L"-status", L"-instancename", instance }, root + L"\\recorder-ownership.log") == 0;
        } catch (const std::exception& error) {
            failure += "; cannot determine owned recorder state: " + std::string(error.what());
        }
    }
    if (owned) {
        try {
            if (runTool(wpr, { L"-stop", root + L"\\cpu.etl", L"-skipPdbGen", L"-instancename", instance },
                        root + L"\\recorder-stop.log") != 0)
                throw std::runtime_error("WPR STOP failed; inspect recorder-stop.log and named instance " + utf16ToUtf8(instance));
        } catch (const std::exception& error) {
            failure += (failure.empty() ? "" : "; ") + std::string(error.what());
            result = 1;
        }
    }
    if (!failure.empty()) writeNew(root + L"\\recorder-error.txt", failure);
    return result;
}

volatile LONG interrupted = 0;
BOOL WINAPI interruptHandler(DWORD signal)
{
    if (signal != CTRL_C_EVENT && signal != CTRL_BREAK_EVENT) return FALSE;
    InterlockedExchange(&interrupted, 1);
    return TRUE;
}

bool cancelled(HANDLE input)
{
    if (InterlockedCompareExchange(&interrupted, 0, 0)) return true;
    if (!input) return false;
    DWORD available = 0;
    if (PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr)) return available != 0;
    if (GetLastError() == ERROR_BROKEN_PIPE || GetLastError() == ERROR_PIPE_NOT_CONNECTED) return true;
    throw winError("read CPU cancellation pipe");
}

// While it exists, Ctrl+C and Ctrl+Break request cancellation (`cancelled` then says so) instead of
// ending forge.
struct CancelScope {
    CancelScope()
    {
        InterlockedExchange(&interrupted, 0);
        if (!SetConsoleCtrlHandler(interruptHandler, TRUE)) throw winError("register CPU cancellation");
    }
    ~CancelScope() { SetConsoleCtrlHandler(interruptHandler, FALSE); }
    CancelScope(const CancelScope&) = delete;
    CancelScope& operator=(const CancelScope&) = delete;
};

struct Environment {
    std::vector<std::pair<std::wstring, std::optional<std::wstring>>> previous;
    Environment() = default;
    Environment(const Environment&) = delete;
    Environment& operator=(const Environment&) = delete;

    void set(const std::wstring& name, const std::wstring& value)
    {
        const DWORD size = GetEnvironmentVariableW(name.c_str(), nullptr, 0);
        std::optional<std::wstring> old;
        if (size) {
            std::wstring text(size, L'\0');
            if (!GetEnvironmentVariableW(name.c_str(), text.data(), size)) throw winError("read symbol environment");
            text.resize(size - 1);
            old = std::move(text);
        }
        previous.emplace_back(name, std::move(old));
        if (!SetEnvironmentVariableW(name.c_str(), value.empty() ? nullptr : value.c_str())) throw winError("set local symbol environment");
    }
    ~Environment()
    {
        for (const auto& [name, value] : previous) SetEnvironmentVariableW(name.c_str(), value ? value->c_str() : nullptr);
    }
};

int captureCpu(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (args.size() < 4 || args[0] != "--capture") throw std::runtime_error("expected --capture new-directory [options] -- absolute.exe [args]");
    HANDLE tokenValue = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tokenValue)) throw winError("query CPU parent token");
    Handle token(tokenValue);
    TOKEN_ELEVATION elevation{};
    DWORD tokenBytes = 0;
    if (!GetTokenInformation(token.value, TokenElevation, &elevation, sizeof(elevation), &tokenBytes)) throw winError("query CPU parent elevation");
    if (elevation.TokenIsElevated) throw std::runtime_error("run CPU capture from an unelevated terminal or VS Code; only the recorder helper may elevate");
    DWORD duration = 10000;
    bool elevate = false, pipe = false, durationSeen = false;
    std::size_t separator = 2;
    for (; separator < args.size() && args[separator] != "--"; ++separator) {
        if (args[separator] == "--duration-ms" && !durationSeen && separator + 1 < args.size()) {
            const auto value = number(args[++separator]);
            if (value < 100 || value > 60000) throw std::runtime_error("CPU duration must be 100..60000 ms");
            duration = static_cast<DWORD>(value);
            durationSeen = true;
        } else if (args[separator] == "--elevate-recorder" && !elevate) elevate = true;
        else if (args[separator] == "--cancel-stdin" && !pipe) pipe = true;
        else throw std::runtime_error("unknown or repeated CPU capture option");
    }
    if (separator + 1 >= args.size() || args[separator] != "--") throw std::runtime_error("CPU capture requires -- executable [arguments]");
    const auto target = local(utf8ToUtf16(args[separator + 1]));
    const auto pdb = verifyLocalProfilePdb(target);
    if (!pdb) throw std::runtime_error(pdb.error());
    const auto xperf = xperfPath();
    systemWpr();
    auto root = utf8ToUtf16(args[1]);
    const auto slash = root.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash + 1 == root.size()) throw std::runtime_error("CPU capture requires a new absolute local directory");
    const auto parent = local(root.substr(0, slash));
    const auto leaf = root.substr(slash + 1);
    if (leaf.empty() || leaf.size() > 128 || leaf.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::wstring::npos)
        throw std::runtime_error("CPU report directory name must use letters, digits, dash or underscore");
    root = parent + L"\\" + leaf;
    HANDLE input = nullptr;
    if (pipe) {
        input = GetStdHandle(STD_INPUT_HANDLE);
        DWORD available = 0;
        if (GetFileType(input) != FILE_TYPE_PIPE || !PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr))
            throw std::runtime_error("--cancel-stdin requires a redirected readable pipe");
    }
    if (!CreateDirectoryW(root.c_str(), nullptr)) throw winError("reserve CPU report directory (existing paths refused)");
    CpuData data;
    NumaTopology numa = readNumaTopology();
    std::optional<std::uint64_t> eventsLost, buffersLost;
    std::optional<double> period;
    bool captureComplete = false, analysisComplete = false, threadBreakdownComplete = false, callPathAnalysisComplete = false;
    bool resumed = false, runningAtStop = false, targetComplete = false;
    DWORD targetPid = 0, targetExit = 0;
    std::string reason = "error", failure;
    Handle helper;
    std::optional<Child> targetChild;
    const CancelScope cancelScope;
    auto stopRecorder = [&] {
        if (!helper.value) return;
        if (!exists(root + L"\\stop")) writeNew(root + L"\\stop", "");
        if (WaitForSingleObject(helper.value, 150000) != WAIT_OBJECT_0)
            throw std::runtime_error("recorder helper did not finish; inspect the owned instance name in ready and recorder logs");
        DWORD exit = 0;
        if (!GetExitCodeProcess(helper.value, &exit)) throw winError("read recorder exit");
        if (exit != 0) {
            const auto message = exists(root + L"\\recorder-error.txt") ? boundedRead(root + L"\\recorder-error.txt") : "recorder helper failed or UAC was denied";
            throw std::runtime_error(message);
        }
    };
    try {
        if (cancelled(input)) throw std::runtime_error("CPU capture cancelled before target launch");
        std::array<wchar_t, 32768> image{};
        const auto length = GetModuleFileNameW(nullptr, image.data(), static_cast<DWORD>(image.size()));
        if (!length || length >= image.size()) throw winError("find recorder helper executable");
        const std::wstring ownImage = local(std::wstring(image.data(), length));
        const std::vector<std::wstring> helperArgs{ L"cpu", L"--recorder-helper", root, std::to_wstring(duration) };
        say(err, "Starting bounded WPR CPU recorder; only the recorder may request elevation.\n");
        if (elevate) {
            auto parameters = commandLine(L"", helperArgs);
            parameters.erase(0, 3);
            SHELLEXECUTEINFOW shell{};
            shell.cbSize = sizeof(shell);
            shell.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
            shell.lpVerb = L"runas";
            shell.lpFile = ownImage.c_str();
            shell.lpParameters = parameters.c_str();
            shell.nShow = SW_HIDE;
            if (!ShellExecuteExW(&shell)) throw winError("request recorder-only elevation (UAC may have been declined)");
            helper.value = shell.hProcess;
        } else {
            auto child = startChild(ownImage, helperArgs, root + L"\\helper.log", CREATE_NO_WINDOW);
            helper.value = std::exchange(child.process.value, nullptr);
        }
        const auto waiting = GetTickCount64();
        while (!exists(root + L"\\ready")) {
            if (WaitForSingleObject(helper.value, 0) == WAIT_OBJECT_0) {
                stopRecorder();
                throw std::runtime_error("CPU recorder exited before ready");
            }
            if (cancelled(input)) throw std::runtime_error("CPU capture cancelled before target launch");
            if (GetTickCount64() - waiting > 15000) throw std::runtime_error("CPU recorder readiness deadline reached");
            Sleep(25);
        }
        std::vector<std::wstring> arguments;
        for (std::size_t index = separator + 2; index < args.size(); ++index) arguments.push_back(utf8ToUtf16(args[index]));
        targetChild.emplace(startChild(target, arguments, root + L"\\target.log", CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP));
        targetPid = targetChild->pid;
        if (cancelled(input)) throw std::runtime_error("CPU capture cancelled before target resume");
        if (ResumeThread(targetChild->thread.value) == static_cast<DWORD>(-1)) throw winError("resume CPU target");
        resumed = true;
        say(err, "Sampling target CPU stacks. At the limit or cancellation, recording stops and the target continues.\n");
        const auto started = GetTickCount64();
        for (;;) {
            if (WaitForSingleObject(targetChild->process.value, 0) == WAIT_OBJECT_0) {
                reason = "exited";
                break;
            }
            if (cancelled(input)) {
                reason = "cancelled";
                break;
            }
            if (GetTickCount64() - started >= duration) {
                reason = "duration";
                break;
            }
            if (WaitForSingleObject(helper.value, 0) == WAIT_OBJECT_0) throw std::runtime_error("CPU recorder exited during capture");
            Sleep(10);
        }
        runningAtStop = WaitForSingleObject(targetChild->process.value, 0) == WAIT_TIMEOUT;
        if (!runningAtStop) {
            if (!GetExitCodeProcess(targetChild->process.value, &targetExit)) throw winError("read CPU target exit");
            targetComplete = true;
        }
        stopRecorder();
        if (reason == "cancelled") throw std::runtime_error("CPU recording cancelled; resumed target was left running");
        say(err, "Analyzing completed CPU trace with local target symbols only.\n");
        Environment environment;
        const auto directory = target.substr(0, target.find_last_of(L"\\/"));
        environment.set(L"_NT_SYMBOL_PATH", directory);
        environment.set(L"_NT_ALT_SYMBOL_PATH", L"");
        environment.set(L"_NT_SOURCE_PATH", L"");
        environment.set(L"_NT_SYMCACHE_PATH", root + L"\\symcache");
        std::vector<std::wstring> analysisArgs{
            L"-i", root + L"\\cpu.etl", L"-symbols",
            L"-a", L"tracestats", L"-ao", root + L"\\trace-summary.txt",
            L"-a", L"profile", L"-freq", L"-ao", root + L"\\sampling-frequency.txt",
            L"-a", L"stack", L"-pid", std::to_wstring(targetPid), L"-butterfly", L"1", L"-ao", root + L"\\stacks.html"
        };
        if (runTool(xperf, analysisArgs, root + L"\\xperf.log", 600000) != 0)
            throw std::runtime_error("xperf analysis failed; inspect xperf.log");
        const auto stats = boundedRead(root + L"\\trace-summary.txt");
        eventsLost = counter(stats, "Total # Lost Events");
        buffersLost = counter(stats, "Total # Lost Buffers");
        if (*eventsLost || *buffersLost) throw std::runtime_error("CPU trace lost events or buffers");
        captureComplete = true;
        period = samplePeriod(boundedRead(root + L"\\sampling-frequency.txt"));
        data = parseStacks(boundedRead(root + L"\\stacks.html"), targetPid);
        const auto threadInventoryPath = root + L"\\thread-inventory.csv";
        if (runTool(xperf, { L"-i", root + L"\\cpu.etl", L"-o", threadInventoryPath, L"-a", L"process", L"-thread" },
                    root + L"\\thread-inventory.log") != 0)
            throw std::runtime_error("xperf thread inventory failed; inspect thread-inventory.log");
        const auto threadIds = parseThreadIds(boundedRead(threadInventoryPath), targetPid);
        if (!DeleteFileW(threadInventoryPath.c_str())) throw winError("remove temporary CPU thread inventory");
        std::uint64_t threadHits = 0, threadReportBytes = 0;
        std::size_t functionRowCount = data.functions.size(), threadCallPathRows = 0;
        std::map<std::pair<std::string, std::string>, std::pair<std::uint64_t, std::uint64_t>> threadWeights;
        std::size_t threadIndex = 0;
        const auto threadAnalysisStarted = GetTickCount64();
        for (const auto tid : threadIds) {
            const auto elapsed = GetTickCount64() - threadAnalysisStarted;
            if (elapsed >= 600000) throw std::runtime_error("CPU per-thread analysis exceeded its 10-minute deadline");
            const auto timeout = static_cast<DWORD>(std::min<std::uint64_t>(120000, 600000 - elapsed));
            ++threadIndex;
            say(err, "Analyzing CPU thread " + std::to_string(threadIndex) + "/" +
                     std::to_string(threadIds.size()) + " (TID " + std::to_string(tid) + ").\n");
            const auto path = root + L"\\thread-" + std::to_wstring(tid) + L".html";
            if (runTool(xperf, { L"-i", root + L"\\cpu.etl", L"-symbols", L"-o", path,
                                L"-a", L"stack", L"-pid", std::to_wstring(targetPid), L"-tid", std::to_wstring(tid),
                                L"-butterfly", L"1" },
                        root + L"\\xperf-thread-" + std::to_wstring(tid) + L".log", timeout) != 0)
                throw std::runtime_error("xperf per-thread analysis failed; inspect the matching xperf-thread log");
            const auto html = boundedRead(path);
            threadReportBytes += html.size();
            if (threadReportBytes > 128 * 1024 * 1024) throw std::runtime_error("CPU per-thread reports exceed 128 MiB");
            auto thread = parseStacks(html, targetPid, tid);
            if (!DeleteFileW(path.c_str())) throw winError("remove temporary CPU thread report");
            if (thread.hits == 0) continue;
            if (!thread.callPathsComplete) throw std::runtime_error("CPU thread call-path analysis is incomplete");
            if (thread.hits > safeInteger - threadHits) throw std::runtime_error("CPU thread stack-hit total overflow");
            threadHits += thread.hits;
            if (thread.functions.size() > reportFunctionRowLimit - functionRowCount)
                throw std::runtime_error("CPU function rows across process and threads exceed 100000");
            functionRowCount += thread.functions.size();
            threadCallPathRows += thread.callPathEdges;
            if (data.callPathEdges + threadCallPathRows > threadCallPathLimit)
                throw std::runtime_error("CPU per-thread call-path edges exceed 50000");
            for (const auto& function : thread.functions) {
                auto& weight = threadWeights[{ function.name, function.address }];
                if (function.self > safeInteger - weight.first || function.inclusive > safeInteger - weight.second)
                    throw std::runtime_error("CPU thread function-weight total overflow");
                weight.first += function.self;
                weight.second += function.inclusive;
            }
            data.threads.push_back({ tid, thread.hits, std::move(thread.functions) });
        }
        if (threadHits != data.hits) throw std::runtime_error("CPU per-thread stack hits do not match process total");
        for (const auto& function : data.functions) {
            const auto found = threadWeights.find({ function.name, function.address });
            if (found == threadWeights.end() || found->second.first != function.self || found->second.second != function.inclusive)
                throw std::runtime_error("CPU per-thread function weights do not match process total");
            threadWeights.erase(found);
        }
        if (!threadWeights.empty()) throw std::runtime_error("CPU per-thread reports contain unmatched functions");
        threadBreakdownComplete = true;
        callPathAnalysisComplete = data.callPathsComplete;
        const auto basename = utf16ToUtf8(target.substr(target.find_last_of(L"\\/") + 1)) + '!';
        if (std::none_of(data.functions.begin(), data.functions.end(), [&](const Function& function) {
                return function.self != 0 && function.name.size() >= basename.size() &&
                       _strnicmp(function.name.c_str(), basename.c_str(), basename.size()) == 0 &&
                       function.name.find("***unknown***") == std::string::npos;
            })) throw std::runtime_error("no sampled executable self stacks resolved using the adjacent PDB");
        resolveSourceLocations(data, target);
        analysisComplete = callPathAnalysisComplete;
    } catch (const std::exception& error) {
        failure = error.what();
        try {
            if (helper.value && WaitForSingleObject(helper.value, 0) != WAIT_OBJECT_0) stopRecorder();
        } catch (const std::exception& cleanup) {
            failure += "; " + std::string(cleanup.what());
        }
        if (targetChild && !resumed) {
            if (!TerminateProcess(targetChild->process.value, ERROR_CANCELLED) ||
                WaitForSingleObject(targetChild->process.value, 15000) != WAIT_OBJECT_0)
                failure += "; failed to clean up never-resumed target";
        }
        if (targetChild && resumed && !targetComplete)
            runningAtStop = WaitForSingleObject(targetChild->process.value, 0) == WAIT_TIMEOUT;
    }
    auto report = reportJson(utf16ToUtf8(target), targetPid, targetComplete, runningAtStop, targetExit, reason,
                             captureComplete, analysisComplete, threadBreakdownComplete, callPathAnalysisComplete,
                             eventsLost, buffersLost, period, data, numa, failure);
    if (report.size() > reportLimit && !data.threads.empty()) {
        data.threads.clear();
        threadBreakdownComplete = false;
        callPathAnalysisComplete = false;
        analysisComplete = false;
        failure += (failure.empty() ? "" : "; ") + std::string("per-thread CPU report exceeded 16 MiB");
        report = reportJson(utf16ToUtf8(target), targetPid, targetComplete, runningAtStop, targetExit, reason,
                            captureComplete, analysisComplete, threadBreakdownComplete, callPathAnalysisComplete,
                            eventsLost, buffersLost, period, data, numa, failure);
    }
    if (report.size() > reportLimit) throw std::runtime_error("normalized CPU report exceeds 16 MiB; raw evidence retained");
    writeNew(root + L"\\profile.json", report);
    say(out, report);
    if (!failure.empty()) say(err, "forge cpu: " + failure + "\n");
    return analysisComplete && failure.empty() ? 0 : 1;
}

std::wstring resolveWindowsExecutable(std::string_view raw)
{
    const std::wstring wide = utf8ToUtf16(raw);
    std::wstring candidate;
    if (wide.find_first_of(L"\\/") != std::wstring::npos) {
        std::array<wchar_t, 32768> full{};
        const DWORD len = GetFullPathNameW(wide.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
        if (!len || len >= full.size()) throw winError("resolve executable path");
        candidate.assign(full.data(), len);
    } else {
        std::array<wchar_t, 32768> found{};
        const DWORD len = SearchPathW(nullptr, wide.c_str(), L".exe", static_cast<DWORD>(found.size()), found.data(), nullptr);
        if (!len || len >= found.size())
            throw std::runtime_error("cannot find executable: " + std::string(raw));
        candidate.assign(found.data(), len);
    }
    const DWORD attrs = GetFileAttributesW(candidate.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
        throw std::runtime_error("executable does not exist: " + utf16ToUtf8(candidate));
    if (attrs & FILE_ATTRIBUTE_DIRECTORY)
        throw std::runtime_error("executable path is a directory: " + utf16ToUtf8(candidate));
    return candidate;
}

// The child a sampler starts: its resolved executable, its arguments and log as Windows takes them,
// and the stdin pipe whose byte or end cancels sampling (null without --cancel-stdin).
struct WindowsLaunch {
    std::wstring target;
    std::vector<std::wstring> arguments;
    std::optional<std::wstring> log;
    HANDLE cancelInput = nullptr;
};

WindowsLaunch windowsLaunch(const SampleChildOptions& options)
{
    WindowsLaunch launch;
    launch.target = resolveWindowsExecutable(options.executable);
    for (const std::string& arg : options.arguments) launch.arguments.push_back(utf8ToUtf16(arg));
    if (options.childLogPath) launch.log = utf8ToUtf16(*options.childLogPath);
    if (options.cancelStdin) {
        launch.cancelInput = GetStdHandle(STD_INPUT_HANDLE);
        DWORD available = 0;
        if (GetFileType(launch.cancelInput) != FILE_TYPE_PIPE ||
            !PeekNamedPipe(launch.cancelInput, nullptr, 0, nullptr, &available, nullptr))
            throw std::runtime_error("--cancel-stdin requires a redirected readable pipe");
    }
    return launch;
}

// Starts launch's child suspended, so a sampler can prepare before it runs.
Child startSampledChild(const WindowsLaunch& launch)
{
    return startChild(launch.target, launch.arguments, launch.log, CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP, CREATE_ALWAYS);
}

// Refuses a 32-bit (WOW64) target process: the samplers read x64 thread contexts and images.
void refuseWow64(HANDLE process)
{
    BOOL isWow64 = FALSE;
    if (IsWow64Process(process, &isWow64) && isWow64)
        throw std::runtime_error("32-bit WOW64 targets are not supported by --sample-child; profile an x64 executable");
}

// A module loaded in a sampled process: where it is mapped, its file, and its file name.
struct WinModule {
    DWORD64 base = 0;
    DWORD size = 0;
    std::wstring path;
    std::string name;
};

// Adds to modules, keyed by base address, each module loaded in process pid that is not there yet;
// true if any was added. While the process starts, before its loader lists its modules, the
// snapshot fails and nothing is added.
bool addLoadedModules(DWORD pid, std::map<DWORD64, WinModule>& modules)
{
    Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid));
    if (snap.value == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    if (!Module32FirstW(snap.value, &me)) return false;
    bool added = false;
    do {
        const DWORD64 base = reinterpret_cast<DWORD64>(me.modBaseAddr);
        if (base == 0 || modules.contains(base)) continue;
        modules.emplace(base, WinModule{ base, me.modBaseSize, me.szExePath[0] ? me.szExePath : me.szModule, utf16ToUtf8(me.szModule) });
        added = true;
    } while (Module32NextW(snap.value, &me));
    return added;
}

// Whether process still runs; one that does is terminated with code and waited for (up to 5 s),
// unless keepRunning.
bool stillRunning(HANDLE process, bool keepRunning, DWORD code)
{
    const bool running = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    if (running && !keepRunning) {
        TerminateProcess(process, code);
        WaitForSingleObject(process, 5000);
    }
    return running;
}

int sampleChildWindows(const SampleChildOptions& options, Sink out, Sink err)
{
    const WindowsLaunch launch = windowsLaunch(options);
    const std::wstring& target = launch.target;
    const HANDLE cancelInput = launch.cancelInput;

    // Build offline local symbol search path (target directory + explicit --symbols directories).
    const auto slash = target.find_last_of(L"\\/");
    std::wstring symPath = slash == std::wstring::npos ? L"." : target.substr(0, slash);
    for (const std::string& dir : options.symbolDirs) {
        std::wstring wideDir = utf8ToUtf16(dir);
        if (wideDir.find(L';') != std::wstring::npos)
            throw std::runtime_error("--symbols directory cannot contain a semicolon");
        symPath += L';';
        symPath += wideDir;
    }

    const CancelScope cancelScope;

    NumaTopology numa = readNumaTopology();
    CpuData data;
    std::optional<double> period;
    bool captureComplete = false, analysisComplete = false, threadBreakdownComplete = false, callPathAnalysisComplete = false;
    bool targetComplete = false, runningAtStop = false;
    DWORD targetPid = 0, targetExit = 0;
    std::string reason = "error", failure;
    double elapsedMs = 0.0;

    std::optional<Child> child;
    bool resumed = false;

    try {
        if (cancelled(cancelInput)) throw std::runtime_error("CPU sampling cancelled before target launch");
        child.emplace(startSampledChild(launch));
        targetPid = child->pid;
        refuseWow64(child->process.value);

        std::lock_guard<std::mutex> dbgLock(forgeDbgHelpMutex());
        const DWORD oldSymOptions = SymGetOptions();
        struct SymGuard {
            HANDLE process;
            DWORD oldOptions;
            bool initialized = false;
            void cleanup()
            {
                if (initialized) {
                    SymCleanup(process);
                    initialized = false;
                }
            }
            ~SymGuard()
            {
                cleanup();
                SymSetOptions(oldOptions);
            }
        } walkSymGuard{ child->process.value, oldSymOptions, false };

        // During the live sampling loop, suppress PDB loading (SYMOPT_IGNORE_CVREC + empty search
        // path) so StackWalk64 reads only PE unwind tables (.pdata) in microseconds instead of
        // stalling the sampler for tens of milliseconds while dbghelp parses multi-MB PDB files.
        SymSetOptions(SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                      SYMOPT_IGNORE_NT_SYMPATH | SYMOPT_DISABLE_SYMSRV_AUTODETECT |
                      SYMOPT_IGNORE_CVREC | SYMOPT_DEFERRED_LOADS);
        if (!SymInitializeW(child->process.value, L"", FALSE))
            throw winError("SymInitializeW for child stack walking");
        walkSymGuard.initialized = true;

        struct TrackedThread {
            Handle handle;
            DWORD tid = 0;
            ULONG64 lastCycles = 0;
            bool hasCycles = false;
        };
        std::map<DWORD, TrackedThread> trackedThreads;
        {
            TrackedThread mainThread;
            mainThread.tid = child->tid;
            mainThread.handle = std::move(child->thread);
            ULONG64 initCycles = 0;
            if (QueryThreadCycleTime(mainThread.handle.value, &initCycles)) {
                mainThread.lastCycles = initCycles;
                mainThread.hasCycles = true;
            }
            trackedThreads.emplace(child->tid, std::move(mainThread));
        }

        std::map<DWORD64, WinModule> knownModules;

        // Reads the target's module list and gives dbghelp, for its unwind tables, each module not
        // known before; true if there was one. Given one by one, not through
        // `SymRefreshModuleList`: its own read of the list came back empty in 3 of 40 `cpu-deep`
        // runs where this one listed the executable and ntdll, and with no unwind tables, walks
        // stopped after their first frame until a later read found a new module (16 in a profile).
        auto refreshModules = [&]() -> bool {
            std::vector<DWORD64> had;
            had.reserve(knownModules.size());
            for (const auto& [base, module] : knownModules) had.push_back(base);
            if (!addLoadedModules(targetPid, knownModules)) return false;
            for (const auto& [base, module] : knownModules)
                if (!std::ranges::binary_search(had, base))
                    SymLoadModuleExW(child->process.value, nullptr, module.path.c_str(), nullptr, base, module.size, nullptr, 0);
            return true;
        };

        auto findKnownModule = [&](DWORD64 addr) -> const WinModule* {
            auto it = knownModules.upper_bound(addr);
            if (it == knownModules.begin()) return nullptr;
            --it;
            if (addr >= it->second.base && addr < it->second.base + it->second.size) return &it->second;
            return nullptr;
        };

        auto refreshThreads = [&] {
            for (auto it = trackedThreads.begin(); it != trackedThreads.end();) {
                if (!it->second.handle.value || WaitForSingleObject(it->second.handle.value, 0) == WAIT_OBJECT_0)
                    it = trackedThreads.erase(it);
                else
                    ++it;
            }
            if (trackedThreads.size() >= threadLimit) return;

            // Prefer ntdll!NtGetNextThread (walks only the target process's threads in
            // microseconds) instead of CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD) which snapshots
            // every thread on the OS.
            using NtGetNextThreadFn = LONG(NTAPI*)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
            static const auto ntGetNextThread = reinterpret_cast<NtGetNextThreadFn>(
                GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread"));
            if (ntGetNextThread) {
                constexpr ACCESS_MASK access =
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION | SYNCHRONIZE;
                HANDLE current = nullptr;
                for (std::size_t scanned = 0; scanned < threadLimit * 4; ++scanned) {
                    HANDLE next = nullptr;
                    const LONG status = ntGetNextThread(child->process.value, current, access, 0, 0, &next);
                    if (current) CloseHandle(current);
                    if (status < 0 || !next) break;
                    current = next;
                    const DWORD tid = GetThreadId(next);
                    if (tid == 0 || trackedThreads.find(tid) != trackedThreads.end()) continue;
                    if (trackedThreads.size() >= threadLimit) break;
                    HANDLE dup = nullptr;
                    if (DuplicateHandle(GetCurrentProcess(), next, GetCurrentProcess(), &dup, 0, FALSE,
                                        DUPLICATE_SAME_ACCESS)) {
                        TrackedThread entry;
                        entry.tid = tid;
                        ULONG64 initCycles = 0;
                        if (QueryThreadCycleTime(dup, &initCycles)) {
                            entry.lastCycles = initCycles;
                            entry.hasCycles = true;
                        }
                        entry.handle.reset(dup);
                        trackedThreads.emplace(tid, std::move(entry));
                    }
                }
                if (current) CloseHandle(current);
                return;
            }

            Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
            if (snap.value == INVALID_HANDLE_VALUE) return;
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            if (!Thread32First(snap.value, &te)) return;
            do {
                if (te.th32OwnerProcessID != targetPid) continue;
                if (trackedThreads.find(te.th32ThreadID) != trackedThreads.end()) continue;
                if (trackedThreads.size() >= threadLimit) break;
                Handle h(OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION | SYNCHRONIZE,
                                    FALSE, te.th32ThreadID));
                if (!h.value) continue;
                TrackedThread entry;
                entry.tid = te.th32ThreadID;
                ULONG64 initCycles = 0;
                if (QueryThreadCycleTime(h.value, &initCycles)) {
                    entry.lastCycles = initCycles;
                    entry.hasCycles = true;
                }
                entry.handle = std::move(h);
                trackedThreads.emplace(te.th32ThreadID, std::move(entry));
            } while (Thread32Next(snap.value, &te));
        };

        Handle timer(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
        if (!timer.value) timer.reset(CreateWaitableTimerW(nullptr, TRUE, nullptr));

        auto waitNextTick = [&]() -> bool {
            if (timer.value) {
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>(options.intervalMs) * 10000LL;
                if (SetWaitableTimer(timer.value, &due, 0, nullptr, nullptr, FALSE)) {
                    HANDLE waitHandles[2]{ child->process.value, timer.value };
                    const DWORD res = WaitForMultipleObjects(2, waitHandles, FALSE,
                                                             static_cast<DWORD>(options.intervalMs + 50));
                    return res == WAIT_OBJECT_0;
                }
            }
            return WaitForSingleObject(child->process.value, static_cast<DWORD>(options.intervalMs)) == WAIT_OBJECT_0;
        };

        if (ResumeThread(trackedThreads.at(child->tid).handle.value) == static_cast<DWORD>(-1))
            throw winError("resume CPU sample-child");
        resumed = true;

        struct RawPcSample {
            std::uint32_t threadId = 0;
            std::vector<DWORD64> pcs;
        };
        const auto startedAt = std::chrono::steady_clock::now();
        std::vector<RawPcSample> rawSamples;
        rawSamples.reserve(4096);
        std::vector<DWORD64> rawPcs;
        rawPcs.reserve(options.maxDepth);
        WalkMemory walkMemory;
        walkMemory.process = child->process.value;
        std::uint64_t ticks = 0;
        auto lastThreadRefresh = startedAt;
        auto lastModuleRefresh = startedAt - std::chrono::seconds(1);
        bool lastRefreshAdded = false;
        // Minimum CPU cycle delta (~15 us on a 3 GHz CPU) to count a thread as CPU-active and
        // ignore idle worker threads parked in NtWaitForWorkViaWorkerFactory.
        constexpr ULONG64 minActiveCycles = 50000ULL;

        for (;;) {
            if (WaitForSingleObject(child->process.value, 0) == WAIT_OBJECT_0) {
                reason = "exited";
                break;
            }
            if (cancelled(cancelInput)) {
                reason = "cancelled";
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            const double elapsedNowMs = std::chrono::duration<double, std::milli>(now - startedAt).count();
            if (elapsedNowMs >= static_cast<double>(options.durationMs)) {
                reason = "duration";
                break;
            }

            if (ticks == 0 || std::chrono::duration<double, std::milli>(now - lastThreadRefresh).count() >= 25.0) {
                refreshThreads();
                lastThreadRefresh = now;
            }
            // Until the target's module list has been read, dbghelp holds no unwind tables for it and
            // a walk treats every frame as a leaf: it takes whatever is at the stack pointer as the
            // return address, giving a stack that ends at a stray address. The first read fails
            // while the target starts, so it is retried every tick, and no thread is walked until it
            // succeeds. Measured on a `cpu-deep` child at 2 ms: retried every 10 ms instead, ticks 2
            // to 4 walked without modules in 9 of 10 runs, and 26 of 30 profiles had work-loop
            // samples that did not reach their caller; retried every tick, 0 of 30. Walking the
            // first tick anyway left every sample ending at a thread's root frame in 1 of 20
            // `loader-spin` and 3 of 20 `cpu-deep` profiles; not walking it, 11 and 19 of 20.
            if (knownModules.empty()) {
                lastRefreshAdded = refreshModules();
                lastModuleRefresh = now;
            }

            ++ticks;
            for (auto& [tid, tracked] : trackedThreads) {
                if (!tracked.handle.value || knownModules.empty()) continue;

                // Check thread cycle delta BEFORE calling SuspendThread so idle/waiting threads are
                // never woken or perturbed and never pollute CPU-mode profiles.
                if (!options.wall) {
                    ULONG64 preCycles = 0;
                    if (QueryThreadCycleTime(tracked.handle.value, &preCycles)) {
                        if (tracked.hasCycles) {
                            const ULONG64 delta = preCycles >= tracked.lastCycles ? (preCycles - tracked.lastCycles) : 0;
                            if (delta < minActiveCycles) continue;
                        }
                        tracked.lastCycles = preCycles;
                        tracked.hasCycles = true;
                    }
                }

                rawPcs.clear();
#if defined(_M_X64) || defined(__x86_64__)
                // Hold the thread only to read its registers and copy its stack, and walk the copy
                // after resuming it. Walking while it was held kept it stopped for the whole walk
                // (12.6 ms for 60 frames), which ran deep-stack targets 4 to 6 times slower.
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_FULL;
                bool copied = false;
                {
                    struct SuspendGuard {
                        HANDLE h;
                        bool suspended = false;
                        explicit SuspendGuard(HANDLE handle) : h(handle)
                        {
                            suspended = SuspendThread(h) != static_cast<DWORD>(-1);
                        }
                        ~SuspendGuard()
                        {
                            if (suspended) ResumeThread(h);
                        }
                    } suspend(tracked.handle.value);
                    copied = suspend.suspended && GetThreadContext(tracked.handle.value, &ctx) &&
                             walkMemory.copyStack(ctx.Rsp);
                }
                if (copied) {
                    // Walks the copied stack from the held thread's registers into rawPcs.
                    auto walkCopy = [&] {
                        rawPcs.clear();
                        CONTEXT walked = ctx; // `StackWalk64` unwinds the context it is given
                        activeWalkMemory = &walkMemory;
                        STACKFRAME64 frame{};
                        frame.AddrPC.Offset = walked.Rip;
                        frame.AddrPC.Mode = AddrModeFlat;
                        frame.AddrFrame.Offset = walked.Rbp;
                        frame.AddrFrame.Mode = AddrModeFlat;
                        frame.AddrStack.Offset = walked.Rsp;
                        frame.AddrStack.Mode = AddrModeFlat;
                        DWORD64 prevPc = 0, prevSp = 0;
                        for (std::size_t depth = 0; depth < options.maxDepth; ++depth) {
                            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, child->process.value, tracked.handle.value, &frame,
                                             &walked, readWalkMemory, SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
                                break;
                            if (frame.AddrPC.Offset == 0) break;
                            if (depth > 0 && frame.AddrPC.Offset == prevPc && frame.AddrStack.Offset == prevSp) break;
                            rawPcs.push_back(frame.AddrPC.Offset);
                            prevPc = frame.AddrPC.Offset;
                            prevSp = frame.AddrStack.Offset;
                            if (frame.AddrReturn.Offset == 0) break;
                        }
                        activeWalkMemory = nullptr;
                    };
                    walkCopy();
                    // A frame in no known module has no unwind tables, so the walk stops at it: its
                    // module was loaded after the list was last read, as the first read, made while
                    // the target loads, can list only the executable and ntdll. So the list is read
                    // again at once and the copy walked again. Reading it only on a tick at least
                    // 50 ms after the last read, 46 of 200 `cpu-deep` profiles had walks that
                    // stopped at `BaseThreadInitThunk`, which calls the executable's entry point,
                    // in a kernel32 not yet listed; reading at once, with the modules given to
                    // dbghelp one by one, 0 of 200. A read that found nothing new is not repeated
                    // for 50 ms, so that code in no module, such as just-in-time compiled code,
                    // does not have the list read at every walk.
                    const bool unknownFrame = std::ranges::any_of(rawPcs, [&](DWORD64 pc) { return !findKnownModule(pc); });
                    if (unknownFrame && (lastRefreshAdded || std::chrono::duration<double, std::milli>(now - lastModuleRefresh).count() >= 50.0)) {
                        lastRefreshAdded = refreshModules();
                        lastModuleRefresh = now;
                        if (lastRefreshAdded) walkCopy();
                    }
                }
#else
                throw std::runtime_error("--sample-child on Windows currently supports x64 only");
#endif

                if (!rawPcs.empty()) rawSamples.push_back({ static_cast<std::uint32_t>(tid), rawPcs });
            }

            if (waitNextTick()) {
                reason = "exited";
                break;
            }
        }

        const auto finishedAt = std::chrono::steady_clock::now();
        elapsedMs = std::chrono::duration<double, std::milli>(finishedAt - startedAt).count();
        const double elapsedUs = elapsedMs * 1000.0;
        period = ticks > 0 && elapsedUs > 0.0 ? (elapsedUs / static_cast<double>(ticks))
                                              : static_cast<double>(options.intervalMs) * 1000.0;

        // Capture any last-moment loaded modules before the process handle is torn down.
        refreshModules();

        runningAtStop = stillRunning(child->process.value, options.keepRunning, ERROR_TIMEOUT);
        if (!runningAtStop) {
            if (!GetExitCodeProcess(child->process.value, &targetExit)) throw winError("read CPU sample-child exit");
            targetComplete = true;
        }

        // Tear down the lightweight sampling session before offline symbol resolution.
        walkSymGuard.cleanup();

        // Offline symbol & source resolution: load only modules actually hit by sampled PCs.
        std::vector<RawStackSample> samples;
        if (reason != "cancelled" && !rawSamples.empty()) {
            const HANDLE offlineSymHandle = static_cast<HANDLE>(&forgeDbgHelpMutex());
            bool offlineInit = false;
            struct OfflineSymGuard {
                HANDLE h;
                bool& init;
                ~OfflineSymGuard()
                {
                    if (init) SymCleanup(h);
                }
            } offlineGuard{ offlineSymHandle, offlineInit };

            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                          SYMOPT_IGNORE_NT_SYMPATH | SYMOPT_DISABLE_SYMSRV_AUTODETECT |
                          SYMOPT_LOAD_LINES);
            if (SymInitializeW(offlineSymHandle, symPath.c_str(), FALSE)) {
                offlineInit = true;
            }

            std::unordered_map<DWORD64, SYM_TYPE> loadedModuleSymType;
            auto ensureModuleLoaded = [&](const WinModule& mod) -> SYM_TYPE {
                auto it = loadedModuleSymType.find(mod.base);
                if (it != loadedModuleSymType.end()) return it->second;
                SYM_TYPE symType = SymNone;
                if (offlineInit && !mod.path.empty()) {
                    if (SymLoadModuleExW(offlineSymHandle, nullptr, mod.path.c_str(), nullptr,
                                         mod.base, mod.size, nullptr, 0) != 0) {
                        IMAGEHLP_MODULEW64 modInfo{};
                        modInfo.SizeOfStruct = sizeof(modInfo);
                        if (SymGetModuleInfoW64(offlineSymHandle, mod.base, &modInfo)) symType = modInfo.SymType;
                    }
                }
                loadedModuleSymType.emplace(mod.base, symType);
                return symType;
            };

            std::unordered_map<DWORD64, SampledFrame> pcCache;
            auto resolvePc = [&](DWORD64 pc, bool isLeaf) -> SampledFrame {
                const DWORD64 lookupAddr = (!isLeaf && pc > 0) ? (pc - 1) : pc;
                if (auto it = pcCache.find(lookupAddr); it != pcCache.end()) return it->second;

                const WinModule* mod = findKnownModule(lookupAddr);
                SampledFrame resolved;
                if (mod && offlineInit) {
                    const SYM_TYPE symType = ensureModuleLoaded(*mod);
                    alignas(SYMBOL_INFOW) unsigned char symBuf[sizeof(SYMBOL_INFOW) + 1024 * sizeof(wchar_t)]{};
                    auto* symInfo = reinterpret_cast<PSYMBOL_INFOW>(symBuf);
                    symInfo->SizeOfStruct = sizeof(SYMBOL_INFOW);
                    symInfo->MaxNameLen = 1024;
                    DWORD64 displacement = 0;
                    const bool symOk = SymFromAddrW(offlineSymHandle, lookupAddr, &displacement, symInfo) &&
                                       symInfo->NameLen > 0;
                    const bool plausible = symOk &&
                                           !(symInfo->Size > 0 && displacement >= symInfo->Size) &&
                                           !(symType == SymExport && displacement > 4096);
                    if (plausible) {
                        std::wstring_view symWide(symInfo->Name, symInfo->NameLen);
                        while (!symWide.empty() && symWide.back() == L'\0') symWide.remove_suffix(1);
                        resolved.name = boundCpuText(mod->name + "!" + utf16ToUtf8(symWide));
                        const DWORD64 rva = symInfo->Address >= mod->base ? (symInfo->Address - mod->base) : symInfo->Address;
                        resolved.address = formatHexAddress(rva);
                        IMAGEHLP_LINEW64 lineInfo{};
                        lineInfo.SizeOfStruct = sizeof(lineInfo);
                        DWORD lineDisp = 0;
                        if (SymGetLineFromAddrW64(offlineSymHandle, symInfo->Address, &lineDisp, &lineInfo) &&
                            lineInfo.FileName && lineInfo.LineNumber > 0) {
                            resolved.sourcePath = boundCpuText(utf16ToUtf8(lineInfo.FileName));
                            resolved.sourceLine = lineInfo.LineNumber;
                        }
                    } else {
                        const DWORD64 rva = lookupAddr - mod->base;
                        resolved.address = formatHexAddress(rva);
                        resolved.name = boundCpuText(mod->name + "+" + resolved.address);
                    }
                } else if (mod) {
                    const DWORD64 rva = lookupAddr - mod->base;
                    resolved.address = formatHexAddress(rva);
                    resolved.name = boundCpuText(mod->name + "+" + resolved.address);
                } else {
                    resolved.address = formatHexAddress(lookupAddr);
                    resolved.name = boundCpuText("unknown!" + resolved.address);
                }
                if (pcCache.size() < 262144) pcCache.emplace(lookupAddr, resolved);
                return resolved;
            };

            samples.reserve(rawSamples.size());
            for (const RawPcSample& raw : rawSamples) {
                RawStackSample resolvedSample;
                resolvedSample.threadId = raw.threadId;
                resolvedSample.frames.reserve(raw.pcs.size());
                for (std::size_t i = 0; i < raw.pcs.size(); ++i)
                    resolvedSample.frames.push_back(resolvePc(raw.pcs[i], i == 0));
                resolvedSample.frames.resize(framesOfWalk(resolvedSample.frames));
                samples.push_back(std::move(resolvedSample));
            }
        }

        if (reason == "cancelled") {
            failure = "CPU sampling cancelled";
        } else {
            captureComplete = true;
            data = aggregateSamples(samples);
            if (data.hits == 0) {
                failure = "no CPU stack samples were collected before the target exited";
            } else {
                threadBreakdownComplete = true;
                callPathAnalysisComplete = data.callPathsComplete;
                analysisComplete = captureComplete && threadBreakdownComplete && callPathAnalysisComplete;
            }
        }
    } catch (const std::exception& error) {
        failure = error.what();
        if (child && !resumed) {
            TerminateProcess(child->process.value, ERROR_CANCELLED);
            WaitForSingleObject(child->process.value, 5000);
        } else if (child && resumed && !targetComplete) {
            runningAtStop = stillRunning(child->process.value, options.keepRunning, ERROR_CANCELLED);
        }
    }

    const std::optional<std::uint64_t> zeroLoss = captureComplete ? std::optional<std::uint64_t>(0) : std::nullopt;
    const std::string targetUtf8 = utf16ToUtf8(target);
    const std::string report = reportJson(targetUtf8, targetPid, targetComplete, runningAtStop, targetExit, reason,
                                          captureComplete, analysisComplete, threadBreakdownComplete,
                                          callPathAnalysisComplete, zeroLoss, zeroLoss, period, data, numa, failure);
    auto text = [&] {
        return formatSampledCpuText(targetUtf8, targetPid, targetComplete, targetExit, reason, period, elapsedMs, options.wall,
                                    options.top, data, failure);
    };
    return emitReport(options, report, text, failure, analysisComplete, out, err);
}

// The ntdll entry points of the kernel's profile objects, which the SDK does not declare (the
// interface `kernrate` used): NtCreateProfileEx makes one, NtStartProfile and NtStopProfile run it,
// and NtQueryIntervalProfile reads a source's events per sample.
struct ProfileCalls {
    using Create = LONG(NTAPI*)(PHANDLE, HANDLE, PVOID, SIZE_T, ULONG, PULONG, ULONG, ULONG, USHORT, PGROUP_AFFINITY);
    using Control = LONG(NTAPI*)(HANDLE);
    using Interval = LONG(NTAPI*)(ULONG, PULONG);
    Create create = nullptr;
    Control start = nullptr, stop = nullptr;
    Interval interval = nullptr;
};

ProfileCalls profileCalls()
{
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    ProfileCalls calls;
    calls.create = reinterpret_cast<ProfileCalls::Create>(GetProcAddress(ntdll, "NtCreateProfileEx"));
    calls.start = reinterpret_cast<ProfileCalls::Control>(GetProcAddress(ntdll, "NtStartProfile"));
    calls.stop = reinterpret_cast<ProfileCalls::Control>(GetProcAddress(ntdll, "NtStopProfile"));
    calls.interval = reinterpret_cast<ProfileCalls::Interval>(GetProcAddress(ntdll, "NtQueryIntervalProfile"));
    if (!calls.create || !calls.start || !calls.stop || !calls.interval)
        throw std::runtime_error("this Windows has no NtCreateProfileEx, NtStartProfile, NtStopProfile or NtQueryIntervalProfile");
    return calls;
}

std::string ntStatusText(LONG status)
{
    char text[16];
    std::snprintf(text, sizeof text, "0x%08lx", static_cast<unsigned long>(status));
    return text;
}

// This machine's profile sources as TraceQueryInformation lists them (it needs no elevation).
std::vector<unsigned char> profileSources()
{
    std::vector<unsigned char> list(4096);
    for (int attempt = 0; attempt < 2; ++attempt) {
        ULONG returned = 0;
        const ULONG status = TraceQueryInformation(0, TraceProfileSourceListInfo, list.data(), static_cast<ULONG>(list.size()), &returned);
        if (status == ERROR_SUCCESS) {
            list.resize(std::min<std::size_t>(returned, list.size()));
            return list;
        }
        if (status != ERROR_INSUFFICIENT_BUFFER && status != ERROR_MORE_DATA)
            throw std::runtime_error("cannot list this machine's hardware profile sources: Windows error " + std::to_string(status));
        list.resize(std::max<std::size_t>(returned, 2 * list.size()));
    }
    throw std::runtime_error("cannot list this machine's hardware profile sources: the list kept growing");
}

// Virtualization-based security and memory integrity as NtQuerySystemInformation's
// SystemIsolatedUserModeInformation (class 165) gives them, unelevated. On an i5-1035G4 with memory
// integrity on it gave 0x37, as Win32_DeviceGuard there said (VirtualizationBasedSecurityStatus 2,
// running; SecurityServicesRunning 2, memory integrity).
VirtualizationState virtualizationState()
{
    std::array<unsigned char, 16> info{}; // SYSTEM_ISOLATED_USER_MODE_INFORMATION
    ULONG returned = 0;
    const LONG status = NtQuerySystemInformation(static_cast<SYSTEM_INFORMATION_CLASS>(165), info.data(), static_cast<ULONG>(info.size()), &returned);
    if (status >= 0) return virtualizationFrom(info);
    VirtualizationState unknown;
    unknown.error = "NtQuerySystemInformation(SystemIsolatedUserModeInformation) returned NTSTATUS " + ntStatusText(status);
    return unknown;
}

// The unit Windows' process times count in, in ms: the clock interval GetSystemTimeAdjustment
// gives. A thread is charged a whole interval at each clock interrupt that finds it running: on an
// i5-1035G4 every process time read was a whole number of 15.625 ms intervals, with the timer
// resolution at 15.625 ms and at 1 ms, and children spinning 10 ms read 0 ms user time in 2 of 3.
double processTimeTickMs()
{
    DWORD adjustment = 0, increment = 0;
    BOOL disabled = FALSE;
    if (!GetSystemTimeAdjustment(&adjustment, &increment, &disabled) || increment == 0) throw winError("read the clock interval");
    return increment / 1e4; // 100 ns units
}

// The user-mode CPU time of process, in ms, from its process times.
double processUserMs(HANDLE process)
{
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(process, &creation, &exit, &kernel, &user)) throw winError("read the target's process times");
    return static_cast<double>((static_cast<std::uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime) / 1e4;
}

// Every active logical processor, as one GROUP_AFFINITY per processor group: a profile counts only
// on the processors it names.
std::vector<GROUP_AFFINITY> activeProcessors()
{
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationGroup, nullptr, &bytes);
    std::vector<unsigned char> data(bytes);
    auto* info = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(data.data());
    if (bytes == 0 || !GetLogicalProcessorInformationEx(RelationGroup, info, &bytes))
        throw winError("read the processor groups");
    std::vector<GROUP_AFFINITY> groups;
    for (WORD g = 0; g < info->Group.ActiveGroupCount; ++g) {
        GROUP_AFFINITY affinity{};
        affinity.Group = g;
        affinity.Mask = info->Group.GroupInfo[g].ActiveProcessorMask;
        groups.push_back(affinity);
    }
    return groups;
}

// A kernel profile object: while it runs, every sample of one source taken while process ran user
// code in [base, base + size) adds one to the 2^shift-byte bucket holding the sampled address. It
// stops and closes before its buckets are freed, since the kernel writes them until then.
struct Profile {
    std::vector<std::uint32_t> buckets; // the kernel's counts: never resized while the profile exists
    Handle handle;
    const ProfileCalls& calls;
    bool running = false;

    // Throws a named error when the kernel refuses. processors: from activeProcessors.
    Profile(const ProfileCalls& calls, HANDLE process, ULONG source, std::uint64_t base, std::uint64_t size, unsigned shift,
            std::vector<GROUP_AFFINITY>& processors)
        : buckets(bucketCount(size, shift)), calls(calls)
    {
        if (buckets.size() > std::numeric_limits<ULONG>::max() / sizeof(ULONG))
            throw std::runtime_error("a profiled range of " + std::to_string(size) + " bytes needs too many buckets");
        HANDLE created = nullptr;
        const LONG status = calls.create(&created, process, reinterpret_cast<PVOID>(base), static_cast<SIZE_T>(size), shift,
                                         reinterpret_cast<PULONG>(buckets.data()), static_cast<ULONG>(buckets.size() * sizeof(ULONG)),
                                         source, static_cast<USHORT>(processors.size()), processors.data());
        if (status < 0) throw std::runtime_error("NtCreateProfileEx refused " + formatHexAddress(base) + " (" + std::to_string(size) + " bytes): NTSTATUS " + ntStatusText(status));
        handle.reset(created);
        if (const LONG started = calls.start(created); started < 0)
            throw std::runtime_error("NtStartProfile refused " + formatHexAddress(base) + ": NTSTATUS " + ntStatusText(started));
        running = true;
    }
    Profile(const Profile&) = delete;
    Profile& operator=(const Profile&) = delete;
    ~Profile() { stop(); }

    void stop()
    {
        if (running) calls.stop(handle.value);
        running = false;
    }

    std::uint64_t total() const { return std::accumulate(buckets.begin(), buckets.end(), std::uint64_t{ 0 }); }
};

// The bucket size of a module's profile: 16 bytes (2^4) resolves a line whose code is at least that
// long, and costs a quarter of the module's size in counts. The kernel takes 2^2 up to 2^31.
constexpr unsigned moduleBucketShift = 4;

// The base address and size of the image of process, created suspended: the base from its PEB (its
// loader has listed no module yet), the size from the PE headers there.
std::pair<std::uint64_t, std::uint64_t> imageRange(HANDLE process)
{
    PROCESS_BASIC_INFORMATION basic{};
    ULONG length = 0;
    if (NtQueryInformationProcess(process, ProcessBasicInformation, &basic, sizeof(basic), &length) < 0)
        throw std::runtime_error("cannot read the target's process information");
    auto read = [&](std::uint64_t address, void* to, std::size_t bytes) {
        if (!ReadProcessMemory(process, reinterpret_cast<LPCVOID>(address), to, bytes, nullptr))
            throw winError("read the target's image headers");
    };
    // The PEB's ImageBaseAddress is the third pointer (winternl.h's `Reserved3[1]`).
    std::uint64_t base = 0;
    read(reinterpret_cast<std::uint64_t>(basic.PebBaseAddress) + offsetof(PEB, Reserved3) + sizeof(PVOID), &base, sizeof(base));
    IMAGE_DOS_HEADER dos{};
    read(base, &dos, sizeof(dos));
    IMAGE_NT_HEADERS64 headers{};
    if (dos.e_magic == IMAGE_DOS_SIGNATURE) read(base + static_cast<std::uint64_t>(dos.e_lfanew), &headers, sizeof(headers));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || headers.Signature != IMAGE_NT_SIGNATURE ||
        headers.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        throw std::runtime_error("the target's image at " + formatHexAddress(base) + " has no x64 PE headers");
    return { base, headers.OptionalHeader.SizeOfImage };
}

int sampleCountersWindows(const SampleChildOptions& options, Sink out, Sink err)
{
    const CounterKind& kind = counterKinds[*options.counter];
    const WindowsLaunch launch = windowsLaunch(options);
    const ProfileCalls calls = profileCalls();
    const auto found = profileSourceFor(profileSources(), kind);
    if (!found) throw std::runtime_error(found.error());
    const auto [source, sourceName] = *found;
    ULONG interval = 0;
    if (const LONG status = calls.interval(source, &interval); status < 0 || interval == 0)
        throw std::runtime_error("cannot read the " + std::string(sourceName) + " source's interval: NTSTATUS " + ntStatusText(status));
    std::vector<GROUP_AFFINITY> processors = activeProcessors();
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const auto lowest = reinterpret_cast<std::uint64_t>(system.lpMinimumApplicationAddress);
    const auto highest = reinterpret_cast<std::uint64_t>(system.lpMaximumApplicationAddress);
    const CancelScope cancelScope;

    CounterRun run;
    run.target = utf16ToUtf8(launch.target);
    run.kind = *options.counter;
    run.source = std::string(sourceName);
    run.interval = interval;
    run.bucketBytes = 1u << moduleBucketShift;
    run.bias = std::string(kind.windowsBias);
    run.userCpuTickMs = processTimeTickMs();
    run.clockHz = nominalClockHz();
    run.virtualization = virtualizationState();
    std::optional<Child> child;
    bool resumed = false, settled = false;
    // A module's profile, or why the kernel refused one.
    struct ModuleProfile {
        std::string path; // UTF-8
        std::optional<Profile> profile;
        std::string error;
    };
    std::deque<ModuleProfile> profiles; // in the order they started; the image's first
    // All of user space: every user-mode sample of the target, in the largest buckets the kernel
    // takes. A range that reaches the kernel's addresses is refused (NTSTATUS 0xc0000022), so
    // kernel-mode samples are not seen.
    std::optional<Profile> everything;
    try {
        if (cancelled(launch.cancelInput)) throw std::runtime_error("CPU sampling cancelled before target launch");
        child.emplace(startSampledChild(launch));
        run.pid = child->pid;
        refuseWow64(child->process.value);
        everything.emplace(calls, child->process.value, source, lowest, highest + 1 - lowest, 31, processors);
        const auto [imageBase, imageSize] = imageRange(child->process.value);
        std::map<DWORD64, WinModule> modules;
        modules.emplace(imageBase, WinModule{ imageBase, static_cast<DWORD>(imageSize), launch.target, fileNameOf(run.target) });
        std::set<DWORD64> profiled{ imageBase };
        profiles.emplace_back().path = run.target;
        profiles.back().profile.emplace(calls, child->process.value, source, imageBase, imageSize, moduleBucketShift, processors);
        if (ResumeThread(child->thread.value) == static_cast<DWORD>(-1)) throw winError("resume CPU sample-child");
        resumed = true;
        const auto startedAt = std::chrono::steady_clock::now();
        for (;;) {
            if (WaitForSingleObject(child->process.value, counterPollMs) == WAIT_OBJECT_0) {
                run.reason = "exited";
                break;
            }
            if (cancelled(launch.cancelInput)) {
                run.reason = "cancelled";
                break;
            }
            if (std::chrono::steady_clock::now() - startedAt >= std::chrono::milliseconds(options.durationMs)) {
                run.reason = "duration";
                break;
            }
            if (!addLoadedModules(child->pid, modules)) continue;
            for (const auto& [base, module] : modules) {
                if (!profiled.insert(base).second) continue;
                ModuleProfile& entry = profiles.emplace_back();
                entry.path = utf16ToUtf8(module.path);
                try {
                    entry.profile.emplace(calls, child->process.value, source, base, module.size, moduleBucketShift, processors);
                } catch (const std::exception& error) {
                    entry.error = std::string("not profiled: ") + error.what();
                }
            }
        }
        run.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startedAt).count();
        // Modules first, so the user-space profile, stopped last, holds every sample they hold.
        for (ModuleProfile& entry : profiles)
            if (entry.profile) entry.profile->stop();
        everything->stop();
        run.userCpuMs = processUserMs(child->process.value);
        run.runningAtStop = stillRunning(child->process.value, options.keepRunning, ERROR_TIMEOUT);
        settled = true;
        if (!run.runningAtStop) {
            DWORD code = 0;
            if (!GetExitCodeProcess(child->process.value, &code)) throw winError("read CPU sample-child exit");
            run.complete = true;
            run.exitCode = code;
        }
        for (const ModuleProfile& entry : profiles) {
            ModuleSamples module;
            module.path = entry.path;
            module.error = entry.error;
            if (entry.profile) module.counts = sampledBuckets(entry.profile->buckets, moduleBucketShift);
            run.modules.push_back(std::move(module));
        }
        run.samples = everything->total();
        if (run.reason == "cancelled") {
            run.failure = "CPU sampling cancelled";
        } else {
            locateModules(run.modules);
            run.tables = tabulate(run.modules);
            if (run.samples < run.tables.samples)
                throw std::runtime_error("the user-space profile counted fewer samples than the modules' profiles");
            run.outside = run.samples - run.tables.samples;
        }
    } catch (const std::exception& error) {
        run.failure = error.what();
        if (child && !resumed) {
            TerminateProcess(child->process.value, ERROR_CANCELLED);
            WaitForSingleObject(child->process.value, 5000);
        } else if (child && !settled) {
            run.runningAtStop = stillRunning(child->process.value, options.keepRunning, ERROR_CANCELLED);
        }
    }
    return emitCounterReport(options, std::move(run), out, err);
}
#elif defined(__linux__)
volatile std::sig_atomic_t linuxInterrupted = 0;

void linuxInterruptHandler(int)
{
    linuxInterrupted = 1;
}

bool linuxCancelled(bool cancelStdin)
{
    if (linuxInterrupted) return true;
    if (!cancelStdin) return false;
    pollfd pfd{};
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN | POLLHUP | POLLERR;
    const int rc = poll(&pfd, 1, 0);
    if (rc > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) return true;
    return false;
}

// While it exists, SIGINT and SIGTERM request cancellation (`linuxCancelled` then says so) instead
// of ending forge.
struct CancelScope {
    struct sigaction oldInt{}, oldTerm{};
    CancelScope()
    {
        linuxInterrupted = 0;
        struct sigaction action{};
        action.sa_handler = linuxInterruptHandler;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, &oldInt);
        sigaction(SIGTERM, &action, &oldTerm);
    }
    ~CancelScope()
    {
        sigaction(SIGINT, &oldInt, nullptr);
        sigaction(SIGTERM, &oldTerm, nullptr);
    }
    CancelScope(const CancelScope&) = delete;
    CancelScope& operator=(const CancelScope&) = delete;
};

std::string resolveLinuxExecutable(std::string_view raw)
{
    namespace fs = std::filesystem;
    if (raw.find('/') != std::string_view::npos) {
        std::error_code ec;
        const fs::path abs = fs::absolute(pathFromUtf8(raw), ec);
        if (ec || !fs::exists(abs, ec) || fs::is_directory(abs, ec))
            throw std::runtime_error("executable does not exist or is a directory: " + std::string(raw));
        if (::access(abs.c_str(), X_OK) != 0)
            throw std::runtime_error("executable is not runnable: " + abs.string());
        return abs.string();
    }
    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv) throw std::runtime_error("cannot resolve executable without PATH: " + std::string(raw));
    std::string_view remaining(pathEnv);
    while (!remaining.empty()) {
        const auto colon = remaining.find(':');
        const std::string_view dir = colon == std::string_view::npos ? remaining : remaining.substr(0, colon);
        if (!dir.empty()) {
            const fs::path candidate = fs::path(dir) / std::string(raw);
            std::error_code ec;
            if (fs::exists(candidate, ec) && !fs::is_directory(candidate, ec) && ::access(candidate.c_str(), X_OK) == 0)
                return fs::absolute(candidate, ec).string();
        }
        if (colon == std::string_view::npos) break;
        remaining.remove_prefix(colon + 1);
    }
    throw std::runtime_error("cannot find executable on PATH: " + std::string(raw));
}

// The target of options, resolved, after checking the pipe --cancel-stdin needs.
std::string resolveLinuxTarget(const SampleChildOptions& options)
{
    std::string target = resolveLinuxExecutable(options.executable);
    if (options.cancelStdin) {
        struct stat st{};
        if (fstat(STDIN_FILENO, &st) != 0 || !S_ISFIFO(st.st_mode))
            throw std::runtime_error("--cancel-stdin requires a redirected readable pipe");
    }
    return target;
}

// Starts target with options' arguments in a child process, stdin from /dev/null and stdout and
// stderr to --child-log (or /dev/null), and returns its pid once it runs the target; throws the
// exec's error, after reaping the child, when it cannot.
pid_t forkLinuxChild(const std::string& target, const SampleChildOptions& options)
{
    // Built before the fork: the child only calls what is safe between fork and exec.
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(target.c_str()));
    for (const std::string& arg : options.arguments) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    int execPipe[2]{ -1, -1 };
    if (pipe2(execPipe, O_CLOEXEC) != 0) throw std::runtime_error("pipe2 failed for child launch");
    const pid_t pid = fork();
    if (pid < 0) {
        close(execPipe[0]);
        close(execPipe[1]);
        throw std::runtime_error("fork failed: " + std::string(std::strerror(errno)));
    }
    if (pid == 0) {
        close(execPipe[0]);
        const int nullIn = open("/dev/null", O_RDONLY);
        if (nullIn >= 0) {
            dup2(nullIn, STDIN_FILENO);
            close(nullIn);
        }
        const int outFd = options.childLogPath ? open(options.childLogPath->c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644)
                                               : open("/dev/null", O_WRONLY);
        if (outFd >= 0) {
            dup2(outFd, STDOUT_FILENO);
            dup2(outFd, STDERR_FILENO);
            close(outFd);
        }
        execv(target.c_str(), argv.data());
        const int errCode = errno;
        const auto ignored = write(execPipe[1], &errCode, sizeof(errCode));
        (void)ignored;
        _exit(127);
    }
    close(execPipe[1]);
    int execErr = 0;
    const ssize_t got = read(execPipe[0], &execErr, sizeof(execErr));
    close(execPipe[0]);
    if (got == static_cast<ssize_t>(sizeof(execErr))) {
        int st = 0;
        waitpid(pid, &st, 0);
        throw std::runtime_error("failed to execute child: " + std::string(std::strerror(execErr)));
    }
    return pid;
}

// Ends the child pid, still running: SIGTERM, then SIGKILL if it has not exited within 200 ms; and
// reaps it. Returns what wait4 gives of its resource use, its user CPU time among it.
rusage stopLinuxChild(pid_t pid)
{
    kill(pid, SIGTERM);
    int status = 0;
    rusage usage{};
    for (int i = 0; i < 20; ++i) {
        if (wait4(pid, &status, WNOHANG, &usage) == pid) return usage;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (wait4(pid, &status, WNOHANG, &usage) == 0) {
        kill(pid, SIGKILL);
        wait4(pid, &status, 0, &usage);
    }
    return usage;
}

// A rusage time in ms.
double linuxMs(const timeval& time)
{
    return static_cast<double>(time.tv_sec) * 1e3 + static_cast<double>(time.tv_usec) / 1e3;
}

struct LinuxProcMap {
    std::uint64_t start = 0;
    std::uint64_t end = 0;
    std::uint64_t fileOffset = 0;
    std::string path;
};

std::vector<LinuxProcMap> readLinuxProcMaps(pid_t pid)
{
    std::vector<LinuxProcMap> maps;
    std::ifstream in("/proc/" + std::to_string(pid) + "/maps");
    std::string line;
    while (std::getline(in, line)) {
        std::uint64_t start = 0, end = 0, offset = 0;
        const auto dash = line.find('-');
        const auto sp1 = line.find(' ', dash == std::string::npos ? 0 : dash + 1);
        if (dash == std::string::npos || sp1 == std::string::npos) continue;
        auto parseHex = [](std::string_view s, std::uint64_t& outVal) {
            const auto r = std::from_chars(s.data(), s.data() + s.size(), outVal, 16);
            return !s.empty() && r.ec == std::errc{} && r.ptr == s.data() + s.size();
        };
        if (!parseHex(std::string_view(line).substr(0, dash), start) ||
            !parseHex(std::string_view(line).substr(dash + 1, sp1 - dash - 1), end))
            continue;
        const auto sp2 = line.find(' ', sp1 + 1);
        const auto sp3 = sp2 == std::string::npos ? std::string::npos : line.find(' ', sp2 + 1);
        if (sp2 == std::string::npos || sp3 == std::string::npos) continue;
        if (!parseHex(std::string_view(line).substr(sp2 + 1, sp3 - sp2 - 1), offset)) continue;
        // Skip device and file-ID fields to reach optional pathname.
        auto pos = sp3 + 1;
        for (int field = 0; field < 2 && pos < line.size(); ++field) {
            pos = line.find(' ', pos);
            if (pos == std::string::npos) break;
            while (pos < line.size() && line[pos] == ' ') ++pos;
        }
        std::string path = (pos != std::string::npos && pos < line.size()) ? line.substr(pos) : std::string();
        maps.push_back({ start, end, offset, std::move(path) });
    }
    return maps;
}

struct ElfSegment {
    std::uint64_t offset = 0;
    std::uint64_t vaddr = 0;
    std::uint64_t filesz = 0;
};

struct ElfFuncSym {
    std::uint64_t vaddr = 0;
    std::uint64_t size = 0;
    std::string name;
};

struct ElfSymbolCacheEntry {
    std::vector<ElfSegment> loads;
    std::vector<ElfFuncSym> symbols;
};

std::string demangleItanium(const std::string& raw)
{
    if (!raw.starts_with("_Z")) return raw;
    int status = 0;
    char* demangled = abi::__cxa_demangle(raw.c_str(), nullptr, nullptr, &status);
    if (status == 0 && demangled) {
        std::string result(demangled);
        std::free(demangled);
        return result;
    }
    if (demangled) std::free(demangled);
    return raw;
}

ElfSymbolCacheEntry loadElfSymbols(const std::string& path)
{
    ElfSymbolCacheEntry entry;
    auto bytesOpt = readFile(path);
    if (!bytesOpt) return entry;
    const std::string& bytes = *bytesOpt;
    if (bytes.size() < 64 || std::memcmp(bytes.data(), "\x7f"
                                                       "ELF",
                                         4) != 0 ||
        static_cast<unsigned char>(bytes[4]) != 2 || static_cast<unsigned char>(bytes[5]) != 1)
        return entry;

    auto readU16 = [&](std::size_t off) -> std::uint16_t {
        std::uint16_t v = 0;
        std::memcpy(&v, bytes.data() + off, sizeof(v));
        return v;
    };
    auto readU32 = [&](std::size_t off) -> std::uint32_t {
        std::uint32_t v = 0;
        std::memcpy(&v, bytes.data() + off, sizeof(v));
        return v;
    };
    auto readU64 = [&](std::size_t off) -> std::uint64_t {
        std::uint64_t v = 0;
        std::memcpy(&v, bytes.data() + off, sizeof(v));
        return v;
    };

    const std::uint64_t phoff = readU64(32);
    const std::uint16_t phentsize = readU16(54);
    const std::uint16_t phnum = readU16(56);
    if (phentsize >= 56 && phoff <= bytes.size()) {
        for (std::uint16_t i = 0; i < phnum; ++i) {
            const std::uint64_t off = phoff + static_cast<std::uint64_t>(i) * phentsize;
            if (off + 56 > bytes.size()) break;
            if (readU32(off) == 1) { // PT_LOAD
                entry.loads.push_back({ readU64(off + 8), readU64(off + 16), readU64(off + 32) });
            }
        }
    }

    const std::uint64_t shoff = readU64(40);
    const std::uint16_t shentsize = readU16(58);
    const std::uint16_t shnum = readU16(60);
    if (shentsize < 64 || shoff >= bytes.size()) return entry;

    auto readTable = [&](std::uint32_t wantType) {
        for (std::uint16_t i = 0; i < shnum; ++i) {
            const std::uint64_t off = shoff + static_cast<std::uint64_t>(i) * shentsize;
            if (off + 64 > bytes.size()) break;
            if (readU32(off + 4) != wantType) continue;
            const std::uint64_t symOff = readU64(off + 24);
            const std::uint64_t symSize = readU64(off + 32);
            const std::uint32_t link = readU32(off + 40);
            const std::uint64_t entSize = readU64(off + 56);
            if (entSize < 24 || link >= shnum || symOff > bytes.size() || symSize > bytes.size() - symOff) continue;
            const std::uint64_t strShOff = shoff + static_cast<std::uint64_t>(link) * shentsize;
            if (strShOff + 64 > bytes.size()) continue;
            const std::uint64_t strOff = readU64(strShOff + 24);
            const std::uint64_t strSize = readU64(strShOff + 32);
            if (strOff > bytes.size() || strSize > bytes.size() - strOff) continue;
            const std::size_t count = static_cast<std::size_t>(symSize / entSize);
            for (std::size_t s = 0; s < count; ++s) {
                const std::uint64_t eOff = symOff + static_cast<std::uint64_t>(s) * entSize;
                const std::uint32_t nameIdx = readU32(eOff);
                const std::uint8_t info = static_cast<unsigned char>(bytes[eOff + 4]);
                const std::uint16_t shndx = readU16(eOff + 6);
                const std::uint64_t value = readU64(eOff + 8);
                const std::uint64_t size = readU64(eOff + 16);
                const std::uint8_t type = info & 0x0f;
                if ((type != 2 && type != 10) || shndx == 0 || value == 0 || nameIdx >= strSize) continue;
                const char* cstr = bytes.data() + strOff + nameIdx;
                const std::size_t maxLen = static_cast<std::size_t>(strSize - nameIdx);
                const std::size_t len = strnlen(cstr, maxLen);
                if (len == 0) continue;
                entry.symbols.push_back({ value, size, demangleItanium(std::string(cstr, len)) });
            }
        }
    };
    readTable(2);  // SHT_SYMTAB
    if (entry.symbols.empty()) readTable(11); // SHT_DYNSYM
    std::sort(entry.symbols.begin(), entry.symbols.end(), [](const ElfFuncSym& a, const ElfFuncSym& b) {
        if (a.vaddr != b.vaddr) return a.vaddr < b.vaddr;
        return a.size > b.size;
    });
    return entry;
}

// The function symbol of elf whose code holds the virtual address vaddr, or null when none does.
const ElfFuncSym* elfSymbolAt(const ElfSymbolCacheEntry& elf, std::uint64_t vaddr)
{
    auto it = std::upper_bound(elf.symbols.begin(), elf.symbols.end(), vaddr,
                               [](std::uint64_t addr, const ElfFuncSym& sym) { return addr < sym.vaddr; });
    if (it == elf.symbols.begin()) return nullptr;
    --it;
    return it->size == 0 || vaddr < it->vaddr + it->size ? &(*it) : nullptr;
}

// The ELF virtual address of byte fileOffset of a file whose loadable segments are loads; the
// offset itself when no segment holds it.
std::uint64_t elfAddressOfOffset(std::span<const ElfSegment> loads, std::uint64_t fileOffset)
{
    for (const ElfSegment& segment : loads)
        if (fileOffset >= segment.offset && fileOffset - segment.offset < segment.filesz)
            return segment.vaddr + (fileOffset - segment.offset);
    return fileOffset;
}

bool readLinuxThreadStat(pid_t pid, pid_t tid, char& stateOut, std::uint64_t& cpuTicksOut)
{
    std::ifstream in("/proc/" + std::to_string(pid) + "/task/" + std::to_string(tid) + "/stat");
    std::string line;
    if (!std::getline(in, line)) return false;
    const auto rparen = line.rfind(')');
    if (rparen == std::string::npos || rparen + 2 >= line.size()) return false;
    stateOut = line[rparen + 2];
    std::istringstream rest(line.substr(rparen + 4));
    std::string tok;
    std::uint64_t utime = 0, stime = 0;
    // After state (field 3), fields 4..13 are 10 tokens; field 14 = utime, field 15 = stime.
    for (int f = 4; f <= 15; ++f) {
        if (!(rest >> tok)) return false;
        if (f == 14) utime = number(tok);
        if (f == 15) stime = number(tok);
    }
    cpuTicksOut = utime + stime;
    return true;
}

int sampleChildLinux(const SampleChildOptions& options, Sink out, Sink err)
{
    const std::string target = resolveLinuxTarget(options);
    const CancelScope cancelScope;

    NumaTopology numa;
    numa.complete = false;
    numa.error = "NUMA topology is only collected on Windows.";
    CpuData data;
    std::optional<double> period;
    bool captureComplete = false, analysisComplete = false, threadBreakdownComplete = false, callPathAnalysisComplete = false;
    bool targetComplete = false, runningAtStop = false;
    std::uint64_t targetPid = 0, targetExit = 0;
    std::string reason = "error", failure;
    double elapsedMs = 0.0;
    pid_t childPid = -1;

    try {
        if (linuxCancelled(options.cancelStdin)) throw std::runtime_error("CPU sampling cancelled before target launch");
        childPid = forkLinuxChild(target, options);
        targetPid = static_cast<std::uint64_t>(childPid);
        const auto startedAt = std::chrono::steady_clock::now();
        std::vector<RawStackSample> samples;
        samples.reserve(4096);
        std::map<pid_t, std::uint64_t> lastCpuTicks;
        std::vector<LinuxProcMap> procMaps;
        std::unordered_map<std::string, ElfSymbolCacheEntry> elfCache;
        std::unordered_map<std::uint64_t, SampledFrame> pcCache;
        std::uint64_t ticks = 0;
        std::uint64_t ptraceEperm = 0;
        bool refreshedMapsThisTick = false;

        auto resolvePc = [&](std::uint64_t pc, bool isLeaf) -> SampledFrame {
            const std::uint64_t lookup = (!isLeaf && pc > 0) ? (pc - 1) : pc;
            if (auto it = pcCache.find(lookup); it != pcCache.end()) return it->second;

            auto findMap = [&]() -> const LinuxProcMap* {
                for (const LinuxProcMap& m : procMaps)
                    if (lookup >= m.start && lookup < m.end) return &m;
                return nullptr;
            };
            const LinuxProcMap* map = findMap();
            if (!map && !refreshedMapsThisTick) {
                procMaps = readLinuxProcMaps(childPid);
                refreshedMapsThisTick = true;
                map = findMap();
            }

            SampledFrame frame;
            if (!map || map->path.empty() || map->path[0] == '[') {
                const std::string tag = (map && !map->path.empty()) ? map->path : std::string("unknown");
                frame.address = formatHexAddress(lookup);
                frame.name = boundCpuText(tag + "!" + frame.address);
                if (pcCache.size() < 262144) pcCache.emplace(lookup, frame);
                return frame;
            }

            const std::uint64_t fileOff = (lookup - map->start) + map->fileOffset;
            const std::string modName = fileNameOf(map->path);

            auto cacheIt = elfCache.find(map->path);
            if (cacheIt == elfCache.end())
                cacheIt = elfCache.emplace(map->path, loadElfSymbols(map->path)).first;
            const ElfSymbolCacheEntry& elf = cacheIt->second;
            const std::uint64_t vaddr = elfAddressOfOffset(elf.loads, fileOff);

            const ElfFuncSym* matched = elfSymbolAt(elf, vaddr);
            if (matched) {
                frame.name = boundCpuText(modName + "!" + matched->name);
                frame.address = formatHexAddress(matched->vaddr);
            } else {
                frame.address = formatHexAddress(vaddr);
                frame.name = boundCpuText(modName + "+" + frame.address);
            }
            if (pcCache.size() < 262144) pcCache.emplace(lookup, frame);
            return frame;
        };

        // Records the target's exit when a waitpid result is it; true if so.
        auto recordExit = [&](pid_t waited, int status) -> bool {
            const auto code = linuxTargetExit(waited, status, childPid);
            if (!code) return false;
            targetComplete = true;
            runningAtStop = false;
            targetExit = *code;
            return true;
        };
        auto checkExited = [&](int& statusOut) -> bool {
            return targetComplete || recordExit(waitpid(childPid, &statusOut, WNOHANG), statusOut);
        };

        int exitStatus = 0;
        for (;;) {
            if (checkExited(exitStatus)) {
                reason = "exited";
                break;
            }
            if (linuxCancelled(options.cancelStdin)) {
                reason = "cancelled";
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double, std::milli>(now - startedAt).count() >= static_cast<double>(options.durationMs)) {
                reason = "duration";
                break;
            }

            refreshedMapsThisTick = false;
            ++ticks;

            std::vector<pid_t> tids;
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator("/proc/" + std::to_string(childPid) + "/task", ec)) {
                const std::string name = entry.path().filename().string();
                pid_t tid = 0;
                const auto parsed = std::from_chars(name.data(), name.data() + name.size(), tid);
                if (parsed.ec == std::errc{} && parsed.ptr == name.data() + name.size() && tid > 0) {
                    tids.push_back(tid);
                    if (tids.size() >= threadLimit) break;
                }
            }

            for (pid_t tid : tids) {
                char st = '?';
                std::uint64_t cpuTicks = 0;
                if (!readLinuxThreadStat(childPid, tid, st, cpuTicks)) continue;
                auto prevIt = lastCpuTicks.find(tid);
                const bool advanced = (prevIt == lastCpuTicks.end()) ? (st == 'R' || cpuTicks > 0) : (cpuTicks > prevIt->second);
                lastCpuTicks[tid] = cpuTicks;
                if (!options.wall && st != 'R' && !advanced) continue;

#if defined(__x86_64__)
                if (ptrace(PTRACE_SEIZE, tid, 0, 0) != 0) {
                    if (errno == EPERM) ++ptraceEperm;
                    continue;
                }
                if (ptrace(PTRACE_INTERRUPT, tid, 0, 0) != 0) {
                    ptrace(PTRACE_DETACH, tid, 0, 0);
                    continue;
                }
                int wstatus = 0;
                const pid_t waited = waitpid(tid, &wstatus, __WALL);
                if (recordExit(waited, wstatus)) break; // the process exited before it stopped
                if (waited != tid || !WIFSTOPPED(wstatus)) {
                    ptrace(PTRACE_DETACH, tid, 0, 0);
                    continue;
                }
                int deliverSig = 0;
                if ((wstatus >> 8) != (SIGTRAP | (PTRACE_EVENT_STOP << 8))) {
                    const int sig = WSTOPSIG(wstatus);
                    if (sig != SIGTRAP && sig != SIGSTOP) deliverSig = sig;
                }

                user_regs_struct regs{};
                std::vector<std::uint64_t> rawPcs;
                if (ptrace(PTRACE_GETREGS, tid, 0, &regs) == 0 && regs.rip != 0) {
                    rawPcs.reserve(options.maxDepth);
                    rawPcs.push_back(regs.rip);
                    std::uint64_t rbp = regs.rbp;
                    for (std::size_t depth = 1; depth < options.maxDepth && rbp >= regs.rsp && (rbp & 7ULL) == 0; ++depth) {
                        std::uint64_t pair[2]{ 0, 0 };
                        iovec localIov{ pair, sizeof(pair) };
                        iovec remoteIov{ reinterpret_cast<void*>(rbp), sizeof(pair) };
                        if (process_vm_readv(childPid, &localIov, 1, &remoteIov, 1, 0) != static_cast<ssize_t>(sizeof(pair)))
                            break;
                        const std::uint64_t nextRbp = pair[0];
                        const std::uint64_t retAddr = pair[1];
                        if (retAddr == 0) break;
                        rawPcs.push_back(retAddr);
                        if (nextRbp <= rbp || nextRbp - rbp > (1ULL << 20)) break;
                        rbp = nextRbp;
                    }
                }
                ptrace(PTRACE_DETACH, tid, 0, reinterpret_cast<void*>(static_cast<std::uintptr_t>(deliverSig)));

                if (!rawPcs.empty()) {
                    RawStackSample sample;
                    sample.threadId = static_cast<std::uint32_t>(tid);
                    sample.frames.reserve(rawPcs.size());
                    for (std::size_t i = 0; i < rawPcs.size(); ++i)
                        sample.frames.push_back(resolvePc(rawPcs[i], i == 0));
                    samples.push_back(std::move(sample));
                }
#else
                throw std::runtime_error("--sample-child on Linux currently supports x86_64 only");
#endif
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(options.intervalMs));
        }

        const auto finishedAt = std::chrono::steady_clock::now();
        elapsedMs = std::chrono::duration<double, std::milli>(finishedAt - startedAt).count();
        const double elapsedUs = elapsedMs * 1000.0;
        period = ticks > 0 && elapsedUs > 0.0 ? (elapsedUs / static_cast<double>(ticks))
                                              : static_cast<double>(options.intervalMs) * 1000.0;

        if (!targetComplete && !checkExited(exitStatus)) {
            runningAtStop = true;
            if (!options.keepRunning) stopLinuxChild(childPid);
        }

        if (reason == "cancelled") {
            failure = "CPU sampling cancelled";
        } else {
            captureComplete = true;
            data = aggregateSamples(samples);
            if (data.hits == 0) {
                if (ptraceEperm > 0)
                    failure = "ptrace(PTRACE_SEIZE) was denied (EPERM); check kernel.yama.ptrace_scope or container ptrace permissions";
                else
                    failure = "no CPU stack samples were collected before the target exited";
            } else {
                threadBreakdownComplete = true;
                callPathAnalysisComplete = data.callPathsComplete;
                analysisComplete = captureComplete && threadBreakdownComplete && callPathAnalysisComplete;
            }
        }
    } catch (const std::exception& error) {
        failure = error.what();
        if (childPid > 0 && !targetComplete && !options.keepRunning) {
            kill(childPid, SIGKILL);
            int st = 0;
            waitpid(childPid, &st, 0);
        }
    }

    const std::optional<std::uint64_t> zeroLoss = captureComplete ? std::optional<std::uint64_t>(0) : std::nullopt;
    const std::string report = reportJson(target, targetPid, targetComplete, runningAtStop, targetExit, reason,
                                          captureComplete, analysisComplete, threadBreakdownComplete,
                                          callPathAnalysisComplete, zeroLoss, zeroLoss, period, data, numa, failure);
    auto text = [&] {
        return formatSampledCpuText(target, targetPid, targetComplete, targetExit, reason, period, elapsedMs, options.wall,
                                    options.top, data, failure);
    };
    return emitReport(options, report, text, failure, analysisComplete, out, err);
}

// The numbers and layouts of linux/perf_event.h that the platform-neutral record reader uses.
static_assert(perfRecordMmap == PERF_RECORD_MMAP && perfRecordLost == PERF_RECORD_LOST &&
              perfRecordThrottle == PERF_RECORD_THROTTLE && perfRecordSample == PERF_RECORD_SAMPLE);
static_assert(counterKinds[0].linuxConfig == PERF_COUNT_HW_CACHE_MISSES &&
              counterKinds[1].linuxConfig == PERF_COUNT_HW_BRANCH_MISSES &&
              counterKinds[2].linuxConfig == PERF_COUNT_HW_CPU_CYCLES && counterKinds[3].linuxConfig == PERF_COUNT_HW_INSTRUCTIONS);

// Events per sample on Linux: the interval Windows fixes for its hardware sources (setting another
// needs a privilege), so a counter run reads the same on both.
constexpr std::uint64_t linuxCounterInterval = 65536;

// Pages of records in each processor's ring buffer: 64 (256 KiB at 4 KiB pages) hold 0.14 s of the
// fastest sampling a processor does (cycles at 5 GHz: 76K samples a second of 24 bytes), 14 polls,
// and stay inside the 516 KiB a processor an unprivileged user may lock
// (kernel.perf_event_mlock_kb).
constexpr std::size_t perfRingPages = 64;

// The events of a counter run, one per processor, and the ring buffer of each: a metadata page,
// then perfRingPages pages of records.
struct PerfRings {
    std::vector<int> fds;
    std::vector<void*> maps;
    std::size_t pageBytes = 0;
    PerfRings() = default;
    PerfRings(const PerfRings&) = delete;
    PerfRings& operator=(const PerfRings&) = delete;
    ~PerfRings()
    {
        for (void* map : maps) munmap(map, (perfRingPages + 1) * pageBytes);
        for (int fd : fds) close(fd);
    }
};

// A named error for perf_event_open's or mmap's errno: with the kernel setting that refused it,
// when one did.
std::runtime_error perfError(std::string action, int error)
{
    action += ": " + std::string(std::strerror(error));
    if (error == EACCES || error == EPERM) {
        std::ifstream in("/proc/sys/kernel/perf_event_paranoid");
        int paranoid = 0;
        if (in >> paranoid)
            action += "; kernel.perf_event_paranoid is " + std::to_string(paranoid) + ", and counting user code needs 2 or less";
    } else if (error == ENOENT || error == EOPNOTSUPP) {
        action += "; this processor (or virtual machine) offers no such hardware counter";
    }
    return std::runtime_error(action);
}

// Opens kind's counter on every online processor for this thread and the processes it starts
// (inherit), counting only once one runs a new program (enable_on_exec): so the next child forked
// is counted from its exec on, and forge itself never. Each sample records the user-mode address
// and process; each executable mapping, its file.
void openPerfRings(PerfRings& rings, const CounterKind& kind)
{
    rings.pageBytes = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    const long processors = sysconf(_SC_NPROCESSORS_CONF);
    for (long cpu = 0; cpu < processors; ++cpu) {
        perf_event_attr attr{};
        attr.size = sizeof(attr);
        attr.type = PERF_TYPE_HARDWARE;
        attr.config = kind.linuxConfig;
        attr.sample_period = linuxCounterInterval;
        attr.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TID;
        attr.disabled = 1;
        attr.inherit = 1;
        attr.enable_on_exec = 1;
        attr.exclude_kernel = 1;
        attr.exclude_hv = 1;
        attr.mmap = 1;
        const int fd = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, static_cast<int>(cpu), -1, PERF_FLAG_FD_CLOEXEC));
        if (fd < 0 && errno == ENODEV) continue; // an offline processor runs nothing
        if (fd < 0)
            throw perfError("perf_event_open refused the " + std::string(kind.linuxEvent) + " counter on processor " + std::to_string(cpu),
                            errno);
        rings.fds.push_back(fd);
        void* map = mmap(nullptr, (perfRingPages + 1) * rings.pageBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) throw perfError("cannot map the counter's ring buffer on processor " + std::to_string(cpu), errno);
        rings.maps.push_back(map);
    }
    if (rings.fds.empty()) throw std::runtime_error("no online processor to count on");
}

// Reads the records each ring holds into records, and frees their space for the kernel.
void drainPerfRings(const PerfRings& rings, PerfRecords& records)
{
    for (void* map : rings.maps) {
        auto* meta = static_cast<perf_event_mmap_page*>(map);
        const std::uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
        const std::uint64_t tail = meta->data_tail;
        readPerfRecords({ static_cast<const unsigned char*>(map) + rings.pageBytes, perfRingPages * rings.pageBytes }, tail, head, records);
        __atomic_store_n(&meta->data_tail, head, __ATOMIC_RELEASE);
    }
}

int sampleCountersLinux(const SampleChildOptions& options, Sink out, Sink err)
{
    const CounterKind& kind = counterKinds[*options.counter];
    const std::string target = resolveLinuxTarget(options);
    if (const std::string refusal = linuxCounterRefusal(kind, cpuVendor()); !refusal.empty()) throw std::runtime_error(refusal);
    const CancelScope cancelScope;
    CounterRun run;
    run.target = target;
    run.kind = *options.counter;
    run.source = std::string(kind.linuxEvent);
    run.interval = linuxCounterInterval;
    pid_t child = -1;
    bool settled = false;
    try {
        if (linuxCancelled(options.cancelStdin)) throw std::runtime_error("CPU sampling cancelled before target launch");
        PerfRings rings;
        openPerfRings(rings, kind);
        child = forkLinuxChild(target, options);
        run.pid = static_cast<std::uint64_t>(child);
        const auto startedAt = std::chrono::steady_clock::now();
        PerfRecords records;
        int status = 0;
        rusage usage{};
        for (;;) {
            drainPerfRings(rings, records);
            if (const auto code = linuxTargetExit(wait4(child, &status, WNOHANG, &usage), status, child)) {
                run.complete = true;
                run.exitCode = *code;
                run.reason = "exited";
                run.userCpuMs = linuxMs(usage.ru_utime);
                break;
            }
            if (linuxCancelled(options.cancelStdin)) {
                run.reason = "cancelled";
                break;
            }
            if (std::chrono::steady_clock::now() - startedAt >= std::chrono::milliseconds(options.durationMs)) {
                run.reason = "duration";
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(counterPollMs));
        }
        run.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startedAt).count();
        // Disabling an event disables the copies the target inherited.
        for (int fd : rings.fds) ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
        drainPerfRings(rings, records);
        if (!run.complete) {
            run.runningAtStop = true;
            if (!options.keepRunning) run.userCpuMs = linuxMs(stopLinuxChild(child).ru_utime);
        }
        settled = true;
        // Samples count per file offset, then per ELF virtual address, which locateCode reads.
        for (const auto& [path, offsets] : samplesByFile(records, static_cast<std::uint32_t>(child), run.outside)) {
            const ElfSymbolCacheEntry elf = loadElfSymbols(path);
            std::map<std::uint64_t, std::uint64_t> byAddress;
            for (const auto& [offset, samples] : offsets) byAddress[elfAddressOfOffset(elf.loads, offset)] += samples;
            ModuleSamples& module = run.modules.emplace_back();
            module.path = path;
            module.counts.assign(byAddress.begin(), byAddress.end());
        }
        run.samples = run.outside;
        for (const ModuleSamples& module : run.modules)
            for (const auto& count : module.counts) run.samples += count.second;
        run.lost = records.lost;
        if (run.reason == "cancelled") {
            run.failure = "CPU sampling cancelled";
        } else {
            locateModules(run.modules);
            run.tables = tabulate(run.modules);
        }
        if (records.throttled != 0)
            run.failure += (run.failure.empty() ? "" : "; ") + std::string("the kernel throttled the counter's interrupts ") +
                           std::to_string(records.throttled) + " times (kernel.perf_event_max_sample_rate), so samples undercount events";
    } catch (const std::exception& error) {
        run.failure = error.what();
        int status = 0;
        if (child > 0 && !settled && !run.complete && waitpid(child, &status, WNOHANG) == 0) {
            run.runningAtStop = true;
            if (!options.keepRunning) stopLinuxChild(child);
        }
    }
    return emitCounterReport(options, std::move(run), out, err);
}
#endif
}

std::expected<std::vector<CodeLocation>, std::string> locateCode(std::string_view modulePath,
                                                                 std::span<const std::uint64_t> offsets)
{
    std::vector<CodeLocation> located(offsets.size());
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(forgeDbgHelpMutex());
    // dbghelp keys a session by a handle; this one names no process, so the session reads files
    // only.
    static const char sessionTag = 0;
    const HANDLE session = const_cast<char*>(&sessionTag);
    const DWORD oldOptions = SymGetOptions();
    // Without SYMOPT_NO_IMAGE_SEARCH: with it, dbghelp 10.0.26100.9818 loaded the PDB of an
    // lld-linked executable but mapped no address to a symbol or line.
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS | SYMOPT_IGNORE_NT_SYMPATH |
                  SYMOPT_EXACT_SYMBOLS | SYMOPT_DISABLE_SYMSRV_AUTODETECT | SYMOPT_IGNORE_CVREC | SYMOPT_LOAD_LINES);
    const std::wstring path = utf8ToUtf16(modulePath);
    const std::wstring directory = path.substr(0, path.find_last_of(L"\\/"));
    if (!SymInitializeW(session, directory.c_str(), FALSE)) {
        const DWORD error = GetLastError();
        SymSetOptions(oldOptions);
        return std::unexpected("cannot start dbghelp for " + std::string(modulePath) + ": Windows error " + std::to_string(error));
    }
    struct Session {
        HANDLE handle;
        DWORD options;
        ~Session()
        {
            SymCleanup(handle);
            SymSetOptions(options);
        }
    } cleanup{ session, oldOptions };
    // Loaded at a fixed address, so offset o is address base + o whatever the image's preferred
    // base.
    constexpr DWORD64 base = 0x10000000;
    if (!SymLoadModuleExW(session, nullptr, path.c_str(), nullptr, base, 0, nullptr, 0))
        return std::unexpected("cannot load " + std::string(modulePath) + ": Windows error " + std::to_string(GetLastError()));
    IMAGEHLP_MODULEW64 module{};
    module.SizeOfStruct = sizeof(module);
    if (!SymGetModuleInfoW64(session, base, &module) || module.SymType == SymNone || module.SymType == SymExport)
        return std::unexpected("no symbols for " + std::string(modulePath) + ": no matching PDB beside it");
    // A symbol's name, without the terminator dbghelp may count in NameLen.
    auto nameOf = [](const SYMBOL_INFOW& symbol) {
        std::wstring_view name(symbol.Name, std::min<ULONG>(symbol.NameLen, symbol.MaxNameLen));
        while (!name.empty() && name.back() == L'\0') name.remove_suffix(1);
        return utf16ToUtf8(name);
    };
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        if (offsets[i] > std::numeric_limits<DWORD64>::max() - base) continue;
        const DWORD64 address = base + offsets[i];
        alignas(SYMBOL_INFOW) unsigned char buffer[sizeof(SYMBOL_INFOW) + 1024 * sizeof(wchar_t)]{};
        auto* symbol = reinterpret_cast<SYMBOL_INFOW*>(buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
        symbol->MaxNameLen = 1024;
        DWORD64 displacement = 0;
        IMAGEHLP_LINEW64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD lineDisplacement = 0;
        // The line table proper gives an inlined call's site in its caller; the innermost inline
        // frame gives the inlined code's own function and line.
        DWORD context = 0, frame = 0;
        bool named = false, lined = false;
        if (SymAddrIncludeInlineTrace(session, address) > 0 &&
            SymQueryInlineTrace(session, address, INLINE_FRAME_CONTEXT_INIT, address, address, &context, &frame)) {
            named = SymFromInlineContextW(session, address, context, &displacement, symbol);
            lined = SymGetLineFromInlineContextW(session, address, context, 0, &lineDisplacement, &line);
        } else {
            named = SymFromAddrW(session, address, &displacement, symbol);
            lined = SymGetLineFromAddrW64(session, address, &lineDisplacement, &line);
        }
        if (named) located[i].function = nameOf(*symbol);
        if (lined && line.FileName && line.LineNumber > 0) {
            located[i].file = utf16ToUtf8(line.FileName);
            located[i].line = line.LineNumber;
        }
        // By address alone, dbghelp names the function holding the code, not an inline frame.
        if (SymFromAddrW(session, address, &displacement, symbol) && symbol->Address >= base) {
            located[i].outer = nameOf(*symbol);
            located[i].outerOffset = symbol->Address - base;
        }
    }
    return located;
#elif defined(__linux__)
    const ElfSymbolCacheEntry elf = loadElfSymbols(std::string(modulePath));
    if (elf.symbols.empty())
        return std::unexpected("no ELF function symbols in " + std::string(modulePath));
    // ELF symbols have no inline frames: the function holding an address is its outer one.
    for (std::size_t i = 0; i < offsets.size(); ++i)
        if (const ElfFuncSym* symbol = elfSymbolAt(elf, offsets[i])) {
            located[i].function = located[i].outer = symbol->name;
            located[i].outerOffset = symbol->vaddr;
        }
    return located;
#else
    (void)modulePath;
    return std::unexpected("reading code locations is supported on Windows and Linux");
#endif
}

int cpuCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    try {
        if (args.size() == 1 && args[0] == "--self-test") return cpuSelfTest(err);
        if (args.size() == 1 && (args[0] == "--help" || args[0] == "-h")) {
            sayHelp(out, cpuUsage());
            return 0;
        }
        if (!args.empty() && args[0] == "--sample-child") {
            const SampleChildOptions options = parseSampleChildArgs(args);
#ifdef _WIN32
            return options.counter ? sampleCountersWindows(options, out, err) : sampleChildWindows(options, out, err);
#elif defined(__linux__)
            return options.counter ? sampleCountersLinux(options, out, err) : sampleChildLinux(options, out, err);
#else
            (void)options;
            say(err, "forge cpu: --sample-child is supported on Windows and Linux\n");
            return 1;
#endif
        }
#ifdef _WIN32
        if (args.size() == 3 && args[0] == "--recorder-helper") {
            const auto duration = number(args[2]);
            if (duration < 100 || duration > 60000) throw std::runtime_error("invalid recorder duration");
            return recorder(utf8ToUtf16(args[1]), static_cast<DWORD>(duration));
        }
        return captureCpu(args, out, err);
#else
        say(err, "forge cpu: --capture requires local Windows with WPR and xperf; use --sample-child on Linux\n");
        return 1;
#endif
    } catch (const std::exception& error) {
        say(err, "forge cpu: " + std::string(error.what()) + "\n");
        return 1;
    }
}
