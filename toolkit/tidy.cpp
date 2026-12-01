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
           "                  [--checks <list>] [--fix] [--text]\n"
           "\n"
           "Run clang-tidy " +
           std::string(clangFormatVersion) + " on C/C++ translation units.\n"
                                             "\n"
                                             "  --changed        Select units changed from HEAD plus untracked units (default).\n"
                                             "  --base <rev>     Select units changed between the merge base and HEAD; check current files.\n"
                                             "  --all            Select all units in compile_commands.json.\n"
                                             "  <path>...        Select specific source files, relative to the working directory.\n"
                                             "  --checks <list>  Replace the enabled checks with these comma-separated globs.\n"
                                             "  --fix            Apply available fixes to source files (read-only by default).\n"
                                             "  --text           Show diagnostics as text instead of JSON.\n"
                                             "  -h, --help       Show this help.\n"
                                             "\n"
                                             "Needs compile_commands.json at the repository root (or working directory outside Git).\n"
                                             "Uses each source's .clang-tidy config, or defaults to performance, bugprone, and analyzer checks.\n"
                                             "Example: forge tidy src/main.cpp --checks 'modernize-use-nullptr' --text\n"
                                             "Exit 0 when clean, 1 for findings, 2 for invalid input or an incomplete check.\n";
}

struct TidyOptions {
    CompileTargets targets;
    bool help = false;
    std::optional<std::string> checks;
    bool fix = false;
    bool text = false;
};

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
        } else if (arg.starts_with("-")) {
            return std::unexpected("unknown option " + std::string(arg));
        } else {
            opts.targets.paths.emplace_back(arg);
        }
    }

    if (opts.targets.conflicting())
        return std::unexpected("give --changed, --base, --all, or file paths, not a mix");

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

bool parseDiagnosticLine(std::string_view rawLine, std::string_view root, TidyDiagnostic& out)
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
        if (auto relative = underRoot(out.file, root))
            out.file = std::move(*relative);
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

std::vector<TidyDiagnostic> parseClangTidyDiagnostics(std::string_view output, std::string_view root)
{
    std::vector<TidyDiagnostic> diagnostics;
    for (std::string_view line : splitLines(output)) {
        TidyDiagnostic diag;
        if (parseDiagnosticLine(line, root, diag))
            diagnostics.push_back(std::move(diag));
    }
    return diagnostics;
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
        for (const TidyDiagnostic& d : diagnostics) {
            if (!d.file.empty())
                say(out, d.file + ":" + std::to_string(d.line) + ":" + std::to_string(d.column) + ": ");
            say(out, d.severity + ": " + d.message);
            if (!d.check.empty())
                say(out, " [" + d.check + "]");
            say(out, "\n");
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

    auto database = readDatabaseUnits(root);
    if (!database)
        return fail(database.error());
    auto selected = selectCompileUnits(*database, *position, opts.targets, "forge tidy", err);
    if (!selected)
        return fail(selected.error());

    if (selected->empty()) {
        emitTidyReport(opts, 0, {}, 0, 0, out, err);
        return 0;
    }

    auto clangTidy = selectTool("clang-tidy", findToolCandidates("clang-tidy"));
    if (!clangTidy)
        return fail(clangTidy.error());

    const std::size_t total = selected->size();
    const std::size_t workers = opts.fix ? 1 : std::min<std::size_t>({ std::max(1u, std::thread::hardware_concurrency()), total, 8 });
    std::atomic<std::size_t> nextIndex{ 0 };
    std::mutex progress;
    struct UnitResult {
        std::vector<TidyDiagnostic> diagnostics;
        std::string failure;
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
            std::vector<std::string> argv{ "-p", root, "--quiet", "--use-color=false" };
            if (isClStyle(unit.command))
                argv.push_back("--extra-arg=-Wno-unused-command-line-argument"); // clang-tidy replaces /c with a syntax-only check.
            if (opts.checks)
                argv.push_back("--checks=-*," + *opts.checks);
            else if (!hasClangTidyConfig(unit.absolute))
                argv.push_back("--checks=" + std::string(defaultTidyChecks));
            if (opts.fix)
                argv.emplace_back("--fix");
            argv.push_back(unit.absolute);

            UnitResult& report = results[idx];
            auto result = runProcess(*clangTidy, argv, "", root);
            if (!result) {
                report.failure = result.error();
                continue;
            }
            report.diagnostics = parseClangTidyDiagnostics(result->out, root);
            auto errDiags = parseClangTidyDiagnostics(result->err, root);
            std::move(errDiags.begin(), errDiags.end(), std::back_inserter(report.diagnostics));
            bool promoted = false;
            bool compileError = false;
            for (const auto& diag : report.diagnostics) {
                if (diag.severity != "error")
                    continue;
                if (diag.check.ends_with(",-warnings-as-errors"))
                    promoted = true;
                else
                    compileError = true;
            }
            if (compileError || (result->exitCode != 0 && !(result->exitCode == 1 && promoted))) {
                std::string_view detail = trim(result->err.empty() ? result->out : result->err);
                report.failure = "clang-tidy failed (exit " + std::to_string(result->exitCode) + ")";
                if (!detail.empty())
                    report.failure += ": " + std::string(detail.substr(0, detail.find_first_of("\r\n")));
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
    std::vector<TidyDiagnostic> allDiagnostics;
    for (std::size_t i = 0; i < total; ++i) {
        auto& report = results[i];
        if (!report.failure.empty()) {
            say(err, "forge tidy: " + (*selected)[i]->file + ": " + report.failure + "\n");
            incomplete = true;
        }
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

    emitTidyReport(opts, total, allDiagnostics, warningCount, errorCount, out, err);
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
    auto diags = parseClangTidyDiagnostics(sample, "C:/repo");
    CHECK(diags.size() == 4);
    if (diags.size() == 4) {
        CHECK(diags[0].file == "toolkit/foo.cpp");
        CHECK(diags[0].line == 12);
        CHECK(diags[0].column == 5);
        CHECK(diags[0].severity == "warning");
        CHECK(diags[0].check == "modernize-use-nullptr");
        CHECK(diags[0].message == "use nullptr");

        CHECK(diags[1].file == "toolkit/foo.cpp");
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
        std::vector<std::string_view> args{ "--base", "main", "--checks", "bugprone-*", "--fix", "--text" };
        auto opts = parseTidyArgs(args);
        CHECK(opts.has_value());
        if (opts) {
            CHECK(opts->targets.base == "main");
            CHECK(opts->checks == "bugprone-*");
            CHECK(opts->fix == true);
            CHECK(opts->text == true);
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

#undef CHECK

} // namespace

int runTidyTests()
{
    tidyTestFailures = 0;
    testParseClangTidyDiagnostics();
    testParseTidyOptions();
    return tidyTestFailures;
}
#endif
