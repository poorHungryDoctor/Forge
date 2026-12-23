#include "forge.h"

#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <format>
#include <queue>
#include <system_error>
#include <tuple>

namespace {

struct OptOptions {
    CompileTargets targets;
    bool help = false;
    bool missedOnly = true;
    std::optional<std::string> passFilter;
    bool text = false;
    bool loops = false;
    std::optional<std::string> machine;
    std::optional<std::pair<std::string, int>> whatIf; // file, line
    std::optional<std::string> profile;
};

// One optimization remark. function: the linkage name of the function it is in. args: its named
// arguments (`VectorizationFactor`, `NumSpills`) with their values; reason: every argument's value,
// concatenated. qualifiedName: the function's name from debug information (definedNames), which
// only --loops gives (empty otherwise).
struct OptRemark {
    std::string kind; // "missed", "passed", "analysis"
    std::string pass;
    std::string name;
    std::string function;
    std::string file;
    int line = 0;
    int column = 0;
    std::string reason;
    std::vector<std::pair<std::string, std::string>> args;
    std::string qualifiedName;
};

struct OptSummary {
    std::size_t missed = 0;
    std::size_t passed = 0;
    std::size_t analysis = 0;
};

// leftOut: with --profile, the remarks the list would hold but leaves out because the profile has
// no samples in their function; empty without a profile.
struct OptReport {
    std::size_t units = 0;
    std::vector<OptRemark> remarks;
    OptSummary summary;
    std::optional<std::size_t> leftOut;
};

std::string optHelp()
{
    return "usage: forge opt [--changed | --base <rev> | --all | <path>...]\n"
           "                 [--missed-only | --all-remarks] [--pass <name>] [--loops]\n"
           "                 [--machine <file>] [--what-if <file>:<line>]\n"
           "                 [--profile <file>] [--text]\n"
           "\n"
           "Compile C/C++ units with Clang " +
           std::string(clangFormatVersion) + " and report optimization remarks.\n" + std::string(codeLoadsHelp) +
           "\n"
           "  --loops          Also report each loop: its versions in the optimized IR,\n"
           "                   their loop-carried cycles, trip counts and operations.\n"
           "  --machine <file> Bound each loop version's cycles per iteration by its\n"
           "                   slowest cycle and its busiest resource (an operation\n"
           "                   class, L1 loads or stores, or the issue slots of its\n"
           "                   machine loop), from a forge-machine-1 file (forge\n"
           "                   hardware measure). Implies --loops.\n"
           "  --what-if <file>:<line>\n"
           "                   Compile the loop at that line again with one promise\n"
           "                   each (__restrict, reassociation, alignment, a trip\n"
           "                   count multiple, -fno-math-errno for the math\n"
           "                   functions it calls, [[gnu::const]] on other\n"
           "                   functions it calls) and list those that change the\n"
           "                   machine code of the functions that hold it, with its\n"
           "                   vector width, copies of the body per iteration\n"
           "                   (unrolled), versions and instructions per element,\n"
           "                   the fewest predicted cycles per element first with\n"
           "                   --machine, else the fewest instructions per element;\n"
           "                   and with every promise at once, listed when that\n"
           "                   beats each promise alone.\n"
           "                   Selects the file's unit when no other is named.\n"
           "                   Implies --loops.\n"
           "  --profile <file> Keep the loops of functions with samples in a profile\n"
           "                   from forge cpu --out, most sampled first, and list\n"
           "                   only those functions' remarks; summary.leftOut\n"
           "                   counts the rest. Implies --loops.\n"
           "  --changed        Select units changed from HEAD plus untracked units\n"
           "                   (default).\n"
           "  --base <rev>     Select units changed between the merge base and HEAD;\n"
           "                   compile current files.\n"
           "  --all            Select all units in compile_commands.json.\n"
           "  <path>...        Select specific source files, relative to the working\n"
           "                   directory.\n"
           "  --missed-only    List missed optimizations only (default).\n"
           "  --all-remarks    Also list successful optimizations and analysis remarks.\n"
           "  --pass <name>    Filter by exact pass name, ignoring case (e.g. inline,\n"
           "                   loop-vectorize).\n"
           "  --compile-commands <p>\n"
           "                   Explicit compile_commands.json path or build directory.\n"
           "  --text           Show remarks and summary as text instead of JSON.\n"
           "  -h, --help       Show this help.\n"
           "\n"
           "Needs compile_commands.json at the repository root (or working directory\n"
           "outside Git). Keeps explicit optimization levels; otherwise uses -O2. Counts\n"
           "include all matching kinds.\n"
           "Example: forge opt src/main.cpp --pass loop-vectorize --text\n"
           "Exit 0 on success (including missed remarks), 2 on invalid input or\n"
           "compilation failure.\n";
}

std::expected<OptOptions, std::string> parseOptArgs(std::span<const std::string_view> args)
{
    OptOptions opts;
    bool sawRemarkMode = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "--help" || arg == "-h") {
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
            opts.targets.base = args[++i];
        } else if (arg == "--missed-only" || arg == "--all-remarks") {
            if (sawRemarkMode && opts.missedOnly != (arg == "--missed-only"))
                return std::unexpected("give --missed-only or --all-remarks, not both");
            opts.missedOnly = arg == "--missed-only";
            sawRemarkMode = true;
        } else if (arg == "--pass") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--pass requires a pass name");
            opts.passFilter = std::string(args[++i]);
        } else if (arg == "--text") {
            opts.text = true;
        } else if (arg == "--loops") {
            opts.loops = true;
        } else if (arg == "--machine") {
            if (opts.machine || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--machine requires one forge-machine-1 file");
            opts.machine = std::string(args[++i]);
            opts.loops = true;
        } else if (arg == "--what-if") {
            std::string_view where = i + 1 < args.size() ? args[i + 1] : std::string_view();
            std::size_t colon = where.rfind(':');
            int line = 0;
            if (colon != std::string_view::npos)
                std::from_chars(where.data() + colon + 1, where.data() + where.size(), line);
            if (opts.whatIf || colon == std::string_view::npos || colon == 0 || line <= 0 ||
                std::to_string(line) != where.substr(colon + 1))
                return std::unexpected("--what-if requires one <file>:<line>, the line of a loop");
            opts.whatIf = std::pair{ std::string(where.substr(0, colon)), line };
            opts.loops = true;
            ++i;
        } else if (arg == "--profile") {
            if (opts.profile || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--profile requires one file that forge cpu --out wrote");
            opts.profile = std::string(args[++i]);
            opts.loops = true;
        } else if (auto cc = parseCompileCommandsFlag(args, i, opts.targets.compileCommands); !cc) {
            return std::unexpected(cc.error());
        } else if (*cc) {
            continue;
        } else if (arg.starts_with('-')) {
            return std::unexpected("unknown option " + std::string(arg));
        } else {
            opts.targets.paths.emplace_back(arg);
        }
    }

    if (opts.targets.conflicting())
        return std::unexpected("give --changed, --base, --all, or file paths, not a mix");
    // A loop to try counterfactuals on names its unit when nothing else does.
    if (opts.whatIf && !opts.targets.changed && !opts.targets.all && !opts.targets.base && opts.targets.paths.empty())
        opts.targets.paths.push_back(opts.whatIf->first);
    return opts;
}

std::string unquoteYamlScalar(std::string_view raw)
{
    raw = trim(raw);
    if (raw.size() >= 2 && raw.front() == '\'' && raw.back() == '\'') {
        std::string out;
        out.reserve(raw.size() - 2);
        for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
            if (raw[i] == '\'' && i + 2 < raw.size() && raw[i + 1] == '\'') {
                out.push_back('\'');
                ++i;
            } else {
                out.push_back(raw[i]);
            }
        }
        return out;
    }
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
        std::string out;
        out.reserve(raw.size() - 2);
        for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 2 < raw.size()) {
                char next = raw[++i];
                switch (next) {
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case '\\': out.push_back('\\'); break;
                case '"':  out.push_back('"'); break;
                default:   out.push_back(next); break;
                }
            } else {
                out.push_back(raw[i]);
            }
        }
        return out;
    }
    return std::string(raw);
}

int parseIntOrZero(std::string_view text)
{
    text = trim(text);
    int value = 0;
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc() || end != text.data() + text.size())
        return 0;
    return value;
}

bool flowMappingClosed(std::string_view text)
{
    bool inSingle = false;
    bool inDouble = false;
    int depth = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (inSingle) {
            if (c == '\'' && i + 1 < text.size() && text[i + 1] == '\'')
                ++i;
            else if (c == '\'')
                inSingle = false;
        } else if (inDouble) {
            if (c == '\\' && i + 1 < text.size())
                ++i;
            else if (c == '"')
                inDouble = false;
        } else {
            if (c == '\'')
                inSingle = true;
            else if (c == '"')
                inDouble = true;
            else if (c == '{')
                ++depth;
            else if (c == '}') {
                --depth;
                if (depth == 0)
                    return true;
            }
        }
    }
    return false;
}

void parseDebugLoc(std::string_view mapping, std::string& file, int& line, int& column)
{
    std::size_t open = mapping.find('{');
    std::size_t close = mapping.rfind('}');
    if (open == std::string_view::npos || close == std::string_view::npos || close <= open)
        return;
    std::string_view body = mapping.substr(open + 1, close - open - 1);

    // Split top-level comma-separated key: value pairs respecting quotes.
    std::vector<std::string_view> parts;
    bool inSingle = false;
    bool inDouble = false;
    std::size_t start = 0;
    for (std::size_t i = 0; i < body.size(); ++i) {
        char c = body[i];
        if (inSingle) {
            if (c == '\'' && i + 1 < body.size() && body[i + 1] == '\'')
                ++i;
            else if (c == '\'')
                inSingle = false;
        } else if (inDouble) {
            if (c == '\\' && i + 1 < body.size())
                ++i;
            else if (c == '"')
                inDouble = false;
        } else {
            if (c == '\'')
                inSingle = true;
            else if (c == '"')
                inDouble = true;
            else if (c == ',') {
                parts.push_back(body.substr(start, i - start));
                start = i + 1;
            }
        }
    }
    parts.push_back(body.substr(start));

    for (std::string_view part : parts) {
        std::size_t colon = part.find(':');
        if (colon == std::string_view::npos)
            continue;
        std::string_view k = trim(part.substr(0, colon));
        std::string_view v = trim(part.substr(colon + 1));
        if (k == "File")
            file = slashes(unquoteYamlScalar(v));
        else if (k == "Line")
            line = parseIntOrZero(v);
        else if (k == "Column")
            column = parseIntOrZero(v);
    }
}

std::string classifyRemarkHeader(std::string_view line)
{
    std::string_view t = trim(line);
    if (!t.starts_with("---"))
        return {};
    std::string_view rest = trim(t.substr(3));
    if (rest == "!Missed")
        return "missed";
    if (rest == "!Passed")
        return "passed";
    if (rest == "!Analysis" || rest == "!AnalysisFPCommute" || rest == "!AnalysisAliasing" ||
        rest == "!Failure")
        return "analysis";
    return {};
}

std::vector<OptRemark> parseOptYaml(std::string_view yaml)
{
    std::vector<OptRemark> remarks;
    std::vector<std::string_view> lines = splitLines(yaml);

    bool inDoc = false;
    bool inArgs = false;
    OptRemark current;

    auto flushDoc = [&]() {
        if (inDoc && !current.kind.empty())
            remarks.push_back(std::move(current));
        inDoc = false;
        inArgs = false;
        current = OptRemark{};
    };

    for (std::size_t i = 0; i < lines.size(); ++i) {
        std::string_view line = lines[i];
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);

        if (line.starts_with("---")) {
            flushDoc();
            std::string kind = classifyRemarkHeader(line);
            if (!kind.empty()) {
                inDoc = true;
                current.kind = std::move(kind);
            }
            continue;
        }
        if (trim(line) == "...") {
            flushDoc();
            continue;
        }
        if (!inDoc)
            continue;

        if (inArgs) {
            if (!line.empty() && line[0] == ' ') {
                std::string_view trimmed = trim(line);
                if (trimmed.starts_with("- ")) {
                    std::string_view item = trim(trimmed.substr(2));
                    std::size_t colon = item.find(':');
                    if (colon != std::string_view::npos) {
                        std::string value = unquoteYamlScalar(item.substr(colon + 1));
                        current.reason += value;
                        current.args.emplace_back(trim(item.substr(0, colon)), std::move(value));
                    }
                }
                // Nested keys like DebugLoc: { ... } under an Arg item are ignored.
                continue;
            }
            inArgs = false;
        }

        // Top-level key in document
        std::size_t colon = line.find(':');
        if (colon == std::string_view::npos)
            continue;
        std::string_view key = trim(line.substr(0, colon));
        std::string_view val = line.substr(colon + 1);

        if (key == "Pass") {
            current.pass = unquoteYamlScalar(val);
        } else if (key == "Name") {
            current.name = unquoteYamlScalar(val);
        } else if (key == "Function") {
            current.function = unquoteYamlScalar(val);
        } else if (key == "DebugLoc") {
            std::string combined = std::string(val);
            while (!flowMappingClosed(combined) && i + 1 < lines.size() && lines[i + 1].starts_with(' ')) {
                ++i;
                std::string_view cont = lines[i];
                if (!cont.empty() && cont.back() == '\r')
                    cont.remove_suffix(1);
                combined.push_back(' ');
                combined.append(cont);
            }
            parseDebugLoc(combined, current.file, current.line, current.column);
        } else if (key == "Args") {
            inArgs = true;
        }
    }
    flushDoc();
    return remarks;
}

// file as a report names it: resolved against directory when relative, then relative to root when
// under it.
std::string reportPath(std::string_view file, std::string_view directory, std::string_view root)
{
    auto path = pathFromUtf8(isAbsolutePath(file) ? file : joinPath(directory, file)).lexically_normal();
    std::string full = pathToUtf8(path);
    return compilePathUnderRoot(full, root).value_or(std::move(full));
}

// Names each remark's file as reportPath does, against directory and root, resolving each distinct
// file once: reportPath asks the file system, and calling it for each remark took 90% of forge
// opt's own time on `toolkit/similar.cpp` and `toolkit/forge.cpp`.
void locateRemarks(std::span<OptRemark> remarks, std::string_view directory, std::string_view root)
{
    std::unordered_map<std::string, std::string> located;
    for (OptRemark& remark : remarks)
        if (!remark.file.empty()) {
            auto [found, added] = located.try_emplace(remark.file);
            if (added)
                found->second = reportPath(remark.file, directory, root);
            remark.file = found->second;
        }
}

// Adds remarks to report's summary and, those passFilter and missedOnly keep, to its list. sampled:
// with --profile, the linkage names of the functions the profile sampled; a remark of any other
// function is counted in report.leftOut instead of listed.
void appendOptRemarks(OptReport& report, std::vector<OptRemark> remarks,
                      const std::optional<std::string>& passFilter, bool missedOnly,
                      const std::set<std::string, std::less<>>* sampled = nullptr)
{
    std::string passLower = passFilter ? lowered(*passFilter) : std::string{};

    for (OptRemark& r : remarks) {
        if (passFilter && lowered(r.pass) != passLower)
            continue;
        if (r.kind == "missed")
            ++report.summary.missed;
        else if (r.kind == "passed")
            ++report.summary.passed;
        else if (r.kind == "analysis")
            ++report.summary.analysis;

        if (missedOnly && r.kind != "missed")
            continue;
        if (sampled != nullptr && !sampled->contains(r.function)) {
            report.leftOut = report.leftOut.value_or(0) + 1;
            continue;
        }
        report.remarks.push_back(std::move(r));
    }
}

struct LoopReport;
void writeLoopReports(JsonWriter& w, const std::vector<LoopReport>& loops);
std::string formatLoopText(const std::vector<LoopReport>& loops);

// The report as one JSON object; loops: the loop report, written as `loops` when given.
std::string formatOptJson(const OptReport& report, const std::vector<LoopReport>* loops)
{
    JsonWriter w;
    w.beginObject()
        .key("units")
        .integer(report.units)
        .key("remarks")
        .beginArray();
    for (const OptRemark& r : report.remarks) {
        w.beginObject()
            .key("kind")
            .string(r.kind)
            .key("pass")
            .string(r.pass)
            .key("name")
            .string(r.name)
            .key("function")
            .string(r.function);
        if (!r.qualifiedName.empty())
            w.key("qualifiedName").string(r.qualifiedName);
        w.key("file")
            .string(r.file)
            .key("line")
            .integer(r.line)
            .key("column")
            .integer(r.column)
            .key("reason")
            .string(r.reason)
            .endObject();
    }
    w.endArray()
        .key("summary")
        .beginObject()
        .key("missed")
        .integer(report.summary.missed)
        .key("passed")
        .integer(report.summary.passed)
        .key("analysis")
        .integer(report.summary.analysis);
    if (report.leftOut)
        w.key("leftOut").integer(*report.leftOut);
    w.endObject();
    if (loops != nullptr)
        writeLoopReports(w, *loops);
    w.endObject();
    return w.text();
}

std::string formatOptText(const OptReport& report, const std::vector<LoopReport>* loops)
{
    std::string out = loops != nullptr ? formatLoopText(*loops) : std::string();
    for (const OptRemark& r : report.remarks) {
        if (!r.file.empty()) {
            out += r.file;
            out += ':';
            out += std::to_string(r.line);
            out += ':';
            out += std::to_string(r.column);
            out += ": ";
        }
        out += r.kind;
        out += " [";
        out += r.pass;
        if (!r.name.empty()) {
            out += '/';
            out += r.name;
        }
        out += "]";
        if (!r.function.empty()) {
            out += " in ";
            out += r.qualifiedName.empty() ? r.function : r.qualifiedName;
        }
        out += ": ";
        out += r.reason;
        out += '\n';
    }
    out += "Summary: ";
    out += std::to_string(report.units);
    out += " units, ";
    out += std::to_string(report.summary.missed);
    out += " missed, ";
    out += std::to_string(report.summary.passed);
    out += " passed, ";
    out += std::to_string(report.summary.analysis);
    out += " analysis";
    if (report.leftOut)
        out += "; " + std::to_string(*report.leftOut) + " remarks not listed: their functions have no samples in the profile";
    out += "\n";
    return out;
}

// The clang flags that write a run's optimization records to yaml.
std::array<std::string, 2> remarkFlags(std::string_view yaml)
{
    return { "-fsave-optimization-record=yaml", "-foptimization-record-file=" + std::string(yaml) };
}

std::expected<std::vector<std::string>, std::string> optCompileArguments(
    const CompileCommand& command, std::string_view objPath, std::string_view yamlPath)
{
    return unitCompileArguments(command, UnitOutput::object, UnitFlags::analysis, remarkFlags(yamlPath), objPath);
}

std::string firstErrorLine(std::string_view text)
{
    std::string_view first;
    for (std::string_view line : splitLines(text)) {
        line = trim(line);
        if (line.find("error: ") != line.npos)
            return std::string(line);
        if (first.empty() && !line.empty())
            first = line;
    }
    return first.empty() ? "compilation failed" : std::string(first);
}

// --- Loops (natural loops, their dependence cycles and trip counts) ---

// A natural loop: a header and the blocks that reach the source of a back edge to it without
// passing through it. A back edge u->h is one whose head h dominates u. blocks: ascending, the
// header included. latches: the back edges' sources. parent: the innermost enclosing loop's index
// in the function's list, -1 when outermost. depth: 1 when outermost.
struct NaturalLoop {
    std::size_t header = 0;
    std::vector<std::size_t> blocks;
    std::vector<std::size_t> latches;
    int parent = -1;
    int depth = 1;
};

// The natural loops of function, those with one header merged, or a named error for a branch to a
// block the function does not have. An irreducible cycle (no header dominating its blocks) has no
// back edge and is not a loop here, as for LLVM's LoopInfo.
std::expected<std::vector<NaturalLoop>, std::string> naturalLoops(const IrDefinition& function)
{
    const std::size_t n = function.blocks.size();
    std::unordered_map<std::string_view, std::size_t> index;
    for (std::size_t i = 0; i < n; ++i)
        index.emplace(function.blocks[i].label, i);
    std::vector<std::vector<std::size_t>> successors(n), predecessors(n);
    for (std::size_t i = 0; i < n; ++i) {
        if (function.blocks[i].instructions.empty())
            return std::unexpected("@" + function.name + ": block %" + function.blocks[i].label + " has no instructions");
        for (const std::string& target : function.blocks[i].instructions.back().blocks) {
            auto found = index.find(target);
            if (found == index.end())
                return std::unexpected("@" + function.name + ": a branch to unknown block %" + target);
            successors[i].push_back(found->second);
            predecessors[found->second].push_back(i);
        }
    }
    std::vector<NaturalLoop> loops;
    if (n == 0)
        return loops;
    const std::vector<std::size_t> idom = immediateDominators(successors, 0);
    auto dominates = [&](std::size_t a, std::size_t b) {
        if (idom[b] == dominatorUnreachable)
            return false;
        for (std::size_t v = b;; v = idom[v]) {
            if (v == a)
                return true;
            if (v == idom[v])
                return false;
        }
    };
    std::map<std::size_t, NaturalLoop> byHeader;
    for (std::size_t u = 0; u < n; ++u)
        for (std::size_t s : successors[u])
            if (dominates(s, u)) {
                NaturalLoop& loop = byHeader[s];
                loop.header = s;
                if (std::ranges::find(loop.latches, u) == loop.latches.end())
                    loop.latches.push_back(u);
            }
    for (auto& [header, loop] : byHeader) {
        std::vector<char> inside(n, 0);
        inside[header] = 1;
        std::vector<std::size_t> stack;
        for (std::size_t latch : loop.latches)
            if (!inside[latch]) {
                inside[latch] = 1;
                stack.push_back(latch);
            }
        while (!stack.empty()) {
            std::size_t v = stack.back();
            stack.pop_back();
            for (std::size_t p : predecessors[v])
                if (!inside[p] && idom[p] != dominatorUnreachable) {
                    inside[p] = 1;
                    stack.push_back(p);
                }
        }
        for (std::size_t i = 0; i < n; ++i)
            if (inside[i])
                loop.blocks.push_back(i);
        loops.push_back(std::move(loop));
    }
    for (std::size_t k = 0; k < loops.size(); ++k) {
        int best = -1;
        for (std::size_t m = 0; m < loops.size(); ++m)
            if (m != k && loops[m].blocks.size() > loops[k].blocks.size() && std::ranges::binary_search(loops[m].blocks, loops[k].header) &&
                (best < 0 || loops[m].blocks.size() < loops[static_cast<std::size_t>(best)].blocks.size()))
                best = static_cast<int>(m);
        loops[k].parent = best;
    }
    for (NaturalLoop& loop : loops)
        for (int p = loop.parent; p >= 0; p = loops[static_cast<std::size_t>(p)].parent)
            ++loop.depth;
    return loops;
}

// The lanes of a vector type `<N x T>` or `<vscale x N x T>` (N), 1 for any other type.
int vectorLanes(std::string_view type)
{
    if (!type.starts_with('<') || type.starts_with("<{"))
        return 1;
    std::string_view rest = trim(type.substr(1));
    if (rest.starts_with("vscale x "))
        rest.remove_prefix(9);
    int lanes = 0;
    std::from_chars(rest.data(), rest.data() + rest.size(), lanes);
    return lanes > 0 ? lanes : 1;
}

// An integer literal as written, or nothing for any other text.
std::optional<long long> integerLiteral(std::string_view text)
{
    long long value = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc() || end != text.data() + text.size())
        return std::nullopt;
    return value;
}

// The name an operation goes by in a cycle's or a loop's counts: the opcode, an intrinsic's base
// name (`@llvm.fmuladd.f32` -> `fmuladd`), or `call` for a call of anything else.
std::string operationName(const IrInstruction& instruction)
{
    if (instruction.opcode != "call" && instruction.opcode != "invoke")
        return instruction.opcode;
    std::string_view callee = instruction.callee;
    if (!callee.starts_with("@llvm."))
        return instruction.opcode;
    callee.remove_prefix(6);
    return std::string(callee.substr(0, callee.find('.')));
}

// One loop-carried dependence cycle: a strongly connected component of the def-use graph of the
// loop's instructions that passes through a phi of its header. kind: `memory` when a member loads
// (a pointer chase); `induction` for one header phi and adds (add, sub, disjoint or, getelementptr)
// of loop-invariant amounts; `reduction` for one header phi and a chain of one associative
// operation family (fadd fsub fmuladd fma; fmul; add sub; mul; and; or; xor; the minimum and
// maximum intrinsics) in which each member takes one cycle value, as the addend of fmuladd and fma
// and the left operand of a subtraction, and adds a value that varies; otherwise `recurrence`.
// members: (block, instruction) indexes in the function, sorted. operations: count per
// operationName, the phis included. line: the first non-phi member's source line. step: an
// induction's step, when every added amount is a literal.
struct LoopCycle {
    std::string kind;
    std::vector<std::pair<std::size_t, std::size_t>> members;
    std::map<std::string, int> operations;
    std::size_t headerPhis = 0;
    bool throughInnerLoop = false;
    int line = 0;
    std::optional<long long> step;
};

// How many times a loop runs, when its exit test compares an induction with a literal or a
// loop-invariant value. constant: the count when start, step and bound are literals. bound: the
// invariant value compared. parameter: the function parameter bound is computed from through casts
// and literal arithmetic, empty when it is not.
struct TripCount {
    std::optional<long long> constant;
    std::string bound;
    std::string parameter;
};

// The operation of model named name (`<class>.<width>`: class one of fadd fmul fma fdiv iadd imul,
// width one of scalar v128 v256), or nullptr when the machine file has no measurement of it.
const MachineOp* machineOp(const MachineModel& model, std::string_view name)
{
    auto found = std::ranges::find(model.ops, name, &MachineOp::name);
    return found == model.ops.end() ? nullptr : &*found;
}

// The level 1 data cache of model, whose latency a load takes and whose read bandwidth loads share,
// or nullptr when the machine file lists none.
const MachineCache* firstDataCache(const MachineModel& model)
{
    auto found = std::ranges::find_if(model.caches, [](const MachineCache& cache) { return cache.level == 1 && cache.kind == "data"; });
    return found == model.caches.end() ? nullptr : &*found;
}

// A cycle's latency per iteration (cycleLatency). unmeasured: operations on it the machine file has
// no latency for; latency leaves them out, so it is then a lower bound.
struct CycleLatency {
    double latency = 0;
    std::set<std::string> unmeasured;
};

// A loop version's bounds on a machine (--machine), in cycles per iteration. cycles: the latency of
// each of the version's cycles, in order; nothing for one whose period is not one path.
// recurrence: the largest; cycle: its index, -1 without one. uses: what one iteration takes of each
// resource by class: operations (`fadd.v128`), bytes (`load`, `store`), and issue slots (`issue`,
// iterationSlots of the back end's machine loop). resource: the largest of uses over its rate
// (resourceRate); resourceClass: that class. unmeasured: classes without a rate or a count, left out
// of both bounds (an exit compare); slotsUnknown: why `issue` has no count, empty when it has one.
// For a reduction cycle that binds: accumulatorClass, the class of its chain; accumulatorsNeeded,
// ceil(latency x perCycle) of that class, the independent chains that keep it busy (Little's law);
// accumulators, the reduction cycles of that class the compiler made (parallel phis).
struct VersionBounds {
    std::vector<std::optional<CycleLatency>> cycles;
    double recurrence = 0;
    int cycle = -1;
    std::map<std::string, double> uses;
    double resource = 0;
    std::string resourceClass;
    std::set<std::string> unmeasured;
    std::string slotsUnknown;
    std::string accumulatorClass;
    int accumulatorsNeeded = 0;
    int accumulators = 0;

    // Whether the recurrence binds: a cycle at least as long as the busiest resource.
    bool recurrenceBinds() const { return cycle >= 0 && recurrence >= resource; }
    // The bound: the larger of the recurrence and the busiest resource.
    double predicted() const { return std::max(recurrence, resource); }
    // The bound per element for a version of step elements per iteration; none without a step.
    std::optional<double> perElement(std::optional<long long> step) const
    {
        return step && *step > 0 ? std::optional(predicted() / static_cast<double>(*step)) : std::nullopt;
    }
};

// A pattern the optimizer leaves in a loop, with the source change that removes it. pattern:
// invariantDivision, errnoCall, indirectCall, invoke or spills. line: where. detail: what was
// found. fix: the change, and what it costs.
struct LoopFinding {
    std::string pattern;
    int line = 0;
    std::string detail;
    std::string fix;
    bool operator==(const LoopFinding&) const = default;
};

// Whether attributes let a function write errno (`memory(..., errnomem: write)`), as the optimizer
// marks the math library functions that may set it under -fmath-errno (the front end's declaration
// of `sqrt` has no `memory`; the optimized one has `memory(errnomem: write)`).
bool writesErrno(std::string_view attributes)
{
    return attributes.find("errnomem: write") != std::string_view::npos || attributes.find("errnomem: readwrite") != std::string_view::npos;
}

// name without its sigil and quotes, as the source spells it (`%x` -> `x`, `@"f"` -> `f`).
std::string sourceName(std::string_view name)
{
    if (name.starts_with('%') || name.starts_with('@'))
        name.remove_prefix(1);
    if (name.size() >= 2 && name.starts_with('"') && name.ends_with('"'))
        name = name.substr(1, name.size() - 2);
    return std::string(name);
}

// The source change that lets math functions leave errno alone: errnoCall's fix and the noMathErrno
// counterfactual's spelling, one text so that --loops and --what-if give one fix.
constexpr std::string_view noMathErrnoSpelling = "compile with -fno-math-errno";

// The name of the function instruction calls when that function may set errno: module's declaration
// of it, or the call itself, lets it write errno (writesErrno). Empty otherwise.
std::string errnoCallee(const IrModule& module, const IrInstruction& instruction)
{
    if ((instruction.opcode != "call" && instruction.opcode != "invoke") || !instruction.callee.starts_with('@'))
        return {};
    std::string name = sourceName(instruction.callee);
    auto declared = module.declarations.find(name);
    return (declared != module.declarations.end() && writesErrno(declared->second)) || writesErrno(instruction.attributes) ? name : std::string();
}

// One IR loop: a version of a source loop (a vector body, a scalar remainder, an unrolled copy).
// location: the first DILocation of its `!llvm.loop` node, else its latch's branch (the loop's
// test), else the terminator of the preheader (the only predecessor outside the loop, when it
// branches to nothing else), else the header's terminator: LLVM's Loop::getStartLoc, but for the
// latch, which keeps the optimizer's loops at their `for`. own: the blocks of no inner loop.
// instructions: own instructions. vectorWidth: the most lanes of any own instruction's type. step:
// elements per iteration, the literal step of the induction the exit test compares. functionName:
// the function's linkage name; qualifiedName: its name from debug information (definedNames), empty
// without it.
struct LoopVersion {
    std::size_t function = 0;
    std::string functionName;
    std::string qualifiedName;
    NaturalLoop loop;
    IrLocation location;
    std::vector<std::string> properties;
    std::vector<std::size_t> own;
    std::size_t instructions = 0;
    int vectorWidth = 1;
    std::optional<long long> step;
    std::optional<TripCount> tripCount;
    std::vector<LoopCycle> cycles;
    std::map<std::string, int> operations;
    std::vector<LoopFinding> findings;
    std::optional<VersionBounds> bounds;
};

// The reduction family of an operation (LoopCycle), empty for one that cannot accumulate.
std::string reductionFamily(std::string_view name)
{
    if (name == "fadd" || name == "fsub" || name == "fmuladd" || name == "fma")
        return "fadd";
    if (name == "add" || name == "sub")
        return "add";
    for (std::string_view op : { "fmul", "mul", "and", "or", "xor", "smin", "smax", "umin", "umax", "minnum", "maxnum", "minimum", "maximum" })
        if (name == op)
            return std::string(op);
    return "";
}

// The loops of every function of module with their cycles, trip counts and operation counts, in
// function order, then header order. A function the loop finder rejects is a named error.
std::expected<std::vector<LoopVersion>, std::string> loopVersions(const IrModule& module)
{
    std::vector<LoopVersion> versions;
    for (std::size_t f = 0; f < module.functions.size(); ++f) {
        const IrDefinition& function = module.functions[f];
        auto loops = naturalLoops(function);
        if (!loops)
            return std::unexpected(loops.error());
        if (loops->empty())
            continue;
        // Where each SSA value is defined, and the innermost loop of each block.
        std::unordered_map<std::string_view, std::pair<std::size_t, std::size_t>> definition;
        for (std::size_t b = 0; b < function.blocks.size(); ++b)
            for (std::size_t i = 0; i < function.blocks[b].instructions.size(); ++i)
                if (const std::string& result = function.blocks[b].instructions[i].result; !result.empty())
                    definition.emplace(result, std::pair{ b, i });
        std::vector<int> innermost(function.blocks.size(), -1);
        for (std::size_t k = 0; k < loops->size(); ++k)
            for (std::size_t b : (*loops)[k].blocks)
                if (innermost[b] < 0 || (*loops)[static_cast<std::size_t>(innermost[b])].blocks.size() > (*loops)[k].blocks.size())
                    innermost[b] = static_cast<int>(k);
        std::unordered_map<std::string_view, std::size_t> blockIndex;
        for (std::size_t b = 0; b < function.blocks.size(); ++b)
            blockIndex.emplace(function.blocks[b].label, b);
        auto at = [&](std::pair<std::size_t, std::size_t> where) -> const IrInstruction& { return function.blocks[where.first].instructions[where.second]; };
        // The scalar a broadcast repeats in every lane, so that a vector body and its scalar
        // remainder name one value: a shufflevector with an all-zero mask of an insertelement into
        // lane 0 (the vectorizer's `%broadcast.splat`), or a constant `splat (double 3.0)`; any
        // other value as it is.
        auto broadcastOf = [&](const std::string& value) -> std::string {
            if (value.starts_with("splat (") && value.ends_with(')')) {
                const std::string_view typed = std::string_view(value).substr(7, value.size() - 8);
                return std::string(trim(typed.substr(typed.find(' ') + 1)));
            }
            auto shuffle = definition.find(value);
            if (shuffle == definition.end() || at(shuffle->second).opcode != "shufflevector" || at(shuffle->second).operands.size() != 3 ||
                at(shuffle->second).operands[2].value != "zeroinitializer")
                return value;
            auto insert = definition.find(at(shuffle->second).operands[0].value);
            if (insert == definition.end() || at(insert->second).opcode != "insertelement" || at(insert->second).operands.size() != 3 ||
                integerLiteral(at(insert->second).operands[2].value) != 0)
                return value;
            return at(insert->second).operands[1].value;
        };

        for (std::size_t k = 0; k < loops->size(); ++k) {
            const NaturalLoop& loop = (*loops)[k];
            LoopVersion version{ f, function.name, {}, loop, {}, {}, {}, 0, 1, {}, {}, {}, {}, {}, {} };
            auto inLoop = [&](std::size_t block) { return std::ranges::binary_search(loop.blocks, block); };
            auto invariant = [&](const std::string& value) {
                auto found = value.starts_with('%') ? definition.find(value) : definition.end();
                return found == definition.end() || !inLoop(found->second.first);
            };
            for (std::size_t b : loop.blocks)
                if (innermost[b] == static_cast<int>(k))
                    version.own.push_back(b);
            for (std::size_t b : version.own)
                for (const IrInstruction& instruction : function.blocks[b].instructions) {
                    ++version.instructions;
                    ++version.operations[operationName(instruction)];
                    version.vectorWidth = std::max(version.vectorWidth, vectorLanes(instruction.type));
                }

            // Patterns in the loop's own blocks that keep the optimizer from widening or
            // simplifying it.
            for (std::size_t b : version.own)
                for (const IrInstruction& instruction : function.blocks[b].instructions) {
                    const int line = instruction.location.line;
                    const bool call = instruction.opcode == "call" || instruction.opcode == "invoke";
                    if (instruction.opcode == "fdiv" && instruction.operands.size() == 2 && invariant(instruction.operands[1].value) &&
                        std::ranges::count(instruction.flags, "arcp") + std::ranges::count(instruction.flags, "fast") == 0)
                        version.findings.push_back({ "invariantDivision", line, "divides by `" + sourceName(broadcastOf(instruction.operands[1].value)) + "`, which the loop does not change",
                                                     "multiply by its reciprocal, computed once before the loop, or allow that with -freciprocal-math "
                                                     "(`arcp`); x/d and x*(1/d) can differ in the last bit" });
                    if (std::string callee = errnoCallee(module, instruction); !callee.empty())
                        version.findings.push_back({ "errnoCall", line, "`" + callee + "` may set errno, so it stays a scalar call",
                                                     std::string(noMathErrnoSpelling) + ": math functions then leave errno alone and become intrinsics the "
                                                                                        "vectorizer can widen" });
                    if (call && instruction.callee.starts_with('%'))
                        version.findings.push_back({ "indirectCall", line, "calls through " + instruction.callee + ", a target the compiler does not know",
                                                     "make the target known (a direct call, a final class, a template parameter) so the call can be "
                                                     "inlined" });
                    if (instruction.opcode == "invoke")
                        version.findings.push_back({ "invoke", line, "`" + sourceName(instruction.callee) + "` may throw, so the call keeps a landing pad",
                                                     "declare it noexcept, or compile without exceptions" });
                }

            // Location (LLVM's Loop::getStartLoc, but for the latch).
            const IrInstruction& headerExit = function.blocks[loop.header].instructions.back();
            for (std::size_t latch : loop.latches) {
                const IrInstruction& back = function.blocks[latch].instructions.back();
                if (auto metadata = back.loop >= 0 ? module.loops.find(back.loop) : module.loops.end(); metadata != module.loops.end()) {
                    version.properties = metadata->second.properties;
                    if (metadata->second.start.line > 0)
                        version.location = metadata->second.start;
                }
            }
            // The loops the optimizer makes (vector bodies, unrolled remainders) keep no location
            // in their `!llvm.loop` (the pinned clang 23.1.1), and Loop::getStartLoc's next choice,
            // the preheader's branch, can hold a line of the body: a sum `*s += x[i]` vectorized
            // behind a runtime alias check had it at the `x[i]`, a loop of its own on the line
            // after its `for`. The latch's branch is the loop's test: on the `for` in each of 18
            // such loops in C kernels, and on the line of the `!llvm.loop` location for 64 of the
            // 73 loops of toolkit/sort.cpp that keep one, where the preheader's branch is for 21 of
            // the 30 with a preheader and the header's for 14 of the other 43.
            for (std::size_t latch : loop.latches)
                if (const IrLocation& test = function.blocks[latch].instructions.back().location; version.location.line == 0 && test.line > 0)
                    version.location = test;
            if (version.location.line == 0) {
                std::vector<std::size_t> outside;
                for (std::size_t b = 0; b < function.blocks.size(); ++b)
                    if (!inLoop(b) && std::ranges::count(function.blocks[b].instructions.back().blocks, function.blocks[loop.header].label) > 0)
                        outside.push_back(b);
                const IrInstruction* preheader = outside.size() == 1 && function.blocks[outside[0]].instructions.back().blocks.size() == 1
                                                     ? &function.blocks[outside[0]].instructions.back()
                                                     : nullptr;
                version.location = preheader != nullptr && preheader->location.line > 0 ? preheader->location : headerExit.location;
            }

            // The def-use graph of the loop's instructions with results, and its cycles.
            std::vector<std::pair<std::size_t, std::size_t>> nodes;
            std::unordered_map<std::string_view, std::size_t> node;
            for (std::size_t b : loop.blocks)
                for (std::size_t i = 0; i < function.blocks[b].instructions.size(); ++i)
                    if (const std::string& result = function.blocks[b].instructions[i].result; !result.empty()) {
                        node.emplace(result, nodes.size());
                        nodes.emplace_back(b, i);
                    }
            std::vector<std::vector<std::size_t>> uses(nodes.size());
            for (std::size_t v = 0; v < nodes.size(); ++v)
                for (const IrOperand& operand : at(nodes[v]).operands)
                    if (auto found = node.find(operand.value); found != node.end())
                        uses[found->second].push_back(v);
            for (const std::vector<std::size_t>& component : stronglyConnectedComponents(uses)) {
                LoopCycle cycle;
                for (std::size_t v : component) {
                    cycle.members.push_back(nodes[v]);
                    const IrInstruction& instruction = at(nodes[v]);
                    cycle.headerPhis += instruction.opcode == "phi" && nodes[v].first == loop.header;
                    cycle.throughInnerLoop = cycle.throughInnerLoop || innermost[nodes[v].first] != static_cast<int>(k);
                    ++cycle.operations[operationName(instruction)];
                }
                if (cycle.headerPhis == 0 || component.size() < 2)
                    continue;
                std::ranges::sort(cycle.members);
                auto inCycle = [&](const std::string& value) {
                    auto found = node.find(value);
                    return found != node.end() && std::ranges::binary_search(cycle.members, nodes[found->second]);
                };
                bool loads = false, adds = true, invariantRest = true, chain = true;
                std::set<std::string> families;
                long long step = 0;
                bool literalStep = true;
                for (auto member : cycle.members) {
                    const IrInstruction& instruction = at(member);
                    if (instruction.opcode == "phi")
                        continue; // header and merge phis join values and compute nothing
                    if (cycle.line == 0)
                        cycle.line = instruction.location.line;
                    const std::string name = operationName(instruction);
                    loads = loads || instruction.opcode == "load";
                    adds = adds && (name == "add" || name == "sub" || name == "getelementptr" || (name == "or" && std::ranges::count(instruction.flags, "disjoint") > 0));
                    std::size_t carried = 0;
                    for (std::size_t o = 0; o < instruction.operands.size(); ++o) {
                        const IrOperand& operand = instruction.operands[o];
                        if (inCycle(operand.value)) {
                            ++carried;
                            // a*b + c accumulates through c alone; c - s negates the sum each time.
                            chain = chain && !((name == "fmuladd" || name == "fma") && o != 2) && !((name == "sub" || name == "fsub") && o != 0);
                            continue;
                        }
                        if (!invariant(operand.value))
                            invariantRest = false;
                        else if (auto literal = integerLiteral(operand.value); literal && name != "getelementptr")
                            step += name == "sub" ? -*literal : *literal;
                        else
                            literalStep = false;
                    }
                    chain = chain && carried == 1 && !reductionFamily(name).empty();
                    families.insert(reductionFamily(name));
                }
                const bool single = cycle.headerPhis == 1;
                cycle.kind = loads                                                       ? "memory"
                             : single && adds && invariantRest                           ? "induction"
                             : single && chain && !invariantRest && families.size() == 1 ? "reduction"
                                                                                         : "recurrence";
                if (cycle.kind == "induction" && literalStep)
                    cycle.step = step;
                version.cycles.push_back(std::move(cycle));
            }

            // The trip count: the exit test of the only exiting block.
            std::vector<std::size_t> exiting;
            for (std::size_t b : loop.blocks)
                for (const std::string& target : function.blocks[b].instructions.back().blocks)
                    if (auto found = blockIndex.find(target); found != blockIndex.end() && !inLoop(found->second)) {
                        exiting.push_back(b);
                        break;
                    }
            const IrInstruction* exitBranch = exiting.size() == 1 ? &function.blocks[exiting[0]].instructions.back() : nullptr;
            const IrInstruction* test = nullptr;
            if (exitBranch != nullptr && exitBranch->opcode == "br" && exitBranch->operands.size() == 1 && exitBranch->blocks.size() == 2)
                if (auto found = node.find(exitBranch->operands[0].value); found != node.end() && at(nodes[found->second]).opcode == "icmp")
                    test = &at(nodes[found->second]);
            for (const LoopCycle& cycle : version.cycles) {
                if (test == nullptr || test->operands.size() != 2 || cycle.kind != "induction" || !cycle.step || *cycle.step == 0)
                    continue;
                int side = -1;
                bool post = false;
                for (int s = 0; s < 2; ++s)
                    if (auto found = node.find(test->operands[static_cast<std::size_t>(s)].value); found != node.end() && std::ranges::count(cycle.members, nodes[found->second]) > 0) {
                        side = s;
                        post = at(nodes[found->second]).opcode != "phi";
                    }
                const std::string& bound = side < 0 ? std::string() : test->operands[static_cast<std::size_t>(1 - side)].value;
                if (side < 0 || !invariant(bound))
                    continue;
                version.step = cycle.step;
                TripCount trips;
                trips.bound = bound;
                // The induction's start: the header phi's value from outside the loop.
                const IrInstruction* phi = nullptr;
                for (auto member : cycle.members)
                    if (at(member).opcode == "phi" && member.first == loop.header)
                        phi = &at(member);
                std::optional<long long> start;
                for (std::size_t p = 0; phi != nullptr && p < phi->blocks.size(); ++p)
                    if (auto from = blockIndex.find(phi->blocks[p]); from != blockIndex.end() && !inLoop(from->second))
                        start = integerLiteral(phi->operands[p].value);
                const std::string& predicate = test->flags.empty() ? std::string() : test->flags.back();
                const bool exitOnTrue = blockIndex.contains(exitBranch->blocks[0]) && !inLoop(blockIndex.at(exitBranch->blocks[0]));
                auto limit = integerLiteral(bound);
                if (start && limit && post && side == 0) {
                    long long distance = *limit - *start;
                    if (((predicate == "eq" && exitOnTrue) || (predicate == "ne" && !exitOnTrue)) && distance % *cycle.step == 0 && distance / *cycle.step > 0)
                        trips.constant = distance / *cycle.step;
                    else if ((predicate == "ult" || predicate == "slt") && !exitOnTrue && distance > 0 && *cycle.step > 0)
                        trips.constant = (distance + *cycle.step - 1) / *cycle.step;
                }
                // The bound's parameter, through casts and integer arithmetic of one value with
                // literals. A phi ends the walk: in SSA every cycle of definitions passes through
                // one, so the walk cannot go around a cycle (an inner loop running to an outer
                // loop's induction would, through its phi and increment).
                for (std::string value = bound; !value.empty();) {
                    if (std::ranges::any_of(module.functions[f].parameters, [&](const IrOperand& parameter) { return parameter.value == value; })) {
                        trips.parameter = value;
                        break;
                    }
                    auto found = definition.find(value);
                    if (found == definition.end())
                        break;
                    const IrInstruction& producer = at(found->second);
                    const std::string name = operationName(producer);
                    const bool arithmetic = irCastOpcode(producer.opcode) ||
                                            std::ranges::count(std::array<std::string_view, 17>{ "add", "sub", "mul", "shl", "lshr", "ashr", "and", "or", "xor", "udiv", "sdiv",
                                                                                                 "urem", "srem", "umin", "umax", "smin", "smax" },
                                                               name) > 0;
                    auto named = std::ranges::find_if(producer.operands, [](const IrOperand& operand) { return operand.value.starts_with('%'); });
                    const bool oneNamed = named != producer.operands.end() &&
                                          std::ranges::all_of(producer.operands, [&](const IrOperand& operand) { return &operand == &*named || integerLiteral(operand.value).has_value(); });
                    value = arithmetic && oneNamed ? named->value : "";
                }
                version.tripCount = std::move(trips);
                break;
            }
            versions.push_back(std::move(version));
        }
    }
    return versions;
}

// --- The staged compile and the loop report ---

// The command's flags that steer the optimizer and back end: optimization levels, vectorizing and
// unrolling switches, floating-point and target options, -mllvm options; -O2 (/O2) when it names no
// level, as forge opt's remarks compile does. The target goes along because a compile of IR
// replaces the module's target triple with the driver's. A flag that adds passes the IR does not
// record (sanitizers, profile use, LTO) is a named error: the staged compile would leave them out.
// arguments: the command's flags, without the compiler, its input and its outputs. clStyle: they
// are clang-cl's. hasOptLevel: they name an optimization level.
std::expected<std::vector<std::string>, std::string> stagedFlags(const std::vector<std::string>& arguments, bool clStyle, bool hasOptLevel)
{
    std::vector<std::string> flags;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        std::string_view bare = arguments[i];
        if (clStyle && bare.starts_with("/clang:"))
            bare.remove_prefix(7);
        for (std::string_view unsupported : { "-fsanitize", "/fsanitize", "-fprofile-instr-use", "-fprofile-use", "-fprofile-sample-use", "-flto" })
            if (bare.starts_with(unsupported))
                return std::unexpected(arguments[i] + " adds passes the IR does not record, so the loop analysis cannot compile in stages");
        if ((bare == "-mllvm" || bare == "-target") && i + 1 < arguments.size()) {
            flags.push_back(arguments[i]);
            flags.push_back(arguments[++i]);
            continue;
        }
        bool steers = (bare.starts_with("-O") && !bare.starts_with("-ObjC")) || (clStyle && bare.starts_with("/O")) || bare == "-fvectorize" ||
                      bare == "-fno-vectorize" || bare == "-fslp-vectorize" || bare == "-fno-slp-vectorize" || bare == "-funroll-loops" ||
                      bare == "-fno-unroll-loops" || bare.starts_with("-ffp-contract=") || bare == "-ffast-math" || bare == "-fno-fast-math" ||
                      (clStyle && bare.starts_with("/fp:")) || bare.starts_with("-march=") || bare.starts_with("-mcpu=") || bare.starts_with("-mtune=") ||
                      (clStyle && bare.starts_with("/arch:")) || bare.starts_with("--target=") || bare == "-m32" || bare == "-m64" ||
                      bare.starts_with("-fveclib=");
        if (steers)
            flags.push_back(arguments[i]);
    }
    if (!hasOptLevel)
        flags.push_back(clStyle ? "/O2" : "-O2");
    return flags;
}

// The qualified name (subprogramName) of each function ir defines with debug information, by its
// linkage name. Read from the front end's IR, which still defines the functions that the optimizer
// drops once it has inlined them everywhere, and remarks name those too; forge opt's line tables
// give a DISubprogram no linkage name to find them by in the optimized IR. A `!dbg` that names no
// DISubprogram is a named error.
std::expected<std::unordered_map<std::string, std::string>, std::string> definedNames(std::string_view ir)
{
    auto records = readMetadataRecords(ir);
    if (!records)
        return std::unexpected(records.error());
    std::unordered_map<std::string, std::string> names;
    for (std::size_t start = 0; start < ir.size();) {
        const std::size_t end = std::min(ir.find('\n', start), ir.size());
        const std::string_view line = ir.substr(start, end - start);
        start = end + 1;
        const long id = line.starts_with("define ") ? definitionSubprogram(line) : -1;
        if (id < 0)
            continue;
        const std::string_view name = irGlobalName(line, line.find('@')).first;
        auto subprogram = metadataRecord(*records, id);
        if (!subprogram || !subprogram->starts_with("!DISubprogram("))
            return std::unexpected("@" + std::string(name) + ": !dbg !" + std::to_string(id) + " is not a DISubprogram");
        names.emplace(name, subprogramName(*subprogram, *records));
    }
    return names;
}

// One unit compiled in three runs of its driver, so that counterfactual compiles can share the
// first: the front end alone (`-Xclang -disable-llvm-passes`) writes frontEnd, the optimizer turns
// it into optimized, and the back end compiles that to assembly. On the kernels of the README the
// optimized IR equals a whole compile's but for value names, and the back end's machine code equals
// a whole compile's. remarks: the optimizer's and the back end's optimization records.
struct StagedCompile {
    std::string frontEnd;
    std::string optimized;
    std::string assembly;
    std::vector<OptRemark> remarks;
    std::vector<std::string> flags; // stagedFlags', for further optimizer and back-end runs
    bool clStyle = false;
};

// The optimizer stage's flags besides the unit's: its optimization record, written to yaml, and the
// order of each value's list of uses kept in the IR it writes. IR text keeps that order only when
// asked to, and the back end's choices depend on it: without it the back end gave other machine
// code than a whole compile for the README's two matrix products and stencil (303 lines of diff
// over 542 instructions); with it, for none of its kernels.
std::array<std::string, 4> optimizerFlags(std::string_view yaml)
{
    auto [recordFlag, recordFile] = remarkFlags(yaml);
    return { std::move(recordFlag), std::move(recordFile), "-Xclang", "-emit-llvm-uselists" };
}

std::expected<StagedCompile, std::string> compileStaged(const std::string& driver, const CompileCommand& command, const std::filesystem::path& directory)
{
    auto stripped = stripCompileOutputArgs(command, true);
    if (!stripped)
        return std::unexpected(stripped.error());
    const bool cl = stripped->clStyle;
    auto flags = stagedFlags(stripped->arguments, cl, stripped->hasOptLevel);
    if (!flags)
        return std::unexpected(flags.error());
    const std::string frontEnd = pathToUtf8(directory / "unit.fe.ll");
    const std::string optimized = pathToUtf8(directory / "unit.opt.ll");
    const std::string assembly = pathToUtf8(directory / "unit.s");
    const std::string optimizerYaml = pathToUtf8(directory / "optimizer.yaml");
    const std::string backEndYaml = pathToUtf8(directory / "backend.yaml");
    // The front end alone: IR before any LLVM pass. Value names keep the source's parameter names
    // for the counterfactuals' spelling; on the kernels of the README the optimized IR is the same
    // with and without them but for names.
    const std::array<std::string, 4> frontEndFlags{ "-gcolumn-info", "-fno-discard-value-names", "-Xclang", "-disable-llvm-passes" };
    auto arguments = unitCompileArguments(command, UnitOutput::textIr, UnitFlags::analysis, frontEndFlags, frontEnd);
    if (!arguments)
        return std::unexpected(arguments.error());
    if (auto jobs = checkClangJobs(driver, *arguments, command, UnitOutput::textIr, std::array<std::string_view, 1>{ frontEnd }); !jobs)
        return std::unexpected(command.file + ": " + jobs.error());
    if (auto ran = runClang(driver, *arguments, command); !ran)
        return std::unexpected(ran.error());
    if (auto ran = runClang(driver, irStageArguments(*flags, cl, false, optimizerFlags(optimizerYaml), frontEnd, optimized), command); !ran)
        return std::unexpected("optimizer: " + ran.error());
    if (auto ran = runClang(driver, irStageArguments(*flags, cl, true, remarkFlags(backEndYaml), optimized, assembly), command); !ran)
        return std::unexpected("back end: " + ran.error());
    StagedCompile staged;
    staged.flags = std::move(*flags);
    staged.clStyle = cl;
    for (auto [path, text] : { std::pair{ &frontEnd, &staged.frontEnd }, std::pair{ &optimized, &staged.optimized }, std::pair{ &assembly, &staged.assembly } }) {
        auto read = readFile(*path);
        if (!read)
            return std::unexpected(read.error());
        *text = std::move(*read);
    }
    for (const std::string* yaml : { &optimizerYaml, &backEndYaml }) {
        auto read = readFile(*yaml);
        if (!read)
            return std::unexpected(read.error());
        std::vector<OptRemark> parsed = parseOptYaml(*read);
        staged.remarks.insert(staged.remarks.end(), std::make_move_iterator(parsed.begin()), std::make_move_iterator(parsed.end()));
    }
    return staged;
}

// What the optimizer made of one source loop. versions: its IR loops. vectorWidth: the most lanes
// among them. For the version that covers the most elements per iteration (the main body):
// unrolled, its elements per iteration over its lanes, the copies of the body one iteration runs,
// whether the vectorizer interleaved them or `loop-unroll` made them (not its chains: unrolled
// copies extend a reduction's chains, which its bounds count as `accumulators`),
// instructionsPerElement, its instructions over its elements per iteration, and, with --machine,
// cyclesPerElement, its predicted cycles per iteration over its elements per iteration.
// machineInstructions: the instructions of the back end's code for the functions that hold the
// versions, the loops around and outside the loop included (a runtime alias check counts there).
struct LoopShape {
    std::size_t versions = 0;
    int vectorWidth = 1;
    long long unrolled = 1;
    double instructionsPerElement = 0;
    std::optional<double> cyclesPerElement;
    long long machineInstructions = 0;
};

// One counterfactual: a promise the source could make, added to the front end's IR. name: its key
// (noalias, reassociate, aligned, tripMultiple, noMathErrno, const). spelling: the source change.
// promise: what the change asserts, which the program must then keep. changesResults: whether the
// program may compute different values (reassociation changes rounding). shape: the loop's shape
// when the optimizer has the promise.
struct WhatIf {
    std::string name;
    std::string spelling;
    std::string promise;
    bool changesResults = false;
    LoopShape shape;
};

// The counterfactuals of one loop. base: its shape as compiled. changed: the variants whose machine
// code differs from the base's in a function that holds the loop. sameCode: the names of those
// whose machine code is the same. notTried: a variant's name and why it does not apply.
struct WhatIfReport {
    LoopShape base;
    std::vector<WhatIf> changed;
    std::vector<std::string> sameCode;
    std::vector<std::pair<std::string, std::string>> notTried;
};

// A source loop: the IR loops (versions) whose locations share one file and line, with the remarks
// of `loop-vectorize`, `loop-unroll` and `regalloc` about it. firstLine, lastLine: the span of its
// versions' own instructions in its file, which a remark's line must fall in. findings: its
// versions' patterns, and spills. whatIf: its counterfactuals (--what-if). samples: the profile's
// self samples in the functions its versions are in (--profile).
struct LoopReport {
    std::string file;
    int line = 0;
    int column = 0;
    int firstLine = 0;
    int lastLine = 0;
    std::vector<LoopVersion> versions;
    std::vector<OptRemark> remarks;
    std::vector<LoopFinding> findings;
    std::optional<WhatIfReport> whatIf;
    long long samples = 0;
};

// Groups versions into source loops, ordered by file and line, and attaches to each the remarks of
// the passes that report on loops (loop-vectorize, loop-unroll, and regalloc's
// LoopSpillReloadCopies) whose function is one of its versions' and whose line falls in its span.
// LLVM reports a remark about a whole loop at the loop's start (`Loop::getStartLoc`,
// `MachineLoop::getStartLoc`), which is where its versions are (all but a loop the optimizer made,
// which is at its test: LoopVersion), so a remark at a version's line and column goes to that
// loop; any other (at an instruction, or at a made loop's preheader) to the innermost loop, by
// nesting depth, whose span holds it, the shorter span on a tie. A shorter span is no sign of an
// inner loop: in the README's `ikj` matrix product the outer loop's own blocks hold only a value
// hoisted from the loop inside it, and that loop's hold the runtime checks of the innermost one, so
// the outer span is the shorter. A version without a location is a source loop of its own, at line
// 0. module: where versions were found. remarks: the unit's, with files as reportPath gives them.
// directory, root: for reportPath.
std::vector<LoopReport> sourceLoops(const IrModule& module, std::vector<LoopVersion> versions, std::span<const OptRemark> remarks,
                                    std::string_view directory, std::string_view root)
{
    std::map<std::tuple<std::string, int, std::size_t>, LoopReport> byLine;
    for (std::size_t v = 0; v < versions.size(); ++v) {
        LoopVersion& version = versions[v];
        LoopReport& report = byLine[{ version.location.file, version.location.line, version.location.line > 0 ? 0 : v }];
        if (report.versions.empty()) {
            report.file = version.location.file.empty() ? std::string() : reportPath(version.location.file, directory, root);
            report.line = version.location.line;
        }
        report.column = report.column == 0 ? version.location.column : std::min(report.column, std::max(version.location.column, 1));
        const IrDefinition& function = module.functions[version.function];
        for (std::size_t b : version.own)
            for (const IrInstruction& instruction : function.blocks[b].instructions)
                if (instruction.location.line > 0 && instruction.location.file == version.location.file) {
                    report.firstLine = report.firstLine == 0 ? instruction.location.line : std::min(report.firstLine, instruction.location.line);
                    report.lastLine = std::max(report.lastLine, instruction.location.line);
                }
        report.versions.push_back(std::move(version));
    }
    std::vector<LoopReport> loops;
    for (auto& [key, report] : byLine)
        loops.push_back(std::move(report));
    std::ranges::stable_sort(loops, [](const LoopReport& a, const LoopReport& b) { return std::tie(a.file, a.line) < std::tie(b.file, b.line); });
    auto span = [](const LoopReport& loop) {
        return std::pair{ loop.firstLine > 0 ? std::min(loop.line, loop.firstLine) : loop.line, std::max(loop.line, loop.lastLine) };
    };
    for (const OptRemark& remark : remarks) {
        if (remark.pass != "loop-vectorize" && remark.pass != "loop-unroll" && !(remark.pass == "regalloc" && remark.name == "LoopSpillReloadCopies"))
            continue;
        // The best loop holding the remark: at its start first, then the deepest, then the
        // shortest.
        LoopReport* best = nullptr;
        std::tuple<bool, int, int> bestRank;
        for (LoopReport& loop : loops) {
            bool ours = std::ranges::any_of(loop.versions, [&](const LoopVersion& version) { return version.functionName == remark.function; });
            auto [first, last] = span(loop);
            if (!ours || loop.line <= 0 || loop.file != remark.file || remark.line < first || remark.line > last)
                continue;
            const bool start = std::ranges::any_of(loop.versions, [&](const LoopVersion& version) {
                return version.location.line == remark.line && version.location.column == remark.column;
            });
            int depth = 0;
            for (const LoopVersion& version : loop.versions)
                depth = std::max(depth, version.loop.depth);
            const std::tuple rank{ start, depth, first - last };
            if (best == nullptr || rank > bestRank) {
                best = &loop;
                bestRank = rank;
            }
        }
        if (best != nullptr)
            best->remarks.push_back(remark);
    }
    for (LoopReport& loop : loops) {
        for (const LoopVersion& version : loop.versions)
            for (const LoopFinding& finding : version.findings)
                if (std::ranges::find(loop.findings, finding) == loop.findings.end())
                    loop.findings.push_back(finding);
        // The register allocator counts the spill code it put in each loop, inner loops included.
        long long spills = 0, reloads = 0;
        for (const OptRemark& remark : loop.remarks)
            if (remark.name == "LoopSpillReloadCopies")
                for (const auto& [key, value] : remark.args) {
                    const long long count = integerLiteral(value).value_or(0);
                    spills += key == "NumSpills" || key == "NumFoldedSpills" ? count : 0;
                    reloads += key == "NumReloads" || key == "NumFoldedReloads" ? count : 0;
                }
        if (spills + reloads > 0)
            loop.findings.push_back({ "spills", loop.line, std::format("{} spills and {} reloads in the loop and the loops inside it", spills, reloads),
                                      "keep fewer values live across the body: fewer accumulators, a smaller unroll, values recomputed rather "
                                      "than kept" });
    }
    return loops;
}

// --- Machine code (the back end's assembly) ---

// A machine basic block of the back end's assembly: from a `.LBB<f>_<n>:` label or a `# %bb.<n>:`
// line (a block nothing jumps to) to the next. irBlock: the IR block named by the comment on its
// label's line, `# %vector.body`; empty for a numbered IR block, a block the back end made itself
// (a split edge), and a block whose label's line says machine code takes its address (clang then
// names it on the next line). loop: the innermost machine loop holding it, an index into its
// function's loops, -1 for none. successors: the blocks its jumps name and, unless it ends in an
// unconditional jump, the next block in layout, each with the issue slots taken on the way: its
// instructions up to the jump that leaves for it, all of them for the next block. A compare, test,
// add, sub, and, inc or dec directly followed by a conditional jump takes one slot for the pair:
// the core decodes the two as one (macro-fusion; Intel 64 and IA-32 Architectures Optimization
// Reference Manual, "Macro-fusion": Intel cores since Sandy Bridge fuse all of these, AMD's fuse
// compare and test), so counting each pair once keeps the count a lower bound on both.
struct MachineBlock {
    std::string irBlock;
    int loop = -1;
    std::vector<std::pair<std::size_t, int>> successors;
};

// A machine loop: header, the index of its header block; parent, the index of the loop around it,
// -1 for an outermost one.
struct MachineLoop {
    std::size_t header = 0;
    int parent = -1;
};

// One function of the back end's assembly: its blocks in layout order, the entry first, and its
// machine loops as the back end's loop analysis found them and printed them in each block's
// comments: `# =>This Inner Loop Header: Depth=2` (or `This Loop Header`) on a header with
// `#   Parent Loop BB0_1 Depth=1` for each loop around it, `#   in Loop: Header=BB0_4 Depth=2` on
// any other block of a loop. code: its instructions as written, one a line, comments and
// directives left out and local labels without their numbers (withoutLabelNumbers): what two
// compiles of the function share when its machine code is the same.
struct MachineFunction {
    std::vector<MachineBlock> blocks;
    std::vector<MachineLoop> loops;
    std::string code;
};

// line with the number taken out of each local label that LLVM numbers by function or across the
// unit (`.LBB3_6` -> `.LBB_6`, `.LCPI3_0` -> `.LCPI_0`, `.LJTI3_0` -> `.LJTI_0`, `.Ltmp12` ->
// `.Ltmp`), so that a function reads the same whatever other functions its unit compiled before it.
std::string withoutLabelNumbers(std::string_view line)
{
    std::string out;
    for (std::size_t i = 0; i < line.size();) {
        if (line.substr(i, 2) != ".L") {
            out += line[i++];
            continue;
        }
        std::size_t letters = i + 2;
        while (letters < line.size() && std::isalpha(static_cast<unsigned char>(line[letters])) != 0)
            ++letters;
        std::size_t digits = letters;
        while (digits < line.size() && std::isdigit(static_cast<unsigned char>(line[digits])) != 0)
            ++digits;
        const std::string_view kind = line.substr(i + 2, letters - i - 2);
        const bool byFunction = (kind == "BB" || kind == "CPI" || kind == "JTI") && digits < line.size() && line[digits] == '_';
        out += line.substr(i, letters - i);
        i = digits > letters && (byFunction || kind == "tmp") ? digits : letters;
    }
    return out;
}

// The functions of a unit's assembly by linkage name (readAssembly).
using MachineCode = std::map<std::string, MachineFunction, std::less<>>;

// Whether mnemonic sets flags that a following conditional jump fuses with: cmp, test, add, sub,
// and, inc, dec, in Intel syntax or with an AT&T size suffix.
bool fusesWithJump(std::string_view mnemonic)
{
    for (std::string_view base : { "cmp", "test", "add", "sub", "and", "inc", "dec" })
        if (mnemonic == base || (mnemonic.size() == base.size() + 1 && mnemonic.starts_with(base) && std::string_view("bwlq").contains(mnemonic.back())))
            return true;
    return false;
}

// The number n of the machine block `BB<f>_<n>` that text starts with, or -1.
long machineBlockNumber(std::string_view text)
{
    const std::size_t underscore = text.find('_');
    long number = -1;
    if (text.starts_with("BB") && underscore != std::string_view::npos)
        std::from_chars(text.data() + underscore + 1, text.data() + text.size(), number);
    return number;
}

// The functions of the back end's assembly (`clang -S`, AT&T or Intel syntax) by linkage name, as
// the `# -- Begin function` comments name them. A jump to anything but a block (through a register
// or memory, or to a function: a tail call) may go to any block a jump table of the function lists
// (`.long .LBB0_6-.LJTI0_0`) or whose address it takes (`# Block address taken` on a label just
// before the block's own: the targets of a computed `goto`), the only blocks LLVM's indirect jumps
// reach. Listing them all for every such jump can only shorten the lightest iteration, and no loop
// holds a tail call's block.
MachineCode readAssembly(std::string_view text)
{
    MachineCode functions;
    // A block being read: its label and number, the jumps out of it with the slots taken up to
    // each, its slots so far, and the loop comments on it: whether it heads a loop, the header of
    // its innermost loop when it does not, and the header of the loop around it when it does.
    struct Pending {
        std::string label;
        long number = -1;
        std::vector<std::pair<std::string, int>> jumps;
        int slots = 0;
        int indirectSlots = -1; // slots taken at a jump to anything but a block, -1 without one
        bool fallsThrough = true;
        bool afterFusable = false;
        bool addressTaken = false;
        bool header = false;
        long inLoop = -1;
        long parent = -1;
        long parentDepth = 0;
    };
    std::string function;
    bool inFunction = false;
    bool takenNext = false; // a `.Ltmp` label before the next block said its address is taken
    MachineFunction machine;
    std::vector<Pending> pending;
    std::vector<std::string> tableTargets;
    auto finish = [&] {
        std::unordered_map<std::string_view, std::size_t> index;
        std::unordered_map<long, int> loopOf; // header block number -> loop
        for (std::size_t b = 0; b < pending.size(); ++b) {
            index.emplace(pending[b].label, b);
            if (pending[b].header) {
                loopOf.emplace(pending[b].number, static_cast<int>(machine.loops.size()));
                machine.loops.push_back({ b, -1 });
            }
        }
        for (MachineLoop& loop : machine.loops)
            if (auto parent = loopOf.find(pending[loop.header].parent); parent != loopOf.end())
                loop.parent = parent->second;
        std::vector<std::size_t> indirect; // where a jump to anything but a block may go
        for (const std::string& target : tableTargets)
            if (auto found = index.find(target); found != index.end())
                indirect.push_back(found->second);
        for (std::size_t b = 0; b < pending.size(); ++b)
            if (pending[b].addressTaken)
                indirect.push_back(b);
        for (std::size_t b = 0; b < pending.size(); ++b) {
            const long header = pending[b].header ? pending[b].number : pending[b].inLoop;
            if (auto loop = loopOf.find(header); loop != loopOf.end())
                machine.blocks[b].loop = loop->second;
            auto edge = [&](std::size_t to, int slots) {
                auto& successors = machine.blocks[b].successors;
                auto same = std::ranges::find(successors, to, &std::pair<std::size_t, int>::first);
                if (same == successors.end())
                    successors.emplace_back(to, slots);
                else
                    same->second = std::min(same->second, slots);
            };
            for (const auto& [target, slots] : pending[b].jumps)
                if (auto found = index.find(target); found != index.end())
                    edge(found->second, slots);
            if (pending[b].indirectSlots >= 0)
                for (std::size_t to : indirect)
                    edge(to, pending[b].indirectSlots);
            if (pending[b].fallsThrough && b + 1 < pending.size())
                edge(b + 1, pending[b].slots);
        }
        functions.insert_or_assign(std::move(function), std::move(machine));
        machine = {};
        pending.clear();
        tableTargets.clear();
        takenNext = false;
    };
    for (std::size_t start = 0; start < text.size();) {
        const std::size_t end = std::min(text.find('\n', start), text.size());
        std::string_view line = text.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (std::size_t at = line.find("# -- Begin function "); at != std::string_view::npos) {
            function = std::string(trim(line.substr(at + 20)));
            inFunction = true;
            continue;
        }
        if (line.find("# -- End function") != std::string_view::npos) {
            if (inFunction)
                finish();
            inFunction = false;
            continue;
        }
        if (!inFunction || line.empty())
            continue;
        const std::size_t hash = line.find('#');
        const std::string_view code = trim(line.substr(0, hash));
        std::string_view comment = hash == std::string_view::npos ? std::string_view() : trim(line.substr(hash + 1));
        std::string label;
        long number = -1;
        if (line.starts_with(".LBB") && code.ends_with(':')) {
            label = std::string(code.substr(0, code.size() - 1));
            number = machineBlockNumber(code.substr(2));
        } else if (line.starts_with("# %bb.") && line.find(':') != std::string_view::npos) {
            const std::size_t colon = line.find(':');
            label = std::string(line.substr(2, colon - 2));
            std::from_chars(line.data() + 6, line.data() + colon, number);
            const std::size_t next = line.find('#', colon);
            comment = next == std::string_view::npos ? std::string_view() : trim(line.substr(next + 1));
        }
        const bool labelLine = !label.empty();
        if (labelLine) {
            MachineBlock block;
            if (comment.starts_with('%')) {
                std::string_view name = comment.substr(1);
                const std::size_t close = name.starts_with('"') ? name.find('"', 1) : std::string_view::npos;
                block.irBlock = std::string(close != std::string_view::npos ? name.substr(1, close - 1) : name.substr(0, name.find_first_of(" \t")));
            }
            machine.blocks.push_back(std::move(block));
            Pending next;
            next.label = std::move(label);
            next.number = number;
            next.addressTaken = takenNext;
            pending.push_back(std::move(next));
            takenNext = false;
        } else if (comment.starts_with("Block address taken")) {
            takenNext = true;
        }
        if (pending.empty())
            continue;
        Pending& block = pending.back();
        // The loop analysis's comments, on the label's line or the comment lines after it.
        if (block.slots == 0 && (labelLine || code.empty())) {
            if (comment.find("Loop Header: Depth=") != std::string_view::npos)
                block.header = true;
            if (std::size_t at = comment.find("in Loop: Header="); at != std::string_view::npos)
                block.inLoop = machineBlockNumber(comment.substr(at + 16));
            if (std::size_t at = comment.find("Parent Loop "); at != std::string_view::npos) {
                const std::size_t depth = comment.find("Depth=", at);
                long levels = 0;
                if (depth != std::string_view::npos)
                    std::from_chars(comment.data() + depth + 6, comment.data() + comment.size(), levels);
                if (levels > block.parentDepth) {
                    block.parent = machineBlockNumber(comment.substr(at + 12));
                    block.parentDepth = levels;
                }
            }
        }
        if (code.empty() || (line[0] != '\t' && line[0] != ' '))
            continue;
        std::string_view mnemonic = code.substr(0, code.find_first_of(" \t"));
        std::string_view operand = trim(code.substr(mnemonic.size()));
        // `notrack` (no indirect branch tracking, -fcf-protection) prefixes a jump without changing
        // it.
        if (mnemonic == "notrack") {
            mnemonic = operand.substr(0, operand.find_first_of(" \t"));
            operand = trim(operand.substr(mnemonic.size()));
        }
        if (mnemonic.starts_with('.')) {
            // A jump table's entry: `.long .LBB0_6-.LJTI0_0` or `.quad .LBB0_6`.
            if ((mnemonic == ".long" || mnemonic == ".quad") && operand.starts_with(".LBB"))
                tableTargets.emplace_back(operand.substr(0, operand.find_first_of("-+@ \t")));
            continue;
        }
        machine.code += withoutLabelNumbers(code) + "\n";
        const bool unconditional = mnemonic == "jmp" || mnemonic == "jmpq";
        const bool conditional = mnemonic.starts_with('j') && !unconditional;
        if (!(conditional && block.afterFusable))
            ++block.slots;
        block.afterFusable = !conditional && fusesWithJump(mnemonic);
        if (unconditional) {
            block.fallsThrough = false;
            if (operand.starts_with(".LBB"))
                block.jumps.emplace_back(std::string(operand), block.slots);
            else
                block.indirectSlots = block.slots;
        } else if (conditional && operand.starts_with(".LBB")) {
            block.jumps.emplace_back(std::string(operand), block.slots);
        }
    }
    return functions;
}

// The fewest issue slots one iteration of an IR loop's machine loop can take: the lightest path
// from the machine loop's header back to it through its blocks, those of loops inside it included,
// a block without an IR name counted where the path takes it. Only the loop's blocks are followed,
// so a block that ends in a return or a tail call, which no loop holds, adds no way around it. The
// machine loop is the innermost one holding a block of IR block header; when no such block is in a
// loop, the innermost one holding blocks of own, the IR loop's own blocks: the back end copies a
// header that only compares and branches into its predecessors, and its name is then gone. A named
// error when no machine loop or more than one is found so, or when the jumps give no way around it.
std::expected<int, std::string> iterationSlots(const MachineFunction& machine, std::string_view header, std::span<const std::string> own)
{
    // The innermost machine loops of the blocks whose IR block's name satisfies named.
    auto loopsOf = [&](auto named) {
        std::set<int> found;
        for (const MachineBlock& block : machine.blocks)
            if (block.loop >= 0 && named(block.irBlock))
                found.insert(block.loop);
        return found;
    };
    std::set<int> found = loopsOf([&](std::string_view name) { return name == header; });
    if (found.empty())
        found = loopsOf([&](std::string_view name) { return !name.empty() && std::ranges::find(own, name) != own.end(); });
    if (found.size() != 1)
        return std::unexpected((found.empty() ? std::string("no machine loop holds") : std::to_string(found.size()) + " machine loops hold") +
                               " blocks of the IR loop with header %" + std::string(header));
    const int loop = *found.begin();
    auto inside = [&](std::size_t b) {
        for (int l = machine.blocks[b].loop; l >= 0; l = machine.loops[static_cast<std::size_t>(l)].parent)
            if (l == loop)
                return true;
        return false;
    };
    // Dijkstra from the header over the loop's blocks; slots are never negative.
    const std::size_t start = machine.loops[static_cast<std::size_t>(loop)].header;
    std::vector<long long> reach(machine.blocks.size(), -1);
    using Entry = std::pair<long long, std::size_t>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue;
    reach[start] = 0;
    queue.emplace(0, start);
    long long lightest = -1;
    while (!queue.empty()) {
        const auto [slots, u] = queue.top();
        queue.pop();
        if (slots != reach[u])
            continue;
        for (const auto& [v, taken] : machine.blocks[u].successors) {
            const long long through = slots + taken;
            if (v == start) {
                if (lightest < 0 || through < lightest)
                    lightest = through;
            } else if (inside(v) && (reach[v] < 0 || through < reach[v])) {
                reach[v] = through;
                queue.emplace(through, v);
            }
        }
    }
    if (lightest < 0)
        return std::unexpected("the jumps give no way around the machine loop of the IR loop with header %" + std::string(header));
    return static_cast<int>(lightest);
}

// --- Bounds from a machine file (--machine) ---

// What model gives a resource class per cycle: an operation's perCycle, the L1 data cache's read
// (`load`) or write (`store`) bytes per cycle, or the issue width (`issue`); 0 when it has no
// measurement.
double resourceRate(const MachineModel& model, std::string_view name)
{
    const MachineCache* l1 = firstDataCache(model);
    if (name == "load")
        return l1 != nullptr ? l1->readBytesPerCycle.value_or(0.0) : 0.0;
    if (name == "store")
        return l1 != nullptr ? l1->writeBytesPerCycle.value_or(0.0) : 0.0;
    if (name == "issue")
        return model.issuePerCycle.value_or(0.0);
    const MachineOp* op = machineOp(model, name);
    return op != nullptr ? op->perCycle : 0.0;
}

// Sets bounds.resource and resourceClass to the busiest of bounds.uses on model, each class's use
// over its rate; a class without a rate goes to bounds.unmeasured instead.
void resourceBound(VersionBounds& bounds, const MachineModel& model)
{
    for (const auto& [name, count] : bounds.uses) {
        const double rate = resourceRate(model, name);
        if (rate <= 0) {
            bounds.unmeasured.insert(name);
            continue;
        }
        if (count / rate > bounds.resource) {
            bounds.resource = count / rate;
            bounds.resourceClass = name;
        }
    }
}

// The features of a function's `"target-features"` attribute (`+avx`, `-sse4a`).
std::set<std::string, std::less<>> targetFeatures(std::string_view attributes)
{
    std::set<std::string, std::less<>> features;
    constexpr std::string_view key = "\"target-features\"=\"";
    std::size_t at = attributes.find(key);
    if (at == std::string_view::npos)
        return features;
    at += key.size();
    std::string_view list = attributes.substr(at, attributes.find('"', at) - at);
    while (!list.empty()) {
        std::size_t comma = list.find(',');
        features.emplace(list.substr(0, comma));
        list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1);
    }
    return features;
}

// The bits of one element of type (`float`, `<4 x i32>`, `ptr`), 0 for a type without one here.
int elementBits(std::string_view type)
{
    if (type.starts_with('<')) {
        std::size_t x = type.find(" x ");
        type = x == std::string_view::npos || !type.ends_with('>') ? std::string_view() : trim(type.substr(x + 3, type.size() - x - 4));
    }
    if (type == "half" || type == "bfloat")
        return 16;
    if (type == "float")
        return 32;
    if (type == "double" || type == "ptr")
        return 64;
    int bits = 0;
    if (type.starts_with('i'))
        std::from_chars(type.data() + 1, type.data() + type.size(), bits);
    return bits;
}

// One use of an execution resource: its class (`fadd.v128`, `load`) and how much: register
// operations, or bytes for `load` and `store`.
using ResourceUse = std::pair<std::string, double>;

// The resources instruction uses on a target with features. fadd and fsub use fadd, fmul fmul, fdiv
// fdiv, the fma intrinsic fma, fmuladd fma with `+fma` and fmul then fadd without it, add, sub and
// disjoint or iadd, mul imul, each at the width of the register its type fills (256 bits for
// floating point with `+avx` and for integers with `+avx2`, otherwise 128), once per register a
// wider type needs. A load uses `load` for its bytes, a store `store`. Phis, getelementptr (folded
// into addressing) and branches use nothing; any other operation returns its operationName with 0:
// the model does not measure it.
std::vector<ResourceUse> resourceUses(const IrInstruction& instruction, const std::set<std::string, std::less<>>& features)
{
    const std::string name = operationName(instruction);
    if (name == "phi" || name == "getelementptr" || name == "br")
        return {};
    if (name == "load" || name == "store") {
        const int bits = elementBits(instruction.type);
        return { { name, bits == 0 ? 0.0 : vectorLanes(instruction.type) * bits / 8.0 } };
    }
    std::vector<std::string> classes;
    if (name == "fadd" || name == "fsub")
        classes = { "fadd" };
    else if (name == "fmul" || name == "fdiv")
        classes = { name };
    else if (name == "fma" || (name == "fmuladd" && features.contains("+fma")))
        classes = { "fma" };
    else if (name == "fmuladd")
        classes = { "fmul", "fadd" };
    else if (name == "add" || name == "sub" || (name == "or" && std::ranges::count(instruction.flags, "disjoint") > 0))
        classes = { "iadd" };
    else if (name == "mul")
        classes = { "imul" };
    else
        return { { name, 0.0 } };
    const int registerBits = features.contains(classes[0][0] == 'f' ? "+avx" : "+avx2") ? 256 : 128;
    std::string width = "scalar";
    double count = 1;
    if (instruction.type.starts_with('<')) {
        const int bits = vectorLanes(instruction.type) * elementBits(instruction.type);
        width = bits > 128 && registerBits == 256 ? "v256" : "v128";
        count = std::max(1.0, std::ceil(static_cast<double>(bits) / registerBits));
    }
    std::vector<ResourceUse> uses;
    for (const std::string& c : classes)
        uses.emplace_back(c + "." + width, count);
    return uses;
}

// The latency per iteration of a cycle of loop in function: the longest path from its header phi
// back to it, each member adding its classes' latencies (a load the L1 latency, getelementptr an
// integer add; fmuladd without `+fma` only its fadd when the path enters through the addend).
// Nothing when the cycle has more than one header phi or runs through an inner loop, whose period
// is not one path.
std::optional<CycleLatency> cycleLatency(const IrDefinition& function, const NaturalLoop& loop, const LoopCycle& cycle, const MachineModel& model,
                                         const std::set<std::string, std::less<>>& features)
{
    if (cycle.headerPhis != 1 || cycle.throughInnerLoop)
        return std::nullopt;
    auto at = [&](std::pair<std::size_t, std::size_t> where) -> const IrInstruction& { return function.blocks[where.first].instructions[where.second]; };
    std::unordered_map<std::string_view, std::size_t> member;
    std::size_t phi = 0;
    for (std::size_t m = 0; m < cycle.members.size(); ++m) {
        member.emplace(at(cycle.members[m]).result, m);
        if (cycle.members[m].first == loop.header && at(cycle.members[m]).opcode == "phi")
            phi = m;
    }
    CycleLatency result;
    // The latency instruction adds to a path that enters it through its operand-th operand.
    auto latency = [&](const IrInstruction& instruction, std::size_t operand) {
        const std::string name = operationName(instruction);
        if (name == "phi")
            return 0.0;
        if (name == "load") {
            const MachineCache* l1 = firstDataCache(model);
            const double cycles = l1 != nullptr ? l1->latencyCycles.value_or(0.0) : 0.0;
            if (cycles <= 0)
                result.unmeasured.insert("load");
            return cycles;
        }
        IrInstruction add;
        add.opcode = "add";
        add.type = "i64";
        std::vector<ResourceUse> uses = resourceUses(name == "getelementptr" ? add : instruction, features);
        if (name == "fmuladd" && uses.size() == 2 && operand == 2)
            uses.erase(uses.begin());
        double sum = 0;
        for (const auto& [cost, count] : uses)
            if (const MachineOp* op = machineOp(model, cost); count > 0 && op != nullptr)
                sum += op->latency;
            else
                result.unmeasured.insert(cost);
        return sum;
    };
    // Longest paths by relaxation; the graph without the edges into the phi has no cycle, so
    // members.size() rounds settle it, and a change after them means it has one.
    constexpr double unreached = -1;
    std::vector<double> arrival(cycle.members.size(), unreached);
    arrival[phi] = 0;
    for (std::size_t round = 0;; ++round) {
        bool changed = false;
        for (std::size_t m = 0; m < cycle.members.size(); ++m) {
            const IrInstruction& instruction = at(cycle.members[m]);
            for (std::size_t o = 0; m != phi && o < instruction.operands.size(); ++o) {
                auto found = member.find(instruction.operands[o].value);
                if (found == member.end() || arrival[found->second] == unreached)
                    continue;
                if (double reach = arrival[found->second] + latency(instruction, o); reach > arrival[m]) {
                    arrival[m] = reach;
                    changed = true;
                }
            }
        }
        if (!changed)
            break;
        if (round == cycle.members.size())
            return std::nullopt;
    }
    for (const IrOperand& incoming : at(cycle.members[phi]).operands)
        if (auto found = member.find(incoming.value); found != member.end())
            result.latency = std::max(result.latency, arrival[found->second]);
    return result;
}

// version's bounds on model; function: the function version is in; slots: the issue slots of one
// iteration of its machine loop (iterationSlots), or why there is no count.
VersionBounds versionBounds(const LoopVersion& version, const IrDefinition& function, const MachineModel& model, const std::expected<int, std::string>& slots)
{
    const auto features = targetFeatures(function.attributes);
    VersionBounds bounds;
    for (std::size_t c = 0; c < version.cycles.size(); ++c) {
        bounds.cycles.push_back(cycleLatency(function, version.loop, version.cycles[c], model, features));
        if (const auto& latency = bounds.cycles.back()) {
            bounds.unmeasured.insert(latency->unmeasured.begin(), latency->unmeasured.end());
            if (bounds.cycle < 0 || latency->latency > bounds.recurrence) {
                bounds.recurrence = latency->latency;
                bounds.cycle = static_cast<int>(c);
            }
        }
    }
    for (std::size_t b : version.own)
        for (const IrInstruction& instruction : function.blocks[b].instructions)
            for (const auto& [cost, count] : resourceUses(instruction, features)) {
                if (count == 0)
                    bounds.unmeasured.insert(cost);
                else
                    bounds.uses[cost] += count;
            }
    if (slots) {
        bounds.uses["issue"] = *slots;
    } else {
        bounds.unmeasured.insert("issue");
        bounds.slotsUnknown = slots.error();
    }
    resourceBound(bounds, model);
    // A reduction that binds: the chains its class needs (Little's law) against those it has.
    if (bounds.recurrenceBinds() && version.cycles[static_cast<std::size_t>(bounds.cycle)].kind == "reduction") {
        auto chainClass = [&](const LoopCycle& cycle) {
            for (auto [b, i] : cycle.members)
                if (const IrInstruction& instruction = function.blocks[b].instructions[i]; instruction.opcode != "phi") {
                    std::vector<ResourceUse> uses = resourceUses(instruction, features);
                    return uses.empty() ? std::string() : uses.back().first; // fmuladd without `+fma` accumulates in its fadd
                }
            return std::string();
        };
        bounds.accumulatorClass = chainClass(version.cycles[static_cast<std::size_t>(bounds.cycle)]);
        if (const MachineOp* op = machineOp(model, bounds.accumulatorClass)) {
            bounds.accumulatorsNeeded = static_cast<int>(std::ceil(op->latency * op->perCycle));
            for (const LoopCycle& cycle : version.cycles)
                bounds.accumulators += cycle.kind == "reduction" && chainClass(cycle) == bounds.accumulatorClass;
        }
    }
    return bounds;
}

// Bounds each of versions, loops of module, on model, with the issue slots of its machine loop in
// machineCode, the back end's assembly of module.
void boundVersions(std::vector<LoopVersion>& versions, const IrModule& module, const MachineCode& machineCode, const MachineModel& model)
{
    for (LoopVersion& version : versions) {
        const IrDefinition& function = module.functions[version.function];
        std::vector<std::string> own;
        for (std::size_t b : version.own)
            own.push_back(function.blocks[b].label);
        auto code = machineCode.find(function.name);
        const auto slots = code == machineCode.end() ? std::expected<int, std::string>(std::unexpected("the back end's assembly has no function " + function.name))
                                                     : iterationSlots(code->second, function.blocks[version.loop.header].label, own);
        version.bounds = versionBounds(version, function, model, slots);
    }
}

// The bounds of a version as JSON members of the open object; step: elements per iteration.
void writeBounds(JsonWriter& w, const VersionBounds& bounds, std::optional<long long> step)
{
    w.key("bounds").beginObject().key("recurrence").number(bounds.recurrence, 3).key("resource").number(bounds.resource, 3);
    w.key("resourceClass").string(bounds.resourceClass).key("predicted").number(bounds.predicted(), 3);
    w.key("binds").string(bounds.recurrenceBinds() ? "recurrence" : "resource");
    w.key("cyclesPerElement");
    if (auto perElement = bounds.perElement(step))
        w.number(*perElement, 3);
    else
        w.null();
    w.key("unmeasured").beginArray();
    for (const std::string& name : bounds.unmeasured)
        w.string(name);
    w.endArray();
    if (!bounds.slotsUnknown.empty())
        w.key("slotsUnknown").string(bounds.slotsUnknown);
    w.key("uses").beginObject();
    for (const auto& [cost, count] : bounds.uses)
        w.key(cost).number(count, 3);
    w.endObject();
    if (bounds.accumulatorsNeeded > 0)
        w.key("accumulators").beginObject().key("class").string(bounds.accumulatorClass).key("needed").integer(bounds.accumulatorsNeeded).key("chosen").integer(bounds.accumulators).endObject();
    w.endObject();
}

// --- Counterfactual compiles (--what-if) ---

// The shape of the versions whose location matches picks.
LoopShape loopShape(const std::vector<LoopVersion>& versions, const std::function<bool(const IrLocation&)>& matches)
{
    LoopShape shape;
    const LoopVersion* main = nullptr;
    for (const LoopVersion& version : versions) {
        if (!matches(version.location))
            continue;
        ++shape.versions;
        shape.vectorWidth = std::max(shape.vectorWidth, version.vectorWidth);
        if (main == nullptr || version.step.value_or(1) > main->step.value_or(1))
            main = &version;
    }
    if (main != nullptr) {
        const long long step = std::max(1LL, main->step.value_or(1));
        shape.unrolled = std::max(1LL, step / main->vectorWidth);
        shape.instructionsPerElement = static_cast<double>(main->instructions) / static_cast<double>(step);
        if (main->bounds)
            shape.cyclesPerElement = main->bounds->perElement(main->step);
    }
    return shape;
}

// The machine code of the functions that hold the versions matches picks, each function's name and
// then its code (MachineFunction::code), and how many instructions that is, or a named error for a
// function the assembly does not have: code that is not there is no evidence of the same code.
// machineCode: the back end's assembly of the module versions are in.
std::expected<std::pair<std::string, long long>, std::string> loopMachineCode(const std::vector<LoopVersion>& versions,
                                                                              const std::function<bool(const IrLocation&)>& matches,
                                                                              const MachineCode& machineCode)
{
    std::set<std::string_view> functions;
    for (const LoopVersion& version : versions)
        if (matches(version.location))
            functions.insert(version.functionName);
    std::string code;
    long long instructions = 0;
    for (std::string_view name : functions) {
        auto found = machineCode.find(name);
        if (found == machineCode.end())
            return std::unexpected("the back end's assembly has no function `" + std::string(name) + "`");
        code += std::string(name) + ":\n" + found->second.code;
        instructions += std::ranges::count(found->second.code, '\n');
    }
    return std::pair{ std::move(code), instructions };
}

// What ranks counterfactuals, the lowest first: the main body's predicted cycles per element where
// there is a prediction (--machine), then its instructions per element where there is not.
std::pair<bool, double> shapeCost(const LoopShape& shape)
{
    return { !shape.cyclesPerElement, shape.cyclesPerElement.value_or(shape.instructionsPerElement) };
}

// "`a`, `b` and `c`" for names.
std::string nameList(const std::vector<std::string>& names)
{
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i)
        out += (i == 0 ? "" : i + 1 == names.size() ? " and "
                                                    : ", ") +
               ("`" + names[i] + "`");
    return out;
}

// The items of the bracketed list that opens at text[open], split at its top-level commas, as
// [begin, end) offsets into text; the last ends at the closing bracket. Empty when the list does
// not close.
std::vector<std::pair<std::size_t, std::size_t>> listItems(std::string_view text, std::size_t open)
{
    std::vector<std::pair<std::size_t, std::size_t>> items;
    int depth = 0;
    for (std::size_t i = open, start = open + 1; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '(' || c == '[' || c == '{' || c == '<')
            ++depth;
        else if ((c == ')' || c == ']' || c == '}' || c == '>') && --depth == 0) {
            items.emplace_back(start, i);
            return items;
        } else if (c == ',' && depth == 1) {
            items.emplace_back(start, i);
            start = i + 1;
        }
    }
    return {};
}

// define, the `define` line of function name, with `noalias` on each `ptr` parameter without it.
std::string withNoalias(std::string_view define, std::string_view name)
{
    std::size_t open = define.find("@" + std::string(name) + "(");
    if (open == std::string_view::npos)
        open = define.find("@\"" + std::string(name) + "\"(");
    if (open == std::string_view::npos)
        return std::string(define);
    const auto parameters = listItems(define, define.find('(', open));
    std::string out(define);
    for (auto parameter = parameters.rbegin(); parameter != parameters.rend(); ++parameter) {
        std::size_t begin = parameter->first;
        while (begin < parameter->second && define[begin] == ' ')
            ++begin;
        std::string_view text = define.substr(begin, parameter->second - begin);
        if (text.starts_with("ptr ") && text.find("noalias") == std::string_view::npos)
            out.insert(begin + 4, "noalias ");
    }
    return out;
}

// The counterfactuals of the loop whose location matches picks, in the unit compiled to staged and
// optimized to the module optimized, of which versions are the loops. Each adds one promise to the
// front end's IR and runs the same optimizer and back end, whose machine code for the functions
// that hold the loop it compares with the base's: noalias on the loop function's pointer parameters
// (`__restrict`), reassoc on the loop's floating-point operations (`#pragma clang fp
// reassociate(on)`), an alignment assumption for each pointer parameter
// (`__builtin_assume_aligned`), an assumption that the parameter the trip count comes from is a
// multiple of the main body's elements per iteration (`__builtin_assume`), calls that leave errno
// alone to each function the loop calls that may set it (-fno-math-errno), and `memory(none)` on
// each function the loop calls that the unit only declares and whose memory effects the optimizer
// does not know (`[[gnu::const]]`). The variants that change the code are ranked by shapeCost.
// driver, unit: the compiler and the unit's command. model: the machine to bound each variant's
// loop on (--machine, whose bounds versions then carry), or null. directory: for the variants'
// files.
std::expected<WhatIfReport, std::string> whatIfVariants(const std::string& driver, const CompileCommand& unit, const StagedCompile& staged,
                                                        const IrModule& optimized, const std::vector<LoopVersion>& versions,
                                                        const std::function<bool(const IrLocation&)>& matches, const MachineModel* model,
                                                        const std::filesystem::path& directory)
{
    WhatIfReport report;
    report.base = loopShape(versions, matches);
    auto baseMachine = loopMachineCode(versions, matches, readAssembly(staged.assembly));
    if (!baseMachine)
        return std::unexpected(baseMachine.error());
    const std::string& baseCode = baseMachine->first;
    report.base.machineInstructions = baseMachine->second;
    auto frontEnd = readIrModule(staged.frontEnd);
    if (!frontEnd)
        return std::unexpected("front-end IR: " + frontEnd.error());
    auto frontEndLoops = loopVersions(*frontEnd);
    if (!frontEndLoops)
        return std::unexpected("front-end IR: " + frontEndLoops.error());
    auto source = std::ranges::find_if(*frontEndLoops, [&](const LoopVersion& version) { return matches(version.location); });
    if (source == frontEndLoops->end())
        return std::unexpected(std::string("the front end's IR has no loop there"));
    const IrDefinition& function = frontEnd->functions[source->function];
    const std::string functionName = function.subprogram.empty() ? sourceName(function.name) : function.subprogram;
    std::vector<std::string> lines;
    for (std::string_view line : splitLines(staged.frontEnd))
        lines.emplace_back(line.ends_with('\r') ? line.substr(0, line.size() - 1) : line);

    // Code inserted at the start of the function goes after its `define` line and entry label.
    std::size_t entry = function.irLine + 1;
    if (entry < lines.size() && !lines[entry].empty() && lines[entry][0] != ' ' && lines[entry].find(':') != std::string::npos)
        ++entry;
    std::vector<std::string> pointers, pointerNames;
    for (const IrOperand& parameter : function.parameters)
        if (parameter.type == "ptr") {
            pointers.push_back(parameter.value);
            pointerNames.push_back(sourceName(parameter.value));
        }
    // A promise's edit of the front end's IR: edit changes lines in place, never adding or removing
    // one, so that the edits of several promises compose; start: the assumptions it adds at the
    // start of the function.
    struct Variant {
        WhatIf what;
        std::function<void(std::vector<std::string>&)> edit;
        std::vector<std::string> start;
    };
    std::vector<Variant> variants;

    if (std::ranges::any_of(function.parameters, [](const IrOperand& p) { return p.type == "ptr" && p.attributes.find("noalias") == std::string::npos; })) {
        std::string promise = pointers.size() == 1 ? "`" + pointerNames[0] + "` reaches memory no other pointer reaches while `" + functionName + "` runs"
                                                   : "no two of " + nameList(pointerNames) + ", nor any other pointer, reach the same memory while `" +
                                                         functionName + "` runs";
        variants.push_back({ { "noalias", "`__restrict` on " + nameList(pointerNames) + " in `" + functionName + "`", std::move(promise), false, {} },
                             [&](std::vector<std::string>& edited) { edited[function.irLine] = withNoalias(edited[function.irLine], function.name); },
                             {} });
    } else
        report.notTried.emplace_back("noalias", pointers.empty() ? "the function has no pointer parameter" : "its pointer parameters are noalias already");

    {
        // Each floating-point operation's line, and the word `reassoc` goes after.
        std::vector<std::pair<std::size_t, std::string>> places;
        for (std::size_t b : source->loop.blocks)
            for (const IrInstruction& instruction : function.blocks[b].instructions) {
                const std::string name = operationName(instruction);
                const bool arithmetic = name == "fadd" || name == "fsub" || name == "fmul" || name == "fdiv";
                if ((!arithmetic && name != "fmuladd" && name != "fma") || std::ranges::count(instruction.flags, "reassoc") > 0)
                    continue;
                std::string word = arithmetic ? " " + name + " " : " call ";
                if (lines[instruction.irLine].find(word) != std::string::npos)
                    places.emplace_back(instruction.irLine, std::move(word));
            }
        if (!places.empty())
            variants.push_back({ { "reassociate", "`#pragma clang fp reassociate(on)` at the top of the loop's body", "the loop's floating-point operations may be evaluated in any order", true, {} },
                                 [places](std::vector<std::string>& edited) {
                                     for (const auto& [line, word] : places)
                                         edited[line].insert(edited[line].find(word) + word.size(), "reassoc ");
                                 },
                                 {} });
        else
            report.notTried.emplace_back("reassociate", "the loop has no floating-point operation to reorder");
    }

    if (!pointers.empty()) {
        std::vector<std::string> code;
        for (const std::string& pointer : pointers)
            code.push_back("  call void @llvm.assume(i1 true) [ \"align\"(ptr " + pointer + ", i64 64) ]");
        variants.push_back({ { "aligned", "`p = __builtin_assume_aligned(p, 64);` at the top of `" + functionName + "` for each p of " + nameList(pointerNames), nameList(pointerNames) + (pointers.size() == 1 ? " is" : " are") + " 64-byte aligned", false, {} },
                             {},
                             std::move(code) });
    } else
        report.notTried.emplace_back("aligned", "the function has no pointer parameter");

    {
        // A trip count that is a multiple of the main body's elements per iteration leaves no
        // remainder for a scalar loop to run.
        const LoopVersion* main = nullptr;
        for (const LoopVersion& version : versions)
            if (matches(version.location) && (main == nullptr || version.step.value_or(1) > main->step.value_or(1)))
                main = &version;
        const long long multiple = main != nullptr ? main->step.value_or(1) : 1;
        const std::string parameter = main != nullptr && main->tripCount ? main->tripCount->parameter : std::string();
        auto declared = std::ranges::find(function.parameters, parameter, &IrOperand::value);
        if (multiple <= 1 || !std::has_single_bit(static_cast<unsigned long long>(multiple)))
            report.notTried.emplace_back("tripMultiple", "the main body runs one element per iteration");
        else if (parameter.empty() || declared == function.parameters.end() || main->functionName != function.name)
            report.notTried.emplace_back("tripMultiple", "the trip count is not computed from a parameter of `" + functionName + "`");
        else {
            const std::string m = std::to_string(multiple);
            variants.push_back({ { "tripMultiple", "`__builtin_assume(" + sourceName(parameter) + " % " + m + " == 0);` at the top of `" + functionName + "`", "`" + sourceName(parameter) + "` is a multiple of " + m, false, {} },
                                 {},
                                 { "  %forge.rem = and " + declared->type + " " + parameter + ", " + std::to_string(multiple - 1),
                                   "  %forge.multiple = icmp eq " + declared->type + " %forge.rem, 0", "  call void @llvm.assume(i1 %forge.multiple)" } });
        }
    }

    {
        // -fno-math-errno for the functions the loop calls that may set errno (errnoCall's), as the
        // IR has it: each call to one of them in the loop's function leaves errno alone. The
        // optimizer infers `memory(errnomem: write)` for the library function, the call's
        // `memory(readwrite, errnomem: none)` meets it in `memory(none)`, and the vectorizer may
        // then widen the call as the function's intrinsic. For loops calling `sqrt`, `exp` and
        // `sinf` the machine code was the same as a whole compile's with -fno-math-errno (verified,
        // the pinned clang, x86-64). Unlike the flag, the edit leaves the unit's other functions as
        // they were.
        std::set<std::string> callees;
        for (const LoopVersion& version : versions)
            if (matches(version.location))
                for (std::size_t b : version.own)
                    for (const IrInstruction& instruction : optimized.functions[version.function].blocks[b].instructions)
                        if (std::string callee = errnoCallee(optimized, instruction); !callee.empty())
                            callees.insert(std::move(callee));
        // Each call's line, and where its arguments end.
        std::vector<std::pair<std::size_t, std::size_t>> places;
        for (const IrBlock& block : function.blocks)
            for (const IrInstruction& instruction : block.instructions) {
                if ((instruction.opcode != "call" && instruction.opcode != "invoke") || !callees.contains(sourceName(instruction.callee)))
                    continue;
                const std::string& line = lines[instruction.irLine];
                const std::size_t at = line.find(instruction.callee + "(");
                const auto arguments = at == std::string::npos ? std::vector<std::pair<std::size_t, std::size_t>>{} : listItems(line, at + instruction.callee.size());
                if (!arguments.empty())
                    places.emplace_back(instruction.irLine, arguments.back().second + 1);
            }
        // Without a vector math library (-fveclib=) a widened call is the scalar one's instruction
        // or library call in each lane, the same values; a vector library's routines may round
        // otherwise (reasoned: not measured).
        const bool vectorLibrary = std::ranges::any_of(staged.flags, [](const std::string& flag) {
            const std::size_t at = flag.find("-fveclib=");
            return at != std::string::npos && flag.substr(at + 9) != "none";
        });
        const std::vector<std::string> names(callees.begin(), callees.end());
        if (!places.empty())
            variants.push_back({ { "noMathErrno", std::string(noMathErrnoSpelling), "no code reads errno to learn whether " + nameList(names) + ", or another math function the unit calls, failed", vectorLibrary, {} },
                                 [places](std::vector<std::string>& edited) {
                                     for (const auto& [line, end] : places)
                                         edited[line].insert(end, " memory(readwrite, errnomem: none)");
                                 },
                                 {} });
        else
            report.notTried.emplace_back("noMathErrno", "the loop calls no function that may set errno");
    }

    {
        // A function whose memory effects the optimizer knows, a library function's (`sqrt`'s
        // `memory(errnomem: write)` under -fmath-errno), needs no promise, and `memory(none)` would
        // contradict what it knows.
        std::vector<std::size_t> declarations;
        std::vector<std::string> callees, known;
        for (std::size_t b : source->loop.blocks)
            for (const IrInstruction& instruction : function.blocks[b].instructions) {
                const std::string name = sourceName(instruction.callee);
                if ((instruction.opcode != "call" && instruction.opcode != "invoke") || !instruction.callee.starts_with('@') ||
                    instruction.callee.starts_with("@llvm.") || !frontEnd->declarations.contains(name) || std::ranges::count(callees, name) > 0 ||
                    std::ranges::count(known, name) > 0)
                    continue;
                if (auto effects = optimized.declarations.find(name); effects != optimized.declarations.end() && effects->second.find("memory(") != std::string::npos) {
                    known.push_back(name);
                    continue;
                }
                for (std::size_t l = 0; l < lines.size(); ++l)
                    if (lines[l].starts_with("declare ") && lines[l].find(instruction.callee + "(") != std::string::npos) {
                        declarations.push_back(l);
                        callees.push_back(name);
                        break;
                    }
            }
        const bool one = callees.size() == 1;
        if (!callees.empty())
            variants.push_back({ { "const", "`[[gnu::const]]` on the declaration of " + nameList(callees), nameList(callees) + (one ? " reads and writes no memory, always returns, never throws, and depends only on its arguments" : " read and write no memory, always return, never throw, and depend only on their arguments"), false, {} },
                                 [declarations](std::vector<std::string>& edited) {
                                     for (std::size_t line : declarations)
                                         edited[line] += " memory(none) nounwind willreturn";
                                 },
                                 {} });
        else if (!known.empty())
            report.notTried.emplace_back("const", "the compiler knows what " + nameList(known) + (known.size() == 1 ? " reads and writes" : " read and write"));
        else
            report.notTried.emplace_back("const", "the loop calls no function the unit only declares");
    }

    // The front end's IR with the edits of parts, whose start code (every promise's is assumptions)
    // goes in in their order.
    auto render = [&](std::span<const Variant* const> parts) {
        std::vector<std::string> edited = lines;
        std::vector<std::string> start;
        for (const Variant* part : parts) {
            if (part->edit)
                part->edit(edited);
            start.insert(start.end(), part->start.begin(), part->start.end());
        }
        if (!start.empty()) {
            edited.insert(edited.begin() + static_cast<std::ptrdiff_t>(entry), start.begin(), start.end());
            if (!frontEnd->declarations.contains("llvm.assume"))
                edited.emplace_back("declare void @llvm.assume(i1 noundef)");
        }
        std::string text;
        for (const std::string& line : edited)
            text += line + "\n";
        return text;
    };
    // The loop's shape and the machine code of the functions that hold it (loopMachineCode) when
    // the optimizer and the back end, with the base's flags, compile ir.
    auto compile = [&](const std::string& name, const std::string& ir) -> std::expected<std::pair<LoopShape, std::string>, std::string> {
        const std::string input = pathToUtf8(directory / ("whatIf." + name + ".ll"));
        const std::string output = pathToUtf8(directory / ("whatIf." + name + ".opt.ll"));
        const std::string assembly = pathToUtf8(directory / ("whatIf." + name + ".s"));
        if (auto written = writeFileAtomically(input, ir); !written)
            return std::unexpected(written.error());
        if (auto ran = runClang(driver, irStageArguments(staged.flags, staged.clStyle, false, optimizerFlags(pathToUtf8(directory / "whatIf.yaml")), input, output), unit); !ran)
            return std::unexpected(name + " variant: " + ran.error());
        if (auto ran = runClang(driver, irStageArguments(staged.flags, staged.clStyle, true, remarkFlags(pathToUtf8(directory / "whatIf.backend.yaml")), output, assembly), unit); !ran)
            return std::unexpected(name + " variant: back end: " + ran.error());
        auto optimizedText = readFile(output);
        if (!optimizedText)
            return std::unexpected(optimizedText.error());
        auto assemblyText = readFile(assembly);
        if (!assemblyText)
            return std::unexpected(assemblyText.error());
        auto module = readIrModule(*optimizedText);
        if (!module)
            return std::unexpected(name + " variant: " + module.error());
        auto variantVersions = loopVersions(*module);
        if (!variantVersions)
            return std::unexpected(name + " variant: " + variantVersions.error());
        const MachineCode machineCode = readAssembly(*assemblyText);
        if (model != nullptr)
            boundVersions(*variantVersions, *module, machineCode, *model);
        LoopShape shape = loopShape(*variantVersions, matches);
        auto machine = loopMachineCode(*variantVersions, matches, machineCode);
        if (!machine)
            return std::unexpected(name + " variant: " + machine.error());
        shape.machineInstructions = machine->second;
        return std::pair{ shape, std::move(machine->first) };
    };

    for (Variant& variant : variants) {
        const std::array<const Variant*, 1> alone{ &variant };
        auto compiled = compile(variant.what.name, render(alone));
        if (!compiled)
            return std::unexpected(compiled.error());
        variant.what.shape = compiled->first;
        if (compiled->second == baseCode)
            report.sameCode.push_back(variant.what.name);
        else
            report.changed.push_back(variant.what);
    }

    // Promises that help only together: alignment does nothing for a scalar sum through a pointer,
    // but once reassociation vectorizes it, the vector adds read the aligned operand in place
    // (SSE's `addpd` folds an aligned load, not an unaligned one): with the test's machine file,
    // 0.25 cycles per element against reassociation's 0.30. One more compile makes every promise
    // that applies at once; it is listed when its shape is cheaper than the base's and each
    // promise's alone.
    if (variants.size() >= 2) {
        std::vector<const Variant*> all;
        WhatIf together;
        for (const Variant& variant : variants) {
            all.push_back(&variant);
            together.name += (together.name.empty() ? "" : "+") + variant.what.name;
            together.spelling += (together.spelling.empty() ? "" : "; ") + variant.what.spelling;
            together.promise += (together.promise.empty() ? "" : "; ") + variant.what.promise;
            together.changesResults = together.changesResults || variant.what.changesResults;
        }
        auto compiled = compile("together", render(all));
        if (!compiled)
            return std::unexpected(compiled.error());
        together.shape = compiled->first;
        const auto cost = shapeCost(together.shape);
        if (cost < shapeCost(report.base) &&
            std::ranges::all_of(report.changed, [&](const WhatIf& variant) { return cost < shapeCost(variant.shape); }))
            report.changed.push_back(std::move(together));
    }
    std::ranges::stable_sort(report.changed, {}, [](const WhatIf& variant) { return shapeCost(variant.shape); });
    return report;
}

void writeShape(JsonWriter& w, const LoopShape& shape)
{
    w.key("versions").integer(shape.versions).key("vectorWidth").integer(shape.vectorWidth).key("unrolled").integer(shape.unrolled);
    w.key("instructionsPerElement").number(shape.instructionsPerElement, 3);
    if (shape.cyclesPerElement)
        w.key("cyclesPerElement").number(*shape.cyclesPerElement, 3);
    w.key("machineInstructions").integer(shape.machineInstructions);
}

std::string shapeText(const LoopShape& shape)
{
    return (shape.cyclesPerElement ? std::format("{:.2f} cycles per element, ", *shape.cyclesPerElement) : std::string()) +
           std::format("{} version{}, vector width {}, unrolled {}, {:.2f} instructions per element, {} machine instructions", shape.versions,
                       shape.versions == 1 ? "" : "s", shape.vectorWidth, shape.unrolled, shape.instructionsPerElement, shape.machineInstructions);
}

// --- Profiles (--profile) ---

// One function's samples in a `forge cpu --out` profile. name: its short name, without module,
// scopes or parameters. file: its source path, as normalizedPath gives it. line: its first line.
// samples: its self samples, those taken in its own code (code inlined into it included).
struct ProfiledFunction {
    std::string name;
    std::string file;
    long long line = 0;
    long long samples = 0;
};

// A profiler's function name without its module, scopes and parameters:
// `forge.exe!ns::Type::run(int)` -> `run`.
std::string shortFunctionName(std::string_view name)
{
    if (std::size_t bang = name.find('!'); bang != std::string_view::npos)
        name.remove_prefix(bang + 1);
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '<')
            ++depth;
        else if (c == '>')
            --depth;
        else if (c == '(' && depth == 0 && !name.substr(0, i).ends_with("operator")) {
            name = name.substr(0, i);
            break;
        } else if (c == ':' && depth == 0 && i + 1 < name.size() && name[i + 1] == ':')
            start = i + 2;
    }
    return std::string(name.substr(std::min(start, name.size())));
}

// The functions with self samples in text, the JSON `forge cpu --out` writes; a named error for
// other JSON.
std::expected<std::vector<ProfiledFunction>, std::string> readProfile(std::string_view text)
{
    auto json = parseJson(text);
    const JsonValue* functions = json ? json->get("functions") : nullptr;
    if (functions == nullptr || !functions->isArray())
        return std::unexpected(std::string("not a forge cpu profile: it has no \"functions\" array"));
    std::vector<ProfiledFunction> profile;
    for (const JsonValue& function : functions->arrVal) {
        const JsonValue* name = function.get("name");
        const JsonValue* self = function.get("selfHits");
        if (name == nullptr || self == nullptr || !name->isString() || !self->isNumber())
            return std::unexpected(std::string("not a forge cpu profile: a function without a name and selfHits"));
        if (self->intOr() <= 0)
            continue;
        const JsonValue* path = function.get("sourcePath");
        const JsonValue* line = function.get("sourceLine");
        profile.push_back({ shortFunctionName(name->strOr()), normalizedPath(std::string(path != nullptr ? path->strOr() : "")),
                            line != nullptr ? line->intOr() : 0, self->intOr() });
    }
    return profile;
}

// The self samples of definition in profile: those of the profiled function with its name and
// source file, the nearest by first line when several are, 0 when none is.
long long functionSamples(const IrDefinition& definition, const std::vector<ProfiledFunction>& profile)
{
    const std::string name = definition.subprogram.empty() ? sourceName(definition.name) : definition.subprogram;
    const std::string file = normalizedPath(definition.location.file);
    const ProfiledFunction* best = nullptr;
    for (const ProfiledFunction& function : profile)
        if (function.name == name && function.file == file &&
            (best == nullptr || std::llabs(function.line - definition.location.line) < std::llabs(best->line - definition.location.line)))
            best = &function;
    return best == nullptr ? 0 : best->samples;
}

void writeLoopReports(JsonWriter& w, const std::vector<LoopReport>& loops)
{
    w.key("loops").beginArray();
    for (const LoopReport& loop : loops) {
        w.beginObject().key("file").string(loop.file).key("line").integer(loop.line).key("column").integer(loop.column);
        w.key("versions").beginArray();
        for (const LoopVersion& version : loop.versions) {
            w.beginObject().key("function").string(version.functionName);
            if (!version.qualifiedName.empty())
                w.key("qualifiedName").string(version.qualifiedName);
            w.key("depth").integer(version.loop.depth);
            w.key("blocks").integer(version.loop.blocks.size()).key("instructions").integer(version.instructions);
            w.key("vectorWidth").integer(version.vectorWidth).key("elementsPerIteration");
            if (version.step)
                w.integer(*version.step);
            else
                w.null();
            w.key("tripCount");
            if (!version.tripCount)
                w.null();
            else {
                w.beginObject().key("constant");
                if (version.tripCount->constant)
                    w.integer(*version.tripCount->constant);
                else
                    w.null();
                w.key("bound").string(version.tripCount->bound).key("parameter");
                if (version.tripCount->parameter.empty())
                    w.null();
                else
                    w.string(version.tripCount->parameter);
                w.endObject();
            }
            w.key("properties").beginArray();
            for (const std::string& property : version.properties)
                w.string(property);
            w.endArray().key("operations").beginObject();
            for (const auto& [name, count] : version.operations)
                w.key(name).integer(count);
            w.endObject().key("cycles").beginArray();
            for (std::size_t c = 0; c < version.cycles.size(); ++c) {
                const LoopCycle& cycle = version.cycles[c];
                w.beginObject().key("kind").string(cycle.kind).key("line").integer(cycle.line).key("operations").beginObject();
                for (const auto& [name, count] : cycle.operations)
                    w.key(name).integer(count);
                w.endObject().key("step");
                if (cycle.step)
                    w.integer(*cycle.step);
                else
                    w.null();
                w.key("throughInnerLoop").boolean(cycle.throughInnerLoop);
                if (version.bounds) {
                    w.key("latency");
                    if (const auto& latency = version.bounds->cycles[c]) {
                        w.beginObject().key("cycles").number(latency->latency, 3).key("unmeasured").beginArray();
                        for (const std::string& name : latency->unmeasured)
                            w.string(name);
                        w.endArray().endObject();
                    } else
                        w.null();
                }
                w.endObject();
            }
            w.endArray();
            if (version.bounds)
                writeBounds(w, *version.bounds, version.step);
            w.endObject();
        }
        w.endArray().key("remarks").beginArray();
        for (const OptRemark& remark : loop.remarks)
            w.beginObject().key("kind").string(remark.kind).key("pass").string(remark.pass).key("name").string(remark.name).key("line").integer(remark.line).key("column").integer(remark.column).key("reason").string(remark.reason).endObject();
        w.endArray().key("findings").beginArray();
        for (const LoopFinding& finding : loop.findings)
            w.beginObject().key("pattern").string(finding.pattern).key("line").integer(finding.line).key("detail").string(finding.detail).key("fix").string(finding.fix).endObject();
        w.endArray();
        if (loop.samples > 0)
            w.key("samples").integer(loop.samples);
        if (const auto& whatIf = loop.whatIf) {
            w.key("whatIf").beginObject().key("base").beginObject();
            writeShape(w, whatIf->base);
            w.endObject().key("changed").beginArray();
            for (const WhatIf& variant : whatIf->changed) {
                w.beginObject().key("name").string(variant.name).key("spelling").string(variant.spelling).key("promise").string(variant.promise);
                w.key("changesResults").boolean(variant.changesResults);
                writeShape(w, variant.shape);
                w.endObject();
            }
            w.endArray().key("sameCode").beginArray();
            for (const std::string& name : whatIf->sameCode)
                w.string(name);
            w.endArray().key("notTried").beginArray();
            for (const auto& [name, reason] : whatIf->notTried)
                w.beginObject().key("name").string(name).key("reason").string(reason).endObject();
            w.endArray().endObject();
        }
        w.endObject();
    }
    w.endArray();
}

// "name count, name count" for counts.
std::string countList(const std::map<std::string, int>& counts)
{
    std::string out;
    for (const auto& [name, count] : counts)
        out += (out.empty() ? "" : ", ") + name + " " + std::to_string(count);
    return out;
}

std::string formatLoopText(const std::vector<LoopReport>& loops)
{
    std::string out;
    for (const LoopReport& loop : loops) {
        out += loop.file + ":" + std::to_string(loop.line) + ":" + std::to_string(loop.column) + ": loop, " + std::to_string(loop.versions.size()) +
               (loop.versions.size() == 1 ? " version" : " versions") + (loop.samples > 0 ? ", " + std::to_string(loop.samples) + " samples\n" : "\n");
        // The main body, the version with the most elements per iteration, before its remainders.
        std::vector<const LoopVersion*> ordered;
        for (const LoopVersion& version : loop.versions)
            ordered.push_back(&version);
        std::ranges::stable_sort(ordered, std::ranges::greater{}, [](const LoopVersion* version) { return version->step.value_or(0); });
        for (const LoopVersion* listed : ordered) {
            const LoopVersion& version = *listed;
            out += "  " + (version.qualifiedName.empty() ? version.functionName : version.qualifiedName) + ": depth " + std::to_string(version.loop.depth) +
                   ", vector width " + std::to_string(version.vectorWidth) +
                   ", " + (version.step ? std::to_string(*version.step) : std::string("?")) + " elements per iteration, " +
                   std::to_string(version.instructions) + " instructions";
            if (version.tripCount && version.tripCount->constant)
                out += ", " + std::to_string(*version.tripCount->constant) + " iterations";
            else if (version.tripCount)
                out += ", runs to " + version.tripCount->bound + (version.tripCount->parameter.empty() ? "" : " (from parameter " + version.tripCount->parameter + ")");
            out += "\n";
            for (const LoopCycle& cycle : version.cycles)
                out += "    " + cycle.kind + " at line " + std::to_string(cycle.line) + ": " + countList(cycle.operations) + "\n";
            if (const auto& bounds = version.bounds) {
                out += std::format("    predicts {:.2f} cycles per iteration", bounds->predicted());
                if (auto perElement = bounds->perElement(version.step))
                    out += std::format(", {:.2f} per element", *perElement);
                out += ": ";
                if (bounds->recurrenceBinds())
                    out += std::format("the {} at line {} takes {:.2f} per iteration", version.cycles[static_cast<std::size_t>(bounds->cycle)].kind,
                                       version.cycles[static_cast<std::size_t>(bounds->cycle)].line, bounds->recurrence);
                else
                    out += std::format("{} is busy {:.2f} cycles", bounds->resourceClass, bounds->resource);
                out += "\n";
                if (!bounds->unmeasured.empty()) {
                    out += "    left out, not measured:";
                    for (const std::string& name : bounds->unmeasured)
                        out += " " + name;
                    out += "\n";
                }
                if (!bounds->slotsUnknown.empty())
                    out += "    no issue slot count: " + bounds->slotsUnknown + "\n";
                if (bounds->accumulatorsNeeded > 0)
                    out += std::format("    the reduction has {} {} chain{}; {} keep it busy\n", bounds->accumulators, bounds->accumulatorClass,
                                       bounds->accumulators == 1 ? "" : "s", bounds->accumulatorsNeeded);
            }
        }
        for (const OptRemark& remark : loop.remarks)
            out += "  " + remark.kind + " [" + remark.pass + "/" + remark.name + "] line " + std::to_string(remark.line) + ": " + remark.reason + "\n";
        for (const LoopFinding& finding : loop.findings)
            out += "  " + finding.pattern + " at line " + std::to_string(finding.line) + ": " + finding.detail + "\n    fix: " + finding.fix + "\n";
        if (const auto& whatIf = loop.whatIf) {
            out += "  what if, from " + shapeText(whatIf->base) + ":\n";
            for (const WhatIf& variant : whatIf->changed)
                out += "    " + variant.name + ": " + shapeText(variant.shape) + "\n      change: " + variant.spelling + "\n      promise: " + variant.promise +
                       (variant.changesResults ? " (changes results)\n" : "\n");
            if (!whatIf->sameCode.empty()) {
                out += "    same code:";
                for (const std::string& name : whatIf->sameCode)
                    out += " " + name;
                out += "\n";
            }
            for (const auto& [name, reason] : whatIf->notTried)
                out += "    not tried, " + name + ": " + reason + "\n";
        }
    }
    return out;
}

// The options of clang 23.1.1 (`clang --help-hidden`, `clang -cc1 -help`, `clang-cl /?`, then each
// tried; options with no help text, `-fuse-ld=`, `--ld-path=`, `--prefix`, are listed by none of
// the three) whose value is code clang loads, or a place it runs a program from before `-###` can
// list its jobs, so that one inside the repository runs the repository's code:
//   `-fplugin=`, `-fpass-plugin=` (driver and -cc1), `-load` (-cc1; `-load=` is an unknown
//   argument): a plugin. A DLL's `DllMain` ran in clang.exe for `-fplugin=` under -fsyntax-only
//   and for `-fpass-plugin=` under -c; `-fplugin=` reaches -cc1 as `-load`.
//   `--hipspv-pass-plugin=`: a pass plugin of HIP's `SPIR-V` compile (help: `<dsopath>`; not tried).
//   `-B`, `--prefix`, `-ccc-install-dir`: where clang looks for its programs, and among them the
//   GPU probe it runs while it builds the jobs, under -### too: `--target=amdgcn-amd-amdhsa
//   -mcpu=native -B <dir>` ran `<dir>/amdgpu-arch`, `-ccc-install-dir <dir>` the same, and
//   `-fopenmp -fopenmp-targets=nvptx64-nvidia-cuda -B <dir>` ran `<dir>/nvptx-arch`.
//   `--offload-arch-tool=`: that probe itself (ran under -### with `--offload-arch=native`).
// Not on the list, since what they locate runs as a job, if at all, and forge runs a compile only
// when `checkClangJobs` finds every job is clang's own: `--sysroot`, `--gcc-toolchain=`,
// `--gcc-install-dir=` (a Linux target's gcc installation, whose `as` clang runs only without the
// integrated assembler, which `checkClangJobs` then asks for; under -### none of them made clang
// run the GPU probe from them), `--cuda-path=` and `--ptxas-path=` (`ptxas` and `fatbinary` jobs of
// a CUDA object), `--dxv-path=` and `--spirv-val-path=` (validators, jobs by their help; -### ran
// neither from them), and `-ccc-gcc-name`, `-fuse-ld=`, `--ld-path=` and `-fthinlto-distributor=`
// (a link's; forge never links, and under -c -### ran nothing of them). Nor are `-mllvm -load=`
// (run: LLVM's unknown argument), `-Xclangas -load` (run: -cc1as's unknown argument), `-isysroot`
// (runs no `as` from it), `/vctoolsdir` and `/winsysroot` (clang-cl links with its own lld-link;
// they give -libpath alone); by their help, `--rocm-path`, `--hip-path`, `--hip-device-lib=` and
// the `--libomptarget-*-bc-path=` (bitcode linked into device code, which clang does not run),
// `-fplugin-arg-`, `-plugin` and `-add-plugin` (name what a loaded plugin does, load nothing), and
// `-resource-dir` and the include, module and profile paths (data clang reads, not code).
enum class LoadForm {
    joined,     // -fplugin=<path>
    separate,   // -load <path>
    joinedOrNot // -B<path> or -B <path>
};
enum class LoadValue {
    path,  // a file or directory, resolved as clang does: absolute, or under the working directory
    config // a configuration file or its directory: refused wherever it is
};
struct LoadOption {
    std::string_view name;
    LoadForm form;
    LoadValue value;
};
constexpr std::array<LoadOption, 13> loadOptions{ {
    { "-fplugin=", LoadForm::joined, LoadValue::path },
    { "-fpass-plugin=", LoadForm::joined, LoadValue::path },
    { "-load", LoadForm::separate, LoadValue::path },
    { "--hipspv-pass-plugin=", LoadForm::joined, LoadValue::path },
    { "-B", LoadForm::joinedOrNot, LoadValue::path },
    { "--prefix=", LoadForm::joined, LoadValue::path },
    { "--prefix", LoadForm::separate, LoadValue::path },
    { "-ccc-install-dir", LoadForm::separate, LoadValue::path },
    { "--offload-arch-tool=", LoadForm::joined, LoadValue::path },
    // A configuration file holds arguments forge would not see, and clang searches the two
    // directories for one, its default configuration included.
    { "--config=", LoadForm::joined, LoadValue::config },
    { "--config", LoadForm::separate, LoadValue::config },
    { "--config-user-dir=", LoadForm::joined, LoadValue::config },
    { "--config-system-dir=", LoadForm::joined, LoadValue::config },
} };

// Whether value, an option's path, is inside top or cannot be told to be outside it (top empty). A
// relative path is taken under directory, the command's, where clang runs, and under forge's own
// working directory, where libclang runs in forge; a bare name too, since Windows' LoadLibrary
// searches the working directory. Each place is taken as written and with links followed, as for a
// compiler (`compilerHeaders`).
bool loadsFromInside(std::string_view value, std::string_view directory, std::string_view top)
{
    if (top.empty())
        return true;
    std::error_code error;
    const std::filesystem::path named = pathFromUtf8(value);
    const std::filesystem::path working = std::filesystem::current_path(error);
    if (error)
        return true;
    for (const std::filesystem::path& base : { pathFromUtf8(directory), working }) {
        const std::filesystem::path place = (base / named).lexically_normal();
        if (isPathUnderRoot(pathToUtf8(place), top))
            return true;
        const std::filesystem::path real = std::filesystem::weakly_canonical(place, error);
        if (error || isPathUnderRoot(pathToUtf8(real), top))
            return true;
    }
    return false;
}

// Whether value starts with two separators: a share on another machine (`\\host\share`,
// `//host/share`, the loopback `\\localhost\C$` too) or a Windows device path (`\\?\`, `\\.\`),
// which the repository names and the machine forge runs on does not own.
bool namesAnotherMachine(std::string_view value)
{
    auto separator = [](char c) { return c == '/' || c == '\\'; };
    return value.size() > 1 && separator(value[0]) && separator(value[1]);
}

// What `checkCodeLoads` knows of a command across the argument lists it reads: forwarded, an
// argument of a -cc1 list (-Xclang, -Wp, -Xpreprocessor, -Xanalyzer) went to an offload compile
// (-Xarch_, -Xopenmp-target, -Xoffload-compiler), where clang puts it among the host's in the order
// written; load, a -load is in some list.
struct CodeLoadScan {
    std::string_view directory, top;
    bool forwarded = false;
    bool load = false;
};

// Checks one list of arguments that clang reads in order: the command's, or those one carrier
// gathers. clang adds the values of each carrier to its -cc1 command together, in the order
// written: those of -Xclang and -Xclang= in one run, those of -Wp, and -Xpreprocessor in another,
// those of -Xanalyzer in a third (measured, `-###`); clang-cl parses its /clang: values as one list
// of their own, after the command's. Each list is checked in the same way, in every spelling, so
// that an option clang-cl ignores but clang reads is still seen. An argument after an option that
// takes one is checked as its value and as an argument itself. Such an option last in its list is a
// problem: clang pairs it with what follows the list (`-Xclang -load` alone loaded `-faddrsig`, the
// next -cc1 argument, by `-###`).
std::expected<void, std::string> scanCodeLoads(std::span<const std::string_view> arguments, CodeLoadScan& scan)
{
    std::vector<std::string_view> xclang, preprocessor, analyzer, passThrough;
    auto unpaired = [](std::string_view option) {
        return std::unexpected(std::string(option).append(" with no argument after it is not passed: forge cannot tell what clang pairs with it"));
    };
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string_view argument = arguments[i];
        const bool last = i + 1 == arguments.size();
        // clang expands the command's own response files before it reads an argument
        // (`expandResponseFiles`), but those it passes on to -cc1, which -cc1 expands, are not
        // forge's to read.
        if (argument.starts_with('@'))
            return std::unexpected("response file passed on to clang's -cc1 is not supported: " + std::string(argument));
        if (argument.starts_with("/clang:") || argument.starts_with("-clang:")) {
            passThrough.push_back(argument.substr(7));
            continue;
        }
        if (argument.starts_with("-Xclang=")) {
            xclang.push_back(argument.substr(8));
            continue;
        }
        if (argument.starts_with("-Wp,")) {
            for (std::string_view rest = argument.substr(4);;) {
                const std::size_t comma = rest.find(',');
                preprocessor.push_back(rest.substr(0, comma));
                if (comma == std::string_view::npos)
                    break;
                rest.remove_prefix(comma + 1);
            }
            continue;
        }
        std::vector<std::string_view>* list = argument == "-Xclang"          ? &xclang
                                              : argument == "-Xpreprocessor" ? &preprocessor
                                              : argument == "-Xanalyzer"     ? &analyzer
                                                                             : nullptr;
        if (list != nullptr) {
            if (last)
                return unpaired(argument);
            list->push_back(arguments[++i]);
            continue;
        }
        if (argument.starts_with("-Xarch_") || argument == "-Xopenmp-target" || argument.starts_with("-Xopenmp-target=") ||
            argument.starts_with("-Xoffload-compiler")) {
            if (last)
                return unpaired(argument);
            const std::string_view forwarded = arguments[++i];
            scan.forwarded = scan.forwarded || forwarded.starts_with("-Xclang") || forwarded.starts_with("-Wp,") || forwarded == "-Xpreprocessor" ||
                             forwarded == "-Xanalyzer";
            if (auto checked = scanCodeLoads(arguments.subspan(i, 1), scan); !checked)
                return checked;
            continue;
        }
        for (const LoadOption& option : loadOptions) {
            const bool separate = argument == option.name && option.form != LoadForm::joined;
            const bool joined = option.form != LoadForm::separate && argument.starts_with(option.name) &&
                                (option.form == LoadForm::joined || argument.size() > option.name.size());
            if (!separate && !joined)
                continue;
            if (separate && last)
                return unpaired(argument);
            const std::string_view value = separate ? arguments[i + 1] : argument.substr(option.name.size());
            const std::string written = separate ? std::string(argument).append(" ").append(value) : std::string(argument);
            if (option.value == LoadValue::config)
                return std::unexpected("configuration files are not supported; put their arguments in compile_commands.json: " + written);
            scan.load = scan.load || option.name == "-load";
            if (namesAnotherMachine(value))
                return std::unexpected("argument that loads code from another machine or a device is not passed: " + written);
            if (loadsFromInside(value, scan.directory, scan.top))
                return std::unexpected("argument that loads code from inside the repository is not passed: " + written);
            break;
        }
    }
    for (const std::vector<std::string_view>* list : { &xclang, &preprocessor, &analyzer, &passThrough })
        if (!list->empty())
            if (auto checked = scanCodeLoads(*list, scan); !checked)
                return checked;
    return {};
}

} // namespace

std::expected<void, std::string> checkCodeLoads(std::span<const std::string> expanded, const CompileCommand& command)
{
    std::vector<std::string_view> arguments;
    for (std::size_t i = 1; i < expanded.size() && expanded[i] != "--"; ++i)
        arguments.emplace_back(expanded[i]);
    CodeLoadScan scan{ command.directory, command.top };
    if (auto checked = scanCodeLoads(arguments, scan); !checked)
        return checked;
    if (scan.load && scan.forwarded)
        return std::unexpected("-load with -cc1 arguments forwarded to an offload compile is not passed: forge cannot tell which argument it loads");
    return {};
}

std::expected<void, std::string> checkCompilerPath(const CompileCommand& command)
{
    if (command.arguments.empty())
        return {};
    const std::string_view compiler = command.arguments.front();
    // A bare name has no directory: clang searches none for its configuration (llvm's
    // `ExpansionContext::findConfigFile` skips an empty directory).
    if (compiler.find_first_of("/\\") == std::string_view::npos)
        return {};
    if (namesAnotherMachine(compiler) || loadsFromInside(compiler, command.directory, command.top))
        return std::unexpected("compiler inside the repository or on another machine is not given to clang-tidy, which reads configuration files and runs programs from its directory: " +
                               std::string(compiler));
    return {};
}

std::expected<StrippedCompileArgs, std::string> stripCompileOutputArgs(const CompileCommand& command,
                                                                       bool stripOptRemarks)
{
    auto expanded = expandResponseFiles(command, ResponseFileRule::driver);
    if (!expanded)
        return std::unexpected(expanded.error());
    if (auto checked = checkCodeLoads(*expanded, command); !checked)
        return std::unexpected(checked.error());
    StrippedCompileArgs stripped;
    stripped.clStyle = isClStyle(command);
    std::size_t end = expanded->size();

    for (std::size_t i = 1; i < end; ++i) {
        const std::string spelled = slashedOpenMp((*expanded)[i], stripped.clStyle);
        std::string_view original = spelled;
        if (original == "--") {
            end = i;
            break;
        }
        std::string_view arg = original;
        // clang-cl reads a bare -MD, -MDd, -MT, -MTd or -LDd as the runtime library (the spelling
        // CMake writes; -MD defines `_DLL`), takes no value after it, and ignores the other bare -M
        // options; only the /clang: spelling reaches the dependency-file options (clang-cl 23.1.1,
        // `clang-cl -###`). So in a clang-cl command an -M option is one only with /clang:.
        bool dependencySpelling = !stripped.clStyle;
        if (stripped.clStyle && arg.starts_with("/clang:")) {
            arg.remove_prefix(7);
            dependencySpelling = true;
        }
        const bool dependencyValue = dependencySpelling && (arg == "-MF" || arg == "-MT" || arg == "-MQ" || arg == "-MJ");
        const bool takesValue = arg == "-o" || dependencyValue || arg == "-serialize-diagnostics" ||
                                (stripped.clStyle && (arg == "/Fo" || arg == "/Fe" || arg == "/Fd" || arg == "/Fa" || arg == "/FA"));
        if (takesValue) {
            ++i;
            if (i == end || (*expanded)[i] == "--")
                return std::unexpected(std::string(arg) + " is missing its value in compile_commands.json");
            continue;
        }
        const bool dependencyFlag = dependencySpelling &&
                                    (arg == "-M" || arg == "-MM" || arg == "-MD" || arg == "-MMD" || arg == "-MP" ||
                                     arg == "-MG" || arg.starts_with("-MF") || arg.starts_with("-MT") ||
                                     arg.starts_with("-MQ") || arg.starts_with("-MJ"));
        if (arg == "-c" || arg == "-S" || arg == "-E" || arg == "-fsyntax-only" || arg.starts_with("-o") ||
            dependencyFlag || arg.starts_with("-serialize-diagnostics=") ||
            arg.starts_with("-save-temps") || arg.starts_with("--save-temps") ||
            arg.starts_with("-ftime-trace") ||
            (stripOptRemarks && (arg.starts_with("-fsave-optimization-record") ||
                                 arg == "-fno-save-optimization-record" ||
                                 arg.starts_with("-foptimization-record-"))) ||
            (stripped.clStyle && (arg == "/c" || arg == "/Zs" || arg == "/E" || arg == "/EP" ||
                                  arg.starts_with("/Fo") || arg.starts_with("/Fe") || arg.starts_with("/Fd") ||
                                  arg.starts_with("/FA") || arg.starts_with("/Fa")))) {
            continue;
        }
        if ((stripped.clStyle && (arg == "/O1" || arg == "/O2" || arg == "/Ox" || arg == "/Od")) ||
            (arg.starts_with("-O") && !arg.starts_with("-ObjC"))) {
            stripped.hasOptLevel = true;
        }
        stripped.arguments.emplace_back(original);
    }
    stripped.tail.assign(std::make_move_iterator(expanded->begin() + static_cast<std::ptrdiff_t>(end)), std::make_move_iterator(expanded->end()));
    // The unit's file last, as a build writes it, goes after what forge adds: clang then reads it
    // as an input whatever the argument before it takes, and the file stands for any other in the
    // compile's key (`ClangJobPlans`). One clang would read as an option or a response file stays.
    if (stripped.tail.empty() && !stripped.arguments.empty()) {
        const std::string_view last = stripped.arguments.back();
        const bool plain = !last.starts_with('-') && !last.starts_with('@') && !(stripped.clStyle && last.starts_with('/'));
        if (plain && namesFile(last, command.file, command.directory)) {
            stripped.tail.push_back(std::move(stripped.arguments.back()));
            stripped.arguments.pop_back();
        }
    }
    return stripped;
}

std::expected<std::vector<std::string>, std::string> unitCompileArguments(const CompileCommand& command, UnitOutput kind, UnitFlags flags,
                                                                          std::span<const std::string> extra, std::string_view output,
                                                                          std::string_view dependencyFile)
{
    auto stripped = stripCompileOutputArgs(command, flags != UnitFlags::asBuilt);
    if (!stripped)
        return std::unexpected(stripped.error());
    std::vector<std::string> result = std::move(stripped->arguments);
    const bool cl = stripped->clStyle;
    auto clang = [&](std::string_view flag) { result.push_back((cl ? "/clang:" : "") + std::string(flag)); };
    if (kind == UnitOutput::textIr)
        clang("-S");
    else
        result.push_back(cl ? "/c" : "-c");
    if (kind != UnitOutput::object)
        clang("-emit-llvm");
    if (flags == UnitFlags::analysisAtO2 || (flags == UnitFlags::analysis && !stripped->hasOptLevel))
        result.push_back(cl ? "/O2" : "-O2");
    if (flags != UnitFlags::asBuilt)
        clang("-gline-tables-only");
    for (const std::string& flag : extra)
        clang(flag);
    if (!dependencyFile.empty()) {
        clang("-MD");
        if (cl)
            result.push_back("/clang:-MF" + std::string(dependencyFile));
        else
            result.insert(result.end(), { "-MF", std::string(dependencyFile) });
    }
    if (cl)
        result.push_back("/Fo" + std::string(output));
    else
        result.insert(result.end(), { "-o", std::string(output) });
    result.insert(result.end(), stripped->tail.begin(), stripped->tail.end());
    return result;
}

std::vector<std::string> irStageArguments(std::span<const std::string> flags, bool clStyle, bool backEnd,
                                          std::span<const std::string> extra, std::string_view input, std::string_view output)
{
    std::vector<std::string> arguments{ "--no-default-config" };
    auto clang = [&](std::string_view flag) { arguments.push_back((clStyle ? "/clang:" : "") + std::string(flag)); };
    arguments.insert(arguments.end(), flags.begin(), flags.end());
    if (backEnd)
        arguments.insert(arguments.end(), { "-Xclang", "-disable-llvm-passes" });
    clang("-S");
    if (!backEnd)
        clang("-emit-llvm");
    for (const std::string& flag : extra)
        clang(flag);
    arguments.emplace_back(input);
    // clang-cl names an assembly file with /Fa and an IR file, as an object, with /Fo.
    if (clStyle)
        arguments.push_back((backEnd ? "/Fa" : "/Fo") + std::string(output));
    else
        arguments.insert(arguments.end(), { "-o", std::string(output) });
    return arguments;
}

int optCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto fail = [&](std::string_view msg) {
        say(err, "forge opt: ");
        say(err, msg);
        say(err, "\n");
        return 2;
    };

    auto opts = parseOptArgs(args);
    if (!opts)
        return fail(opts.error());
    if (opts->help) {
        sayHelp(out, optHelp());
        return 0;
    }

    auto position = compileTargetPosition(opts->targets);
    if (!position)
        return fail(position.error());
    const auto& root = position->root;
    auto database = readDatabaseUnits(root, opts->targets.compileCommands);
    if (!database)
        return fail(database.error());
    auto selected = selectCompileUnits(*database, *position, opts->targets, "forge opt", err);
    if (!selected)
        return fail(selected.error());
    std::optional<MachineModel> machine;
    if (opts->machine) {
        auto text = readFile(*opts->machine);
        if (!text)
            return fail(text.error());
        auto model = readMachineModel(*text);
        if (!model)
            return fail(*opts->machine + ": " + model.error());
        machine = std::move(*model);
    }
    std::optional<std::vector<ProfiledFunction>> profile;
    if (opts->profile) {
        auto text = readFile(*opts->profile);
        if (!text)
            return fail(text.error());
        auto read = readProfile(*text);
        if (!read)
            return fail(*opts->profile + ": " + read.error());
        profile = std::move(*read);
    }

    std::string whatIfFile;
    bool whatIfDone = false;
    if (opts->whatIf) {
        std::error_code ec;
        whatIfFile = reportPath(opts->whatIf->first, pathToUtf8(std::filesystem::current_path(ec)), root);
    }

    OptReport report;
    report.units = selected->size();
    if (profile)
        report.leftOut = 0;
    std::vector<LoopReport> loops;
    if (selected->empty()) {
        say(err, "forge opt: no matching translation units\n");
    } else {
        auto tempDir = createTempDirectory("forge-opt");
        if (!tempDir)
            return fail(tempDir.error());
        const auto yaml = tempDir->path / "unit.opt.yaml";
        const std::string objPath = pathToUtf8(tempDir->path / "unit.obj");
        const std::string yamlPath = pathToUtf8(yaml);

        PinnedClangs drivers;
        for (std::size_t i = 0; i < selected->size(); ++i) {
            const auto& unit = *(*selected)[i];
            say(err, "forge opt: [" + std::to_string(i + 1) + "/" + std::to_string(selected->size()) + "] " + unit.file + "\n");
            auto driver = drivers.find(unit.command);
            if (!driver)
                return fail(driver.error());
            if (opts->loops) {
                auto staged = compileStaged(*driver, unit.command, tempDir->path);
                if (!staged)
                    return fail(staged.error());
                auto module = readIrModule(staged->optimized);
                if (!module)
                    return fail(unit.file + ": " + module.error());
                auto versions = loopVersions(*module);
                if (!versions)
                    return fail(unit.file + ": " + versions.error());
                if (machine)
                    boundVersions(*versions, *module, readAssembly(staged->assembly), *machine);
                // Each function's self samples in the profile, and the names of those with some.
                std::vector<long long> samples(module->functions.size(), 0);
                std::set<std::string, std::less<>> sampled;
                if (profile)
                    for (std::size_t f = 0; f < module->functions.size(); ++f)
                        if ((samples[f] = functionSamples(module->functions[f], *profile)) > 0)
                            sampled.insert(module->functions[f].name);
                auto names = definedNames(staged->frontEnd);
                if (!names)
                    return fail(unit.file + ": " + names.error());
                for (LoopVersion& version : *versions)
                    if (auto found = names->find(version.functionName); found != names->end())
                        version.qualifiedName = found->second;
                for (OptRemark& remark : staged->remarks)
                    if (auto found = names->find(remark.function); found != names->end())
                        remark.qualifiedName = found->second;
                locateRemarks(staged->remarks, unit.command.directory, root);
                for (LoopReport& loop : sourceLoops(*module, std::move(*versions), staged->remarks, unit.command.directory, root)) {
                    std::set<std::size_t> functions;
                    for (const LoopVersion& version : loop.versions)
                        if (functions.insert(version.function).second)
                            loop.samples += samples[version.function];
                    if (opts->whatIf && !whatIfDone && loop.file == whatIfFile && loop.line == opts->whatIf->second) {
                        say(err, "forge opt: what if, at " + loop.file + ":" + std::to_string(loop.line) + "\n");
                        auto matches = [&](const IrLocation& location) {
                            return location.line == opts->whatIf->second && !location.file.empty() &&
                                   reportPath(location.file, unit.command.directory, root) == whatIfFile;
                        };
                        auto variants = whatIfVariants(*driver, unit.command, *staged, *module, loop.versions, matches, machine ? &*machine : nullptr, tempDir->path);
                        if (!variants)
                            return fail(unit.file + ": what if at line " + std::to_string(loop.line) + ": " + variants.error());
                        loop.whatIf = std::move(*variants);
                        whatIfDone = true;
                    }
                    loops.push_back(std::move(loop));
                }
                appendOptRemarks(report, std::move(staged->remarks), opts->passFilter, opts->missedOnly, profile ? &sampled : nullptr);
                continue;
            }
            auto compileArgs = optCompileArguments(unit.command, objPath, yamlPath);
            if (!compileArgs)
                return fail(unit.file + ": " + compileArgs.error());
            if (auto jobs = checkClangJobs(*driver, *compileArgs, unit.command, UnitOutput::object, std::array<std::string_view, 2>{ objPath, yamlPath }); !jobs)
                return fail(unit.file + ": " + jobs.error());
            auto compiled = runProcess(*driver, *compileArgs, "", unit.command.directory);
            if (!compiled)
                return fail(unit.file + ": " + compiled.error());
            if (compiled->exitCode != 0)
                return fail(unit.file + ": " + firstErrorLine(compiled->err.empty() ? compiled->out : compiled->err));

            std::error_code ec;
            if (std::filesystem::exists(yaml, ec)) {
                auto yamlBytes = readFile(yamlPath);
                if (!yamlBytes)
                    return fail(yamlBytes.error());
                std::vector<OptRemark> remarks = parseOptYaml(*yamlBytes);
                locateRemarks(remarks, unit.command.directory, root);
                appendOptRemarks(report, std::move(remarks), opts->passFilter, opts->missedOnly);
                std::filesystem::remove(yaml, ec);
            }
            if (ec)
                return fail(yamlPath + ": " + ec.message());
        }
    }

    if (opts->whatIf && !whatIfDone) {
        std::string lines;
        for (const LoopReport& loop : loops)
            if (loop.file == whatIfFile)
                lines += (lines.empty() ? "" : ", ") + std::to_string(loop.line);
        return fail("no loop at " + whatIfFile + ":" + std::to_string(opts->whatIf->second) + " in the selected units" +
                    (lines.empty() ? std::string(" (none in that file)") : "; loops there start at lines " + lines));
    }

    if (profile) {
        // Only the loops of sampled functions, the most sampled first.
        std::erase_if(loops, [](const LoopReport& loop) { return loop.samples == 0; });
        std::ranges::stable_sort(loops, std::greater<>(), &LoopReport::samples);
        if (loops.empty())
            say(err, "forge opt: no loop is in a function the profile sampled\n");
    }

    const std::vector<LoopReport>* loopReport = opts->loops ? &loops : nullptr;
    if (opts->text)
        say(out, formatOptText(report, loopReport));
    else
        say(out, formatOptJson(report, loopReport) + "\n");
    return 0;
}

#ifdef FORGE_TESTS
int runOptTests()
{
    int checks = 0;
    int failures = 0;
    auto check = [&](bool cond, const char* expr, int line) {
        ++checks;
        if (!cond) {
            ++failures;
            std::fprintf(stderr, "opt.cpp:%d: check failed: %s\n", line, expr);
        }
    };
#define OPT_CHECK(cond) check((cond), #cond, __LINE__)

    // 1. YAML remark parsing for !Missed, !Passed, and !Analysis.
    {
        constexpr std::string_view sampleYaml =
            "--- !Missed\n"
            "Pass:            inline\n"
            "Name:            NoDefinition\n"
            "DebugLoc:        { File: 'C:\\src\\foo.cpp', \n"
            "                   Line: 42, Column: 15 }\n"
            "Function:        caller\n"
            "Args:\n"
            "  - String:          ''''\n"
            "  - Callee:          helper\n"
            "    DebugLoc:        { File: 'C:\\src\\foo.h', Line: 10, Column: 0 }\n"
            "  - String:          ''' will not be inlined into '''\n"
            "  - Caller:          caller\n"
            "  - String:          ''' because its definition is unavailable'\n"
            "...\n"
            "--- !Passed\n"
            "Pass:            loop-vectorize\n"
            "Name:            Vectorized\n"
            "DebugLoc:        { File: 'src/bar.cpp', Line: 100, Column: 5 }\n"
            "Function:        sum_array\n"
            "Args:\n"
            "  - String:          'vectorized loop (vectorization width: '\n"
            "  - VectorizationFactor: '4'\n"
            "  - String:          ', interleaved count: '\n"
            "  - InterleaveCount: '2'\n"
            "  - String:          ')'\n"
            "...\n"
            "--- !Analysis\n"
            "Pass:            gvn\n"
            "Name:            LoadClobbered\n"
            "Function:        compute\n"
            "Args:\n"
            "  - String:          'load not eliminated'\n"
            "...\n";

        std::vector<OptRemark> parsed = parseOptYaml(sampleYaml);
        OPT_CHECK(parsed.size() == 3);
        if (parsed.size() == 3) {
            OPT_CHECK(parsed[0].kind == "missed");
            OPT_CHECK(parsed[0].pass == "inline");
            OPT_CHECK(parsed[0].name == "NoDefinition");
            OPT_CHECK(parsed[0].function == "caller");
            OPT_CHECK(parsed[0].file == "C:/src/foo.cpp");
            OPT_CHECK(parsed[0].line == 42);
            OPT_CHECK(parsed[0].column == 15);
            OPT_CHECK(parsed[0].reason == "'helper' will not be inlined into 'caller' because its definition is unavailable");

            OPT_CHECK(parsed[1].kind == "passed");
            OPT_CHECK(parsed[1].pass == "loop-vectorize");
            OPT_CHECK(parsed[1].name == "Vectorized");
            OPT_CHECK(parsed[1].function == "sum_array");
            OPT_CHECK(parsed[1].file == "src/bar.cpp");
            OPT_CHECK(parsed[1].line == 100);
            OPT_CHECK(parsed[1].column == 5);
            OPT_CHECK(parsed[1].reason == "vectorized loop (vectorization width: 4, interleaved count: 2)");

            OPT_CHECK(parsed[2].kind == "analysis");
            OPT_CHECK(parsed[2].pass == "gvn");
            OPT_CHECK(parsed[2].file.empty());
            OPT_CHECK(parsed[2].line == 0);
            OPT_CHECK(parsed[2].column == 0);
            OPT_CHECK(parsed[2].reason == "load not eliminated");
        }

        // 2. --pass filtering and --missed-only vs --all-remarks + JSON structure.
        OptReport missedInline{ 2, {}, {}, {} };
        appendOptRemarks(missedInline, parsed, std::string("inline"), true);
        OPT_CHECK(missedInline.units == 2);
        OPT_CHECK(missedInline.remarks.size() == 1);
        OPT_CHECK(missedInline.summary.missed == 1);
        OPT_CHECK(missedInline.summary.passed == 0);
        OPT_CHECK(missedInline.summary.analysis == 0);

        OptReport allAll;
        appendOptRemarks(allAll, parsed, std::nullopt, false);
        OPT_CHECK(allAll.remarks.size() == 3);
        OPT_CHECK(allAll.summary.missed == 1);
        OPT_CHECK(allAll.summary.passed == 1);
        OPT_CHECK(allAll.summary.analysis == 1);

        OptReport missedOnlyAll;
        appendOptRemarks(missedOnlyAll, std::move(parsed), std::nullopt, true);
        OPT_CHECK(missedOnlyAll.remarks.size() == 1);
        OPT_CHECK(missedOnlyAll.summary.missed == 1);
        OPT_CHECK(missedOnlyAll.summary.passed == 1);
        OPT_CHECK(missedOnlyAll.summary.analysis == 1);

        std::string jsonText = formatOptJson(missedInline, nullptr);
        auto json = parseJson(jsonText);
        OPT_CHECK(json.has_value());
        if (json) {
            const JsonValue* unitsVal = json->get("units");
            const JsonValue* remarksVal = json->get("remarks");
            const JsonValue* summaryVal = json->get("summary");
            OPT_CHECK(unitsVal && unitsVal->intVal == 2);
            OPT_CHECK(remarksVal && remarksVal->arrVal.size() == 1);
            OPT_CHECK(summaryVal && summaryVal->get("missed") && summaryVal->get("missed")->intVal == 1);
        }
    }

    // 3. Option parsing.
    {
        auto def = parseOptArgs(std::vector<std::string_view>{});
        OPT_CHECK(def && def->missedOnly && !def->text);

        auto allPass = parseOptArgs(std::vector<std::string_view>{ "--all", "--all-remarks", "--pass", "gvn", "--text" });
        OPT_CHECK(allPass.has_value() && allPass->targets.all && !allPass->missedOnly &&
                  allPass->passFilter == "gvn" && allPass->text);

        auto base = parseOptArgs(std::vector<std::string_view>{ "--base", "main", "--missed-only" });
        OPT_CHECK(base.has_value() && base->targets.base == "main" && base->missedOnly);

        auto paths = parseOptArgs(std::vector<std::string_view>{ "toolkit/du.cpp", "toolkit/opt.cpp" });
        OPT_CHECK(paths.has_value() && paths->targets.paths.size() == 2);

        auto conflict = parseOptArgs(std::vector<std::string_view>{ "--all", "--changed" });
        OPT_CHECK(!conflict.has_value());
        OPT_CHECK(!parseOptArgs(std::array<std::string_view, 2>{ "--all-remarks", "--missed-only" }));

        auto missingPass = parseOptArgs(std::vector<std::string_view>{ "--pass" });
        OPT_CHECK(!missingPass.has_value());

        auto unknown = parseOptArgs(std::vector<std::string_view>{ "--bogus" });
        OPT_CHECK(!unknown.has_value());

        // --what-if splits at the last colon, so a drive letter stays in the file, and selects that
        // file's unit when nothing else is named; a line must be a positive number.
        auto whatIf = parseOptArgs(std::vector<std::string_view>{ "--what-if", "C:/src/k.c:12" });
        OPT_CHECK(whatIf && whatIf->loops && whatIf->whatIf && whatIf->whatIf->first == "C:/src/k.c" && whatIf->whatIf->second == 12 &&
                  whatIf->targets.paths == std::vector<std::string>{ "C:/src/k.c" });
        auto whatIfAll = parseOptArgs(std::vector<std::string_view>{ "--what-if", "k.c:3", "--all" });
        OPT_CHECK(whatIfAll && whatIfAll->targets.all && whatIfAll->targets.paths.empty());
        for (std::string_view bad : { "k.c", "k.c:0", "k.c:-2", "k.c:4x", ":4" })
            OPT_CHECK(!parseOptArgs(std::vector<std::string_view>{ "--what-if", bad }));
        auto profile = parseOptArgs(std::vector<std::string_view>{ "--profile", "cpu.json" });
        OPT_CHECK(profile && profile->loops && profile->profile == "cpu.json");
        OPT_CHECK(!parseOptArgs(std::vector<std::string_view>{ "--profile" }) && !parseOptArgs(std::vector<std::string_view>{ "--profile", "--text" }));
    }

    // 4. --help via optCommand.
    {
        std::string outStr, errStr;
        auto writeStr = [](void* ctx, std::string_view text) { static_cast<std::string*>(ctx)->append(text); };
        Sink out{ &outStr, writeStr, false };
        Sink err{ &errStr, writeStr, false };
        int code = optCommand(std::vector<std::string_view>{ "--help" }, out, err);
        OPT_CHECK(code == 0 && errStr.empty() && outStr.starts_with("usage: forge opt"));
    }

    // 5. clang-cl's -openmp survives the output strip; /clang:-openmp is -o with the file `penmp`.
    {
        auto cl = optCompileArguments(CompileCommand{ "C:/b", "a.c", { "clang-cl", "-openmp", "/clang:-openmp", "/c", "a.c" } }, "a.obj", "a.yaml");
        OPT_CHECK(cl && std::ranges::count(*cl, std::string("/openmp")) == 1 && std::ranges::count(*cl, std::string("/clang:-openmp")) == 0);
        // A clang-cl command keeps its bare runtime-library options, and -MT takes no value; a
        // clang command drops the same spellings as dependency-file options.
        using Strings = std::vector<std::string>;
        auto runtime = stripCompileOutputArgs(CompileCommand{ "C:/b", "a.c", { "clang-cl", "-MT", "-DFOO", "-MTd", "-MD", "/clang:-MD", "/clang:-MF", "/clang:x.d", "/c", "a.c" } });
        OPT_CHECK(runtime && runtime->arguments == Strings({ "-MT", "-DFOO", "-MTd", "-MD" }) && runtime->tail == Strings({ "a.c" }));
        auto dependencies = stripCompileOutputArgs(CompileCommand{ "/b", "a.c", { "clang", "-MT", "target", "-MD", "-MF", "x.d", "-DFOO", "-c", "a.c" } });
        OPT_CHECK(dependencies && dependencies->arguments == Strings({ "-DFOO" }) && dependencies->tail == Strings({ "a.c" }));
    }

    // 6. Natural loops, their nesting, cycles and trip counts, on hand-written IR: a sum over a
    // 16-element row nested in a loop to `n`, a vector body, a pointer chase, and a cycle with two
    // entries, which no block dominates and so is no loop.
    {
        constexpr std::string_view ir = "define float @nest(ptr %a, i64 %n) !dbg !3 {\n"
                                        "entry:\n"
                                        "  br label %outer\n"
                                        "outer:\n"
                                        "  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]\n"
                                        "  %s = phi float [ 0.0, %entry ], [ %t.next, %latch ]\n"
                                        "  br label %inner\n"
                                        "inner:\n"
                                        "  %j = phi i64 [ 0, %outer ], [ %j.next, %inner ]\n"
                                        "  %t = phi float [ %s, %outer ], [ %t.next, %inner ]\n"
                                        "  %p = getelementptr float, ptr %a, i64 %j\n"
                                        "  %x = load float, ptr %p, align 4\n"
                                        "  %t.next = fadd float %t, %x, !dbg !6\n"
                                        "  %j.next = add nuw nsw i64 %j, 1\n"
                                        "  %jd = icmp eq i64 %j.next, 16\n"
                                        "  br i1 %jd, label %latch, label %inner, !llvm.loop !7\n"
                                        "latch:\n"
                                        "  %i.next = add i64 %i, 1\n"
                                        "  %id = icmp ult i64 %i.next, %n\n"
                                        "  br i1 %id, label %outer, label %exit, !llvm.loop !9\n"
                                        "exit:\n"
                                        "  ret float %t.next\n"
                                        "}\n"
                                        "define void @vector(ptr %a, i32 %count) {\n"
                                        "entry:\n"
                                        "  %wide = zext nneg i32 %count to i64\n"
                                        "  %n = and i64 %wide, 4294967288\n"
                                        "  br label %body\n"
                                        "body:\n"
                                        "  %index = phi i64 [ 0, %entry ], [ %index.next, %body ]\n"
                                        "  %ind = phi <4 x i32> [ <i32 0, i32 1, i32 2, i32 3>, %entry ], [ %ind.next, %body ]\n"
                                        "  %acc = phi <4 x float> [ zeroinitializer, %entry ], [ %acc.next, %body ]\n"
                                        "  %p = getelementptr float, ptr %a, i64 %index\n"
                                        "  %v = load <4 x float>, ptr %p, align 4\n"
                                        "  %acc.next = fadd reassoc <4 x float> %acc, %v\n"
                                        "  %ind.next = add <4 x i32> %ind, splat (i32 4)\n"
                                        "  %index.next = add nuw i64 %index, 8\n"
                                        "  %done = icmp eq i64 %index.next, %n\n"
                                        "  br i1 %done, label %exit, label %body\n"
                                        "exit:\n"
                                        "  ret void\n"
                                        "}\n"
                                        "define i64 @chase(ptr %p) {\n"
                                        "entry:\n"
                                        "  br label %loop\n"
                                        "loop:\n"
                                        "  %q = phi ptr [ %p, %entry ], [ %next, %loop ]\n"
                                        "  %c = phi i64 [ 0, %entry ], [ %c.next, %loop ]\n"
                                        "  %next = load ptr, ptr %q, align 8\n"
                                        "  %c.next = add i64 %c, 1\n"
                                        "  %done = icmp eq ptr %next, null\n"
                                        "  br i1 %done, label %exit, label %loop\n"
                                        "exit:\n"
                                        "  ret i64 %c.next\n"
                                        "}\n"
                                        "define void @triangle(i64 %n) {\n"
                                        "entry:\n"
                                        "  br label %outer\n"
                                        "outer:\n"
                                        "  %i = phi i64 [ 1, %entry ], [ %i.next, %latch ]\n"
                                        "  br label %inner\n"
                                        "inner:\n"
                                        "  %j = phi i64 [ 0, %outer ], [ %j.next, %inner ]\n"
                                        "  %j.next = add nuw i64 %j, 1\n"
                                        "  %jd = icmp eq i64 %j.next, %i\n"
                                        "  br i1 %jd, label %latch, label %inner\n"
                                        "latch:\n"
                                        "  %i.next = add i64 %i, 1\n"
                                        "  %id = icmp ult i64 %i.next, %n\n"
                                        "  br i1 %id, label %outer, label %exit\n"
                                        "exit:\n"
                                        "  ret void\n"
                                        "}\n"
                                        "define void @tangle(i1 %c) {\n"
                                        "entry:\n"
                                        "  br i1 %c, label %a, label %b\n"
                                        "a:\n"
                                        "  br label %b\n"
                                        "b:\n"
                                        "  br label %a\n"
                                        "}\n"
                                        "!1 = !DIFile(filename: \"k.c\", directory: \"/src\")\n"
                                        "!3 = distinct !DISubprogram(name: \"nest\", scope: !1, file: !1, line: 1)\n"
                                        "!6 = !DILocation(line: 5, column: 13, scope: !3)\n"
                                        "!7 = distinct !{!7, !8}\n"
                                        "!8 = !DILocation(line: 4, column: 9, scope: !3)\n"
                                        "!9 = distinct !{!9, !10, !11}\n"
                                        "!10 = !DILocation(line: 3, column: 5, scope: !3)\n"
                                        "!11 = !{!\"llvm.loop.mustprogress\"}\n";
        auto module = readIrModule(ir);
        OPT_CHECK(module.has_value());
        std::vector<LoopVersion> versions;
        if (auto found = module ? loopVersions(*module) : std::unexpected(module.error()); found)
            versions = std::move(*found);
        OPT_CHECK(versions.size() == 6);
        auto find = [&](std::string_view function, int depth) -> const LoopVersion* {
            for (const LoopVersion& version : versions)
                if (version.functionName == function && version.loop.depth == depth)
                    return &version;
            return nullptr;
        };
        auto cycle = [](const LoopVersion* version, std::string_view kind) -> const LoopCycle* {
            if (version != nullptr)
                for (const LoopCycle& c : version->cycles)
                    if (c.kind == kind)
                        return &c;
            return nullptr;
        };
        const LoopVersion* outer = find("nest", 1);
        const LoopVersion* inner = find("nest", 2);
        OPT_CHECK(outer && outer->loop.blocks == std::vector<std::size_t>({ 1, 2, 3 }) && outer->loop.latches == std::vector<std::size_t>{ 3 } && outer->own == std::vector<std::size_t>({ 1, 3 }));
        OPT_CHECK(outer && outer->location.line == 3 && outer->location.column == 5 && outer->properties == std::vector<std::string>{ "llvm.loop.mustprogress" });
        OPT_CHECK(outer && outer->tripCount && !outer->tripCount->constant && outer->tripCount->bound == "%n" && outer->tripCount->parameter == "%n" && outer->step == 1);
        OPT_CHECK(outer && outer->cycles.size() == 2 && cycle(outer, "induction") && cycle(outer, "induction")->step == 1);
        const LoopCycle* sum = cycle(outer, "reduction");
        OPT_CHECK(sum && sum->throughInnerLoop && sum->members.size() == 3 && sum->line == 5);
        OPT_CHECK(inner && inner->loop.parent == 0 && inner->loop.blocks == std::vector<std::size_t>{ 2 } && inner->location.line == 4);
        OPT_CHECK(inner && inner->tripCount && inner->tripCount->constant == 16 && inner->tripCount->parameter.empty());
        const LoopCycle* row = cycle(inner, "reduction");
        const std::map<std::string, int> addAndPhi{ { "fadd", 1 }, { "phi", 1 } };
        OPT_CHECK(row && !row->throughInnerLoop && row->operations == addAndPhi && row->line == 5);

        const LoopVersion* vector = find("vector", 1);
        OPT_CHECK(vector && vector->vectorWidth == 4 && vector->step == 8 && vector->tripCount && vector->tripCount->parameter == "%count");
        OPT_CHECK(vector && vector->cycles.size() == 3 && std::ranges::count(vector->cycles, std::string("induction"), &LoopCycle::kind) == 2 && cycle(vector, "reduction"));

        const LoopVersion* chase = find("chase", 1);
        OPT_CHECK(chase && cycle(chase, "memory") && cycle(chase, "induction") && !chase->tripCount && chase->location.line == 0);
        // The inner loop runs to the outer loop's induction, which no parameter gives.
        const LoopVersion* toOuter = find("triangle", 2);
        OPT_CHECK(toOuter && toOuter->tripCount && toOuter->tripCount->bound == "%i" && toOuter->tripCount->parameter.empty() && !toOuter->tripCount->constant);
        OPT_CHECK(!find("tangle", 1));
    }

    // 7. Bounds from a machine file, derived by hand for a dot product unrolled twice: one sum
    // through two fmuladds (without `+fma` each is an fmul feeding an fadd, and the sum enters
    // through the addend: 2 x 4.25 = 8.5 cycles per iteration; with `+fma`, 2 x 5 = 10). Little's
    // law: ceil(4.25 x 2) = 9 and ceil(5 x 2) = 10 chains keep the units busy; there is 1.
    {
        constexpr std::string_view machineText =
            R"({"schema":"forge-machine-1","ops":{"fadd.scalar":{"latency":4.25,"perCycle":2},"fmul.scalar":{"latency":4,"perCycle":2},)"
            R"("fma.scalar":{"latency":5,"perCycle":2},"iadd.scalar":{"latency":1,"perCycle":4}},)"
            R"("caches":[{"level":1,"kind":"data","bytes":49152,"latencyCycles":5,"readBytesPerCycle":64}]})";
        auto machine = readMachineModel(machineText);
        OPT_CHECK(machine.has_value());
        std::string ir;
        for (std::string_view name : { "dot", "dotFma" })
            ir += "define float @" + std::string(name) + "(ptr %x, ptr %y, i64 %n) " + (name == "dot" ? "#0" : "#1") +
                  " {\n"
                  "entry:\n"
                  "  br label %loop\n"
                  "loop:\n"
                  "  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]\n"
                  "  %s = phi float [ 0.0, %entry ], [ %s2, %loop ]\n"
                  "  %px = getelementptr float, ptr %x, i64 %i\n"
                  "  %py = getelementptr float, ptr %y, i64 %i\n"
                  "  %a0 = load float, ptr %px, align 4\n"
                  "  %b0 = load float, ptr %py, align 4\n"
                  "  %s1 = call float @llvm.fmuladd.f32(float %a0, float %b0, float %s)\n"
                  "  %px1 = getelementptr i8, ptr %px, i64 4\n"
                  "  %py1 = getelementptr i8, ptr %py, i64 4\n"
                  "  %a1 = load float, ptr %px1, align 4\n"
                  "  %b1 = load float, ptr %py1, align 4\n"
                  "  %s2 = call float @llvm.fmuladd.f32(float %a1, float %b1, float %s1)\n"
                  "  %i.next = add nuw i64 %i, 2\n"
                  "  %done = icmp eq i64 %i.next, %n\n"
                  "  br i1 %done, label %exit, label %loop\n"
                  "exit:\n"
                  "  ret float %s2\n"
                  "}\n";
        // y = y*c + x[i] carries y through a multiplicand: a linear recurrence, no reduction,
        // though its other operands vary as a reduction's do; the path waits for the fmul and the
        // fadd, 4 + 4.25 = 8.25.
        ir += "define float @filter(ptr %x, float %c, i64 %n) #0 {\n"
              "entry:\n"
              "  br label %loop\n"
              "loop:\n"
              "  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]\n"
              "  %y = phi float [ 0.0, %entry ], [ %y1, %loop ]\n"
              "  %px = getelementptr float, ptr %x, i64 %i\n"
              "  %xi = load float, ptr %px, align 4\n"
              "  %y1 = call float @llvm.fmuladd.f32(float %y, float %c, float %xi)\n"
              "  %i.next = add nuw i64 %i, 1\n"
              "  %done = icmp eq i64 %i.next, %n\n"
              "  br i1 %done, label %exit, label %loop\n"
              "exit:\n"
              "  ret float %y1\n"
              "}\n"
              "declare float @llvm.fmuladd.f32(float, float, float)\n"
              "attributes #0 = { \"target-features\"=\"+sse2\" }\n"
              "attributes #1 = { \"target-features\"=\"+avx,+fma\" }\n";
        auto module = readIrModule(ir);
        auto versions = module ? loopVersions(*module) : std::unexpected(module.error());
        OPT_CHECK(versions && versions->size() == 3);
        if (machine && versions && versions->size() == 3) {
            // No assembly here: each version's issue slots are uncounted, and say why.
            const std::expected<int, std::string> uncounted = std::unexpected(std::string("uncounted"));
            const VersionBounds filter = versionBounds((*versions)[2], module->functions[2], *machine, uncounted);
            const LoopCycle* product = filter.cycle >= 0 ? &(*versions)[2].cycles[static_cast<std::size_t>(filter.cycle)] : nullptr;
            OPT_CHECK(product && product->kind == "recurrence" && filter.recurrence == 8.25 && filter.accumulatorsNeeded == 0);
            const VersionBounds dot = versionBounds((*versions)[0], module->functions[0], *machine, uncounted);
            const VersionBounds fma = versionBounds((*versions)[1], module->functions[1], *machine, uncounted);
            const LoopCycle* sum = dot.cycle >= 0 ? &(*versions)[0].cycles[static_cast<std::size_t>(dot.cycle)] : nullptr;
            OPT_CHECK(sum && sum->kind == "reduction" && dot.recurrence == 8.5 && fma.recurrence == 10);
            OPT_CHECK(dot.resource == 1 && dot.resourceClass == "fadd.scalar" && fma.resource == 1 && fma.resourceClass == "fma.scalar");
            const std::map<std::string, double> uses{ { "fadd.scalar", 2 }, { "fmul.scalar", 2 }, { "iadd.scalar", 1 }, { "load", 16 } };
            OPT_CHECK((dot.uses == uses && dot.unmeasured == std::set<std::string>{ "icmp", "issue" } && dot.slotsUnknown == "uncounted"));
            OPT_CHECK(dot.accumulatorClass == "fadd.scalar" && dot.accumulatorsNeeded == 9 && dot.accumulators == 1);
            OPT_CHECK(fma.accumulatorClass == "fma.scalar" && fma.accumulatorsNeeded == 10 && fma.accumulators == 1);
            const auto induction = std::ranges::find((*versions)[0].cycles, std::string("induction"), &LoopCycle::kind) - (*versions)[0].cycles.begin();
            OPT_CHECK(dot.cycles.size() == 2 && dot.cycles[static_cast<std::size_t>(induction)] && dot.cycles[static_cast<std::size_t>(induction)]->latency == 1);
        }
        // A vector wider than the register counts once per register.
        IrInstruction wide;
        wide.opcode = "fadd";
        wide.type = "<8 x float>";
        OPT_CHECK((resourceUses(wide, {}) == std::vector<ResourceUse>{ { "fadd.v128", 2.0 } }));
        OPT_CHECK((resourceUses(wide, { "+avx" }) == std::vector<ResourceUse>{ { "fadd.v256", 1.0 } }));
        wide.opcode = "add";
        wide.type = "<8 x i32>";
        OPT_CHECK((resourceUses(wide, { "+avx" }) == std::vector<ResourceUse>{ { "iadd.v128", 2.0 } }));
        // A store uses the bytes it writes: the stored value's type, as the reader gives it.
        auto stores = readIrModule("define void @s(ptr %p, <4 x float> %v) {\n"
                                   "entry:\n"
                                   "  store <4 x float> %v, ptr %p, align 4\n"
                                   "  ret void\n"
                                   "}\n");
        const IrInstruction* store = stores && stores->functions.size() == 1 && !stores->functions[0].blocks.empty() && !stores->functions[0].blocks[0].instructions.empty()
                                         ? &stores->functions[0].blocks[0].instructions.front()
                                         : nullptr;
        OPT_CHECK(store && (resourceUses(*store, {}) == std::vector<ResourceUse>{ { "store", 16.0 } }));
    }

    // 8. Patterns the optimizer leaves in a loop, each beside a near miss that must not fire: a
    // division by an invariant (by a varying value; with `arcp`), a call that may set errno (one
    // that touches no memory), an indirect call (a direct one), an invoke (a call); and spills the
    // register allocator reports for the loop (not those it reports for the whole function).
    {
        constexpr std::string_view ir = "define void @patterns(ptr %x, float %d, ptr %fp, i64 %n) personality ptr @personality !dbg !3 {\n"
                                        "entry:\n"
                                        "  br label %loop\n"
                                        "loop:\n"
                                        "  %i = phi i64 [ 0, %entry ], [ %i.next, %next ]\n"
                                        "  %p = getelementptr float, ptr %x, i64 %i\n"
                                        "  %v = load float, ptr %p, align 4\n"
                                        "  %q1 = fdiv float %v, %d, !dbg !5\n"
                                        "  %q2 = fdiv float %d, %v\n"
                                        "  %q3 = fdiv arcp float %v, %d\n"
                                        "  %s1 = call float @sinf(float %q1)\n"
                                        "  %s2 = call float @cosf(float %q2)\n"
                                        "  %r1 = call float %fp(float %s1)\n"
                                        "  %r2 = call float @direct(float %s2)\n"
                                        "  invoke void @mayThrow(float %r1)\n"
                                        "          to label %next unwind label %pad\n"
                                        "next:\n"
                                        "  store float %r2, ptr %p, align 4\n"
                                        "  %i.next = add i64 %i, 1\n"
                                        "  %done = icmp eq i64 %i.next, %n\n"
                                        "  br i1 %done, label %exit, label %loop, !llvm.loop !6\n"
                                        "pad:\n"
                                        "  %lp = landingpad { ptr, i32 }\n"
                                        "          cleanup\n"
                                        "  resume { ptr, i32 } %lp\n"
                                        "exit:\n"
                                        "  ret void\n"
                                        "}\n"
                                        "declare float @sinf(float) #0\n"
                                        "declare float @cosf(float) #1\n"
                                        "declare float @direct(float)\n"
                                        "declare void @mayThrow(float)\n"
                                        "declare i32 @personality(...)\n"
                                        "attributes #0 = { nounwind memory(errnomem: write) }\n"
                                        "attributes #1 = { nounwind memory(none) }\n"
                                        "!1 = !DIFile(filename: \"p.c\", directory: \"/src\")\n"
                                        "!3 = distinct !DISubprogram(name: \"patterns\", scope: !1, file: !1, line: 1)\n"
                                        "!5 = !DILocation(line: 7, column: 9, scope: !3)\n"
                                        "!6 = distinct !{!6, !7}\n"
                                        "!7 = !DILocation(line: 4, column: 5, scope: !3)\n";
        auto module = readIrModule(ir);
        OPT_CHECK(module.has_value());
        std::vector<LoopVersion> versions;
        if (auto found = module ? loopVersions(*module) : std::unexpected(module.error()); found)
            versions = std::move(*found);
        OPT_CHECK(versions.size() == 1 && versions[0].loop.blocks.size() == 2);
        std::vector<std::string> patterns;
        if (!versions.empty())
            for (const LoopFinding& finding : versions[0].findings)
                patterns.push_back(finding.pattern + " " + std::to_string(finding.line) + " " + finding.detail);
        const std::vector<std::string> expected{ "invariantDivision 7 divides by `d`, which the loop does not change",
                                                 "errnoCall 0 `sinf` may set errno, so it stays a scalar call",
                                                 "indirectCall 0 calls through %fp, a target the compiler does not know",
                                                 "invoke 0 `mayThrow` may throw, so the call keeps a landing pad" };
        OPT_CHECK(patterns == expected);

        const std::string file = reportPath("/src/p.c", "/src", "/src");
        auto remark = [&](std::string name, std::string function, std::vector<std::pair<std::string, std::string>> args) {
            return OptRemark{ "missed", "regalloc", std::move(name), std::move(function), file, 4, 5, "", std::move(args), {} };
        };
        const std::vector<OptRemark> remarks{ remark("LoopSpillReloadCopies", "patterns", { { "NumSpills", "2" }, { "String", " spills " }, { "NumFoldedSpills", "1" }, { "NumReloads", "3" } }),
                                              remark("SpillReloadCopies", "patterns", { { "NumSpills", "40" }, { "NumReloads", "40" } }),
                                              remark("LoopSpillReloadCopies", "other", { { "NumSpills", "7" } }) };
        std::vector<LoopReport> loops = module ? sourceLoops(*module, versions, remarks, "/src", "/src") : std::vector<LoopReport>{};
        OPT_CHECK(loops.size() == 1 && loops[0].file == file && loops[0].line == 4 && loops[0].findings.size() == 5);
        OPT_CHECK(!loops.empty() && !loops[0].findings.empty() && loops[0].findings.back().pattern == "spills" &&
                  loops[0].findings.back().detail.starts_with("3 spills and 3 reloads"));
    }

    // 9. The flags the staged compile's later runs keep, the counterfactual IR edits and the
    // profile's names.
    {
        auto kept = stagedFlags({ "-O3", "-Iinclude", "-DX=1", "-mllvm", "-unroll-count=2", "-target", "aarch64-linux-gnu", "-march=armv8-a", "-fno-math-errno",
                                  "-fveclib=SVML" },
                                false, true);
        const std::vector<std::string> steering{ "-O3", "-mllvm", "-unroll-count=2", "-target", "aarch64-linux-gnu", "-march=armv8-a", "-fveclib=SVML" };
        OPT_CHECK(kept && *kept == steering);
        auto defaulted = stagedFlags({ "/clang:-ffast-math", "/Iinclude" }, true, false);
        const std::vector<std::string> clDefault{ "/clang:-ffast-math", "/O2" };
        OPT_CHECK(defaulted && *defaulted == clDefault);
        OPT_CHECK(!stagedFlags({ "-O2", "-fsanitize=address" }, false, true) && !stagedFlags({ "/clang:-flto=thin" }, true, false));

        OPT_CHECK(withNoalias("define void @f(ptr noundef %a, i32 %n, ptr noalias %b, ptr %c) #0 {", "f") ==
                  "define void @f(ptr noalias noundef %a, i32 %n, ptr noalias %b, ptr noalias %c) #0 {");
        OPT_CHECK(withNoalias("define nonnull ptr @\"?g@@YAPEAHPEAH@Z\"(ptr %a) {", "?g@@YAPEAHPEAH@Z") == "define nonnull ptr @\"?g@@YAPEAHPEAH@Z\"(ptr noalias %a) {");
        OPT_CHECK(shortFunctionName("forge.exe!ns::Type<a::b>::run(int, char)") == "run");
        OPT_CHECK(shortFunctionName("k!Type::operator()(int)") == "operator()");
        OPT_CHECK(shortFunctionName("dot") == "dot");
        // Two functions named dot in one file (overloads): the nearer first line decides.
        auto profile = readProfile(R"({"functions":[{"name":"k.exe!dot","selfHits":5,"sourcePath":"C:\\src\\k.c","sourceLine":3},)"
                                   R"({"name":"k.exe!dot","selfHits":9,"sourcePath":"C:/src/k.c","sourceLine":30},)"
                                   R"({"name":"k.exe!idle","selfHits":0,"sourcePath":"C:/src/k.c","sourceLine":40}]})");
        OPT_CHECK(profile && profile->size() == 2);
        OPT_CHECK(!readProfile(R"({"functions":[{"selfHits":1}]})") && !readProfile(R"({"loops":[]})"));
        IrDefinition dot;
        dot.subprogram = "dot";
        dot.location = IrLocation{ "C:/src/k.c", 28, 0 };
        OPT_CHECK(profile && functionSamples(dot, *profile) == 9);
        dot.location.line = 4;
        OPT_CHECK(profile && functionSamples(dot, *profile) == 5);
        dot.subprogram = "idle";
        OPT_CHECK(profile && functionSamples(dot, *profile) == 0);
    }

    // 10. With a profile, the list keeps the remarks of sampled functions and counts the others it
    // would have listed: missed in f (sampled), missed and passed in g, missed in a function the
    // module no longer defines. Listed: f's; left out: g's missed and the other's, 2 (the passed one
    // is not listed either way). The summary still counts every kind.
    {
        auto remark = [](std::string kind, std::string function) { return OptRemark{ std::move(kind), "inline", "N", std::move(function), "", 0, 0, "", {}, {} }; };
        const std::vector<OptRemark> remarks{ remark("missed", "f"), remark("missed", "g"), remark("passed", "g"), remark("missed", "gone") };
        const std::set<std::string, std::less<>> sampled{ "f" };
        OptReport profiled;
        appendOptRemarks(profiled, remarks, std::nullopt, true, &sampled);
        OPT_CHECK(profiled.remarks.size() == 1 && profiled.remarks[0].function == "f" && profiled.leftOut == 2u);
        OPT_CHECK(profiled.summary.missed == 3 && profiled.summary.passed == 1);
        OptReport everything;
        appendOptRemarks(everything, remarks, std::nullopt, true);
        OPT_CHECK(everything.remarks.size() == 3 && !everything.leftOut);
    }

    // 11. Names from the front end's IR: a member of struct Box in namespace ns by its quoted
    // linkage name, scopes as clang writes them for CodeView line tables (no linkage name in the
    // DISubprogram); a function without debug information has none; a `!dbg` on something else is
    // an error.
    {
        const std::string debug = "!1 = !DIFile(filename: \"k.cpp\", directory: \"C:\\\\proj\")\n"
                                  "!3 = !DICompositeType(tag: DW_TAG_structure_type, name: \"Box\", scope: !4, file: !1, line: 1)\n"
                                  "!4 = !DINamespace(name: \"ns\", scope: null)\n"
                                  "!5 = distinct !DISubprogram(name: \"f\", scope: !3, file: !1, line: 2, unit: !0)\n";
        const std::string defines = "define void @\"?f@Box@ns@@QEAAXXZ\"(ptr %this) !dbg !5 {\n  ret void\n}\n"
                                    "define void @plain() {\n  ret void\n}\n";
        auto names = definedNames(defines + debug);
        OPT_CHECK(names && *names == (std::unordered_map<std::string, std::string>{ { "?f@Box@ns@@QEAAXXZ", "ns::Box::f" } }));
        auto wrong = definedNames("define void @g() !dbg !4 {\n  ret void\n}\n" + debug);
        OPT_CHECK(!wrong && wrong.error().find("@g") != std::string::npos);
    }

    // 12. Machine code from assembly, hand-written after clang's: AT&T (`clang -S`) and Intel
    // (clang-cl), each block's loop from the loop analysis's comments. In ?f, the lightest
    // iteration of %loop goes header (`addl`, `testb`+`je` fused: 2) -> .LBB0_3, a block without an
    // IR name (`addl`: 1) -> %latch (`decl`+`jne` fused: 1) = 4; the other way takes %bb.2, a second
    // block of IR block %loop (3 `imull` and a `jmp`: 4). Without fusion it would be 6, skipping the
    // unnamed block 3. In table (-fcf-protection), the header (`movl`, `movslq`, `addq`, then a
    // `notrack` jump through a register: 4) goes only to the jump table's blocks: %one (`addl`,
    // `cmpl`+`jl` fused: 2 back to the header; its `jmp` after the `jl` is not on that way) or %two,
    // next in layout (`addl`, `imull`, `jmp`: 3), so 6; counting %one's whole block, or falling into
    // %two alone, would make it 7. In rotated, the back end copied the IR loop's header %cond, a
    // compare and a branch, into %entry and %inc: the machine loop starts at %body (`call`: 1) and
    // %inc (`add`, `cmp`+`jne` fused: 2), 3, found only through the IR loop's blocks. In nest, tail
    // merging gave the inner machine loop's header the name of %guard, a block before the IR loop:
    // its iteration is %guard (`test`+`je` fused: 1) and %inner (4 `imul`, `dec`, `jmp`: 6), 7, not
    // the 3 of leaving through %latch (`dec`+`jne` fused: 1) and %outer (`mov`: 1), blocks of the
    // outer loop only; the outer iteration passes through %guard, a block of the loop inside it: 3.
    // Own blocks in both loops are an error. In labels, the jump of a computed `goto` (1) goes only to
    // the block whose address is taken, %op (`add`, `jmp`: 2): 3, where any block would allow 1.
    {
        const std::string assembly = "\t.globl\t\"?f@@YAXXZ\"                     # -- Begin function ?f@@YAXXZ\n"
                                     "\"?f@@YAXXZ\":                            # @\"?f@@YAXXZ\"\n"
                                     "# %bb.0:                                # %entry\n"
                                     "\ttestl\t%ecx, %ecx\n"
                                     "\tjle\t.LBB0_5\n"
                                     ".LBB0_1:                                # %loop\n"
                                     "                                        # =>This Inner Loop Header: Depth=1\n"
                                     "\taddl\t$1, %eax\n"
                                     "\ttestb\t$1, %al\n"
                                     "\tje\t.LBB0_3\n"
                                     "# %bb.2:                                # %loop\n"
                                     "                                        #   in Loop: Header=BB0_1 Depth=1\n"
                                     "\timull\t%eax, %edx\n"
                                     "\timull\t%eax, %edx\n"
                                     "\timull\t%eax, %edx\n"
                                     "\tjmp\t.LBB0_4\n"
                                     ".LBB0_3:                                #   in Loop: Header=BB0_1 Depth=1\n"
                                     "\taddl\t$2, %edx\n"
                                     ".Ltmp0:\n"
                                     ".LBB0_4:                                # %latch\n"
                                     "                                        #   in Loop: Header=BB0_1 Depth=1\n"
                                     "\t.cv_loc\t0 1 6 5                         # f.c:6:5\n"
                                     "\tdecl\t%ecx\n"
                                     "\t.cv_loc\t0 1 6 7                         # f.c:6:7\n"
                                     "\tjne\t.LBB0_1\n"
                                     ".LBB0_5:                                # %exit\n"
                                     "\tretq\n"
                                     "                                        # -- End function\n"
                                     "\t.globl\ttable                           # -- Begin function table\n"
                                     "table:                                  # @table\n"
                                     "# %bb.0:                                # %entry\n"
                                     "\txorl\t%eax, %eax\n"
                                     "\tleaq\t.LJTI1_0(%rip), %rdx\n"
                                     "\tjmp\t.LBB1_1\n"
                                     ".LBB1_3:                                # %exit\n"
                                     "\tretq\n"
                                     ".LBB1_1:                                # %body\n"
                                     "                                        # =>This Inner Loop Header: Depth=1\n"
                                     "\tmovl\t%eax, %ecx\n"
                                     "\tmovslq\t(%rdx,%rcx,4), %rcx\n"
                                     "\taddq\t%rdx, %rcx\n"
                                     "\tnotrack\t\tjmpq\t*%rcx\n"
                                     ".LBB1_4:                                # %two\n"
                                     "                                        #   in Loop: Header=BB1_1 Depth=1\n"
                                     "\taddl\t$2, %eax\n"
                                     "\timull\t%eax, %eax\n"
                                     "\tjmp\t.LBB1_1\n"
                                     ".LBB1_2:                                # %one\n"
                                     "                                        #   in Loop: Header=BB1_1 Depth=1\n"
                                     "\taddl\t$1, %eax\n"
                                     "\tcmpl\t$100, %eax\n"
                                     "\tjl\t.LBB1_1\n"
                                     "\tjmp\t.LBB1_3\n"
                                     "\t.section\t.rodata,\"a\",@progbits\n"
                                     "\t.p2align\t2, 0x0\n"
                                     ".LJTI1_0:\n"
                                     "\t.long\t.LBB1_2-.LJTI1_0\n"
                                     "\t.long\t.LBB1_4-.LJTI1_0\n"
                                     "                                        # -- End function\n"
                                     "\t.intel_syntax noprefix\n"
                                     "\t.globl\trotated                         # -- Begin function rotated\n"
                                     "rotated:                                # @rotated\n"
                                     "# %bb.0:                                # %entry\n"
                                     "\tcmp\trcx, rdx\n"
                                     "\tje\t.LBB2_3\n"
                                     ".LBB2_1:                                # %body\n"
                                     "                                        # =>This Inner Loop Header: Depth=1\n"
                                     "\tcall\tuse\n"
                                     "# %bb.2:                                # %inc\n"
                                     "                                        #   in Loop: Header=BB2_1 Depth=1\n"
                                     "\tadd\trcx, 24\n"
                                     "\tcmp\trcx, rdx\n"
                                     "\tjne\t.LBB2_1\n"
                                     ".LBB2_3:                                # %end\n"
                                     "\tret\n"
                                     "                                        # -- End function\n"
                                     "\t.globl\tnest                            # -- Begin function nest\n"
                                     "nest:                                   # @nest\n"
                                     "# %bb.0:                                # %entry\n"
                                     "\txor\teax, eax\n"
                                     ".LBB3_1:                                # %outer\n"
                                     "                                        # =>This Loop Header: Depth=1\n"
                                     "                                        #     Child Loop BB3_2 Depth 2\n"
                                     "\tmov\tecx, edx\n"
                                     ".LBB3_2:                                # %guard\n"
                                     "                                        #   Parent Loop BB3_1 Depth=1\n"
                                     "                                        # =>  This Inner Loop Header: Depth=2\n"
                                     "\ttest\tecx, ecx\n"
                                     "\tje\t.LBB3_4\n"
                                     "# %bb.3:                                # %inner\n"
                                     "                                        #   in Loop: Header=BB3_2 Depth=2\n"
                                     "\timul\teax, ecx\n"
                                     "\timul\teax, ecx\n"
                                     "\timul\teax, ecx\n"
                                     "\timul\teax, ecx\n"
                                     "\tdec\tecx\n"
                                     "\tjmp\t.LBB3_2\n"
                                     ".LBB3_4:                                # %latch\n"
                                     "                                        #   in Loop: Header=BB3_1 Depth=1\n"
                                     "\tdec\tr8d\n"
                                     "\tjne\t.LBB3_1\n"
                                     "# %bb.5:                                # %exit\n"
                                     "\tret\n"
                                     "                                        # -- End function\n"
                                     "\t.globl\tlabels                          # -- Begin function labels\n"
                                     "labels:                                 # @labels\n"
                                     "# %bb.0:                                # %entry\n"
                                     "\tlea\trax, [rip + .Ltmp1]\n"
                                     ".LBB4_1:                                # %dispatch\n"
                                     "                                        # =>This Inner Loop Header: Depth=1\n"
                                     "\tjmp\trax\n"
                                     ".Ltmp1:                                 # Block address taken\n"
                                     ".LBB4_2:                                # %op\n"
                                     "                                        #   in Loop: Header=BB4_1 Depth=1\n"
                                     "\tadd\tecx, 1\n"
                                     "\tjmp\t.LBB4_1\n"
                                     "                                        # -- End function\n";
        const auto functions = readAssembly(assembly);
        const bool all = functions.size() == 5 && std::ranges::all_of(std::array{ "?f@@YAXXZ", "table", "rotated", "nest", "labels" },
                                                                      [&](std::string_view name) { return functions.contains(name); });
        OPT_CHECK(all);
        if (all) {
            auto slots = [&](std::string_view function, std::string_view header, const std::vector<std::string>& own) {
                return iterationSlots(functions.find(function)->second, header, own);
            };
            auto loop = slots("?f@@YAXXZ", "loop", { "loop", "latch" });
            OPT_CHECK(loop && *loop == 4);
            auto body = slots("table", "body", { "body", "one", "two" });
            OPT_CHECK(body && *body == 6);
            auto cond = slots("rotated", "cond", { "cond", "body", "inc" });
            OPT_CHECK(cond && *cond == 3);
            auto lost = slots("rotated", "cond", { "cond" });
            OPT_CHECK(!lost && lost.error().starts_with("no machine loop"));
            auto inner = slots("nest", "inner", { "inner" });
            OPT_CHECK(inner && *inner == 7);
            auto outer = slots("nest", "outer", { "outer", "latch" });
            OPT_CHECK(outer && *outer == 3);
            auto both = slots("nest", "none", { "outer", "inner" });
            OPT_CHECK(!both && both.error().starts_with("2 machine loops"));
            auto dispatch = slots("labels", "dispatch", { "dispatch", "op" });
            OPT_CHECK(dispatch && *dispatch == 3);
            // A function's code: its instructions, without directives, comments, or the numbers in
            // the labels they name, which count the functions and labels of the unit before it.
            OPT_CHECK(functions.find("?f@@YAXXZ")->second.code ==
                          "testl\t%ecx, %ecx\njle\t.LBB_5\naddl\t$1, %eax\ntestb\t$1, %al\nje\t.LBB_3\nimull\t%eax, %edx\nimull\t%eax, %edx\n"
                          "imull\t%eax, %edx\njmp\t.LBB_4\naddl\t$2, %edx\ndecl\t%ecx\njne\t.LBB_1\nretq\n" &&
                      functions.find("labels")->second.code == "lea\trax, [rip + .Ltmp]\njmp\trax\nadd\tecx, 1\njmp\t.LBB_1\n");
            // A loop in a function the assembly does not have: an error, not code that matches.
            LoopVersion absent;
            absent.functionName = "absent";
            auto missing = loopMachineCode({ absent }, [](const IrLocation&) { return true; }, functions);
            OPT_CHECK(!missing && missing.error() == "the back end's assembly has no function `absent`");
        }
    }

    // 13. The bound: the larger of the recurrence and the busiest resource, each class's use over
    // its rate. Uses per iteration: 2 fadd.v128 at 2 a cycle (1), 64 load bytes at 64 (1), 32 store
    // bytes at 16 (2), 15 issue slots at 5 (3): issue binds at 3. Without an issue width the stores
    // bind at 2 and issue is unmeasured; a recurrence of 4 binds over both.
    {
        MachineModel model;
        model.ops = { { "fadd.v128", 4, 2, 0 } };
        MachineCache l1;
        l1.level = 1;
        l1.kind = "data";
        l1.readBytesPerCycle = 64;
        l1.writeBytesPerCycle = 16;
        model.caches = { l1 };
        model.issuePerCycle = 5;
        VersionBounds bounds;
        bounds.uses = { { "fadd.v128", 2 }, { "load", 64 }, { "store", 32 }, { "issue", 15 } };
        VersionBounds issueBinds = bounds;
        resourceBound(issueBinds, model);
        OPT_CHECK(issueBinds.resource == 3 && issueBinds.resourceClass == "issue" && issueBinds.predicted() == 3 && issueBinds.unmeasured.empty() &&
                  !issueBinds.recurrenceBinds());
        model.issuePerCycle.reset();
        VersionBounds storeBinds = bounds;
        storeBinds.recurrence = 4;
        storeBinds.cycle = 0;
        resourceBound(storeBinds, model);
        OPT_CHECK(storeBinds.resource == 2 && storeBinds.resourceClass == "store" && storeBinds.unmeasured == std::set<std::string>{ "issue" });
        OPT_CHECK(storeBinds.predicted() == 4 && storeBinds.recurrenceBinds());
    }

    // 14. Remarks go to the loop they are about, whatever the loops' line spans. LLVM reports a
    // remark about a whole loop at the loop's start, so each of these at a start belongs to that
    // loop. In two (the stencil's shape), the outer loop's own block holds the inner loop's runtime
    // check at 28:9 and the inner loop an instruction at 27:20, so both spans are 27 to 28 or wider
    // and the outer one is shorter; the remark at 27:20 is at no start and goes to the innermost loop
    // whose span holds it. In three (the `ikj` product's shape), the outer loop's own blocks reach only
    // line 11 (a value hoisted from the middle loop) and the middle loop's reach 13 (the inner loop's
    // runtime check), so the outer span is the shorter of the two that hold the middle loop's start.
    {
        constexpr std::string_view ir = "define void @two(i64 %n) !dbg !3 {\n"
                                        "entry:\n"
                                        "  br label %outer\n"
                                        "outer:\n"
                                        "  %i = phi i64 [ 0, %entry ], [ %i.next, %outer.latch ]\n"
                                        "  %c = add i64 %i, 3, !dbg !22\n"
                                        "  br label %inner\n"
                                        "inner:\n"
                                        "  %j = phi i64 [ 0, %outer ], [ %j.next, %inner ]\n"
                                        "  %x = add i64 %j, %c, !dbg !23\n"
                                        "  %y = add i64 %x, 5, !dbg !24\n"
                                        "  %j.next = add i64 %j, 1, !dbg !22\n"
                                        "  %jd = icmp eq i64 %j.next, %y\n"
                                        "  br i1 %jd, label %outer.latch, label %inner, !llvm.loop !30\n"
                                        "outer.latch:\n"
                                        "  %i.next = add i64 %i, 1, !dbg !21\n"
                                        "  %id = icmp eq i64 %i.next, %n\n"
                                        "  br i1 %id, label %exit, label %outer, !llvm.loop !31\n"
                                        "exit:\n"
                                        "  ret void\n"
                                        "}\n"
                                        "define void @three(i64 %n) !dbg !4 {\n"
                                        "entry:\n"
                                        "  br label %outer\n"
                                        "outer:\n"
                                        "  %i = phi i64 [ 0, %entry ], [ %i.next, %outer.latch ]\n"
                                        "  %h = add i64 %i, 7, !dbg !41\n"
                                        "  br label %middle\n"
                                        "middle:\n"
                                        "  %k = phi i64 [ 0, %outer ], [ %k.next, %middle.latch ]\n"
                                        "  %c = add i64 %k, %h, !dbg !43\n"
                                        "  br label %inner\n"
                                        "inner:\n"
                                        "  %j = phi i64 [ 0, %middle ], [ %j.next, %inner ]\n"
                                        "  %x = add i64 %j, %c, !dbg !43\n"
                                        "  %j.next = add i64 %j, 1, !dbg !42\n"
                                        "  %jd = icmp eq i64 %j.next, %x\n"
                                        "  br i1 %jd, label %middle.latch, label %inner, !llvm.loop !50\n"
                                        "middle.latch:\n"
                                        "  %k.next = add i64 %k, 1, !dbg !41\n"
                                        "  %kd = icmp eq i64 %k.next, %n\n"
                                        "  br i1 %kd, label %outer.latch, label %middle, !llvm.loop !51\n"
                                        "outer.latch:\n"
                                        "  %i.next = add i64 %i, 1, !dbg !40\n"
                                        "  %id = icmp eq i64 %i.next, %n\n"
                                        "  br i1 %id, label %exit, label %outer, !llvm.loop !52\n"
                                        "exit:\n"
                                        "  ret void\n"
                                        "}\n"
                                        "!1 = !DIFile(filename: \"s.c\", directory: \"/src\")\n"
                                        "!3 = distinct !DISubprogram(name: \"two\", scope: !1, file: !1, line: 25)\n"
                                        "!4 = distinct !DISubprogram(name: \"three\", scope: !1, file: !1, line: 8)\n"
                                        "!21 = !DILocation(line: 27, column: 5, scope: !3)\n"
                                        "!22 = !DILocation(line: 28, column: 9, scope: !3)\n"
                                        "!23 = !DILocation(line: 29, column: 13, scope: !3)\n"
                                        "!24 = !DILocation(line: 27, column: 20, scope: !3)\n"
                                        "!30 = distinct !{!30, !22}\n"
                                        "!31 = distinct !{!31, !21}\n"
                                        "!40 = !DILocation(line: 10, column: 5, scope: !4)\n"
                                        "!41 = !DILocation(line: 11, column: 9, scope: !4)\n"
                                        "!42 = !DILocation(line: 12, column: 13, scope: !4)\n"
                                        "!43 = !DILocation(line: 13, column: 30, scope: !4)\n"
                                        "!50 = distinct !{!50, !42}\n"
                                        "!51 = distinct !{!51, !41}\n"
                                        "!52 = distinct !{!52, !40}\n";
        auto module = readIrModule(ir);
        auto versions = module ? loopVersions(*module) : std::unexpected(module.error());
        OPT_CHECK(versions && versions->size() == 5);
        const std::string file = reportPath("/src/s.c", "/src", "/src");
        auto remark = [&](std::string pass, std::string name, std::string function, int line, int column) {
            return OptRemark{ "missed", std::move(pass), std::move(name), std::move(function), file, line, column, "", {}, {} };
        };
        const std::vector<OptRemark> remarks{ remark("loop-vectorize", "Vectorized", "two", 28, 9), remark("loop-vectorize", "CantVectorizeInstruction", "two", 27, 20),
                                              remark("regalloc", "LoopSpillReloadCopies", "two", 27, 5), remark("regalloc", "LoopSpillReloadCopies", "three", 11, 9),
                                              remark("regalloc", "LoopSpillReloadCopies", "three", 10, 5), remark("loop-unroll", "PartialUnrolled", "three", 12, 13) };
        std::vector<LoopReport> loops = versions ? sourceLoops(*module, *versions, remarks, "/src", "/src") : std::vector<LoopReport>{};
        // Each loop's remarks, as `line:column`, by its own line.
        std::map<int, std::vector<std::string>> attached;
        for (const LoopReport& loop : loops)
            for (const OptRemark& r : loop.remarks)
                attached[loop.line].push_back(std::format("{}:{}", r.line, r.column));
        const std::map<int, std::vector<std::string>> expected{ { 10, { "10:5" } }, { 11, { "11:9" } }, { 12, { "12:13" } }, { 27, { "27:5" } }, { 28, { "28:9", "27:20" } } };
        OPT_CHECK(loops.size() == 5 && attached == expected);
    }

    // 15. A division is one finding however many versions of the loop hold it: the vector body
    // divides by `%broadcast.splat`, the vectorizer's copy of `d` in every lane, and by a constant
    // splat, where the scalar remainder divides by `%d` and the constant itself (the IR clang -O2
    // writes for `x[i] / d / 3.0`). Expected, by hand: one finding for each division, naming `d`
    // and the constant.
    {
        constexpr std::string_view ir = "define void @scale3(ptr %x, double %d, i64 %n) !dbg !3 {\n"
                                        "entry:\n"
                                        "  %broadcast.splatinsert = insertelement <2 x double> poison, double %d, i64 0\n"
                                        "  %broadcast.splat = shufflevector <2 x double> %broadcast.splatinsert, <2 x double> poison, <2 x i32> zeroinitializer\n"
                                        "  br label %vector\n"
                                        "vector:\n"
                                        "  %i = phi i64 [ 0, %entry ], [ %i.next, %vector ]\n"
                                        "  %p = getelementptr double, ptr %x, i64 %i\n"
                                        "  %v = load <2 x double>, ptr %p, align 8\n"
                                        "  %q = fdiv <2 x double> %v, %broadcast.splat, !dbg !5\n"
                                        "  %t = fdiv <2 x double> %q, splat (double 3.000000e+00), !dbg !6\n"
                                        "  store <2 x double> %t, ptr %p, align 8\n"
                                        "  %i.next = add i64 %i, 2\n"
                                        "  %vd = icmp eq i64 %i.next, %n\n"
                                        "  br i1 %vd, label %scalar, label %vector, !llvm.loop !8\n"
                                        "scalar:\n"
                                        "  %j = phi i64 [ %i.next, %vector ], [ %j.next, %scalar ]\n"
                                        "  %ps = getelementptr double, ptr %x, i64 %j\n"
                                        "  %s = load double, ptr %ps, align 8\n"
                                        "  %qs = fdiv double %s, %d, !dbg !5\n"
                                        "  %ts = fdiv double %qs, 3.000000e+00, !dbg !6\n"
                                        "  store double %ts, ptr %ps, align 8\n"
                                        "  %j.next = add i64 %j, 1\n"
                                        "  %sd = icmp eq i64 %j.next, %n\n"
                                        "  br i1 %sd, label %exit, label %scalar, !llvm.loop !9\n"
                                        "exit:\n"
                                        "  ret void\n"
                                        "}\n"
                                        "!1 = !DIFile(filename: \"d.c\", directory: \"/src\")\n"
                                        "!3 = distinct !DISubprogram(name: \"scale3\", scope: !1, file: !1, line: 1)\n"
                                        "!5 = !DILocation(line: 4, column: 21, scope: !3)\n"
                                        "!6 = !DILocation(line: 4, column: 25, scope: !3)\n"
                                        "!7 = !DILocation(line: 3, column: 5, scope: !3)\n"
                                        "!8 = distinct !{!8, !7}\n"
                                        "!9 = distinct !{!9, !7}\n";
        auto module = readIrModule(ir);
        auto versions = module ? loopVersions(*module) : std::unexpected(module.error());
        std::vector<LoopReport> loops = versions ? sourceLoops(*module, *versions, {}, "/src", "/src") : std::vector<LoopReport>{};
        std::vector<std::string> details;
        for (const LoopReport& loop : loops)
            for (const LoopFinding& finding : loop.findings)
                details.push_back(std::format("{} {} {}", finding.pattern, finding.line, finding.detail));
        const std::vector<std::string> expected{ "invariantDivision 4 divides by `d`, which the loop does not change",
                                                 "invariantDivision 4 divides by `3.000000e+00`, which the loop does not change" };
        OPT_CHECK(loops.size() == 1 && loops[0].versions.size() == 2 && details == expected);
    }

#undef OPT_CHECK
    std::fprintf(stderr, "opt: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
#endif
