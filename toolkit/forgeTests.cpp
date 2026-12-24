// Tests of forge.cpp, run by tests.cpp.
#include "tests.h"
#include "version.h"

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

// `forge help options` is the option names' record: the names every command shares, then each
// retired name with its replacement and the commands that had it. The list is written out here, not
// read from retiredOption's table, so a row or a command the listing drops fails. The index names
// the topic, and an unknown topic is an error, not the index.
void helpOptionsListsSharedAndRetiredNames()
{
    Result r = runForge({ "help", "options" });
    CHECK(r.code == 0);
    CHECK(r.err.empty());
    CHECK(r.out.starts_with("usage: forge help options\n"));
    for (std::string_view line : splitLines(r.out))
        CHECK(line.size() <= 80);
    for (std::string_view shared : { "\n  -j N, --jobs N  ", "\n  --top N  ", "\n  --<name>-ms N  ", "\n  --apply  " })
        CHECK(r.out.find(shared) != std::string::npos);
    constexpr std::string_view retired =
        "\n"
        "Retired names. Each exits 2 with one line that names its replacement:\n"
        "  --threads is now --jobs\n"
        "      grep, seek, du, deps, impact\n"
        "  --limit is now --top\n"
        "      grep, seek, impact, plan critical, similar, json get, json diff, eval\n"
        "  --workers is now --jobs\n"
        "      plan schedule, plan diff, plan whatif\n"
        "  --save is now --out\n"
        "      buildtime\n"
        "  --sample is now --sample-ms\n"
        "      ps\n"
        "  --interval is now --interval-ms\n"
        "      ps top, watch\n"
        "  --timeout is now --timeout-ms\n"
        "      ps kill, ps wait, locks\n"
        "  --stall-timeout is now --stall-timeout-ms, which takes milliseconds\n"
        "      watch\n"
        "  --report is now --json\n"
        "      clean\n"
        "  --yes is now --apply\n"
        "      ps kill, ps suspend, ps resume, ps priority, locks\n"
        "  --dry-run is retired: previewing is now the default; --apply makes the change\n"
        "      ps kill, ps suspend, ps resume, ps priority, locks, clean, plan run\n";
    CHECK(r.out.ends_with(retired));
    if (!r.out.ends_with(retired))
        std::fprintf(stderr, "forge help options printed:\n%s", r.out.c_str());

    CHECK(runForge({ "help" }).out.find("`forge help options`") != std::string::npos);

    for (const auto& args : std::vector<std::vector<std::string_view>>{ { "help", "option" }, { "help", "options", "grep" } }) {
        Result unknown = runForge(args);
        CHECK(unknown.code == 1);
        CHECK(unknown.out.empty());
        CHECK(unknown.err == "forge help: the only topic is `options`; a command's help is `forge <command> --help`\n");
    }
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

#ifdef _WIN32
// The fetched MSVC sysroot (README "Prerequisites"): the pinned toolset's directory under the cache
// root, and INCLUDE and LIB lists naming the pinned toolset and SDK inside it.
void msvcSysrootIsThePinnedToolsetUnderTheCacheRoot()
{
    const MsvcSysroot sysroot = msvcSysroot("C:\\Users\\x\\AppData\\Local");
    const std::string root = "C:\\Users\\x\\AppData\\Local\\toolchains\\msvc-" + std::string(msvcToolsVersion);
    const std::string vc = root + "\\VC\\Tools\\MSVC\\" + std::string(msvcToolsVersion);
    const std::string include = root + "\\Windows Kits\\10\\Include\\" + std::string(windowsSdkVersion);
    const std::string lib = root + "\\Windows Kits\\10\\Lib\\" + std::string(windowsSdkVersion);
    CHECK(sysroot.root == root);
    CHECK(sysroot.include == vc + "\\include;" + include + "\\ucrt;" + include + "\\um;" + include + "\\shared;" + include + "\\winrt");
    CHECK(sysroot.lib == vc + "\\lib\\x64;" + lib + "\\ucrt\\x64;" + lib + "\\um\\x64");
    const MsvcSysroot none = msvcSysroot("");
    CHECK(none.root.empty() && none.include.empty() && none.lib.empty());
}
#endif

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

// --- shared graph algorithms (forge.h): components, dominators ---

namespace {
using TestGraph = std::vector<std::vector<std::size_t>>;
constexpr std::size_t noNode = std::numeric_limits<std::size_t>::max();

// Nodes reached from `root` by a plain search that never enters `removed` (noNode removes nothing).
std::vector<bool> graphReach(const TestGraph& g, std::size_t root, std::size_t removed)
{
    std::vector<bool> seen(g.size(), false);
    if (root == removed)
        return seen;
    std::vector<std::size_t> work{ root };
    seen[root] = true;
    while (!work.empty()) {
        std::size_t u = work.back();
        work.pop_back();
        for (std::size_t v : g[u]) {
            if (v != removed && !seen[v]) {
                seen[v] = true;
                work.push_back(v);
            }
        }
    }
    return seen;
}

// Random graph: `edges` pairs drawn uniformly (so self-loops and repeated pairs occur by chance);
// `dag` keeps only forward pairs u < v.
TestGraph randomGraph(std::mt19937& rng, std::size_t n, std::size_t edges, bool dag)
{
    TestGraph g(n);
    for (std::size_t i = 0; i < edges; ++i) {
        std::size_t u = rng() % n;
        std::size_t v = rng() % n;
        if (dag && u >= v)
            continue;
        g[u].push_back(v);
        if (rng() % 8 == 0)
            g[u].push_back(v); // a deliberate multi-edge
    }
    return g;
}

// Checks immediateDominators against the definition: d dominates v iff v is unreachable from the
// root once d is removed (a node dominates itself); the immediate dominator of v is the strict
// dominator that every other strict dominator also dominates.
void checkDominatorsAgainstDefinition(const TestGraph& g, std::size_t root)
{
    const std::size_t n = g.size();
    std::vector<std::size_t> idom = immediateDominators(g, root);
    CHECK(idom.size() == n);
    if (idom.size() != n)
        return;
    std::vector<bool> reachable = graphReach(g, root, noNode);
    std::vector<std::vector<bool>> without(n);
    for (std::size_t d = 0; d < n; ++d)
        without[d] = graphReach(g, root, d);
    auto dominates = [&](std::size_t d, std::size_t v) { return reachable[v] && !without[d][v]; };
    for (std::size_t v = 0; v < n; ++v) {
        if (!reachable[v]) {
            CHECK(idom[v] == dominatorUnreachable);
            continue;
        }
        if (v == root) {
            CHECK(idom[v] == root);
            continue;
        }
        std::size_t expected = noNode;
        for (std::size_t d = 0; d < n; ++d) {
            if (d == v || !dominates(d, v))
                continue;
            bool closest = true;
            for (std::size_t other = 0; other < n; ++other) {
                if (other != v && other != d && dominates(other, v) && !dominates(other, d))
                    closest = false;
            }
            if (closest)
                expected = d;
        }
        CHECK(idom[v] == expected);
    }
}
} // namespace

void graphAlgorithmTests()
{
    std::mt19937 rng(20261209);

    // Dominators: 400 graphs with cycles, self-loops, multi-edges and unreachable nodes, 200 DAGs.
    for (int i = 0; i < 600; ++i) {
        bool dag = i >= 400;
        std::size_t n = 1 + rng() % 22;
        TestGraph g = randomGraph(rng, n, rng() % (3 * n + 1), dag);
        checkDominatorsAgainstDefinition(g, dag ? 0 : rng() % n);
    }
    {
        // Hand-derived: the diamond 0->{1,2}->3 has idom(3) = 0; the loop 0->1->2->1, 2->3 has
        // idom(1) = 0, idom(2) = 1, idom(3) = 2; node 4 is unreachable.
        TestGraph diamond{ { 1, 2 }, { 3 }, { 3 }, {} };
        CHECK((immediateDominators(diamond, 0) == std::vector<std::size_t>{ 0, 0, 0, 0 }));
        TestGraph loop{ { 1 }, { 2 }, { 1, 3 }, {}, {} };
        CHECK((immediateDominators(loop, 0) ==
               std::vector<std::size_t>{ 0, 0, 1, 2, dominatorUnreachable }));
    }
    {
        // A 100k-node chain: iterative, so no stack overflow; idom(i) = i - 1.
        const std::size_t n = 100000;
        TestGraph chain(n);
        for (std::size_t i = 0; i + 1 < n; ++i)
            chain[i].push_back(i + 1);
        std::vector<std::size_t> idom = immediateDominators(chain, 0);
        bool ok = idom.size() == n && idom[0] == 0;
        for (std::size_t i = 1; ok && i < n; ++i)
            ok = idom[i] == i - 1;
        CHECK(ok);
    }

    // Components: against mutual reachability, on random graphs; completion order checked too.
    for (int i = 0; i < 300; ++i) {
        std::size_t n = 1 + rng() % 20;
        TestGraph g = randomGraph(rng, n, rng() % (2 * n + 1), false);
        std::vector<std::vector<bool>> reach(n);
        for (std::size_t u = 0; u < n; ++u)
            reach[u] = graphReach(g, u, noNode);
        auto comps = stronglyConnectedComponents(g);
        std::vector<std::size_t> componentOf(n, noNode);
        bool wellFormed = true;
        for (std::size_t c = 0; c < comps.size(); ++c) {
            wellFormed = wellFormed && !comps[c].empty() && std::is_sorted(comps[c].begin(), comps[c].end());
            for (std::size_t v : comps[c]) {
                wellFormed = wellFormed && componentOf[v] == noNode;
                componentOf[v] = c;
            }
        }
        CHECK(wellFormed);
        bool partition = true;
        for (std::size_t u = 0; u < n; ++u) {
            partition = partition && componentOf[u] != noNode;
            for (std::size_t v = 0; v < n; ++v) {
                bool mutual = reach[u][v] && reach[v][u];
                partition = partition && (mutual == (componentOf[u] == componentOf[v]));
                // A component comes before any component that reaches it.
                if (reach[u][v] && componentOf[u] != componentOf[v])
                    partition = partition && componentOf[v] < componentOf[u];
            }
        }
        CHECK(partition);
    }
    {
        // A 100k-node ring is one component; the same nodes as a chain are 100k singletons.
        const std::size_t n = 100000;
        TestGraph ring(n);
        for (std::size_t i = 0; i < n; ++i)
            ring[i].push_back((i + 1) % n);
        auto ringComps = stronglyConnectedComponents(ring);
        CHECK(ringComps.size() == 1 && ringComps[0].size() == n);
        ring[n - 1].clear();
        CHECK(stronglyConnectedComponents(ring).size() == n);
    }

    // Topological order: taking the smallest (rank, node) among ready nodes gives the
    // lexicographically smallest valid order, found here by trying every permutation of relabelled
    // random DAGs with tied ranks; a cycle throws.
    for (int i = 0; i < 200; ++i) {
        const std::size_t n = 1 + rng() % 7;
        const TestGraph g = randomGraph(rng, n, rng() % (2 * n + 1), true);
        std::vector<std::size_t> label(n), rank(n);
        std::iota(label.begin(), label.end(), std::size_t{ 0 });
        for (std::size_t k = n; k > 1; --k)
            std::swap(label[k - 1], label[rng() % k]);
        TestGraph h(n);
        for (std::size_t u = 0; u < n; ++u)
            for (std::size_t v : g[u])
                h[label[u]].push_back(label[v]);
        for (std::size_t& r : rank)
            r = rng() % 3;
        auto key = [&](const std::vector<std::size_t>& order) {
            std::vector<std::pair<std::size_t, std::size_t>> k;
            for (std::size_t v : order)
                k.push_back({ rank[v], v });
            return k;
        };
        std::vector<std::size_t> perm(n), best;
        std::iota(perm.begin(), perm.end(), std::size_t{ 0 });
        do {
            std::vector<std::size_t> pos(n);
            for (std::size_t p = 0; p < n; ++p)
                pos[perm[p]] = p;
            bool valid = true;
            for (std::size_t u = 0; u < n; ++u)
                for (std::size_t v : h[u])
                    valid = valid && pos[u] < pos[v];
            if (valid && (best.empty() || key(perm) < key(best)))
                best = perm;
        } while (std::next_permutation(perm.begin(), perm.end()));
        CHECK(topologicalOrder(h, rank) == best);
    }
    bool threw = false;
    try {
        (void)topologicalOrder(TestGraph{ { 1 }, { 0 } }, std::vector<std::size_t>{ 0, 0 });
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

// Every retired option name, in the command that had it, is refused with exit 2 and one line that
// names its replacement (one name per idea: --jobs, --top, --out, -ms durations, --apply). The
// table is written out per command, not read from retiredOption's own, so a parser that never asks
// it fails here. A retired name as an option's value, or after `--`, is an ordinary argument.
void retiredOptionsNameTheirReplacement()
{
    struct Case {
        std::vector<std::string_view> args;
        std::string_view message;
    };
    const std::vector<Case> cases = {
        { { "grep", "--threads", "2", "x" }, "forge grep: --threads is now --jobs\n" },
        { { "grep", "--threads=2", "x" }, "forge grep: --threads is now --jobs\n" },
        { { "grep", "--limit", "5", "x" }, "forge grep: --limit is now --top\n" },
        { { "du", "--threads", "2" }, "forge du: --threads is now --jobs\n" },
        { { "deps", "--threads", "2" }, "forge deps: --threads is now --jobs\n" },
        { { "impact", "--threads", "2" }, "forge impact: --threads is now --jobs\n" },
        { { "impact", "--limit", "5" }, "forge impact: --limit is now --top\n" },
        { { "plan", "schedule", "--workers", "2" }, "forge plan schedule: --workers is now --jobs\n" },
        { { "plan", "diff", "--workers", "2" }, "forge plan diff: --workers is now --jobs\n" },
        { { "plan", "whatif", "--workers", "2" }, "forge plan whatif: --workers is now --jobs\n" },
        { { "plan", "critical", "--limit", "5" }, "forge plan critical: --limit is now --top\n" },
        { { "similar", "--find", "x", "--limit", "5" }, "forge similar: --limit is now --top\n" },
        { { "json", "get", ".a", "--limit", "5" }, "forge json: --limit is now --top\n" },
        { { "json", "diff", "a", "b", "--limit", "5" }, "forge json: --limit is now --top\n" },
        { { "eval", "a", "b", "--limit", "5" }, "forge eval: --limit is now --top\n" },
        { { "buildtime", "--save", "x.json" }, "forge buildtime: --save is now --out\n" },
        { { "locks", "x", "--kill", "--timeout", "5" }, "forge locks: --timeout is now --timeout-ms\n" },
        { { "watch", "--once", "--interval", "100" }, "forge watch: --interval is now --interval-ms\n" },
        { { "watch", "--once", "--stall-timeout", "5" },
          "forge watch: --stall-timeout is now --stall-timeout-ms, which takes milliseconds\n" },
        { { "clean", "--report" }, "forge clean: --report is now --json\n" },
        { { "clean", "--dry-run" }, "forge clean: --dry-run is retired: previewing is now the default; --apply makes the change\n" },
        { { "plan", "run", "--dry-run" }, "forge plan run: --dry-run is retired: previewing is now the default; --apply makes the change\n" },
        { { "locks", "x", "--kill", "--yes" }, "forge locks: --yes is now --apply\n" },
        { { "locks", "x", "--kill", "--dry-run" }, "forge locks: --dry-run is retired: previewing is now the default; --apply makes the change\n" },
#ifdef _WIN32
        { { "seek", "--threads", "2", "x" }, "forge seek: --threads is now --jobs\n" },
        { { "seek", "--limit", "5", "x" }, "forge seek: --limit is now --top\n" },
        { { "ps", "--sample", "100" }, "forge ps: --sample is now --sample-ms\n" },
        { { "ps", "top", "--once", "--interval", "0" }, "forge ps top: --interval is now --interval-ms\n" },
        { { "ps", "kill", "4", "--timeout", "5" }, "forge ps kill: --timeout is now --timeout-ms\n" },
        { { "ps", "wait", "4", "--timeout", "5" }, "forge ps wait: --timeout is now --timeout-ms\n" },
        { { "ps", "kill", "4", "--yes" }, "forge ps kill: --yes is now --apply\n" },
        { { "ps", "kill", "4", "--dry-run" }, "forge ps kill: --dry-run is retired: previewing is now the default; --apply makes the change\n" },
        { { "ps", "suspend", "4", "--yes" }, "forge ps suspend: --yes is now --apply\n" },
        { { "ps", "resume", "4", "--dry-run" }, "forge ps resume: --dry-run is retired: previewing is now the default; --apply makes the change\n" },
        { { "ps", "priority", "4", "idle", "--yes" }, "forge ps priority: --yes is now --apply\n" },
#endif
    };
    // The first line of stderr: watch follows every argument error with its usage.
    for (const Case& c : cases) {
        Result r = runForge(c.args);
        std::string first = r.err.substr(0, r.err.find('\n') + 1);
        CHECK(r.code == 2);
        CHECK(r.out.empty());
        CHECK(first == c.message);
        if (first != c.message)
            std::fprintf(stderr, "retired option: %s\n  wanted: %s", r.err.c_str(), std::string(c.message).c_str());
    }

    // Every command with a worker count takes it as -j N and --jobs N: a count of 0 is that
    // option's own error, named as typed, not an unknown option.
    const std::vector<std::vector<std::string_view>> jobCommands = {
        { "grep" },
        { "du" },
        { "deps" },
        { "impact" },
        { "plan", "schedule" },
        { "plan", "diff" },
        { "plan", "whatif" },
        { "plan", "run" },
        { "tidy" },
        { "odr" },
        { "traits" },
        { "headers" },
        { "traps" },
        { "buildtime" },
#ifdef _WIN32
        { "seek" },
#endif
    };
    for (const auto& command : jobCommands) {
        for (std::string_view flag : { "-j", "--jobs" }) {
            std::vector<std::string_view> args = command;
            args.insert(args.end(), { flag, "0" });
            Result r = runForge(args);
            bool named = r.code == 2 && r.err.find(" " + std::string(flag)) != std::string::npos &&
                         (flag == "--jobs" || r.err.find("--jobs") == std::string::npos) &&
                         r.err.find("unknown") == std::string::npos;
            CHECK(named);
            if (!named)
                std::fprintf(stderr, "%s %s 0: exit %d, %s", std::string(command[0]).c_str(), std::string(flag).c_str(), r.code,
                             r.err.c_str());
        }
    }

    std::string dir = makeTempDir();
    writeFixture(dir + "a.txt", "--threads\n");
    Result value = runForge({ "grep", "-F", "-e", "--threads", dir + "a.txt" });
    CHECK(value.code == 0 && value.out.find("--threads") != std::string::npos);
    Result literal = runForge({ "grep", "-F", "--", "--limit", dir + "a.txt" });
    CHECK(literal.code == 1 && literal.err.empty());
    removeAll(dir);
}

#ifdef _WIN32
// Each file in dir and its contents, as "name=contents;" sorted by name: what a replace left on
// disk.
static std::string filesWithContents(const std::string& dir)
{
    std::vector<std::string> names = filesInDir(dir);
    std::sort(names.begin(), names.end());
    std::string listed;
    for (const auto& name : names)
        listed += name + "=" + readFile(dir + name).value_or("<unreadable>") + ";";
    return listed;
}

// What `settleReplaceFailure` leaves on disk after each code, each case's files made by hand as
// `ReplaceFileW` leaves them (its documentation, quoted at the definition): a hold (32, 1175, or 5
// on a target that is not read-only) is tried again with both files kept; 1176 and 1177, which take
// the target away, move the new contents onto it, and keep them in the temporary file when that
// fails; any other code, and a timer that cannot wait, delete the temporary file and leave the
// target.
void replaceFailureLeavesTheFilesEachCodeAllows()
{
    resetReplaceHoldBudget();
    const std::string dir = makeTempDir();
    const std::string target = dir + "state.json", temp = dir + "state.json.tmp", renamed = dir + "renamed";
    const std::wstring wideTarget = utf8ToUtf16(target), wideTemp = utf8ToUtf16(temp);
    auto lay = [&](bool withTarget) {
        for (const std::string& file : { target, temp, renamed })
            DeleteFileW(utf8ToUtf16(file).c_str());
        if (withTarget)
            writeFixture(target, "old");
        writeFixture(temp, "new");
    };
    auto settleOnce = [&](unsigned long error) {
        ReplaceHoldWait wait;
        return settleReplaceFailure(error, wideTarget, wideTemp, wait);
    };
    for (unsigned long held : { 32ul, 1175ul }) {
        lay(true);
        CHECK(!settleOnce(held).has_value());
        CHECK(filesWithContents(dir) == "state.json=old;state.json.tmp=new;");
    }
    lay(true);
    CHECK(SetFileAttributesW(wideTarget.c_str(), FILE_ATTRIBUTE_READONLY));
    auto readOnly = settleOnce(5);
    CHECK(readOnly && !*readOnly && readOnly->error() == "cannot write " + target + ": Windows error 5");
    CHECK(SetFileAttributesW(wideTarget.c_str(), FILE_ATTRIBUTE_NORMAL));
    CHECK(filesWithContents(dir) == "state.json=old;");
    lay(true);
    {
        // A target another handle set to delete on close gives 5 too, and is a hold.
        Handle deleting(CreateFileW(wideTarget.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        FILE_DISPOSITION_INFO disposition{ TRUE };
        CHECK(deleting && SetFileInformationByHandle(deleting.value, FileDispositionInfo, &disposition, sizeof disposition));
        CHECK(!settleOnce(5).has_value());
    }
    CHECK(filesWithContents(dir) == "state.json.tmp=new;"); // its holder deleted it; the new contents are kept
    lay(true);
    auto other = settleOnce(87); // `ERROR_INVALID_PARAMETER`, the documentation's example of any other code
    CHECK(other && !*other && other->error() == "cannot write " + target + ": Windows error 87");
    CHECK(filesWithContents(dir) == "state.json=old;");
    lay(false);
    auto moved = settleOnce(1176);
    CHECK(moved && moved->has_value());
    CHECK(filesWithContents(dir) == "state.json=new;");
    lay(false);
    // A read-only file made at the target's name since makes the move fail, where deleting the
    // temporary file would not.
    writeFixture(target, "other");
    CHECK(SetFileAttributesW(wideTarget.c_str(), FILE_ATTRIBUTE_READONLY));
    auto kept = settleOnce(1176);
    CHECK(kept && !*kept &&
          kept->error() == "cannot write " + target +
                               ": Windows error 1176, which left no file there, and moving the new contents there "
                               "failed: Windows error 5; they are kept in " +
                               temp);
    CHECK(SetFileAttributesW(wideTarget.c_str(), FILE_ATTRIBUTE_NORMAL));
    CHECK(filesWithContents(dir) == "state.json=other;state.json.tmp=new;");
    lay(false);
    writeFixture(renamed, "old"); // where 1177 leaves the old contents, under a name it does not report
    auto finished = settleOnce(1177);
    CHECK(finished && finished->has_value());
    CHECK(filesWithContents(dir) == "renamed=old;state.json=new;");
    lay(true);
    {
        ReplaceHoldWait wait;
        wait.timer = Handle(CreateEventW(nullptr, FALSE, FALSE, nullptr)); // no timer: `SetWaitableTimer` fails
        auto untimed = settleReplaceFailure(32, wideTarget, wideTemp, wait);
        CHECK(untimed && !*untimed &&
              untimed->error() == "cannot write " + target +
                                      ": Windows error 32, and no timer to wait for a retry: Windows error 6");
    }
    CHECK(filesWithContents(dir) == "state.json=old;");
    resetReplaceHoldBudget();
    removeAll(dir);
}

// The process's one wait budget, through replaceFileContents and `settleReplaceFailure`, against a
// handle without FILE_SHARE_DELETE: a hold released inside the budget lands after the release; a
// hold that lasts spends the whole budget once, in tries spaced by the timer's wait; after that a
// hold fails at once, saying the budget ran out.
void replaceWaitsOutHoldsWithinOneBudgetPerProcess()
{
    resetReplaceHoldBudget();
    const std::string dir = makeTempDir();
    const std::string path = dir + "state.json", temp = dir + "state.json.tmp";
    const std::wstring widePath = utf8ToUtf16(path), wideTemp = utf8ToUtf16(temp);
    writeFixture(path, "old\n");
    auto hold = [&] {
        return Handle(CreateFileW(widePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr));
    };
    // The ms a message of a hold the budget ran out on names, or nothing when it is not that
    // message.
    auto heldMs = [&](const std::string& message) -> std::optional<long long> {
        const std::string head = "cannot write " + path + ": Windows error 32, the file still held by another process after ";
        const std::string tail = " ms, and the process's 5000 ms budget for waiting on held files ran out";
        if (message.size() <= head.size() + tail.size() || !message.starts_with(head) || !message.ends_with(tail))
            return std::nullopt;
        const char* last = message.data() + message.size() - tail.size();
        long long ms = -1;
        const auto [end, failure] = std::from_chars(message.data() + head.size(), last, ms);
        if (failure != std::errc() || end != last)
            return std::nullopt;
        return ms;
    };
    {
        Handle held = hold();
        CHECK(held);
        std::chrono::steady_clock::time_point releasing;
        std::thread release([&] {
            std::this_thread::sleep_for(replaceHoldBound / 4);
            releasing = std::chrono::steady_clock::now();
            held.reset();
        });
        auto written = replaceFileContents(path, "new\n");
        const auto returned = std::chrono::steady_clock::now();
        release.join();
        CHECK(written.has_value());
        CHECK(returned >= releasing); // the try that met the hold was repeated until the hold ended
    }
    CHECK(filesWithContents(dir) == "state.json=new\n;");
    resetReplaceHoldBudget();
    writeFixture(temp, "newer\n");
    {
        ReplaceHoldWait wait;
        std::optional<std::expected<void, std::string>> settled;
        long long tries = 0;
        do {
            ++tries;
            settled = settleReplaceFailure(ERROR_SHARING_VIOLATION, widePath, wideTemp, wait);
        } while (!settled);
        CHECK(std::chrono::steady_clock::now() - wait.start >= replaceHoldBound);
        // Each wait but the last lasts at least 1 ms (its due time; 1.01 ms the least of 9,000 on a
        // `Ryzen AI MAX+ PRO 395`), so at most 5,001 tries: a try without a wait (62 us there)
        // would make tens of thousands. A 1 ms wait took median 1.54 ms there, about 3,200 tries; a
        // step of 10 ms or more allows at most 501.
        CHECK(tries > 500 && tries <= 5001);
        CHECK(!*settled);
        const auto ms = heldMs(settled->error());
        CHECK(ms && *ms >= replaceHoldBound.count());
    }
    CHECK(filesWithContents(dir) == "state.json=new\n;");
    {
        // A quarter of the bound: a budget per file would wait all of it.
        Handle held = hold();
        CHECK(held);
        const auto start = std::chrono::steady_clock::now();
        auto written = replaceFileContents(path, "newest\n");
        CHECK(std::chrono::steady_clock::now() - start < replaceHoldBound / 4);
        const auto ms = written ? std::nullopt : heldMs(written.error());
        CHECK(ms && *ms < replaceHoldBound.count() / 4);
    }
    CHECK(filesWithContents(dir) == "state.json=new\n;");
    resetReplaceHoldBudget();
    removeAll(dir);
}
#endif
