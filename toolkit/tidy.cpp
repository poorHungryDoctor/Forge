#include "forge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <iterator>
#include <mutex>
#include <thread>
#include <tuple>

namespace {

constexpr std::string_view defaultTidyChecks =
    "-*,performance-*,bugprone-*,clang-analyzer-*,-bugprone-easily-swappable-parameters";

std::string tidyHelp()
{
    return "usage: forge tidy [--changed | --base <rev> | --all | <path>...]\n"
           "                  [--checks <list>] [--only-targets] [--system-headers] [--fix]\n"
           "                  [-j|--jobs <N>] [--text]\n"
           "\n"
           "Run clang-tidy " +
           std::string(clangFormatVersion) + " on C/C++ translation units.\n" + std::string(codeLoadsHelp) +
           "\n"
           "  --changed         Select units changed from HEAD plus untracked units\n"
           "                    (default).\n"
           "  --base <rev>      Select units changed between the merge base and HEAD;\n"
           "                    check current files.\n"
           "  --all             Select all units in compile_commands.json.\n"
           "  <path>...         Select specific source files, relative to the working\n"
           "                    directory.\n"
           "  --checks <list>   Replace the enabled checks with these comma-separated\n"
           "                    globs.\n"
           "  --only-targets    Limit findings to selected units and Git-changed\n"
           "                    headers they include.\n"
           "  --system-headers  Include system header findings (excluded by default).\n"
           "  --fix             Apply available fixes (read-only by default); runs\n"
           "                    one unit at a time.\n"
           "  -j, --jobs <N>    clang-tidy processes at once (default: available\n"
           "                    hardware threads).\n"
           "  --compile-commands <p>\n"
           "                    Explicit compile_commands.json path or build directory.\n"
           "  --text            Show diagnostics and per-check counts instead of JSON.\n"
           "  -h, --help        Show this help.\n"
           "\n"
           "Needs compile_commands.json at the repository root (or working directory\n"
           "outside Git). Uses each source's .clang-tidy config, or defaults to\n"
           "performance, bugprone, and analyzer checks.\n"
           "Example: forge tidy src/main.cpp --checks 'modernize-use-nullptr' --text\n"
           "Exit 0 when clean, 1 for findings, 2 for invalid input or an incomplete check.\n"
           "A unit clang-tidy skips (no database entry it matches) is named on stderr,\n"
           "is not counted as checked, and makes the check incomplete.\n";
}

struct TidyOptions {
    CompileTargets targets;
    bool help = false;
    std::optional<std::string> checks;
    bool onlyTargets = false;
    bool systemHeaders = false;
    bool fix = false;
    bool text = false;
    std::size_t jobs = 0; // 0: one per hardware thread
};

// The number of clang-tidy processes to run at once: --jobs, else one per hardware thread, never
// more than total units; one with --fix, whose edits to shared headers would otherwise race.
std::size_t tidyWorkerCount(const TidyOptions& opts, std::size_t total)
{
    if (opts.fix)
        return 1;
    const std::size_t wanted = opts.jobs != 0 ? opts.jobs : std::max(1u, std::thread::hardware_concurrency());
    return std::min(wanted, total);
}

std::expected<TidyOptions, std::string> parseTidyArgs(std::span<const std::string_view> args)
{
    TidyOptions opts;
    for (std::string_view arg : args) {
        if (arg == "--help" || arg == "-h") {
            opts.help = true;
            return opts;
        }
    }

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "--changed") {
            opts.targets.changed = true;
        } else if (arg == "--all") {
            opts.targets.all = true;
        } else if (arg == "--only-targets") {
            opts.onlyTargets = true;
        } else if (arg == "--system-headers") {
            opts.systemHeaders = true;
        } else if (arg == "--fix") {
            opts.fix = true;
        } else if (arg == "--text") {
            opts.text = true;
        } else if (arg == "--base") {
            if (opts.targets.base || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--base requires exactly one local revision");
            opts.targets.base = args[++i];
        } else if (arg == "--checks") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with("--"))
                return std::unexpected("--checks requires a non-empty check list");
            opts.checks = std::string(args[++i]);
        } else if (arg.starts_with("--checks=")) {
            std::string_view val = arg.substr(9);
            if (val.empty())
                return std::unexpected("--checks= requires a non-empty check list");
            opts.checks = std::string(val);
        } else if (auto jobs = parseJobsOption(args, i)) {
            if (!*jobs)
                return std::unexpected(jobs->error());
            opts.jobs = **jobs;
        } else if (auto cc = parseCompileCommandsFlag(args, i, opts.targets.compileCommands); !cc) {
            return std::unexpected(cc.error());
        } else if (*cc) {
            continue;
        } else if (arg.starts_with("-")) {
            return std::unexpected("unknown option " + std::string(arg));
        } else {
            opts.targets.paths.emplace_back(arg);
        }
    }

    if (opts.targets.conflicting())
        return std::unexpected("give --changed, --base, --all, or file paths, not a mix");
    if (opts.fix && opts.jobs > 1)
        return std::unexpected("--fix runs one clang-tidy at a time (fixes can edit shared headers); drop --jobs");

    return opts;
}

struct TidyDiagnostic {
    std::string file;
    std::uint64_t line = 0;
    std::uint64_t column = 0;
    std::string severity;
    std::string check;
    std::string message;

    bool operator==(const TidyDiagnostic& other) const = default;
};

bool parseDiagnosticLine(std::string_view rawLine, TidyDiagnostic& out)
{
    if (!rawLine.empty() && rawLine.back() == '\r')
        rawLine.remove_suffix(1);

    std::string_view message = rawLine;
    if (!rawLine.starts_with("warning: ") && !rawLine.starts_with("error: ")) {
        std::size_t at = std::min(rawLine.find(": warning: "), rawLine.find(": error: "));
        if (at == rawLine.npos)
            return false;
        std::string_view loc = rawLine.substr(0, at);
        std::size_t col = loc.rfind(':');
        if (col == loc.npos || col == 0)
            return false;
        std::size_t row = loc.rfind(':', col - 1);
        if (row == loc.npos || row == 0)
            return false;
        auto parseNumber = [](std::string_view text, std::uint64_t& value) {
            const char* end = text.data() + text.size();
            auto [p, ec] = std::from_chars(text.data(), end, value);
            return ec == std::errc() && p == end;
        };
        if (!parseNumber(loc.substr(row + 1, col - row - 1), out.line) ||
            !parseNumber(loc.substr(col + 1), out.column))
            return false;
        out.file = slashes(std::string(loc.substr(0, row)));
        message = rawLine.substr(at + 2);
    }

    const std::size_t colon = message.find(':');
    out.severity = message.substr(0, colon);
    std::string_view rest = trim(message.substr(colon + 1));
    if (!rest.empty() && rest.back() == ']') {
        std::size_t openBracket = rest.rfind('[');
        if (openBracket != std::string_view::npos && openBracket > 0 && rest[openBracket - 1] == ' ') {
            std::string_view candidate = rest.substr(openBracket + 1, rest.size() - openBracket - 2);
            if (!candidate.empty() && candidate.find(' ') == std::string_view::npos) {
                out.check = candidate;
                rest = trim(rest.substr(0, openBracket));
            }
        }
    }

    out.message = std::string(rest);
    return true;
}

std::vector<TidyDiagnostic> parseClangTidyDiagnostics(std::string_view output)
{
    std::vector<TidyDiagnostic> diagnostics;
    for (std::string_view line : splitLines(output)) {
        TidyDiagnostic diag;
        if (parseDiagnosticLine(line, diag))
            diagnostics.push_back(std::move(diag));
    }
    return diagnostics;
}

// Whether one clang-tidy run checked its unit, and why the check is incomplete (empty when it is
// not).
struct TidyVerdict {
    bool checked = false;
    std::string failure;
};

// Whether any error in diagnostics is a warning promoted by WarningsAsErrors, which makes
// clang-tidy exit 1 though the unit compiled.
bool tidyErrorsPromoted(std::span<const TidyDiagnostic> diagnostics)
{
    return std::any_of(diagnostics.begin(), diagnostics.end(), [](const TidyDiagnostic& d) {
        return d.severity == "error" && d.check.ends_with(",-warnings-as-errors");
    });
}

// The verdict on one clang-tidy run. result: the run; diagnostics: those parsed from both of its
// output streams. A compile error leaves the unit checked but the check incomplete. clang-tidy
// prints "Skipping <path>. Compile command not found." on stderr and exits 0 when no database entry
// matches the file it was given (`clang-tidy` 23.1.1, 2026-12-08), so a clean exit is not proof of
// a check: any line starting "Skipping " on either stream marks the unit unchecked.
TidyVerdict tidyVerdict(const ProcessResult& result, std::span<const TidyDiagnostic> diagnostics)
{
    for (std::string_view stream : { std::string_view(result.err), std::string_view(result.out) })
        for (std::string_view line : splitLines(stream))
            if (line = trim(line); line.starts_with("Skipping "))
                return { false, "clang-tidy did not check it: " + std::string(line) };
    const bool compileError = std::any_of(diagnostics.begin(), diagnostics.end(), [](const TidyDiagnostic& d) {
        return d.severity == "error" && !d.check.ends_with(",-warnings-as-errors");
    });
    if (compileError || (result.exitCode != 0 && !(result.exitCode == 1 && tidyErrorsPromoted(diagnostics)))) {
        std::string_view detail = trim(result.err.empty() ? result.out : result.err);
        std::string failure = "clang-tidy failed (exit " + std::to_string(result.exitCode) + ")";
        if (!detail.empty())
            failure += ": " + std::string(detail.substr(0, detail.find_first_of("\r\n")));
        return { true, std::move(failure) };
    }
    return { true, {} };
}

bool isTidyHeader(std::string_view path)
{
    const std::string ext = lowered(pathToUtf8(pathFromUtf8(path).extension()));
    return ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx" || ext == ".inl" ||
           ext == ".inc" || ext == ".ipp" || ext == ".tpp" || ext == ".cuh";
}

std::expected<std::vector<std::string>, std::string> tidyChangedHeaders(const TidyOptions& opts, const std::string& root)
{
    if (!opts.targets.paths.empty() || opts.targets.all) {
        auto git = repositoryPosition();
        if (!git)
            return std::vector<std::string>{};
    }

    auto git = [&](std::vector<std::string> args) -> std::expected<std::string, std::string> {
        std::vector<std::string> command{ "--no-optional-locks", "--no-replace-objects", "-c", "protocol.allow=never",
                                          "-c", "core.fsmonitor=false", "-C", root };
        std::move(args.begin(), args.end(), std::back_inserter(command));
        auto result = runProcess("git", command, "");
        if (!result)
            return std::unexpected(result.error());
        if (result->exitCode != 0)
            return std::unexpected(std::string(trim(result->err)));
        return std::move(result->out);
    };

    std::vector<std::string> diff{ "diff", "--name-only", "-z", "--no-ext-diff", "--no-renames", "--no-relative",
                                   "--diff-filter=AMT" };
    if (opts.targets.base) {
        auto base = git({ "rev-parse", "--verify", "--end-of-options", *opts.targets.base + "^{commit}" });
        if (!base)
            return std::unexpected(base.error());
        auto mergeBase = git({ "merge-base", std::string(trim(*base)), "HEAD" });
        if (!mergeBase)
            return std::unexpected(mergeBase.error());
        diff.emplace_back(trim(*mergeBase));
    }
    diff.emplace_back("HEAD");
    diff.emplace_back("--");
    auto changed = git(std::move(diff));
    if (!changed)
        return std::unexpected(changed.error());

    std::vector<std::string> headers;
    auto append = [&](std::string_view paths) {
        while (!paths.empty()) {
            const auto end = paths.find('\0');
            if (end == paths.npos)
                break;
            auto path = paths.substr(0, end);
            if (isTidyHeader(path)) {
                std::string full = joinPath(root, path);
                std::error_code ec;
                if (!std::filesystem::is_symlink(pathFromUtf8(full), ec))
                    headers.push_back(std::move(full));
            }
            paths.remove_prefix(end + 1);
        }
    };
    append(*changed);
    if (!opts.targets.base) {
        auto others = git({ "ls-files", "--others", "--exclude-standard", "-z" });
        if (!others)
            return std::unexpected(others.error());
        append(*others);
    }
    return headers;
}

std::string tidyPathKey(std::string_view path, std::string_view directory = {})
{
    auto full = pathFromUtf8(path);
    if (!full.is_absolute() && !directory.empty())
        full = pathFromUtf8(directory) / full;
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(full, ec);
    auto key = slashes(pathToUtf8(ec ? full.lexically_normal() : canonical));
#ifdef _WIN32
    return lowered(key);
#else
    return key;
#endif
}

std::string tidyHeaderFilter(const std::vector<std::string>& paths, std::string_view directory)
{
    if (paths.empty())
        return "^$";
    std::string regex = "^(";
    auto add = [&](std::string_view path) {
        if (regex.size() > 2)
            regex += '|';
        for (char c : path) {
#ifdef _WIN32
            if (c == '/') {
                regex += "[/\\\\]";
                continue;
            }
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
                const char lower = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
                regex += { '[', lower, static_cast<char>(lower - 'a' + 'A'), ']' };
                continue;
            }
#endif
            if (std::string_view(R"(\.^$|()[]*+?{})").find(c) != std::string_view::npos)
                regex += '\\';
            regex += c;
        }
    };
    // The header paths come from git (long names) and directory from compile_commands.json, which
    // can spell the same folder another way (a Windows 8.3 short name such as RUNNER~1 in CI's
    // TEMP), so relative paths are taken both as written and between canonical forms.
    std::vector<std::string> added;
    auto addPath = [&](const std::string& path) {
        if (std::find(added.begin(), added.end(), path) == added.end()) {
            added.push_back(path);
            add(path);
        }
    };
    auto canonical = [](std::string_view path) {
        std::error_code ec;
        auto full = std::filesystem::weakly_canonical(pathFromUtf8(path), ec);
        return ec ? pathFromUtf8(path) : full;
    };
    const auto canonicalDirectory = canonical(directory);
    for (const auto& path : paths) {
        const auto canonicalPath = canonical(path);
        addPath(slashes(path));
        addPath(slashes(pathToUtf8(canonicalPath)));
        for (const auto& relative : { pathFromUtf8(path).lexically_relative(pathFromUtf8(directory)),
                                      canonicalPath.lexically_relative(canonicalDirectory) }) {
            if (!relative.empty()) {
                auto local = slashes(pathToUtf8(relative));
                addPath(local);
                addPath("./" + local);
            }
        }
    }
    return regex + ")$";
}

std::optional<std::string> tidyReplacementPath(std::string_view field)
{
    field = trim(field);
    if (field.empty() || field.starts_with('"') || field.starts_with('|') || field.starts_with('>'))
        return std::nullopt;
    if (!field.starts_with('\''))
        return std::string(field);
    if (field.size() < 2 || !field.ends_with('\''))
        return std::nullopt;
    field.remove_prefix(1);
    field.remove_suffix(1);
    std::string path;
    for (std::size_t i = 0; i < field.size(); ++i) {
        path += field[i];
        if (field[i] == '\'' && (++i == field.size() || field[i] != '\''))
            return std::nullopt;
    }
    return path;
}

// clang-tidy can offer a fix in a different file than the displayed diagnostic. Check its
// exported replacement destinations before permitting the native --fix pass to write.
enum class TidyFixScope { noFixes, selected, excluded };

TidyFixScope tidyFixScope(std::string_view output, std::string_view directory,
                          const std::unordered_set<std::string>& targets)
{
    bool found = false;
    constexpr std::string_view field = "- FilePath:";
    for (auto line : splitLines(output)) {
        line = trim(line);
        if (!line.starts_with(field))
            continue;
        auto path = tidyReplacementPath(line.substr(field.size()));
        if (!path || !targets.contains(tidyPathKey(*path, directory)))
            return TidyFixScope::excluded;
        found = true;
    }
    return found ? TidyFixScope::selected : TidyFixScope::noFixes;
}

bool hasClangTidyConfig(std::string_view file)
{
    for (auto dir = pathFromUtf8(file).parent_path(); !dir.empty();) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(dir / ".clang-tidy", ec))
            return true;
        auto parent = dir.parent_path();
        if (parent == dir)
            break;
        dir = std::move(parent);
    }
    return false;
}

void emitTidyReport(const TidyOptions& opts, std::size_t checkedCount,
                    std::span<const TidyDiagnostic> diagnostics, std::size_t warningCount,
                    std::size_t errorCount, Sink out, Sink err)
{
    if (opts.text) {
        std::map<std::string_view, std::size_t> checkCounts;
        for (const TidyDiagnostic& d : diagnostics) {
            if (!d.file.empty())
                say(out, d.file + ":" + std::to_string(d.line) + ":" + std::to_string(d.column) + ": ");
            say(out, d.severity + ": " + d.message);
            if (!d.check.empty()) {
                say(out, " [" + d.check + "]");
                std::string_view check = d.check;
                if (check.ends_with(",-warnings-as-errors"))
                    check.remove_suffix(std::string_view(",-warnings-as-errors").size());
                ++checkCounts[check];
            }
            say(out, "\n");
        }
        if (!checkCounts.empty()) {
            say(out, "\nChecks:\n");
            for (const auto& [check, count] : checkCounts)
                say(out, "  " + std::string(check) + ": " + std::to_string(count) + "\n");
        }
    } else {
        JsonWriter json;
        json.beginObject()
            .key("checked")
            .integer(checkedCount)
            .key("diagnostics")
            .beginArray();
        for (const TidyDiagnostic& d : diagnostics) {
            json.beginObject()
                .key("file")
                .string(d.file)
                .key("line")
                .integer(d.line)
                .key("column")
                .integer(d.column)
                .key("severity")
                .string(d.severity)
                .key("check")
                .string(d.check)
                .key("message")
                .string(d.message)
                .endObject();
        }
        json.endArray()
            .key("counts")
            .beginObject()
            .key("warning")
            .integer(warningCount)
            .key("error")
            .integer(errorCount)
            .endObject()
            .endObject();
        say(out, json.text() + "\n");
    }

    say(err, "forge tidy: checked " + std::to_string(checkedCount) + " unit" + (checkedCount == 1 ? "" : "s") +
                 ", " + std::to_string(warningCount) + " warning" + (warningCount == 1 ? "" : "s") + ", " +
                 std::to_string(errorCount) + " error" + (errorCount == 1 ? "" : "s") + "\n");
}

// The compile_commands.json clang-tidy reads: each entry of database, its arguments passed through
// slashedOpenMp. Given the database itself, clang-tidy dropped clang-cl's -openmp as `-o penmp` and
// parsed OpenMP units without _OPENMP (LLVM 23.1.1, 2026-12-08).
std::string tidyDatabase(std::span<const DatabaseUnit* const> database)
{
    JsonWriter json;
    json.beginArray();
    for (const DatabaseUnit* entry : database) {
        const DatabaseUnit& unit = *entry;
        const bool clStyle = isClStyle(unit.command);
        json.beginObject().key("directory").string(unit.command.directory).key("file").string(unit.command.file).key("arguments").beginArray();
        for (const std::string& argument : unit.command.arguments)
            json.string(slashedOpenMp(argument, clStyle));
        json.endArray().endObject();
    }
    json.endArray();
    return json.text();
}

} // namespace

int tidyCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    const auto fail = [&](std::string_view message) {
        say(err, "forge tidy: " + std::string(message) + "\n");
        return 2;
    };
    auto parsedOpts = parseTidyArgs(args);
    if (!parsedOpts)
        return fail(parsedOpts.error());
    const TidyOptions& opts = *parsedOpts;
    if (opts.help) {
        sayHelp(out, tidyHelp());
        return 0;
    }

    auto position = compileTargetPosition(opts.targets);
    if (!position)
        return fail(position.error());
    const std::string& root = position->root;

    auto database = readDatabaseUnits(root, opts.targets.compileCommands);
    if (!database)
        return fail(database.error());
    auto selected = selectCompileUnits(*database, *position, opts.targets, "forge tidy", err);
    if (!selected)
        return fail(selected.error());

    if (selected->empty()) {
        emitTidyReport(opts, 0, {}, 0, 0, out, err);
        return 0;
    }

    std::vector<std::string> headers;
    std::unordered_set<std::string> targetPaths;
    if (opts.onlyTargets) {
        auto changed = tidyChangedHeaders(opts, root);
        const bool gitScope = !opts.targets.all && opts.targets.paths.empty();
        if (!changed && gitScope)
            return fail("cannot list changed headers: " + changed.error());
        if (changed)
            headers = std::move(*changed);
        for (const auto& header : headers)
            targetPaths.insert(tidyPathKey(header));
        for (const DatabaseUnit* unit : *selected)
            targetPaths.insert(tidyPathKey(unit->absolute));
    }

    auto clangTidy = selectTool("clang-tidy", findToolCandidates("clang-tidy"));
    if (!clangTidy)
        return fail(clangTidy.error());
    auto databaseDirectory = createTempDirectory("forge-tidy");
    if (!databaseDirectory)
        return fail(databaseDirectory.error());
    const std::string databasePath = pathToUtf8(databaseDirectory->path);
    // The entries of each file run, by the key selectCompileUnits chose them by; the database
    // clang-tidy reads holds these alone, so it can run no entry forge did not check.
    std::unordered_multimap<std::string, const DatabaseUnit*> entriesOf;
    std::vector<const DatabaseUnit*> checkedEntries;
    {
        std::unordered_set<std::string> chosen;
        for (const DatabaseUnit* unit : *selected)
            chosen.insert(normalizedPath(unit->file));
        for (const DatabaseUnit& unit : *database)
            if (std::string key = normalizedPath(unit.file); chosen.contains(key)) {
                entriesOf.emplace(std::move(key), &unit);
                checkedEntries.push_back(&unit);
            }
    }
    if (auto written = writeFileAtomically(joinPath(databasePath, "compile_commands.json"), tidyDatabase(checkedEntries)); !written)
        return fail(written.error());

    const std::size_t total = selected->size();
    const std::size_t workers = tidyWorkerCount(opts, total);
    std::atomic<std::size_t> nextIndex{ 0 };
    std::mutex progress;
    struct UnitResult {
        std::vector<TidyDiagnostic> diagnostics;
        std::string failure;
        bool checked = false;
        bool skippedFixes = false;
    };
    std::vector<UnitResult> results(total);

    auto worker = [&] {
        for (;;) {
            std::size_t idx = nextIndex.fetch_add(1, std::memory_order_relaxed);
            if (idx >= total)
                return;
            const DatabaseUnit& unit = *(*selected)[idx];
            {
                std::lock_guard lock(progress);
                say(err, "forge tidy: [" + std::to_string(idx + 1) + "/" + std::to_string(total) + "] " + unit.file + "\n");
            }
            std::vector<std::string> argv{ "-p", databasePath, "--quiet", "--use-color=false",
                                           opts.systemHeaders ? "--system-headers=true" : "--system-headers=false" };
            if (isClStyle(unit.command))
                argv.push_back("--extra-arg=-Wno-unused-command-line-argument"); // clang-tidy replaces /c with a syntax-only check.
            if (opts.checks)
                argv.push_back("--checks=-*," + *opts.checks);
            else if (!hasClangTidyConfig(unit.absolute))
                argv.push_back("--checks=" + std::string(defaultTidyChecks));
            if (opts.onlyTargets) {
                argv.push_back("--header-filter=" + (opts.fix ? tidyHeaderFilter(headers, unit.command.directory) : ".*"));
                if (opts.fix)
                    argv.emplace_back("--export-fixes=-");
            } else if (opts.fix) {
                argv.emplace_back("--fix");
            }
            argv.push_back(unit.absolute);

            UnitResult& report = results[idx];
            // clang-tidy reads the unit's arguments from the database itself, and its response
            // files by its own rule: they are checked as it will read them. It builds clang's jobs
            // only to take the -cc1 arguments, and runs none of them.
            // clang-tidy runs every entry of the file, each checked here.
            std::string refusal;
            for (auto [entry, last] = entriesOf.equal_range(normalizedPath(unit.file)); entry != last && refusal.empty(); ++entry) {
                const CompileCommand& command = entry->second->command;
                auto expanded = expandResponseFiles(command, ResponseFileRule::tooling);
                if (!expanded)
                    refusal = expanded.error();
                else if (auto checked = checkCodeLoads(*expanded, command); !checked)
                    refusal = checked.error();
                else if (auto compiler = checkCompilerPath(command); !compiler)
                    refusal = compiler.error();
            }
            if (!refusal.empty()) {
                report.failure = std::move(refusal);
                continue;
            }
            auto result = runProcess(*clangTidy, argv, "", root);
            if (!result) {
                report.failure = result.error();
                continue;
            }
            report.diagnostics = parseClangTidyDiagnostics(result->out);
            auto errDiags = parseClangTidyDiagnostics(result->err);
            std::move(errDiags.begin(), errDiags.end(), std::back_inserter(report.diagnostics));
            auto verdict = tidyVerdict(*result, report.diagnostics);
            report.checked = verdict.checked;
            report.failure = std::move(verdict.failure);
            if (report.failure.empty() && opts.fix && opts.onlyTargets && !report.diagnostics.empty()) {
                const auto fixScope = tidyFixScope(result->out, unit.command.directory, targetPaths);
                if (fixScope == TidyFixScope::excluded) {
                    report.skippedFixes = true;
                } else if (fixScope == TidyFixScope::selected) {
                    argv[argv.size() - 2] = "--fix";
                    auto fixed = runProcess(*clangTidy, argv, "", root);
                    if (!fixed || (fixed->exitCode != 0 && !(fixed->exitCode == 1 && tidyErrorsPromoted(report.diagnostics))))
                        report.failure = fixed ? "clang-tidy --fix failed (exit " + std::to_string(fixed->exitCode) + ")"
                                               : fixed.error();
                }
            }
            if (opts.onlyTargets) {
                std::erase_if(report.diagnostics, [&](const TidyDiagnostic& d) {
                    return !d.file.empty() && (d.severity != "error" || d.check.ends_with(",-warnings-as-errors")) &&
                           !targetPaths.contains(tidyPathKey(d.file, unit.command.directory));
                });
            }
            for (auto& d : report.diagnostics) {
                if (auto relative = underRoot(d.file, root))
                    d.file = std::move(*relative);
            }
        }
    };

    {
        std::vector<std::jthread> threads;
        threads.reserve(workers - 1);
        for (std::size_t w = 1; w < workers; ++w)
            threads.emplace_back(worker);
        worker();
    }

    bool incomplete = false;
    std::size_t checkedCount = 0;
    std::vector<TidyDiagnostic> allDiagnostics;
    for (std::size_t i = 0; i < total; ++i) {
        auto& report = results[i];
        checkedCount += report.checked;
        if (!report.failure.empty()) {
            say(err, "forge tidy: " + (*selected)[i]->file + ": " + report.failure + "\n");
            incomplete = true;
        }
        if (report.skippedFixes)
            say(err, "forge tidy: " + (*selected)[i]->file + ": skipped fixes with out-of-scope replacements\n");
        std::move(report.diagnostics.begin(), report.diagnostics.end(), std::back_inserter(allDiagnostics));
    }

    std::sort(allDiagnostics.begin(), allDiagnostics.end(), [](const TidyDiagnostic& a, const TidyDiagnostic& b) {
        return std::tie(a.file, a.line, a.column, a.severity, a.check, a.message) <
               std::tie(b.file, b.line, b.column, b.severity, b.check, b.message);
    });
    allDiagnostics.erase(std::unique(allDiagnostics.begin(), allDiagnostics.end()), allDiagnostics.end());

    std::size_t warningCount = 0;
    std::size_t errorCount = 0;
    for (const TidyDiagnostic& d : allDiagnostics) {
        if (d.severity == "error")
            ++errorCount;
        else if (d.severity == "warning")
            ++warningCount;
    }

    emitTidyReport(opts, checkedCount, allDiagnostics, warningCount, errorCount, out, err);
    return incomplete ? 2 : allDiagnostics.empty() ? 0
                                                   : 1;
}

#ifdef FORGE_TESTS
namespace {

int tidyTestFailures = 0;

void tidyCheck(bool ok, const char* expr, int line)
{
    if (ok)
        return;
    ++tidyTestFailures;
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, line, expr);
}

#define CHECK(expr) tidyCheck(static_cast<bool>(expr), #expr, __LINE__)

void testParseClangTidyDiagnostics()
{
    const std::string sample =
        "C:\\repo\\toolkit\\foo.cpp:12:5: warning: use nullptr [modernize-use-nullptr]\n"
        "C:/repo/toolkit/foo.cpp:15:10: error: 'x' was not declared in this scope [clang-diagnostic-error]\n"
        "C:\\repo\\toolkit\\foo.cpp:15:10: note: expanded from macro 'X'\n"
        "toolkit/bar.cpp:3:1: warning: unused variable 'v'\n"
        "error: unknown argument: '-bad-option' [clang-diagnostic-error]\n";
    auto diags = parseClangTidyDiagnostics(sample);
    CHECK(diags.size() == 4);
    if (diags.size() == 4) {
        CHECK(diags[0].file == "C:/repo/toolkit/foo.cpp");
        CHECK(diags[0].line == 12);
        CHECK(diags[0].column == 5);
        CHECK(diags[0].severity == "warning");
        CHECK(diags[0].check == "modernize-use-nullptr");
        CHECK(diags[0].message == "use nullptr");

        CHECK(diags[1].file == "C:/repo/toolkit/foo.cpp");
        CHECK(diags[1].line == 15);
        CHECK(diags[1].column == 10);
        CHECK(diags[1].severity == "error");
        CHECK(diags[1].check == "clang-diagnostic-error");
        CHECK(diags[1].message == "'x' was not declared in this scope");

        CHECK(diags[2].file == "toolkit/bar.cpp");
        CHECK(diags[2].line == 3);
        CHECK(diags[2].column == 1);
        CHECK(diags[2].severity == "warning");
        CHECK(diags[2].check.empty());
        CHECK(diags[2].message == "unused variable 'v'");
        CHECK(diags[3].file.empty() && diags[3].line == 0 && diags[3].column == 0);
        CHECK(diags[3].severity == "error" && diags[3].message == "unknown argument: '-bad-option'");
    }
}

void testParseTidyOptions()
{
    {
        std::vector<std::string_view> args{};
        auto opts = parseTidyArgs(args);
        CHECK(opts.has_value());
        if (opts) {
            CHECK(!opts->targets.conflicting());
            CHECK(!opts->targets.all);
            CHECK(!opts->fix);
            CHECK(!opts->text);
        }
    }
    {
        std::vector<std::string_view> args{ "--base", "main", "--checks", "bugprone-*", "--fix", "--text",
                                             "--only-targets", "--system-headers" };
        auto opts = parseTidyArgs(args);
        CHECK(opts.has_value());
        if (opts) {
            CHECK(opts->targets.base == "main");
            CHECK(opts->checks == "bugprone-*");
            CHECK(opts->fix == true);
            CHECK(opts->text == true);
            CHECK(opts->onlyTargets && opts->systemHeaders);
            CHECK(!opts->targets.changed);
        }
    }
    {
        std::vector<std::string_view> args{ "--checks=performance-*" };
        auto opts = parseTidyArgs(args);
        CHECK(opts.has_value());
        if (opts)
            CHECK(opts->checks == "performance-*");
    }
    {
        std::vector<std::string_view> args{ "--all", "--changed" };
        CHECK(!parseTidyArgs(args).has_value());
    }
    {
        std::vector<std::string_view> args{ "--base" };
        CHECK(!parseTidyArgs(args).has_value());
    }
    {
        std::vector<std::string_view> args{ "--unknown" };
        CHECK(!parseTidyArgs(args).has_value());
    }
    CHECK(!parseTidyArgs(std::array<std::string_view, 2>{ "--checks", "--text" }));
}

void testTidyJobs()
{
    auto jobsOf = [](std::vector<std::string_view> args) -> std::optional<std::size_t> {
        auto opts = parseTidyArgs(args);
        return opts ? std::optional<std::size_t>(opts->jobs) : std::nullopt;
    };
    CHECK(jobsOf({}) == 0u);
    CHECK(jobsOf({ "-j", "3" }) == 3u);
    CHECK(jobsOf({ "--jobs=12" }) == 12u);
    CHECK(jobsOf({ "--fix", "--jobs", "1" }) == 1u);
    CHECK(!jobsOf({ "--jobs", "0" }));
    CHECK(!jobsOf({ "--jobs" }));
    CHECK(!jobsOf({ "--jobs=x" }));
    CHECK(!jobsOf({ "--fix", "--jobs", "2" }));

    // Workers: --jobs, else the hardware threads, never more than the units; one with --fix.
    TidyOptions opts;
    const std::size_t hardware = std::max(1u, std::thread::hardware_concurrency());
    CHECK(tidyWorkerCount(opts, 1000) == std::min<std::size_t>(hardware, 1000));
    opts.jobs = hardware + 5;
    CHECK(tidyWorkerCount(opts, 1000) == hardware + 5);
    CHECK(tidyWorkerCount(opts, 2) == 2);
    opts.jobs = 0;
    opts.fix = true;
    CHECK(tidyWorkerCount(opts, 1000) == 1);
}

void testTidyReplacementScope()
{
    const std::string directory = pathToUtf8(std::filesystem::current_path());
    std::unordered_set<std::string> paths{ tidyPathKey("that's selected.cpp", directory) };
    constexpr std::string_view selected =
        "      Replacements:\n"
        "        - FilePath:        'that''s selected.cpp'\n"
        "          Offset:          0\n";
    CHECK(tidyFixScope(selected, directory, paths) == TidyFixScope::selected);
    CHECK(tidyFixScope(std::string(selected) + "        - FilePath: ../untouched.h\n", directory, paths) ==
          TidyFixScope::excluded);
    CHECK(tidyFixScope("        - FilePath: \"nonliteral\\tfile.h\"\n", directory, paths) == TidyFixScope::excluded);
}

// clang-tidy 23.1.1 exits 0 having checked nothing when no database entry matches the file: the run
// must read as a skipped unit, not a clean one.
void testTidyVerdict()
{
    constexpr std::string_view skip = "Skipping C:\\repo\\m.c. Compile command not found.";
    auto skipped = tidyVerdict(ProcessResult{ 0, "", std::string(skip) + "\r\n" }, {});
    CHECK(!skipped.checked);
    CHECK(skipped.failure.find(skip) != std::string::npos);

    auto clean = tidyVerdict(ProcessResult{ 0, "", "" }, {});
    CHECK(clean.checked && clean.failure.empty());

    // A compile error is a checked unit whose check is incomplete; a promoted warning is a finding.
    std::vector<TidyDiagnostic> compileError{ { "m.c", 1, 10, "error", "clang-diagnostic-error", "'a.h' file not found" } };
    auto broken = tidyVerdict(ProcessResult{ 1, "m.c:1:10: error: 'a.h' file not found [clang-diagnostic-error]\n", "" }, compileError);
    CHECK(broken.checked && broken.failure.starts_with("clang-tidy failed (exit 1)"));
    std::vector<TidyDiagnostic> promoted{ { "m.c", 1, 1, "error", "modernize-use-nullptr,-warnings-as-errors", "use nullptr" } };
    auto finding = tidyVerdict(ProcessResult{ 1, "", "" }, promoted);
    CHECK(finding.checked && finding.failure.empty());
}

#undef CHECK

} // namespace

int runTidyTests()
{
    tidyTestFailures = 0;
    testParseClangTidyDiagnostics();
    testParseTidyOptions();
    testTidyJobs();
    testTidyReplacementScope();
    testTidyVerdict();
    return tidyTestFailures;
}
#endif
