#include "forge.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <shellapi.h>
#endif

namespace {
constexpr std::size_t reportLimit = 16 * 1024 * 1024;
constexpr std::size_t callPathLimit = 10000;
constexpr std::uint64_t safeInteger = 9007199254740991ULL;
constexpr std::size_t threadLimit = 128;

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

const char* cpuUsage()
{
    return "usage: forge cpu --capture new-report-directory [--duration-ms 10000] [--elevate-recorder] [--cancel-stdin] -- absolute-local.exe [args...]\n"
           "       forge cpu --self-test | --help\n"
           "Windows CPU sampling through installed WPR and Windows Performance Toolkit xperf.\n"
           "Explicit --elevate-recorder permits UAC for the recorder helper only, never the target.\n"
           "Recording stops on process exit, cancellation, or duration (100..60000 ms). A resumed target continues running.\n"
           "A matching adjacent local target PDB is required. No symbol downloads, registry edits, or automatic installation.\n"
           "A new local directory is required. Saves profile.json, cpu.etl, target.log and tool diagnostics; JSON also goes to stdout.\n"
           "Do not redirect stdout to the report's profile.json. Only the launched PID is analyzed, not descendants.\n"
           "Thread hotspots include every target thread recorded in the trace, including threads created after launch; reports are limited to 128 target threads.\n"
           "--cancel-stdin requires a redirected readable pipe; any byte or EOF requests recording cleanup.\n"
           "Self counts are additive; inclusive counts overlap. Neither is exact elapsed function timing.\n"
           "Reports include butterfly caller/callee edges and optional PDB function-entry source locations, not hot instruction lines.\n"
           "NUMA output is Windows system topology only; thread processor residency and local/remote memory traffic are not measured.\n"
           "Exit 0 requires zero transport loss, valid target stacks and local executable attribution; it does not certify target completion.\n";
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
    say(err, std::to_string(passed) + " CPU checks passed, " + std::to_string(failed) + " failed\n");
    return failed == 0 ? 0 : 1;
}

#ifdef _WIN32
// Used only by the Windows report writer; at namespace scope outside this block they are unused on
// Linux, which -Werror rejects.
constexpr std::size_t reportFunctionRowLimit = 100000;
constexpr std::size_t threadCallPathLimit = 50000;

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
    DWORD pid;
};

Child startChild(const std::wstring& executable, const std::vector<std::wstring>& arguments,
                 const std::wstring& log, DWORD flags)
{
    SECURITY_ATTRIBUTES security{ sizeof(security), nullptr, TRUE };
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0, nullptr));
    Handle output(CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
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
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr))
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
    return { Handle(information.hProcess), Handle(information.hThread), information.dwProcessId };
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
    HANDLE process = GetCurrentProcess();
    const DWORD oldOptions = SymGetOptions();
    bool initialized = false;
    auto cleanup = [&] {
        if (initialized) {
            SymCleanup(process);
            initialized = false;
        }
        SymSetOptions(oldOptions);
    };
    try {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                      SYMOPT_IGNORE_NT_SYMPATH | SYMOPT_EXACT_SYMBOLS | SYMOPT_DISABLE_SYMSRV_AUTODETECT |
                      SYMOPT_IGNORE_CVREC | SYMOPT_NO_IMAGE_SEARCH | SYMOPT_LOAD_LINES);
        const auto directory = target.substr(0, target.find_last_of(L"\\/"));
        if (!SymInitializeW(process, directory.c_str(), FALSE)) throw winError("SymInitializeW for source locations");
        initialized = true;
        const auto base = SymLoadModuleExW(process, nullptr, target.c_str(), nullptr, 0, 0, nullptr, 0);
        if (!base) throw winError("SymLoadModuleExW for source locations");
        std::size_t lookedUp = 0, foundLines = 0;
        auto resolve = [&](std::vector<Function>& functions) {
            for (Function& function : functions) {
                const auto rva = relativeAddress(function.address);
                if (!rva || *rva > std::numeric_limits<DWORD64>::max() - base) continue;
                ++lookedUp;
                IMAGEHLP_LINEW64 line{};
                line.SizeOfStruct = sizeof(line);
                DWORD displacement = 0;
                if (SymGetLineFromAddrW64(process, base + *rva, &displacement, &line) && line.FileName &&
                    line.LineNumber > 0) {
                    function.sourcePath = utf16ToUtf8(line.FileName);
                    function.sourceLine = line.LineNumber;
                    ++foundLines;
                }
            }
        };
        resolve(data.functions);
        for (ThreadProfile& thread : data.threads) resolve(thread.functions);
        cleanup();
        if (!lookedUp)
            data.sourceError = "No sampled function-entry addresses could be mapped.";
        else if (!foundLines)
            data.sourceError = "The matching PDB did not provide source lines for sampled function entries.";
    } catch (const std::exception& error) {
        cleanup();
        data.sourceError = error.what();
    }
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

struct Environment {
    std::vector<std::pair<std::wstring, std::optional<std::wstring>>> previous;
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
    InterlockedExchange(&interrupted, 0);
    if (!SetConsoleCtrlHandler(interruptHandler, TRUE)) throw winError("register CPU cancellation");
    struct HandlerCleanup {
        ~HandlerCleanup() { SetConsoleCtrlHandler(interruptHandler, FALSE); }
    } handlerCleanup;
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
#ifdef _WIN32
        if (args.size() == 3 && args[0] == "--recorder-helper") {
            const auto duration = number(args[2]);
            if (duration < 100 || duration > 60000) throw std::runtime_error("invalid recorder duration");
            return recorder(utf8ToUtf16(args[1]), static_cast<DWORD>(duration));
        }
        return captureCpu(args, out, err);
#else
        say(err, "forge cpu: capture requires local Windows with WPR and Windows Performance Toolkit xperf\n");
        return 1;
#endif
    } catch (const std::exception& error) {
        say(err, "forge cpu: " + std::string(error.what()) + "\n");
        return 1;
    }
}
