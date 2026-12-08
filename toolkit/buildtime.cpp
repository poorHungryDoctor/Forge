#include "forge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <numeric>
#include <sstream>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>

std::mutex& forgeDbgHelpMutex();
#endif

namespace {

struct BuildtimeOptions {
    CompileTargets targets;
    std::vector<std::string> traces;
    std::optional<std::string> save;
    std::optional<std::string> diff;
    std::size_t top = 20;
    std::size_t jobs = 0;
    bool help = false;
    bool text = false;
};

struct BuildtimeUnit {
    std::string file;
    double totalMs = 0.0;
    double frontendMs = 0.0;
    double backendMs = 0.0;
    double parseHeadersMs = 0.0;
    double templatesMs = 0.0;
    double codegenMs = 0.0;
};

struct BuildtimeHeader {
    std::string path;
    double inclusiveMs = 0.0;
    double selfMs = 0.0;
    std::size_t count = 0;
    std::unordered_set<std::string> unitSet;
    double maxMs = 0.0;
};

struct BuildtimeTemplate {
    std::string name;
    std::string kind;
    double totalMs = 0.0;
    std::size_t count = 0;
    double maxMs = 0.0;
};

struct BuildtimeFunction {
    std::string name;
    double totalMs = 0.0;
    double optMs = 0.0;
    double codegenMs = 0.0;
    std::size_t count = 0;
    double maxMs = 0.0;
};

struct BuildtimePass {
    std::string name;
    double totalMs = 0.0;
    std::size_t count = 0;
    double maxMs = 0.0;
};

struct BuildtimeReport {
    std::vector<BuildtimeUnit> units;
    std::vector<BuildtimeHeader> headers;
    std::vector<BuildtimeTemplate> templates;
    std::vector<BuildtimeFunction> functions;
    std::vector<BuildtimePass> passes;
    std::size_t uniqueHeaders = 0;
    std::size_t uniqueTemplates = 0;
    std::size_t uniqueFunctions = 0;
    std::size_t unitCount = 0;
    double totalMs = 0.0;
    double frontendMs = 0.0;
    double backendMs = 0.0;
};

struct TraceEvent {
    std::int64_t ts = 0;
    std::int64_t dur = 0;
    std::string name;
    std::string detail;
};

struct HeaderEvent {
    std::int64_t ts = 0;
    std::int64_t dur = 0;
    std::int64_t self = 0;
    std::string path;
    bool outermostSamePath = true;
};

struct BaselineReport {
    BuildtimeReport report;
};

std::string buildtimeHelp()
{
    return "usage: forge buildtime [--changed | --base <rev> | --all | <path>...]\n"
           "                       [--trace <path>...] [--top <N>] [-j|--jobs <N>]\n"
           "                       [--out <file>] [--diff <baseline.json>] [--text]\n"
           "\n"
           "Compile with pinned Clang " +
           std::string(clangFormatVersion) +
           " -ftime-trace and aggregate build costs.\n"
           "\n"
           "  --changed          Select units changed from HEAD plus untracked units\n"
           "                     (default).\n"
           "  --base <rev>       Select units changed between the merge base and HEAD.\n"
           "  --all              Select all units in compile_commands.json.\n"
           "  <path>...          Select specific source files.\n"
           "  --trace <path>...  Parse existing trace JSON files/directories without\n"
           "                     compiling.\n"
           "  --top <N>          Maximum rows per ranked category (default 20).\n"
           "  -j, --jobs <N>     Parallel compilation workers (default: available\n"
           "                     CPUs).\n"
           "  --out <file>       Also write the compact JSON report to <file>.\n"
           "  --diff <file>      Compare with a saved forge buildtime report.\n"
           "  --compile-commands <p>\n"
           "                     Explicit compile_commands.json path or build directory.\n"
           "  --text             Render aligned text tables instead of JSON.\n"
           "  -h, --help         Show this help.\n"
           "\n"
           "Exit 0 on success, 2 on invalid input, trace/compile-database errors, or\n"
           "compilation failure.\n";
}

std::optional<std::size_t> parsePositiveSize(std::string_view text)
{
    std::uint64_t value = 0;
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || end != text.data() + text.size() || value == 0 ||
        value > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
        return std::nullopt;
    return static_cast<std::size_t>(value);
}

std::expected<BuildtimeOptions, std::string> parseBuildtimeArgs(std::span<const std::string_view> args)
{
    BuildtimeOptions opts;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "-h" || arg == "--help") {
            opts.help = true;
            return opts;
        }
        if (arg == "--changed") {
            opts.targets.changed = true;
        } else if (arg == "--all") {
            opts.targets.all = true;
        } else if (arg == "--base") {
            if (opts.targets.base || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--base requires exactly one local revision");
            opts.targets.base = std::string(args[++i]);
        } else if (arg == "--trace") {
            std::size_t begin = opts.traces.size();
            while (i + 1 < args.size() && !args[i + 1].starts_with('-'))
                opts.traces.emplace_back(args[++i]);
            if (opts.traces.size() == begin)
                return std::unexpected("--trace requires at least one path");
        } else if (auto jobs = parseJobsOption(args, i)) {
            if (!*jobs)
                return std::unexpected(jobs->error());
            opts.jobs = **jobs;
        } else if (arg == "--top") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected(std::string(arg) + " requires a positive integer");
            auto value = parsePositiveSize(args[++i]);
            if (!value)
                return std::unexpected(std::string(arg) + " requires an integer >= 1");
            opts.top = *value;
        } else if (arg == "--out" || arg == "--diff") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected(std::string(arg) + " requires a path");
            if (arg == "--out") {
                if (opts.save)
                    return std::unexpected("--out may be given only once");
                opts.save = std::string(args[++i]);
            } else {
                if (opts.diff)
                    return std::unexpected("--diff may be given only once");
                opts.diff = std::string(args[++i]);
            }
        } else if (arg == "--text") {
            opts.text = true;
        } else if (auto cc = parseCompileCommandsFlag(args, i, opts.targets.compileCommands); !cc) {
            return std::unexpected(cc.error());
        } else if (*cc) {
            continue;
        } else if (auto retired = retiredOption("buildtime", arg)) {
            return std::unexpected(*retired);
        } else if (arg.starts_with('-')) {
            return std::unexpected("unknown option " + std::string(arg));
        } else {
            opts.targets.paths.emplace_back(arg);
        }
    }

    if (opts.targets.conflicting())
        return std::unexpected("give --changed, --base, --all, or file paths, not a mix");
    if (!opts.traces.empty() &&
        (opts.targets.changed || opts.targets.all || opts.targets.base || !opts.targets.paths.empty()))
        return std::unexpected("--trace cannot be mixed with compile target selection or source paths");
    return opts;
}

std::optional<std::int64_t> jsonMicroseconds(const JsonValue& value)
{
    if (!value.isNumber() || !std::isfinite(value.numVal) || value.numVal < 0.0 ||
        value.numVal > static_cast<double>(std::numeric_limits<std::int64_t>::max()) ||
        std::floor(value.numVal) != value.numVal)
        return std::nullopt;
    return static_cast<std::int64_t>(value.numVal);
}

std::expected<std::vector<TraceEvent>, std::string> parseTraceEvents(std::string_view bytes,
                                                                     std::string_view file)
{
    auto parsed = parseJsonDetailed(bytes);
    if (!parsed)
        return std::unexpected(std::string(file) + ":" + std::to_string(parsed.error().line) + ":" +
                               std::to_string(parsed.error().column) + ": " + parsed.error().message);
    const JsonValue* events = parsed->get("traceEvents");
    if (!events || !events->isArray())
        return std::unexpected(std::string(file) + ": missing or invalid traceEvents array");

    struct PendingAsync {
        std::int64_t ts = 0;
        std::string name;
        std::string detail;
    };
    std::unordered_map<std::string, std::vector<PendingAsync>> asyncStacks;

    std::vector<TraceEvent> result;
    result.reserve(events->arrVal.size());
    for (const JsonValue& raw : events->arrVal) {
        if (!raw.isObject())
            continue;
        const JsonValue* ph = raw.get("ph");
        if (!ph || !ph->isString())
            continue;
        const std::string_view phase = ph->strVal;
        const JsonValue* name = raw.get("name");
        const JsonValue* ts = raw.get("ts");
        if (!name || !name->isString() || !ts)
            continue;
        if (phase == "b" || phase == "e") {
            auto timestamp = jsonMicroseconds(*ts);
            if (!timestamp)
                return std::unexpected(std::string(file) + ": event has invalid ts");
            std::string stackKey = name->strVal;
            if (const JsonValue* id = raw.get("id")) {
                stackKey.push_back('\0');
                if (id->isString())
                    stackKey += id->strVal;
                else if (id->isNumber())
                    stackKey += std::to_string(id->intOr(0));
            }
            if (phase == "b") {
                PendingAsync pending;
                pending.ts = *timestamp;
                pending.name = name->strVal;
                if (const JsonValue* args = raw.get("args"); args && args->isObject()) {
                    if (const JsonValue* detail = args->get("detail"); detail && detail->isString())
                        pending.detail = detail->strVal;
                }
                asyncStacks[stackKey].push_back(std::move(pending));
            } else {
                auto it = asyncStacks.find(stackKey);
                if (it != asyncStacks.end() && !it->second.empty()) {
                    PendingAsync begin = std::move(it->second.back());
                    it->second.pop_back();
                    TraceEvent event;
                    event.ts = begin.ts;
                    event.dur = *timestamp >= begin.ts ? (*timestamp - begin.ts) : 0;
                    event.name = std::move(begin.name);
                    event.detail = std::move(begin.detail);
                    result.push_back(std::move(event));
                }
            }
            continue;
        }
        if (phase != "X")
            continue;
        const JsonValue* dur = raw.get("dur");
        if (!dur)
            continue;
        auto timestamp = jsonMicroseconds(*ts);
        auto duration = jsonMicroseconds(*dur);
        if (!timestamp || !duration)
            return std::unexpected(std::string(file) + ": event has invalid ts/dur");
        if (*duration > std::numeric_limits<std::int64_t>::max() - *timestamp)
            return std::unexpected(std::string(file) + ": event timestamp range overflows");
        TraceEvent event;
        event.ts = *timestamp;
        event.dur = *duration;
        event.name = name->strVal;
        if (const JsonValue* args = raw.get("args"); args && args->isObject()) {
            if (const JsonValue* detail = args->get("detail"); detail && detail->isString())
                event.detail = detail->strVal;
        }
        result.push_back(std::move(event));
    }
    return result;
}

std::string normalizedTracePath(std::string path, std::string_view root)
{
    path = slashes(std::move(path));
    if (!root.empty() && isAbsolutePath(path)) {
        if (auto relative = compilePathUnderRoot(path, root))
            return *relative;
    }
    return path;
}

bool isTemplateEvent(std::string_view name)
{
    return name == "InstantiateClass" || name == "InstantiateFunction" ||
           name == "PerformPendingInstantiations";
}

std::string templateKind(std::string_view name)
{
    if (name == "InstantiateClass")
        return "class";
    if (name == "InstantiateFunction")
        return "function";
    return "pending";
}

bool isPassWrapper(std::string_view name)
{
    return name == "PassManager" || name == "FunctionToLoopPassAdaptor" ||
           name == "ModuleToFunctionPassAdaptor" || name == "AnalysisManager" ||
           name == "PassInstrumentation" || name == "Total PassManager";
}

std::vector<std::int64_t> topLevelDurations(const std::vector<TraceEvent>& events,
                                            const std::function<bool(const TraceEvent&)>& matches)
{
    std::vector<const TraceEvent*> selected;
    for (const TraceEvent& event : events)
        if (matches(event))
            selected.push_back(&event);
    std::sort(selected.begin(), selected.end(), [](const TraceEvent* a, const TraceEvent* b) {
        if (a->ts != b->ts)
            return a->ts < b->ts;
        return a->dur > b->dur;
    });
    std::vector<std::int64_t> result;
    std::vector<const TraceEvent*> stack;
    for (const TraceEvent* event : selected) {
        while (!stack.empty() && stack.back()->ts + stack.back()->dur <= event->ts)
            stack.pop_back();
        if (stack.empty())
            result.push_back(event->dur);
        stack.push_back(event);
    }
    return result;
}

double milliseconds(std::int64_t microseconds)
{
    return static_cast<double>(microseconds) / 1000.0;
}

BuildtimeUnit analyzeTrace(std::string_view file, const std::vector<TraceEvent>& events,
                           std::unordered_map<std::string, BuildtimeHeader>& headers,
                           std::unordered_map<std::string, BuildtimeTemplate>& templates,
                           std::unordered_map<std::string, BuildtimeFunction>& functions,
                           std::unordered_map<std::string, BuildtimePass>& passes,
                           std::string_view root)
{
    BuildtimeUnit unit;
    unit.file = std::string(file);

    std::vector<const TraceEvent*> sourceEvents;
    std::int64_t minTimestamp = std::numeric_limits<std::int64_t>::max();
    std::int64_t maxTimestamp = 0;
    std::int64_t executeCompilerUs = 0;
    for (const TraceEvent& event : events) {
        minTimestamp = std::min(minTimestamp, event.ts);
        maxTimestamp = std::max(maxTimestamp, event.ts + event.dur);
        if (event.name == "ExecuteCompiler")
            executeCompilerUs = std::max(executeCompilerUs, event.dur);
        if (event.name == "Frontend")
            unit.frontendMs += milliseconds(event.dur);
        else if (event.name == "Backend")
            unit.backendMs += milliseconds(event.dur);
        if (event.name == "Source" && !event.detail.empty())
            sourceEvents.push_back(&event);
    }
    unit.totalMs = milliseconds(executeCompilerUs > 0 ? executeCompilerUs
                                                     : (minTimestamp == std::numeric_limits<std::int64_t>::max()
                                                            ? 0
                                                            : maxTimestamp - minTimestamp));

    std::sort(sourceEvents.begin(), sourceEvents.end(), [](const TraceEvent* a, const TraceEvent* b) {
        if (a->ts != b->ts)
            return a->ts < b->ts;
        if (a->dur != b->dur)
            return a->dur > b->dur;
        return a->detail < b->detail;
    });
    std::vector<std::size_t> sourceStack;
    std::unordered_map<std::string, std::size_t> activePaths;
    std::vector<HeaderEvent> sourceRows;
    sourceRows.reserve(sourceEvents.size());
    for (const TraceEvent* raw : sourceEvents) {
        while (!sourceStack.empty()) {
            const HeaderEvent& parent = sourceRows[sourceStack.back()];
            if (raw->ts < parent.ts + parent.dur)
                break;
            auto active = activePaths.find(parent.path);
            if (active != activePaths.end() && --active->second == 0)
                activePaths.erase(active);
            sourceStack.pop_back();
        }
        HeaderEvent row;
        row.ts = raw->ts;
        row.dur = raw->dur;
        row.self = raw->dur;
        row.path = normalizedTracePath(raw->detail, root);
        row.outermostSamePath = !activePaths.contains(row.path);
        if (!sourceStack.empty()) {
            HeaderEvent& parent = sourceRows[sourceStack.back()];
            parent.self = std::max<std::int64_t>(0, parent.self - row.dur);
        } else {
            unit.parseHeadersMs += milliseconds(row.dur);
        }
        sourceRows.push_back(std::move(row));
        sourceStack.push_back(sourceRows.size() - 1);
        ++activePaths[sourceRows.back().path];
    }
    for (const HeaderEvent& row : sourceRows) {
        BuildtimeHeader& header = headers[row.path];
        header.path = row.path;
        ++header.count;
        header.unitSet.insert(unit.file);
        header.maxMs = std::max(header.maxMs, milliseconds(row.dur));
        if (row.outermostSamePath) {
            header.inclusiveMs += milliseconds(row.dur);
            header.selfMs += milliseconds(row.self);
        }
    }

    std::unordered_map<std::string, BuildtimeFunction> localFunctions;
    for (const TraceEvent& event : events) {
        if (isTemplateEvent(event.name) && !event.detail.empty()) {
            std::string key = templateKind(event.name) + '\0' + event.detail;
            BuildtimeTemplate& item = templates[key];
            item.name = event.detail;
            item.kind = templateKind(event.name);
            item.totalMs += milliseconds(event.dur);
            item.maxMs = std::max(item.maxMs, milliseconds(event.dur));
            ++item.count;
        }
        if ((event.name == "OptFunction" || event.name == "CodeGen Function") && !event.detail.empty()) {
            BuildtimeFunction& item = localFunctions[event.detail];
            item.name = event.detail;
            const double duration = milliseconds(event.dur);
            item.totalMs += duration;
            if (event.name == "OptFunction")
                item.optMs += duration;
            else {
                item.codegenMs += duration;
                unit.codegenMs += duration;
            }
        }
        bool candidate = !event.name.starts_with("Total ") &&
                         (event.name == "PassManager" || (!isPassWrapper(event.name) && event.name.ends_with("Pass")));
        if (candidate) {
            std::string passName = event.detail.empty() ? event.name : event.detail;
            if (!passName.empty() && !passName.starts_with("Total ") && !isPassWrapper(passName)) {
                BuildtimePass& item = passes[passName];
                item.name = passName;
                item.totalMs += milliseconds(event.dur);
                item.maxMs = std::max(item.maxMs, milliseconds(event.dur));
                ++item.count;
            }
        }
    }
    for (auto& [name, local] : localFunctions) {
        BuildtimeFunction& item = functions[name];
        item.name = name;
        item.totalMs += local.totalMs;
        item.optMs += local.optMs;
        item.codegenMs += local.codegenMs;
        item.maxMs = std::max(item.maxMs, local.totalMs);
        ++item.count;
    }
    auto topTemplates = topLevelDurations(events, [](const TraceEvent& event) {
        return isTemplateEvent(event.name) && !event.detail.empty();
    });
    unit.templatesMs = std::accumulate(topTemplates.begin(), topTemplates.end(), 0.0,
                                       [](double sum, std::int64_t value) { return sum + milliseconds(value); });
    if (unit.codegenMs == 0.0) {
        for (const TraceEvent& event : events)
            if (event.name == "Total CodeGen Function")
                unit.codegenMs += milliseconds(event.dur);
    }
    return unit;
}

void rankAndLimit(BuildtimeReport& report, std::size_t top)
{
    std::sort(report.units.begin(), report.units.end(), [](const BuildtimeUnit& a, const BuildtimeUnit& b) {
        if (a.totalMs != b.totalMs)
            return a.totalMs > b.totalMs;
        return a.file < b.file;
    });
    std::sort(report.headers.begin(), report.headers.end(), [](const BuildtimeHeader& a, const BuildtimeHeader& b) {
        if (a.inclusiveMs != b.inclusiveMs)
            return a.inclusiveMs > b.inclusiveMs;
        return a.path < b.path;
    });
    std::sort(report.templates.begin(), report.templates.end(), [](const BuildtimeTemplate& a, const BuildtimeTemplate& b) {
        if (a.totalMs != b.totalMs)
            return a.totalMs > b.totalMs;
        if (a.name != b.name)
            return a.name < b.name;
        return a.kind < b.kind;
    });
    std::sort(report.functions.begin(), report.functions.end(), [](const BuildtimeFunction& a, const BuildtimeFunction& b) {
        if (a.totalMs != b.totalMs)
            return a.totalMs > b.totalMs;
        return a.name < b.name;
    });
    std::sort(report.passes.begin(), report.passes.end(), [](const BuildtimePass& a, const BuildtimePass& b) {
        if (a.totalMs != b.totalMs)
            return a.totalMs > b.totalMs;
        return a.name < b.name;
    });
    if (report.units.size() > top)
        report.units.resize(top);
    if (report.headers.size() > top)
        report.headers.resize(top);
    if (report.templates.size() > top)
        report.templates.resize(top);
    if (report.functions.size() > top)
        report.functions.resize(top);
    if (report.passes.size() > top)
        report.passes.resize(top);
}

std::expected<BuildtimeReport, std::string> loadTraces(const std::vector<std::string>& traces,
                                                       std::string_view root, std::size_t top)
{
    std::vector<std::string> files;
    std::error_code ec;
    for (const std::string& trace : traces) {
        auto path = pathFromUtf8(trace);
        if (std::filesystem::is_directory(path, ec)) {
            for (std::filesystem::recursive_directory_iterator it(path, ec), end; it != end && !ec; it.increment(ec)) {
                if (it->is_regular_file(ec) && lowered(pathToUtf8(it->path().extension())) == ".json")
                    files.push_back(pathToUtf8(it->path()));
            }
            if (ec)
                return std::unexpected(trace + ": " + ec.message());
        } else if (!ec && std::filesystem::is_regular_file(path, ec)) {
            files.push_back(trace);
        } else {
            return std::unexpected(trace + ": cannot read trace path" + (ec ? ": " + ec.message() : ""));
        }
        ec.clear();
    }
    if (files.empty())
        return std::unexpected("no trace JSON files found");
    std::sort(files.begin(), files.end());

    BuildtimeReport report;
    std::unordered_map<std::string, BuildtimeHeader> headers;
    std::unordered_map<std::string, BuildtimeTemplate> templates;
    std::unordered_map<std::string, BuildtimeFunction> functions;
    std::unordered_map<std::string, BuildtimePass> passes;
    for (const std::string& file : files) {
        auto bytes = readFile(file);
        if (!bytes)
            return std::unexpected(bytes.error());
        auto events = parseTraceEvents(*bytes, file);
        if (!events)
            return std::unexpected(events.error());
        std::string unitFile = normalizedTracePath(file, root);
        report.units.push_back(analyzeTrace(unitFile, *events, headers, templates, functions, passes, root));
    }
    report.unitCount = report.units.size();
    for (const BuildtimeUnit& unit : report.units) {
        report.totalMs += unit.totalMs;
        report.frontendMs += unit.frontendMs;
        report.backendMs += unit.backendMs;
    }
    report.uniqueHeaders = headers.size();
    report.uniqueTemplates = templates.size();
    report.uniqueFunctions = functions.size();
    for (auto& [key, value] : headers) {
        static_cast<void>(key);
        report.headers.push_back(std::move(value));
    }
    for (auto& [key, value] : templates) {
        static_cast<void>(key);
        report.templates.push_back(std::move(value));
    }
    for (auto& [key, value] : functions) {
        static_cast<void>(key);
        report.functions.push_back(std::move(value));
    }
    for (auto& [key, value] : passes) {
        static_cast<void>(key);
        report.passes.push_back(std::move(value));
    }
    rankAndLimit(report, top);
    return report;
}

struct TempBuildtimeDir {
    std::filesystem::path path;

    TempBuildtimeDir() = default;
    explicit TempBuildtimeDir(std::filesystem::path p) : path(std::move(p)) {}
    TempBuildtimeDir(const TempBuildtimeDir&) = delete;
    TempBuildtimeDir& operator=(const TempBuildtimeDir&) = delete;
    TempBuildtimeDir(TempBuildtimeDir&& other) noexcept : path(std::exchange(other.path, {})) {}
    TempBuildtimeDir& operator=(TempBuildtimeDir&& other) noexcept
    {
        if (this != &other) {
            clearQuietly();
            path = std::exchange(other.path, {});
        }
        return *this;
    }

    ~TempBuildtimeDir() { clearQuietly(); }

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

std::expected<TempBuildtimeDir, std::string> createTempBuildtimeDir()
{
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec)
        return std::unexpected("cannot locate temporary directory: " + ec.message());
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto path = base / ("forge-buildtime-" + std::to_string(stamp) + "-" + std::to_string(attempt));
        if (std::filesystem::create_directory(path, ec))
            return TempBuildtimeDir{ std::move(path) };
        if (ec)
            return std::unexpected("cannot create temporary directory: " + ec.message());
    }
    return std::unexpected("cannot reserve a unique temporary directory");
}

std::expected<std::vector<std::string>, std::string>
buildtimeCompileArguments(const CompileCommand& command, std::string_view objPath,
                          std::string_view tracePath)
{
    auto stripped = stripCompileOutputArgs(command, false);
    if (!stripped)
        return std::unexpected(stripped.error());
    std::vector<std::string> result = std::move(stripped->arguments);
    if (stripped->clStyle) {
        result.push_back("/c");
        result.push_back("/clang:-ftime-trace=" + std::string(tracePath));
        result.push_back("/Fo" + std::string(objPath));
    } else {
        result.push_back("-c");
        result.push_back("-ftime-trace=" + std::string(tracePath));
        result.push_back("-o");
        result.push_back(std::string(objPath));
    }
    const auto tailOffset = static_cast<std::ptrdiff_t>(stripped->tailIndex);
    result.insert(result.end(), command.arguments.begin() + tailOffset, command.arguments.end());
    return result;
}

std::string firstBuildtimeError(std::string_view text)
{
    std::string first;
    for (std::string_view line : splitLines(text)) {
        line = trim(line);
        if (line.find("error: ") != line.npos)
            return std::string(line);
        if (first.empty() && !line.empty())
            first = std::string(line);
    }
    return first.empty() ? "compilation failed" : first;
}

struct CompilationPlan {
    const DatabaseUnit* unit = nullptr;
    std::string driver;
    std::vector<std::string> arguments;
    std::string tracePath;
    std::string alternateTracePath;
    std::string error;
};

std::expected<BuildtimeReport, std::string>
compileTraces(std::span<const DatabaseUnit* const> selected, std::string_view root, std::size_t workers,
              std::size_t top, Sink err)
{
    auto temp = createTempBuildtimeDir();
    if (!temp)
        return std::unexpected(temp.error());
    TempBuildtimeDir guard = std::move(*temp);
    std::vector<CompilationPlan> plans(selected.size());

    std::array<std::optional<std::string>, 3> drivers;
    for (std::size_t i = 0; i < selected.size(); ++i) {
        const DatabaseUnit& unit = *selected[i];
        CompilationPlan& plan = plans[i];
        plan.unit = &unit;
        auto obj = guard.path / ("unit-" + std::to_string(i) + ".obj");
        auto trace = guard.path / ("unit-" + std::to_string(i) + ".json");
        auto altTrace = obj;
        altTrace.replace_extension(".json");
        plan.tracePath = pathToUtf8(trace);
        plan.alternateTracePath = pathToUtf8(altTrace);
        const std::size_t kind = isClStyle(unit.command) ? 0 : unit.command.file.ends_with(".c") ? 1 : 2;
        auto& driver = drivers[kind];
        if (!driver) {
            auto pinned = findPinnedClang(unit.command);
            if (!pinned)
                return std::unexpected(pinned.error());
            driver = std::move(*pinned);
        }
        plan.driver = *driver;
        auto arguments = buildtimeCompileArguments(unit.command, pathToUtf8(obj), plan.tracePath);
        if (!arguments)
            return std::unexpected(unit.file + ": " + arguments.error());
        plan.arguments = std::move(*arguments);
        say(err, "forge buildtime: [" + std::to_string(i + 1) + "/" + std::to_string(selected.size()) +
                     "] " + unit.file + "\n");
    }

    workers = std::min(workers, selected.size());
    if (workers == 0)
        workers = 1;
    std::atomic<std::size_t> next{ 0 };
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&] {
            for (;;) {
                std::size_t index = next.fetch_add(1);
                if (index >= plans.size())
                    break;
                auto result = runProcess(plans[index].driver, plans[index].arguments, "",
                                         plans[index].unit->command.directory);
                if (!result)
                    plans[index].error = plans[index].unit->file + ": " + result.error();
                else if (result->exitCode != 0)
                    plans[index].error = plans[index].unit->file + ": " +
                                         firstBuildtimeError(result->err.empty() ? result->out : result->err);
            }
        });
    }
    for (std::thread& thread : threads)
        thread.join();
    for (const CompilationPlan& plan : plans)
        if (!plan.error.empty())
            return std::unexpected(plan.error);

    BuildtimeReport report;
    std::unordered_map<std::string, BuildtimeHeader> headers;
    std::unordered_map<std::string, BuildtimeTemplate> templates;
    std::unordered_map<std::string, BuildtimeFunction> functions;
    std::unordered_map<std::string, BuildtimePass> passes;
    for (const CompilationPlan& plan : plans) {
        std::error_code ec;
        std::string tracePath = plan.tracePath;
        if (!std::filesystem::exists(pathFromUtf8(tracePath), ec)) {
            tracePath = plan.alternateTracePath;
            if (!std::filesystem::exists(pathFromUtf8(tracePath), ec))
                tracePath.clear();
        }
        if (tracePath.empty())
            return std::unexpected(plan.unit->file + ": Clang did not produce the requested time trace " +
                                   plan.tracePath + (ec ? ": " + ec.message() : ""));
        auto bytes = readFile(tracePath);
        if (!bytes)
            return std::unexpected(plan.unit->file + ": " + bytes.error());
        auto events = parseTraceEvents(*bytes, tracePath);
        if (!events)
            return std::unexpected(events.error());
        report.units.push_back(analyzeTrace(plan.unit->file, *events, headers, templates, functions, passes,
                                             root));
    }
    report.unitCount = report.units.size();
    for (const BuildtimeUnit& unit : report.units) {
        report.totalMs += unit.totalMs;
        report.frontendMs += unit.frontendMs;
        report.backendMs += unit.backendMs;
    }
    report.uniqueHeaders = headers.size();
    report.uniqueTemplates = templates.size();
    report.uniqueFunctions = functions.size();
    for (auto& [key, value] : headers) {
        static_cast<void>(key);
        report.headers.push_back(std::move(value));
    }
    for (auto& [key, value] : templates) {
        static_cast<void>(key);
        report.templates.push_back(std::move(value));
    }
    for (auto& [key, value] : functions) {
        static_cast<void>(key);
        report.functions.push_back(std::move(value));
    }
    for (auto& [key, value] : passes) {
        static_cast<void>(key);
        report.passes.push_back(std::move(value));
    }
    rankAndLimit(report, top);
    return report;
}

std::string formatBuildtimeJson(const BuildtimeReport& report)
{
    JsonWriter w;
    w.beginObject().key("summary").beginObject()
        .key("units").integer(report.unitCount)
        .key("totalMs").number(report.totalMs)
        .key("frontendMs").number(report.frontendMs)
        .key("backendMs").number(report.backendMs)
        .key("headersUnique").integer(report.uniqueHeaders)
        .key("templatesUnique").integer(report.uniqueTemplates)
        .key("functionsUnique").integer(report.uniqueFunctions)
        .endObject()
        .key("units").beginArray();
    for (const BuildtimeUnit& unit : report.units)
        w.beginObject().key("file").string(unit.file).key("totalMs").number(unit.totalMs)
            .key("frontendMs").number(unit.frontendMs).key("backendMs").number(unit.backendMs)
            .key("parseHeadersMs").number(unit.parseHeadersMs).key("templatesMs").number(unit.templatesMs)
            .key("codegenMs").number(unit.codegenMs).endObject();
    w.endArray().key("headers").beginArray();
    for (const BuildtimeHeader& header : report.headers)
        w.beginObject().key("path").string(header.path).key("inclusiveMs").number(header.inclusiveMs)
            .key("selfMs").number(header.selfMs).key("count").integer(header.count)
            .key("units").integer(header.unitSet.size()).key("maxMs").number(header.maxMs).endObject();
    w.endArray().key("templates").beginArray();
    for (const BuildtimeTemplate& item : report.templates)
        w.beginObject().key("name").string(item.name).key("kind").string(item.kind)
            .key("totalMs").number(item.totalMs).key("count").integer(item.count)
            .key("maxMs").number(item.maxMs).endObject();
    w.endArray().key("functions").beginArray();
    for (const BuildtimeFunction& item : report.functions)
        w.beginObject().key("name").string(item.name).key("totalMs").number(item.totalMs)
            .key("optMs").number(item.optMs).key("codegenMs").number(item.codegenMs)
            .key("count").integer(item.count).key("maxMs").number(item.maxMs).endObject();
    w.endArray().key("passes").beginArray();
    for (const BuildtimePass& item : report.passes)
        w.beginObject().key("name").string(item.name).key("totalMs").number(item.totalMs)
            .key("count").integer(item.count).key("maxMs").number(item.maxMs).endObject();
    w.endArray().endObject();
    return w.text();
}

std::string buildtimeDisplayName(const std::string& name)
{
#ifdef _WIN32
    // DbgHelp may partially undecorate plain labels that happen to start with '?'.
    if (name.starts_with('?') && name.find('@') != name.npos && name.find('\0') == name.npos) {
        std::array<char, 8192> undecorated{};
        std::lock_guard lock(forgeDbgHelpMutex());
        const DWORD length = UnDecorateSymbolName(name.c_str(), undecorated.data(),
            static_cast<DWORD>(undecorated.size()),
            UNDNAME_NO_MS_KEYWORDS | UNDNAME_NO_FUNCTION_RETURNS | UNDNAME_NO_ACCESS_SPECIFIERS);
        if (length != 0 && length < undecorated.size() && undecorated[0] != '?')
            return std::string(undecorated.data(), length);
    }
#endif
    return name;
}

std::string buildtimeTextLabel(std::string_view value, std::size_t width, bool path = false)
{
    const auto continuation = [&](std::size_t index) {
        return (static_cast<unsigned char>(value[index]) & 0xC0u) == 0x80u;
    };
    std::string label;
    const std::size_t limit = width - 2;
    if (value.size() <= limit)
        label = value;
    else {
        std::size_t head = path ? 0 : (limit - 3) * 2 / 3;
        std::size_t tail = value.size() - (limit - 3 - head);
        while (head != 0 && continuation(head))
            --head;
        while (tail < value.size() && continuation(tail))
            ++tail;
        label = std::string(value.substr(0, head)) + "..." + std::string(value.substr(tail));
    }
    for (char& c : label)
        if (static_cast<unsigned char>(c) < 0x20u || c == '\x7f')
            c = ' ';
    return label;
}

std::string formatBuildtimeText(const BuildtimeReport& report)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(3);
    out << "Summary: " << report.unitCount << " units, " << report.totalMs << " ms total, "
        << report.frontendMs << " ms frontend, " << report.backendMs << " ms backend\n";
    out << "\nUnits\n";
    out << std::left << std::setw(44) << "File" << std::right << std::setw(14) << "Total ms"
        << std::setw(14) << "Front ms" << std::setw(14) << "Back ms" << '\n';
    for (const BuildtimeUnit& unit : report.units)
        out << std::left << std::setw(44) << buildtimeTextLabel(unit.file, 44, true)
            << std::right << std::setw(14) << unit.totalMs
            << std::setw(14) << unit.frontendMs << std::setw(14) << unit.backendMs << '\n';
    auto section = [&](std::string_view title) {
        out << '\n' << title << '\n';
    };
    section("Headers");
    out << std::left << std::setw(58) << "Path" << std::right << std::setw(13) << "Inclusive"
        << std::setw(13) << "Self" << std::setw(9) << "Count" << std::setw(9) << "Units" << '\n';
    for (const BuildtimeHeader& header : report.headers)
        out << std::left << std::setw(58) << buildtimeTextLabel(header.path, 58, true) << std::right << std::setw(13)
            << header.inclusiveMs << std::setw(13) << header.selfMs << std::setw(9) << header.count
            << std::setw(9) << header.unitSet.size() << '\n';
    section("Templates");
    out << std::left << std::setw(58) << "Name" << std::setw(12) << "Kind" << std::right
        << std::setw(13) << "Total ms" << std::setw(9) << "Count" << '\n';
    for (const BuildtimeTemplate& item : report.templates)
        out << std::left << std::setw(58) << buildtimeTextLabel(item.name, 58)
            << std::setw(12) << item.kind << std::right
            << std::setw(13) << item.totalMs << std::setw(9) << item.count << '\n';
    section("Functions");
    out << std::left << std::setw(58) << "Name" << std::right << std::setw(13) << "Total ms"
        << std::setw(13) << "Opt ms" << std::setw(13) << "Codegen ms" << '\n';
    for (const BuildtimeFunction& item : report.functions)
        out << std::left << std::setw(58) << buildtimeTextLabel(buildtimeDisplayName(item.name), 58)
            << std::right << std::setw(13) << item.totalMs
            << std::setw(13) << item.optMs << std::setw(13) << item.codegenMs << '\n';
    section("Passes");
    out << std::left << std::setw(64) << "Name" << std::right << std::setw(13) << "Total ms"
        << std::setw(9) << "Count" << '\n';
    for (const BuildtimePass& item : report.passes)
        out << std::left << std::setw(64) << buildtimeTextLabel(buildtimeDisplayName(item.name), 64)
            << std::right << std::setw(13) << item.totalMs
            << std::setw(9) << item.count << '\n';
    return out.str();
}

const JsonValue* requireNumber(const JsonValue& object, std::string_view key)
{
    const JsonValue* value = object.get(key);
    return value && value->isNumber() && std::isfinite(value->numVal) ? value : nullptr;
}

std::expected<BaselineReport, std::string> parseBaseline(std::string_view bytes, std::string_view file)
{
    auto parsed = parseJsonDetailed(bytes);
    if (!parsed)
        return std::unexpected(std::string(file) + ":" + std::to_string(parsed.error().line) + ":" +
                               std::to_string(parsed.error().column) + ": " + parsed.error().message);
    const JsonValue* summary = parsed->get("summary");
    const JsonValue* units = parsed->get("units");
    const JsonValue* headers = parsed->get("headers");
    const JsonValue* templates = parsed->get("templates");
    const JsonValue* functions = parsed->get("functions");
    if (!summary || !summary->isObject() || !units || !units->isArray() ||
        !headers || !headers->isArray() || !templates || !templates->isArray() ||
        !functions || !functions->isArray())
        return std::unexpected(std::string(file) + ": invalid forge buildtime report schema");

    BaselineReport result;
    const JsonValue* count = requireNumber(*summary, "units");
    const JsonValue* total = requireNumber(*summary, "totalMs");
    const JsonValue* frontend = requireNumber(*summary, "frontendMs");
    const JsonValue* backend = requireNumber(*summary, "backendMs");
    if (!count || !count->intVal || *count->intVal < 0 || !total || total->numVal < 0.0 ||
        !frontend || frontend->numVal < 0.0 || !backend || backend->numVal < 0.0)
        return std::unexpected(std::string(file) + ": invalid forge buildtime summary");
    result.report.unitCount = static_cast<std::size_t>(*count->intVal);
    result.report.totalMs = total->numVal;
    result.report.frontendMs = frontend->numVal;
    result.report.backendMs = backend->numVal;

    for (const JsonValue& row : units->arrVal) {
        const JsonValue* name = row.get("file");
        const JsonValue* totalMs = requireNumber(row, "totalMs");
        const JsonValue* frontMs = requireNumber(row, "frontendMs");
        const JsonValue* backMs = requireNumber(row, "backendMs");
        if (!name || !name->isString() || !totalMs || totalMs->numVal < 0.0 || !frontMs ||
            frontMs->numVal < 0.0 || !backMs || backMs->numVal < 0.0)
            return std::unexpected(std::string(file) + ": invalid unit row");
        result.report.units.push_back(BuildtimeUnit{ name->strVal, totalMs->numVal, frontMs->numVal,
                                                    backMs->numVal, 0.0, 0.0, 0.0 });
    }
    for (const JsonValue& row : headers->arrVal) {
        const JsonValue* path = row.get("path");
        const JsonValue* inclusive = requireNumber(row, "inclusiveMs");
        const JsonValue* self = requireNumber(row, "selfMs");
        if (!path || !path->isString() || !inclusive || inclusive->numVal < 0.0 ||
            !self || self->numVal < 0.0)
            return std::unexpected(std::string(file) + ": invalid header row");
        result.report.headers.push_back(
            BuildtimeHeader{ path->strVal, inclusive->numVal, self->numVal, 0, {}, 0.0 });
    }
    for (const JsonValue& row : templates->arrVal) {
        const JsonValue* name = row.get("name");
        const JsonValue* kind = row.get("kind");
        const JsonValue* totalMs = requireNumber(row, "totalMs");
        if (!name || !name->isString() || !kind || !kind->isString() || !totalMs ||
            totalMs->numVal < 0.0)
            return std::unexpected(std::string(file) + ": invalid template row");
        result.report.templates.push_back(BuildtimeTemplate{ name->strVal, kind->strVal, totalMs->numVal });
    }
    for (const JsonValue& row : functions->arrVal) {
        const JsonValue* name = row.get("name");
        const JsonValue* totalMs = requireNumber(row, "totalMs");
        if (!name || !name->isString() || !totalMs || totalMs->numVal < 0.0)
            return std::unexpected(std::string(file) + ": invalid function row");
        result.report.functions.push_back(BuildtimeFunction{ name->strVal, totalMs->numVal });
    }
    return result;
}

std::expected<BaselineReport, std::string> loadBaseline(std::string_view path)
{
    auto bytes = readFile(path);
    if (!bytes)
        return std::unexpected("cannot read baseline " + std::string(path) + ": " + bytes.error());
    return parseBaseline(*bytes, path);
}

double deltaPercent(double before, double after)
{
    return before > 0.0 ? ((after - before) * 100.0 / before) : 0.0;
}

void writeOptionalPercent(JsonWriter& w, std::string_view key, double before, double after)
{
    w.key(key);
    if (before > 0.0)
        w.number(deltaPercent(before, after));
    else
        w.null();
}

struct UnitDelta {
    std::string file;
    double before;
    double after;
};

struct HeaderDelta {
    std::string path;
    double before;
    double after;
    double beforeSelf;
    double afterSelf;
};

struct ItemDelta {
    std::string name;
    std::string kind;
    double before;
    double after;
};

std::string formatBuildtimeDiffJson(const BuildtimeReport& baseline, const BuildtimeReport& current,
                                    std::size_t top)
{
    JsonWriter w;
    w.beginObject().key("mode").string("diff").key("baseline").beginObject()
        .key("units").integer(baseline.unitCount).key("totalMs").number(baseline.totalMs)
        .key("frontendMs").number(baseline.frontendMs).key("backendMs").number(baseline.backendMs)
        .endObject().key("current").beginObject()
        .key("units").integer(current.unitCount).key("totalMs").number(current.totalMs)
        .key("frontendMs").number(current.frontendMs).key("backendMs").number(current.backendMs)
        .endObject().key("delta").beginObject()
        .key("units").integer(static_cast<std::int64_t>(current.unitCount) -
                             static_cast<std::int64_t>(baseline.unitCount))
        .key("totalMs").number(current.totalMs - baseline.totalMs);
    writeOptionalPercent(w, "totalPct", baseline.totalMs, current.totalMs);
    w.key("frontendMs").number(current.frontendMs - baseline.frontendMs);
    writeOptionalPercent(w, "frontendPct", baseline.frontendMs, current.frontendMs);
    w.key("backendMs").number(current.backendMs - baseline.backendMs);
    writeOptionalPercent(w, "backendPct", baseline.backendMs, current.backendMs);
    w.endObject();

    std::map<std::string, UnitDelta> unitMap;
    for (const BuildtimeUnit& row : baseline.units)
        unitMap[row.file].before = row.totalMs;
    for (const BuildtimeUnit& row : current.units)
        unitMap[row.file].after = row.totalMs;
    std::vector<UnitDelta> units;
    for (auto& [file, row] : unitMap) {
        row.file = file;
        units.push_back(row);
    }
    std::sort(units.begin(), units.end(), [](const UnitDelta& a, const UnitDelta& b) {
        double ad = std::abs(a.after - a.before);
        double bd = std::abs(b.after - b.before);
        return ad != bd ? ad > bd : a.file < b.file;
    });
    if (units.size() > top)
        units.resize(top);
    w.key("units").beginArray();
    for (const UnitDelta& row : units) {
        w.beginObject().key("file").string(row.file).key("beforeMs").number(row.before)
            .key("afterMs").number(row.after).key("deltaMs").number(row.after - row.before);
        writeOptionalPercent(w, "deltaPct", row.before, row.after);
        w.endObject();
    }
    w.endArray();

    std::map<std::string, HeaderDelta> headerMap;
    for (const BuildtimeHeader& row : baseline.headers) {
        HeaderDelta& item = headerMap[row.path];
        item.before = row.inclusiveMs;
        item.beforeSelf = row.selfMs;
    }
    for (const BuildtimeHeader& row : current.headers) {
        HeaderDelta& item = headerMap[row.path];
        item.after = row.inclusiveMs;
        item.afterSelf = row.selfMs;
    }
    std::vector<HeaderDelta> headerRows;
    for (auto& [path, row] : headerMap) {
        row.path = path;
        headerRows.push_back(row);
    }
    std::sort(headerRows.begin(), headerRows.end(), [](const HeaderDelta& a, const HeaderDelta& b) {
        double ad = std::abs(a.after - a.before);
        double bd = std::abs(b.after - b.before);
        return ad != bd ? ad > bd : a.path < b.path;
    });
    if (headerRows.size() > top)
        headerRows.resize(top);
    w.key("headers").beginArray();
    for (const HeaderDelta& row : headerRows) {
        w.beginObject().key("path").string(row.path)
            .key("beforeInclusiveMs").number(row.before).key("afterInclusiveMs").number(row.after)
            .key("deltaInclusiveMs").number(row.after - row.before);
        writeOptionalPercent(w, "deltaInclusivePct", row.before, row.after);
        w.key("beforeSelfMs").number(row.beforeSelf).key("afterSelfMs").number(row.afterSelf)
            .key("deltaSelfMs").number(row.afterSelf - row.beforeSelf);
        writeOptionalPercent(w, "deltaSelfPct", row.beforeSelf, row.afterSelf);
        w.endObject();
    }
    w.endArray();

    std::map<std::pair<std::string, std::string>, ItemDelta> templateMap;
    for (const BuildtimeTemplate& row : baseline.templates)
        templateMap[{ row.name, row.kind }].before = row.totalMs;
    for (const BuildtimeTemplate& row : current.templates)
        templateMap[{ row.name, row.kind }].after = row.totalMs;
    std::vector<ItemDelta> templateRows;
    for (auto& [key, row] : templateMap) {
        row.name = key.first;
        row.kind = key.second;
        templateRows.push_back(row);
    }
    std::sort(templateRows.begin(), templateRows.end(), [](const ItemDelta& a, const ItemDelta& b) {
        double ad = std::abs(a.after - a.before);
        double bd = std::abs(b.after - b.before);
        return ad != bd ? ad > bd : std::tie(a.name, a.kind) < std::tie(b.name, b.kind);
    });
    if (templateRows.size() > top)
        templateRows.resize(top);
    w.key("templates").beginArray();
    for (const ItemDelta& row : templateRows) {
        w.beginObject().key("name").string(row.name).key("kind").string(row.kind)
            .key("beforeMs").number(row.before).key("afterMs").number(row.after)
            .key("deltaMs").number(row.after - row.before);
        writeOptionalPercent(w, "deltaPct", row.before, row.after);
        w.endObject();
    }
    w.endArray();

    std::map<std::string, ItemDelta> functionMap;
    for (const BuildtimeFunction& row : baseline.functions)
        functionMap[row.name].before = row.totalMs;
    for (const BuildtimeFunction& row : current.functions)
        functionMap[row.name].after = row.totalMs;
    std::vector<ItemDelta> functionRows;
    for (auto& [name, row] : functionMap) {
        row.name = name;
        functionRows.push_back(row);
    }
    std::sort(functionRows.begin(), functionRows.end(), [](const ItemDelta& a, const ItemDelta& b) {
        double ad = std::abs(a.after - a.before);
        double bd = std::abs(b.after - b.before);
        return ad != bd ? ad > bd : a.name < b.name;
    });
    if (functionRows.size() > top)
        functionRows.resize(top);
    w.key("functions").beginArray();
    for (const ItemDelta& row : functionRows) {
        w.beginObject().key("name").string(row.name).key("beforeMs").number(row.before)
            .key("afterMs").number(row.after).key("deltaMs").number(row.after - row.before);
        writeOptionalPercent(w, "deltaPct", row.before, row.after);
        w.endObject();
    }
    w.endArray().endObject();
    return w.text();
}

std::string formatBuildtimeDiffText(std::string_view json, const BuildtimeReport& baseline,
                                    const BuildtimeReport& current)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(3)
        << "Buildtime diff\n"
        << std::left << std::setw(20) << "Metric" << std::right << std::setw(16) << "Before"
        << std::setw(16) << "After" << std::setw(16) << "Delta" << '\n'
        << std::left << std::setw(20) << "Units" << std::right << std::setw(16) << baseline.unitCount
        << std::setw(16) << current.unitCount << std::setw(16)
        << static_cast<std::int64_t>(current.unitCount) - static_cast<std::int64_t>(baseline.unitCount) << '\n'
        << std::left << std::setw(20) << "Total ms" << std::right << std::setw(16) << baseline.totalMs
        << std::setw(16) << current.totalMs << std::setw(16) << current.totalMs - baseline.totalMs << '\n'
        << std::left << std::setw(20) << "Frontend ms" << std::right << std::setw(16) << baseline.frontendMs
        << std::setw(16) << current.frontendMs << std::setw(16) << current.frontendMs - baseline.frontendMs << '\n'
        << std::left << std::setw(20) << "Backend ms" << std::right << std::setw(16) << baseline.backendMs
        << std::setw(16) << current.backendMs << std::setw(16) << current.backendMs - baseline.backendMs << '\n';

    auto parsed = parseJson(json);
    if (!parsed)
        return out.str();
    auto appendRows = [&](std::string_view title, std::string_view key, std::string_view deltaKey) {
        const JsonValue* rows = parsed->get(key);
        if (!rows || !rows->isArray() || rows->arrVal.empty())
            return;
        out << '\n' << title << '\n'
            << std::left << std::setw(52) << "Name" << std::right << std::setw(15) << "Before ms"
            << std::setw(15) << "After ms" << std::setw(15) << "Delta ms" << '\n';
        for (const JsonValue& row : rows->arrVal) {
            std::string name;
            if (const JsonValue* value = row.get("path"))
                name = value->strVal;
            else if (const JsonValue* value = row.get("file"))
                name = value->strVal;
            else if (const JsonValue* value = row.get("name"))
                name = value->strVal;
            if (key == "functions")
                name = buildtimeDisplayName(name);
            const JsonValue* before = row.get(key == "headers" ? "beforeInclusiveMs" : "beforeMs");
            const JsonValue* after = row.get(key == "headers" ? "afterInclusiveMs" : "afterMs");
            const JsonValue* delta = row.get(deltaKey);
            if (before && after && delta)
                out << std::left << std::setw(52) << buildtimeTextLabel(name, 52, key == "units" || key == "headers")
                    << std::right << std::setw(15) << before->numVal
                    << std::setw(15) << after->numVal << std::setw(15) << delta->numVal << '\n';
        }
    };
    appendRows("Units", "units", "deltaMs");
    appendRows("Headers", "headers", "deltaInclusiveMs");
    appendRows("Templates", "templates", "deltaMs");
    appendRows("Functions", "functions", "deltaMs");
    return out.str();
}

std::expected<void, std::string> saveBuildtimeReport(std::string_view path, std::string_view bytes)
{
    auto outputPath = pathFromUtf8(path);
    std::error_code ec;
    auto parent = outputPath.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec)
            return std::unexpected(std::string(path) + ": cannot create parent directories: " + ec.message());
    }
    std::ofstream stream(outputPath, std::ios::binary);
    if (!stream)
        return std::unexpected(std::string(path) + ": cannot open report for writing");
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    stream.close();
    if (!stream)
        return std::unexpected(std::string(path) + ": cannot write report");
    return {};
}

} // namespace

int buildtimeCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto fail = [&](std::string_view text) {
        say(err, "forge buildtime: ");
        say(err, text);
        say(err, "\n");
        return 2;
    };
    auto opts = parseBuildtimeArgs(args);
    if (!opts)
        return fail(opts.error());
    if (opts->help) {
        sayHelp(out, buildtimeHelp());
        return 0;
    }

    BuildtimeReport report;
    if (!opts->traces.empty()) {
        std::error_code ec;
        auto cwd = std::filesystem::current_path(ec);
        if (ec)
            return fail("cannot locate the working directory: " + ec.message());
        auto loaded = loadTraces(opts->traces, pathToUtf8(cwd), opts->top);
        if (!loaded)
            return fail(loaded.error());
        report = std::move(*loaded);
    } else {
        auto position = compileTargetPosition(opts->targets);
        if (!position)
            return fail(position.error());
        auto database = readDatabaseUnits(position->root, opts->targets.compileCommands);
        if (!database)
            return fail(database.error());
        auto selected = selectCompileUnits(*database, *position, opts->targets, "forge buildtime", err);
        if (!selected)
            return fail(selected.error());
        if (selected->empty())
            say(err, "forge buildtime: no matching translation units\n");
        std::size_t workers = opts->jobs;
        if (workers == 0) {
            const unsigned available = std::thread::hardware_concurrency();
            workers = available == 0 ? 1 : static_cast<std::size_t>(available);
        }
        if (selected->empty()) {
            rankAndLimit(report, opts->top);
        } else {
            auto compiled = compileTraces(*selected, position->root, workers, opts->top, err);
            if (!compiled)
                return fail(compiled.error());
            report = std::move(*compiled);
        }
    }

    std::string rendered;
    if (opts->diff) {
        auto baseline = loadBaseline(*opts->diff);
        if (!baseline)
            return fail(baseline.error());
        std::string json = formatBuildtimeDiffJson(baseline->report, report, opts->top);
        rendered = opts->text ? formatBuildtimeDiffText(json, baseline->report, report) : json + "\n";
        if (opts->save) {
            auto saved = saveBuildtimeReport(*opts->save, json);
            if (!saved)
                return fail(saved.error());
        }
    } else {
        rendered = opts->text ? formatBuildtimeText(report) : formatBuildtimeJson(report) + "\n";
        if (opts->save) {
            auto saved = saveBuildtimeReport(*opts->save, formatBuildtimeJson(report));
            if (!saved)
                return fail(saved.error());
        }
    }
    say(out, rendered);
    return 0;
}

#ifdef FORGE_TESTS
namespace {

int buildtimeTestChecks = 0;
int buildtimeTestFailures = 0;

void buildtimeCheck(bool condition, const char* expression, int line)
{
    ++buildtimeTestChecks;
    if (!condition) {
        ++buildtimeTestFailures;
        std::fprintf(stderr, "buildtime.cpp:%d: check failed: %s\n", line, expression);
    }
}

#define BUILDTIME_CHECK(condition) buildtimeCheck((condition), #condition, __LINE__)

std::string captureBuildtime(std::span<const std::string_view> args, std::string& err, int& code)
{
    std::string out;
    err.clear();
    auto writeString = [](void* context, std::string_view text) {
        static_cast<std::string*>(context)->append(text);
    };
    Sink outSink{ &out, writeString, false };
    Sink errSink{ &err, writeString, false };
    code = buildtimeCommand(args, outSink, errSink);
    return out;
}

struct TestTempDir {
    std::filesystem::path path;
    TestTempDir()
    {
        std::error_code ec;
        auto base = std::filesystem::temp_directory_path(ec);
        if (ec)
            return;
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int i = 0; i < 100; ++i) {
            path = base / ("forge-buildtime-test-" + std::to_string(stamp) + "-" + std::to_string(i));
            if (std::filesystem::create_directory(path, ec))
                return;
            ec.clear();
        }
        path.clear();
    }
    ~TestTempDir()
    {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

void writeTestFile(const std::filesystem::path& path, std::string_view bytes)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void testBuildtimeParsing()
{
    BUILDTIME_CHECK(parseBuildtimeArgs(std::span<const std::string_view>{}).has_value());
    auto help = parseBuildtimeArgs(std::vector<std::string_view>{ "--help" });
    BUILDTIME_CHECK(help && help->help);
    auto shortHelp = parseBuildtimeArgs(std::vector<std::string_view>{ "-h" });
    BUILDTIME_CHECK(shortHelp && shortHelp->help);
    BUILDTIME_CHECK(!parseBuildtimeArgs(std::vector<std::string_view>{ "--trace", "a.json", "--all" }));
    BUILDTIME_CHECK(!parseBuildtimeArgs(std::vector<std::string_view>{ "--top", "0" }));
    BUILDTIME_CHECK(!parseBuildtimeArgs(std::vector<std::string_view>{ "-j", "0" }));
    BUILDTIME_CHECK(!parseBuildtimeArgs(std::vector<std::string_view>{ "--unknown" }));
    std::string out, err;
    int code = 0;
    out = captureBuildtime(std::vector<std::string_view>{ "-h" }, err, code);
    BUILDTIME_CHECK(code == 0 && err.empty() && out.starts_with("usage: forge buildtime"));
    (void)captureBuildtime(std::vector<std::string_view>{ "--top", "0" }, err, code);
    BUILDTIME_CHECK(code == 2 && err.starts_with("forge buildtime: "));
}

std::string simpleTrace(std::string_view tail)
{
    std::string text = R"({"traceEvents":[)"
                       R"({"name":"ExecuteCompiler","ph":"X","ts":0,"dur":10000})";
    text += tail;
    text += "]}";
    return text;
}

void testNestedHeaderTiming()
{
    std::string json = simpleTrace(
        R"(,{"name":"Source","ph":"X","ts":0,"dur":10000,"args":{"detail":"a.h"}},)"
        R"({"name":"Source","ph":"X","ts":1000,"dur":6000,"args":{"detail":"b.h"}},)"
        R"({"name":"Source","ph":"X","ts":2000,"dur":2000,"args":{"detail":"c.h"}},)"
        R"({"name":"Total Source","ph":"X","ts":0,"dur":18000})");
    TestTempDir temp;
    BUILDTIME_CHECK(!temp.path.empty());
    auto trace = temp.path / "one.json";
    writeTestFile(trace, json);
    std::string err;
    int code = 0;
    std::string traceArg = pathToUtf8(trace);
    std::string output = captureBuildtime(std::vector<std::string_view>{ "--trace", traceArg }, err, code);
    BUILDTIME_CHECK(code == 0);
    auto parsed = parseJson(output);
    BUILDTIME_CHECK(parsed.has_value());
    if (parsed) {
        const JsonValue* headers = parsed->get("headers");
        BUILDTIME_CHECK(headers && headers->isArray() && headers->arrVal.size() == 3);
        if (headers && headers->isArray()) {
            auto find = [&](std::string_view path) -> const JsonValue* {
                for (const JsonValue& row : headers->arrVal)
                    if (row.get("path") && row.get("path")->strOr() == path)
                        return &row;
                return nullptr;
            };
            const JsonValue* a = find("a.h");
            const JsonValue* b = find("b.h");
            const JsonValue* c = find("c.h");
            BUILDTIME_CHECK(a && std::abs(a->get("inclusiveMs")->numVal - 10.0) < 0.0001);
            BUILDTIME_CHECK(a && std::abs(a->get("selfMs")->numVal - 4.0) < 0.0001);
            BUILDTIME_CHECK(b && std::abs(b->get("inclusiveMs")->numVal - 6.0) < 0.0001);
            BUILDTIME_CHECK(b && std::abs(b->get("selfMs")->numVal - 4.0) < 0.0001);
            BUILDTIME_CHECK(c && std::abs(c->get("selfMs")->numVal - 2.0) < 0.0001);
            BUILDTIME_CHECK(parsed->get("summary")->get("totalMs")->numVal == 10.0);
        }
    }
}

std::string aggregateTrace(std::string_view header, std::int64_t templateUs, std::int64_t optUs,
                           std::int64_t codegenUs)
{
    std::string text = R"({"traceEvents":[)"
                       R"({"name":"ExecuteCompiler","ph":"X","ts":0,"dur":20000},)"
                       R"({"name":"Frontend","ph":"X","ts":0,"dur":12000},)"
                       R"({"name":"Backend","ph":"X","ts":12000,"dur":8000})";
    if (!header.empty()) {
        text += R"(,{"name":"Source","ph":"X","ts":0,"dur":5000,"args":{"detail":")";
        text += header;
        text += R"("}})";
    }
    if (templateUs > 0) {
        text += R"(,{"name":"InstantiateClass","ph":"X","ts":100,"dur":)";
        text += std::to_string(templateUs);
        text += R"(,"args":{"detail":"Widget<int>"}})";
    }
    text += R"(,{"name":"OptFunction","ph":"X","ts":13000,"dur":)";
    text += std::to_string(optUs);
    text += ",\"args\":{\"detail\":\"work()\"}},";
    text += R"({"name":"CodeGen Function","ph":"X","ts":16000,"dur":)";
    text += std::to_string(codegenUs);
    text += ",\"args\":{\"detail\":\"work()\"}},";
    text += R"({"name":"PassManager","ph":"X","ts":13000,"dur":3000,"args":{"detail":"InstCombinePass"}})";
    text += "]}";
    return text;
}

void testAggregateAndText()
{
    TestTempDir temp;
    BUILDTIME_CHECK(!temp.path.empty());
    writeTestFile(temp.path / "a.json", aggregateTrace("base.h", 7000, 2000, 3000));
    writeTestFile(temp.path / "b.json", aggregateTrace("base.h", 3000, 1000, 4000));
    std::string dir = pathToUtf8(temp.path);
    std::string err;
    int code = 0;
    std::string output = captureBuildtime(std::vector<std::string_view>{ "--trace", dir, "--top", "1" }, err, code);
    BUILDTIME_CHECK(code == 0);
    auto parsed = parseJson(output);
    BUILDTIME_CHECK(parsed.has_value());
    if (parsed) {
        const JsonValue* templates = parsed->get("templates");
        const JsonValue* functions = parsed->get("functions");
        const JsonValue* headers = parsed->get("headers");
        BUILDTIME_CHECK(templates && templates->arrVal.size() == 1);
        if (templates && !templates->arrVal.empty()) {
            BUILDTIME_CHECK(templates->arrVal[0].get("count")->intOr() == 2);
            BUILDTIME_CHECK(templates->arrVal[0].get("totalMs")->numVal == 10.0);
        }
        BUILDTIME_CHECK(functions && functions->arrVal.size() == 1);
        if (functions && !functions->arrVal.empty()) {
            BUILDTIME_CHECK(functions->arrVal[0].get("optMs")->numVal == 3.0);
            BUILDTIME_CHECK(functions->arrVal[0].get("codegenMs")->numVal == 7.0);
        }
        BUILDTIME_CHECK(headers && headers->arrVal.size() == 1 &&
                        headers->arrVal[0].get("count")->intOr() == 2 &&
                        headers->arrVal[0].get("units")->intOr() == 2);
    }
    output = captureBuildtime(std::vector<std::string_view>{ "--trace", dir, "--text" }, err, code);
    BUILDTIME_CHECK(code == 0 && output.find("Headers") != output.npos &&
                    output.find("Templates") != output.npos && output.find("Functions") != output.npos);
}

void testBuildtimeTextLabels()
{
    const std::string decorated = "?slow@Example@@YAXH@Z";
    const std::string fallback = "?not-a-decorated-symbol";
    const std::string header = "C:/SDK/" + std::string(90, 'a') + "/include/vector";
    const std::string templ = "std::vector<" + std::string(90, 'b') + ">::iterator";
    BuildtimeReport report;
    report.headers.push_back({ header, 12.0, 3.0, 2, {}, 9.0 });
    report.templates.push_back({ templ, "class", 4.0, 1, 4.0 });
    report.functions.push_back({ decorated, 5.0 });
    report.functions.push_back({ fallback, 10.0 });
    report.passes.push_back({ decorated, 6.0 });
    const std::string json = formatBuildtimeJson(report);
    const std::string text = formatBuildtimeText(report);
    const auto row = [&](std::string_view needle) -> std::string_view {
        const auto start = text.find(needle);
        if (start == text.npos)
            return {};
        const auto end = text.find('\n', start);
        return std::string_view(text).substr(start, end - start);
    };
    const auto headerRow = row("...aaaaaaaa");
    const auto templateRow = row("std::vector<");
    BUILDTIME_CHECK(headerRow.size() == 102 && headerRow.find("/include/vector") < 58 &&
                    headerRow.find("12.000") == 65);
    BUILDTIME_CHECK(templateRow.size() == 92 && templateRow.find("...") < 58 &&
                    templateRow.find(">::iterator") < 58 && templateRow.find("class") == 58);
    BUILDTIME_CHECK(json.find(header) != json.npos && json.find(templ) != json.npos);
    const std::string rawField = "\"name\":\"" + decorated + "\"";
    const auto raw = json.find(rawField);
    BUILDTIME_CHECK(raw != json.npos && json.find(rawField, raw + rawField.size()) != json.npos);
    BUILDTIME_CHECK(row(fallback).size() == 97);
#ifdef _WIN32
    const auto functionRow = row("Example::slow(int)");
    BUILDTIME_CHECK(functionRow.size() == 97);
    BUILDTIME_CHECK(text.find("Example::slow(int)", text.find("\nPasses\n")) != text.npos);
    BUILDTIME_CHECK(text.find(decorated) == text.npos);
#else
    BUILDTIME_CHECK(row(decorated).size() == 97);
#endif
    const std::string diff = formatBuildtimeDiffText(formatBuildtimeDiffJson({}, report, 10), {}, report);
    BUILDTIME_CHECK(diff.find(header) == diff.npos && diff.find("/include/vector") != diff.npos);
}

void testSaveAndDiff()
{
    TestTempDir temp;
    BUILDTIME_CHECK(!temp.path.empty());
    auto baselineTrace = temp.path / "a.json";
    auto currentTrace = temp.path / "b.json";
    auto baselineReport = temp.path / "out" / "baseline.json";
    writeTestFile(baselineTrace, aggregateTrace("", 4000, 1000, 2000));
    writeTestFile(currentTrace, aggregateTrace("slow.h", 9000, 1000, 2000));
    std::string baselineArg = pathToUtf8(baselineTrace);
    std::string currentArg = pathToUtf8(currentTrace);
    std::string reportArg = pathToUtf8(baselineReport);
    std::string err;
    int code = 0;
    std::string output = captureBuildtime(std::vector<std::string_view>{ "--trace", baselineArg,
                                                                         "--out", reportArg },
                                          err, code);
    BUILDTIME_CHECK(code == 0 && std::filesystem::exists(baselineReport));
    output = captureBuildtime(std::vector<std::string_view>{ "--trace", currentArg,
                                                              "--diff", reportArg }, err, code);
    BUILDTIME_CHECK(code == 0);
    auto parsed = parseJson(output);
    BUILDTIME_CHECK(parsed.has_value());
    if (parsed) {
        const JsonValue* delta = parsed->get("delta");
        const JsonValue* headers = parsed->get("headers");
        const JsonValue* templates = parsed->get("templates");
        BUILDTIME_CHECK(delta && delta->get("totalMs")->numVal == 0.0);
        BUILDTIME_CHECK(headers && headers->arrVal.size() == 1 &&
                        headers->arrVal[0].get("deltaInclusiveMs")->numVal == 5.0);
        BUILDTIME_CHECK(templates && templates->arrVal.size() == 1 &&
                        templates->arrVal[0].get("deltaMs")->numVal == 5.0 &&
                        templates->arrVal[0].get("deltaPct")->numVal == 125.0);
    }
    auto corrupt = temp.path / "corrupt.json";
    writeTestFile(corrupt, "{}");
    std::string corruptArg = pathToUtf8(corrupt);
    (void)captureBuildtime(std::vector<std::string_view>{ "--trace", currentArg, "--diff", corruptArg },
                           err, code);
    BUILDTIME_CHECK(code == 2);
    std::string missingArg = pathToUtf8(temp.path / "missing.json");
    (void)captureBuildtime(std::vector<std::string_view>{ "--trace", currentArg, "--diff", missingArg },
                           err, code);
    BUILDTIME_CHECK(code == 2);
}

void testPinnedClangEndToEnd()
{
    TestTempDir temp;
    BUILDTIME_CHECK(!temp.path.empty());
    writeTestFile(temp.path / "heavy.h",
                  "#pragma once\n"
                  "#include <string>\n"
                  "#include <vector>\n"
                  "template<unsigned N> struct Heavy { static constexpr unsigned value = Heavy<N-1>::value+1; };\n"
                  "template<> struct Heavy<0> { static constexpr unsigned value = 1; };\n"
                  "inline std::vector<std::string> heavyList() { return {\"a\", \"b\"}; }\n");
    writeTestFile(temp.path / "unit.cpp", "#include \"heavy.h\"\nint use = Heavy<20>::value;\n");
    JsonWriter db;
    db.beginArray().beginObject().key("directory").string(pathToUtf8(temp.path)).key("file").string("unit.cpp")
        .key("arguments").beginArray();
#ifdef _WIN32
    db.string("clang-cl.exe").string("/std:c++20").string("/c").string("unit.cpp");
#else
    db.string("clang++").string("-std=c++20").string("-c").string("unit.cpp");
#endif
    db.endArray().endObject().endArray();
    writeTestFile(temp.path / "compile_commands.json", db.text());

    std::error_code ec;
    auto old = std::filesystem::current_path(ec);
    BUILDTIME_CHECK(!ec);
    std::filesystem::current_path(temp.path, ec);
    BUILDTIME_CHECK(!ec);
    std::string err;
    int code = 0;
    std::string output = captureBuildtime(std::vector<std::string_view>{ "--all" }, err, code);
    std::filesystem::current_path(old, ec);
    BUILDTIME_CHECK(code == 0);
    auto parsed = parseJson(output);
    BUILDTIME_CHECK(parsed.has_value());
    if (parsed) {
        const JsonValue* summary = parsed->get("summary");
        const JsonValue* headers = parsed->get("headers");
        BUILDTIME_CHECK(summary && summary->get("units")->intOr() == 1 &&
                        summary->get("totalMs")->numVal > 0.0);
        bool found = false;
        if (headers && headers->isArray())
            for (const JsonValue& row : headers->arrVal)
                if (row.get("path") && row.get("path")->strVal.find("heavy.h") != std::string::npos)
                    found = true;
        BUILDTIME_CHECK(found);
    }
}

#undef BUILDTIME_CHECK

} // namespace

int runBuildtimeTests()
{
    buildtimeTestChecks = 0;
    buildtimeTestFailures = 0;
    testBuildtimeParsing();
    testNestedHeaderTiming();
    testAggregateAndText();
    testBuildtimeTextLabels();
    testSaveAndDiff();
    testPinnedClangEndToEnd();
    std::fprintf(stderr, "buildtime: %d checks, %d failures\n", buildtimeTestChecks,
                 buildtimeTestFailures);
    return buildtimeTestFailures;
}
#endif
