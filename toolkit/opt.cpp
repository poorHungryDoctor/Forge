#include "forge.h"

#include <array>
#include <chrono>
#include <system_error>

namespace {

struct OptOptions {
    CompileTargets targets;
    bool help = false;
    bool missedOnly = true;
    std::optional<std::string> passFilter;
    bool text = false;
};

struct OptRemark {
    std::string kind; // "missed", "passed", "analysis"
    std::string pass;
    std::string name;
    std::string function;
    std::string file;
    int line = 0;
    int column = 0;
    std::string reason;
};

struct OptSummary {
    std::size_t missed = 0;
    std::size_t passed = 0;
    std::size_t analysis = 0;
};

struct OptReport {
    std::size_t units = 0;
    std::vector<OptRemark> remarks;
    OptSummary summary;
};

std::string optHelp()
{
    return "usage: forge opt [--changed | --base <rev> | --all | <path>...]\n"
           "                 [--missed-only | --all-remarks] [--pass <name>] [--text]\n"
           "\n"
           "Compile C/C++ units with Clang " +
           std::string(clangFormatVersion) + " and report optimization remarks.\n"
                                             "\n"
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
                        std::string_view val = item.substr(colon + 1);
                        current.reason += unquoteYamlScalar(val);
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

void appendOptRemarks(OptReport& report, std::vector<OptRemark> remarks,
                      const std::optional<std::string>& passFilter, bool missedOnly,
                      std::string_view directory = {}, std::string_view root = {})
{
    std::string passLower = passFilter ? lowered(*passFilter) : std::string{};
    std::unordered_map<std::string, std::string> locations;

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
        if (!r.file.empty() && !directory.empty()) {
            auto [location, newFile] = locations.try_emplace(r.file);
            if (newFile) {
                auto path = pathFromUtf8(isAbsolutePath(r.file) ? r.file : joinPath(directory, r.file)).lexically_normal();
                std::string full = pathToUtf8(path);
                location->second = compilePathUnderRoot(full, root).value_or(std::move(full));
            }
            r.file = location->second;
        }
        report.remarks.push_back(std::move(r));
    }
}

std::string formatOptJson(const OptReport& report)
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
            .string(r.function)
            .key("file")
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
        .integer(report.summary.analysis)
        .endObject()
        .endObject();
    return w.text();
}

std::string formatOptText(const OptReport& report)
{
    std::string out;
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
            out += r.function;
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
    out += " analysis\n";
    return out;
}

std::expected<std::vector<std::string>, std::string> optCompileArguments(
    const CompileCommand& command, std::string_view objPath, std::string_view yamlPath)
{
    auto stripped = stripCompileOutputArgs(command, true);
    if (!stripped)
        return std::unexpected(stripped.error());
    std::vector<std::string> result = std::move(stripped->arguments);
    if (stripped->clStyle) {
        result.push_back("/c");
        if (!stripped->hasOptLevel)
            result.push_back("/O2");
        result.push_back("/clang:-gline-tables-only");
        result.push_back("/clang:-fsave-optimization-record=yaml");
        result.push_back("/clang:-foptimization-record-file=" + std::string(yamlPath));
        result.push_back("/Fo" + std::string(objPath));
    } else {
        result.push_back("-c");
        if (!stripped->hasOptLevel)
            result.push_back("-O2");
        result.push_back("-gline-tables-only");
        result.push_back("-fsave-optimization-record=yaml");
        result.push_back("-foptimization-record-file=" + std::string(yamlPath));
        result.push_back("-o");
        result.push_back(std::string(objPath));
    }
    const auto tailOffset = static_cast<std::ptrdiff_t>(stripped->tailIndex);
    result.insert(result.end(), command.arguments.begin() + tailOffset, command.arguments.end());
    return result;
}

struct TempDirGuard {
    std::filesystem::path dir;
    explicit TempDirGuard(std::filesystem::path value) : dir(std::move(value)) {}
    TempDirGuard(const TempDirGuard&) = delete;
    TempDirGuard& operator=(const TempDirGuard&) = delete;
    ~TempDirGuard()
    {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
};

std::expected<std::filesystem::path, std::string> createTempOptDir()
{
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec)
        return std::unexpected("cannot locate temporary directory: " + ec.message());
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto dir = base / ("forge-opt-" + std::to_string(stamp) + "-" + std::to_string(attempt));
        if (std::filesystem::create_directory(dir, ec))
            return dir;
        if (ec)
            return std::unexpected("cannot create temporary directory: " + ec.message());
    }
    return std::unexpected("cannot reserve a unique temporary directory");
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

} // namespace

std::expected<StrippedCompileArgs, std::string> stripCompileOutputArgs(const CompileCommand& command,
                                                                       bool stripOptRemarks)
{
    StrippedCompileArgs stripped;
    stripped.clStyle = isClStyle(command);
    std::size_t end = command.arguments.size();

    for (std::size_t i = 1; i < end; ++i) {
        std::string_view original = command.arguments[i];
        if (original == "--") {
            end = i;
            break;
        }
        if (original.starts_with('@'))
            return std::unexpected("response files are not supported; expand them in compile_commands.json");
        std::string_view arg = original;
        if (stripped.clStyle && arg.starts_with("/clang:"))
            arg.remove_prefix(7);
        const bool takesValue = arg == "-o" || arg == "-MF" || arg == "-MT" || arg == "-MQ" || arg == "-MJ" ||
                                arg == "-serialize-diagnostics" ||
                                (stripped.clStyle && (arg == "/Fo" || arg == "/Fe" || arg == "/Fd" || arg == "/Fa" || arg == "/FA"));
        if (takesValue) {
            ++i;
            if (i == end || command.arguments[i] == "--")
                return std::unexpected(std::string(arg) + " is missing its value in compile_commands.json");
            continue;
        }
        if (arg == "-c" || arg == "-S" || arg == "-E" || arg == "-fsyntax-only" ||
            arg.starts_with("-o") || arg == "-M" || arg == "-MM" || arg == "-MD" || arg == "-MMD" ||
            arg == "-MP" || arg == "-MG" || arg.starts_with("-MF") || arg.starts_with("-MT") ||
            arg.starts_with("-MQ") || arg.starts_with("-MJ") || arg.starts_with("-serialize-diagnostics=") ||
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
    stripped.tailIndex = end;
    return stripped;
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

    OptReport report;
    report.units = selected->size();
    if (selected->empty()) {
        say(err, "forge opt: no matching translation units\n");
    } else {
        auto tempDir = createTempOptDir();
        if (!tempDir)
            return fail(tempDir.error());
        TempDirGuard tempGuard{ *tempDir };
        const auto yaml = *tempDir / "unit.opt.yaml";
        const std::string objPath = pathToUtf8(*tempDir / "unit.obj");
        const std::string yamlPath = pathToUtf8(yaml);

        std::array<std::optional<std::string>, 3> drivers;
        for (std::size_t i = 0; i < selected->size(); ++i) {
            const auto& unit = *(*selected)[i];
            say(err, "forge opt: [" + std::to_string(i + 1) + "/" + std::to_string(selected->size()) + "] " + unit.file + "\n");
            auto& driver = drivers[isClStyle(unit.command) ? 0 : unit.command.file.ends_with(".c") ? 1
                                                                                                   : 2];
            if (!driver) {
                auto clang = findPinnedClang(unit.command);
                if (!clang)
                    return fail(clang.error());
                driver = std::move(*clang);
            }
            auto compileArgs = optCompileArguments(unit.command, objPath, yamlPath);
            if (!compileArgs)
                return fail(unit.file + ": " + compileArgs.error());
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
                appendOptRemarks(report, parseOptYaml(*yamlBytes), opts->passFilter, opts->missedOnly,
                                 unit.command.directory, root);
                std::filesystem::remove(yaml, ec);
            }
            if (ec)
                return fail(yamlPath + ": " + ec.message());
        }
    }

    if (opts->text)
        say(out, formatOptText(report));
    else
        say(out, formatOptJson(report) + "\n");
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
        OptReport missedInline{ 2, {}, {} };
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

        std::string jsonText = formatOptJson(missedInline);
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

#undef OPT_CHECK
    std::fprintf(stderr, "opt: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
#endif
