// Tests of tidy.cpp, run by tests.cpp.
#include "tests.h"

#ifdef _WIN32
namespace {

// forge tidy parses a clang-cl unit built with -openmp with _OPENMP defined, though clang-tidy on
// its own drops -openmp as -o with the file `penmp` (LLVM 23.1.1).
void tidyKeepsClangClOpenMp()
{
    const std::string dir = makeTempDir();
    writeFixture(dir + "omp.c", "#ifndef _OPENMP\n#error _OPENMP is not defined\n#endif\nint value;\n");
    JsonWriter db;
    db.beginArray().beginObject().key("directory").string(slashes(dir)).key("file").string("omp.c").key("arguments").beginArray();
    db.string("clang-cl").string("-openmp").string("/c").string("omp.c").endArray().endObject().endArray();
    writeFixture(dir + "compile_commands.json", db.text());
    withCurrentDirectory(dir, [&] {
        auto run = runForge({ "tidy", "omp.c", "--checks", "bugprone-branch-clone" });
        CHECK(run.code == 0 && (run.out + run.err).find("_OPENMP is not defined") == std::string::npos);
    });
    removeAll(dir);
}

} // namespace
#endif

namespace {
// forge tidy checks a unit whose database entry has a relative "directory", taken relative to the
// database file's directory, run from another directory. clang-tidy 23.1.1, given such an entry,
// prints "Skipping ... Compile command not found." and exits 0.
void tidyResolvesARelativeDatabaseDirectory()
{
    const std::string dir = makeTempDir();
    std::filesystem::create_directory(pathFromUtf8(dir + "inc"));
    std::filesystem::create_directory(pathFromUtf8(dir + "sub"));
    writeFixture(dir + "m.c", "#include \"a.h\"\nint main(void) { return ANSWER; }\n");
    writeFixture(dir + "inc/a.h", "#define ANSWER 0\n");
    writeFixture(dir + "sub/.keep", "");
    makeRepository(dir, { "m.c", "inc", "sub" }, "initial", __LINE__);
    auto database = [&](std::string_view include) {
        writeFixture(dir + "compile_commands.json", R"([{"directory": ".", "file": "m.c", "arguments": ["clang", ")" +
                                                        std::string(include) + R"(", "-c", "m.c"]}])");
    };
    withCurrentDirectory(dir + "sub", [&] {
        database("-Inope");
        auto wrong = runForge({ "tidy", "../m.c", "--checks", "bugprone-branch-clone" });
        CHECK(wrong.code == 2 && (wrong.out + wrong.err).find("'a.h' file not found") != std::string::npos);
        database("-Iinc");
        auto right = runForge({ "tidy", "../m.c", "--checks", "bugprone-branch-clone" });
        auto doc = parseJson(right.out);
        CHECK(right.code == 0 && doc && doc->get("checked") && doc->get("checked")->intOr(-1) == 1);
    });
    removeAll(dir);
}

// forge opt's clang (whose arguments `stripCompileOutputArgs` makes, as forge buildtime's, cache
// gaps', similar's, tokens' and keys' are made) and forge tidy's clang-tidy (which reads the
// database itself) never get a unit whose argument loads code from inside the repository: the unit
// is the named problem and the program is not run. The same argument naming a file outside is given
// clang as written. The pinned LLVM is a fake that records what it is run with.
void aUnitWhoseArgumentLoadsCodeFromTheRepositoryIsNotRun()
{
    const std::string dir = slashes(makeTempDir());
    const std::string outside = slashes(makeTempDir());
    const std::string cache = slashes(makeTempDir());
    writeFixture(dir + "inside.c", "int inside;\n");
    writeFixture(dir + "outside.c", "int outside;\n");
    makeRepository(dir, { "inside.c", "outside.c" }, "initial", __LINE__);
    const std::string plugin = dir + "plugins/p.dll";
    const std::string elsewhere = outside + "p.dll";
    JsonWriter db;
    db.beginArray();
    for (const auto& [file, argument] : { std::pair{ "inside.c", "-fplugin=" + plugin }, std::pair{ "outside.c", "-fplugin=" + elsewhere } }) {
        db.beginObject().key("directory").string(dir).key("file").string(file).key("arguments").beginArray();
        db.string("clang").string(argument).string("-c").string(file).endArray().endObject();
    }
    writeFixture(dir + "compile_commands.json", db.endArray().text());
#ifdef _WIN32
    const ScopedVariable cacheRoot("LOCALAPPDATA", cache.substr(0, cache.size() - 1));
#else
    const ScopedVariable cacheRoot("XDG_CACHE_HOME", cache.substr(0, cache.size() - 1));
#endif
    const ScopedVariable mode(childModeEnvVar, "compiler");
    const std::string bin = toolchainDirectory(cache.substr(0, cache.size() - 1));
    const std::string clang = fakeCompiler(bin, "clang");
    const std::string clangTidy = fakeCompiler(bin, "clang-tidy");
    const std::string refused = ": argument that loads code from inside the repository is not passed: -fplugin=" + plugin;
    std::error_code error;
    withCurrentDirectory(dir, [&] {
        const Result opt = runForge({ "opt", "inside.c" });
        CHECK(opt.code != 0 && opt.err.find("inside.c" + refused) != std::string::npos);
        const Result tidy = runForge({ "tidy", "inside.c", "--checks", "bugprone-branch-clone" });
        CHECK(tidy.err.find("forge tidy: inside.c" + refused) != std::string::npos);
        CHECK(!std::filesystem::exists(pathFromUtf8(clang + ".runs"), error) && !std::filesystem::exists(pathFromUtf8(clangTidy + ".runs"), error));
        (void)runForge({ "opt", "outside.c" });
        CHECK(readFile(clang + ".runs").value_or("").starts_with("-fplugin=" + elsewhere + " "));
        (void)runForge({ "tidy", "outside.c", "--checks", "bugprone-branch-clone" });
        CHECK(readFile(clangTidy + ".runs").value_or("").find("outside.c") != std::string::npos);
    });
    removeAll(dir);
    removeAll(outside);
    removeAll(cache);
}

// A response file is the command's arguments: forge opt gives clang the arguments it holds,
// checked, and forge tidy lets clang-tidy read a clean one itself; one holding a plugin inside the
// repository is the unit's problem to both. Each reads it by its reader's rule: in single quotes,
// the plugin is an argument to clang (GNU's split) and, on Windows, a file name to clang-tidy
// (Windows' split, clang tooling's there). The pinned LLVM is a fake that records what it is run
// with.
void aResponseFileIsCheckedAsTheArgumentsItHolds()
{
    const std::string dir = slashes(makeTempDir());
    const std::string cache = slashes(makeTempDir());
    writeFixture(dir + "clean.c", "int clean;\n");
    writeFixture(dir + "loads.c", "int loads;\n");
    writeFixture(dir + "clean.rsp", "-DCLEAN\n");
    writeFixture(dir + "loads.rsp", "-fplugin=" + dir + "plugins/p.dll\n");
    writeFixture(dir + "quoted.c", "int quoted;\n");
    writeFixture(dir + "quoted.rsp", "'-fplugin=" + dir + "plugins/p.dll'\n");
    makeRepository(dir, { "clean.c", "loads.c", "quoted.c", "clean.rsp", "loads.rsp", "quoted.rsp" }, "initial", __LINE__);
    JsonWriter db;
    db.beginArray();
    for (const char* unit : { "clean", "loads", "quoted" }) {
        const std::string file = std::string(unit) + ".c";
        db.beginObject().key("directory").string(dir).key("file").string(file).key("arguments").beginArray();
        db.string("clang").string("@" + std::string(unit) + ".rsp").string("-c").string(file).endArray().endObject();
    }
    writeFixture(dir + "compile_commands.json", db.endArray().text());
#ifdef _WIN32
    const ScopedVariable cacheRoot("LOCALAPPDATA", cache.substr(0, cache.size() - 1));
#else
    const ScopedVariable cacheRoot("XDG_CACHE_HOME", cache.substr(0, cache.size() - 1));
#endif
    const ScopedVariable mode(childModeEnvVar, "compiler");
    const std::string bin = toolchainDirectory(cache.substr(0, cache.size() - 1));
    const std::string clang = fakeCompiler(bin, "clang");
    const std::string clangTidy = fakeCompiler(bin, "clang-tidy");
    const std::string refused = "loads.c: argument that loads code from inside the repository is not passed: -fplugin=" + dir + "plugins/p.dll";
    std::error_code error;
    withCurrentDirectory(dir, [&] {
        CHECK(runForge({ "opt", "loads.c" }).err.find(refused) != std::string::npos);
        CHECK(runForge({ "tidy", "loads.c", "--checks", "bugprone-branch-clone" }).err.find("forge tidy: " + refused) != std::string::npos);
        CHECK(!std::filesystem::exists(pathFromUtf8(clang + ".runs"), error) && !std::filesystem::exists(pathFromUtf8(clangTidy + ".runs"), error));
        (void)runForge({ "opt", "clean.c" });
        CHECK(readFile(clang + ".runs").value_or("").starts_with("-DCLEAN "));
        (void)runForge({ "tidy", "clean.c", "--checks", "bugprone-branch-clone" });
        CHECK(readFile(clangTidy + ".runs").value_or("").find("clean.c") != std::string::npos);
        const std::string quoted = "quoted.c: argument that loads code from inside the repository is not passed: -fplugin=" + dir + "plugins/p.dll";
        CHECK(runForge({ "opt", "quoted.c" }).err.find(quoted) != std::string::npos);
        const Result tidy = runForge({ "tidy", "quoted.c", "--checks", "bugprone-branch-clone" });
#ifdef _WIN32
        CHECK(tidy.err.find(quoted) == std::string::npos && readFile(clangTidy + ".runs").value_or("").find("quoted.c") != std::string::npos);
#else
        CHECK(tidy.err.find("forge tidy: " + quoted) != std::string::npos);
#endif
    });
    removeAll(dir);
    removeAll(cache);
}

// Each compile forge runs on a database's arguments (forge opt's object and its staged compile,
// buildtime's, cache gaps' and similar's) asks the pinned clang for its jobs first, and a unit with
// a job that is not clang's own compiler is the named problem, never compiled. The pinned LLVM is a
// fake whose -### lists an `as` job besides its own, with -fintegrated-as too.
void aCompileWithAJobBesidesClangsIsNotRun()
{
    const std::string dir = slashes(makeTempDir());
    const std::string cache = slashes(makeTempDir());
    writeFixture(dir + "a.c", "int f(int n) { return n + 1; }\n");
    makeRepository(dir, { "a.c" }, "initial", __LINE__);
    JsonWriter db;
    db.beginArray().beginObject().key("directory").string(dir).key("file").string("a.c").key("arguments").beginArray();
    db.string("clang").string("-c").string("a.c").endArray().endObject();
    writeFixture(dir + "compile_commands.json", db.endArray().text());
#ifdef _WIN32
    const ScopedVariable cacheRoot("LOCALAPPDATA", cache.substr(0, cache.size() - 1));
#else
    const ScopedVariable cacheRoot("XDG_CACHE_HOME", cache.substr(0, cache.size() - 1));
#endif
    const ScopedVariable mode(childModeEnvVar, "compiler");
    const std::string bin = toolchainDirectory(cache.substr(0, cache.size() - 1));
    const std::string clang = fakeCompiler(bin, "clang");
    writeFixture(clang + ".jobs", " \"as\" \"--64\"\n");
    const std::string refused = "a.c: clang would run as for it, a program other than its own compiler, which forge does not run";
    std::error_code error;
    withCurrentDirectory(dir, [&] {
        for (const std::vector<std::string_view>& run : { std::vector<std::string_view>{ "opt", "a.c" }, std::vector<std::string_view>{ "opt", "--loops", "a.c" },
                                                          std::vector<std::string_view>{ "buildtime", "a.c" }, std::vector<std::string_view>{ "cache", "gaps", "a.c" },
                                                          std::vector<std::string_view>{ "similar", "a.c:1-1" } }) {
            const Result result = runForge(run);
            CHECK((result.err + result.out).find(refused) != std::string::npos);
        }
        CHECK(!std::filesystem::exists(pathFromUtf8(clang + ".runs"), error));
    });
    removeAll(dir);
    removeAll(cache);
}

// clang-tidy, the pinned one, takes the compiler a database names as clang's own path, and runs
// every entry of the file it is given. So forge tidy refuses a compiler inside the repository,
// whose directory is where clang reads its default configuration (`clang.cfg` there) and runs
// `offload-arch` from, and checks each entry of a file: the second of two, whose -B inside the
// repository would make clang run the `amdgpu-arch` there (a fake that records its runs) to resolve
// -mcpu=native, is the unit's problem. A bare compiler name has no directory, and the configuration
// beside the unit is not read. The database clang-tidy reads holds the checked entries alone: on
// Windows clang-tidy puts a "file" of `/b.c` under its directory (llvm's `is_relative`), where
// forge takes it as another file, so that entry would run unchecked.
void clangTidyRunsNoEntryForgeDidNotCheck()
{
    const std::string dir = slashes(makeTempDir());
    const std::string guarded = "#ifdef FROM_CONFIG\n#error the configuration file was read\n#endif\nint unit;\n";
    writeFixture(dir + "m.c", guarded);
    writeFixture(dir + "n.c", guarded);
    writeFixture(dir + "a.c", "int a;\n");
    writeFixture(dir + "b.c", "int b;\n");
    makeDirectory(dir + "tools");
    writeFixture(dir + "tools/clang.cfg", "-DFROM_CONFIG\n");
    writeFixture(dir + "clang.cfg", "-DFROM_CONFIG\n");
    makeRepository(dir, { "m.c", "n.c", "a.c", "b.c" }, "initial", __LINE__);
    const ScopedVariable mode(childModeEnvVar, "compiler");
    const std::string probe = fakeCompiler(dir + "tools", "amdgpu-arch");
    JsonWriter db;
    db.beginArray();
    const Strings native{ "clang", "--target=amdgcn-amd-amdhsa", "-mcpu=native", "-B", dir + "tools/", "-c" };
    auto with = [](Strings arguments, const char* file) {
        arguments.push_back(file);
        return arguments;
    };
    std::vector<std::pair<std::string, Strings>> entries{ { "m.c", { dir + "tools/clang", "-c", "m.c" } }, { "n.c", { "clang", "-c", "n.c" } }, { "a.c", { "clang", "-c", "a.c" } }, { "a.c", with(native, "a.c") }, { "b.c", { "clang", "-c", "b.c" } } };
#ifdef _WIN32
    entries.emplace_back("/b.c", with(native, "b.c"));
#endif
    for (const auto& [file, arguments] : entries) {
        db.beginObject().key("directory").string(dir).key("file").string(file).key("arguments").beginArray();
        for (const std::string& argument : arguments)
            db.string(argument);
        db.endArray().endObject();
    }
    writeFixture(dir + "compile_commands.json", db.endArray().text());
    std::error_code error;
    withCurrentDirectory(dir, [&] {
        const Result inside = runForge({ "tidy", "m.c", "--checks", "bugprone-branch-clone" });
        CHECK(inside.err.find("forge tidy: m.c: compiler inside the repository or on another machine is not given to clang-tidy") != std::string::npos &&
              (inside.out + inside.err).find("the configuration file was read") == std::string::npos);
        const Result bare = runForge({ "tidy", "n.c", "--checks", "bugprone-branch-clone" });
        CHECK(bare.code == 0 && (bare.out + bare.err).find("the configuration file was read") == std::string::npos);
        const Result second = runForge({ "tidy", "a.c", "--checks", "bugprone-branch-clone" });
        CHECK(second.err.find("forge tidy: a.c: argument that loads code from inside the repository is not passed: -B " + dir + "tools/") != std::string::npos);
        const Result spelled = runForge({ "tidy", "b.c", "--checks", "bugprone-branch-clone" });
        CHECK(spelled.code == 0);
        CHECK(!std::filesystem::exists(pathFromUtf8(probe + ".runs"), error));
    });
    removeAll(dir);
}
} // namespace

int runLlvmCommandTests(std::string_view command)
{
    const int before = failures;
    failures += command == "tidy" ? runTidyTests() : runOptTests();
    if (command == "opt") {
        optReadsIrStructure();
        optAnalysesLoops();
        optStagesMatchWholeCompile();
    }
#ifdef _WIN32
    if (command == "tidy")
        tidyKeepsClangClOpenMp();
#endif
    if (command == "tidy") {
        tidyResolvesARelativeDatabaseDirectory();
        aUnitWhoseArgumentLoadsCodeFromTheRepositoryIsNotRun();
        aResponseFileIsCheckedAsTheArgumentsItHolds();
        aCompileWithAJobBesidesClangsIsNotRun();
        clangTidyRunsNoEntryForgeDidNotCheck();
    }
    const std::string dir = makeTempDir();
    std::filesystem::create_directory(pathFromUtf8(dir + "src"));
    std::filesystem::create_directory(pathFromUtf8(dir + "objects"));
    const std::string file = dir + "src/unit with spaces.cpp";
    const std::string shared = dir + "src/shared.h";
    const std::string changedHeader = dir + "src/changed[1].h";
    constexpr std::string_view sharedSource = "int* shared = 0;\n";
    std::string source = "extern int helper(int);\n"
                         "int sample(int n) { int* p = 0; return helper(n) + (p != 0); }\n";
    if (command == "tidy") {
        writeFixture(shared, sharedSource);
        writeFixture(changedHeader, "int* changed = nullptr;\n");
        writeFixture(dir + "src/system.h", "#pragma clang system_header\nint* systemValue = 0;\n");
        source.insert(0, "#include \"shared.h\"\n#include \"changed[1].h\"\n#include \"system.h\"\n");
    }
    writeFixture(file, "int sample(int n) { return n; }\n");
    makeRepository(dir, { "src" }, "initial", __LINE__);
    writeFixture(file, source);
    if (command == "tidy")
        writeFixture(changedHeader, "int* changed = 0;\n");
    commitFiles(dir, { "src" }, "new body", __LINE__);

    JsonWriter db;
    db.beginArray().beginObject().key("directory").string(slashes(dir + "objects")).key("file").string("../src/unit with spaces.cpp").key("arguments").beginArray();
#ifdef _WIN32
    if (command == "tidy")
        db.string("clang-cl").string("/WX").string("/c");
    else
#endif
        db.string("clang++").string("-c").string("-MD").string("-MF").string("original.d").string("-o").string("original.o");
    db.string("../src/unit with spaces.cpp").endArray().endObject().endArray();
    writeFixture(dir + "compile_commands.json", db.text());
    writeFixture(dir + "src/.clang-tidy",
                 "Checks: '-*,modernize-use-nullptr'\nWarningsAsErrors: '*'\nUseColor: true\nSystemHeaders: true\n");

    withCurrentDirectory(dir + "src", [&] {
        const char* count = command == "tidy" ? "checked" : "units";
        auto selected = [&](const Result& result, int expected) {
            auto doc = parseJson(result.out);
            CHECK(doc && doc->get(count) && doc->get(count)->intOr(-1) == expected);
        };
        auto unchanged = runForge({ command });
        CHECK(unchanged.code == 0);
        selected(unchanged, 0);
        auto branch = runForge({ command, "--base", "HEAD^" });
        selected(branch, 1);
        if (command == "tidy") {
            CHECK(branch.code == 1);
            CHECK(branch.out.find("modernize-use-nullptr,-warnings-as-errors") != std::string::npos);
            CHECK(branch.out.find("src/unit with spaces.cpp") != std::string::npos);
            CHECK(branch.out.find("src/shared.h") != std::string::npos);
            CHECK(branch.out.find("src/system.h") == std::string::npos);
            auto system = runForge({ "tidy", "unit with spaces.cpp", "--system-headers" });
            CHECK(system.code == 1 && system.out.find("src/system.h") != std::string::npos);
            auto scoped = runForge({ "tidy", "--base", "HEAD^", "--only-targets", "--text" });
            CHECK(scoped.code == 1 && scoped.out.find("src/changed[1].h") != std::string::npos);
            CHECK(scoped.out.find("src/shared.h") == std::string::npos);
            CHECK(scoped.out.find("modernize-use-nullptr: 3") != std::string::npos);
            auto named = runForge({ "tidy", "unit with spaces.cpp", "--only-targets" });
            CHECK(named.code == 1 && named.out.find("src/changed[1].h") == std::string::npos);
            writeFixture(changedHeader, "int* changed = 0; // unstaged edit\n");
            auto worktree = runForge({ "tidy", "unit with spaces.cpp", "--only-targets" });
            CHECK(worktree.code == 1 && worktree.out.find("src/changed[1].h") != std::string::npos);
            CHECK(readFile(file) == source);
            auto override = runForge({ "tidy", "unit with spaces.cpp", "--checks", "modernize-use-override" });
            CHECK(override.code == 0);
            auto invalid = runForge({ "tidy", "unit with spaces.cpp", "--checks", "does-not-exist" });
            CHECK(invalid.code == 2 && invalid.err.find("no checks enabled") != std::string::npos);
            auto fix = runForge({ "tidy", "--base", "HEAD^", "--only-targets", "--fix" });
            auto fixed = readFile(file);
            CHECK(fix.code == 1 && fixed && fixed->find("nullptr") != std::string::npos);
            auto fixedHeader = readFile(changedHeader);
            CHECK(fixedHeader && fixedHeader->find("nullptr") != std::string::npos);
            CHECK(readFile(shared) == sharedSource);

            writeFixture(shared, "#error failure in excluded header\n");
            commitFiles(dir, { "src/shared.h" }, "broken shared header", __LINE__);
            auto brokenHeader = runForge({ "tidy", "unit with spaces.cpp", "--only-targets" });
            CHECK(brokenHeader.code == 2 && brokenHeader.out.find("failure in excluded header") != std::string::npos);
        } else {
            CHECK(branch.code == 0);
            auto missed = runForge({ "opt", "unit with spaces.cpp", "--text", "--pass", "INLINE" });
            CHECK(missed.code == 0 && missed.out.find("missed [inline/NoDefinition]") != std::string::npos);
            CHECK(missed.out.find("src/unit with spaces.cpp:2:") != std::string::npos);
            CHECK(std::filesystem::is_empty(pathFromUtf8(dir + "objects")));
            // A remark names its file from the repository root, not from the compile directory
            // (`../src/`), with --loops and without; with --loops, also its function as the source
            // names it.
            for (bool loops : { false, true }) {
                std::vector<std::string_view> args{ "opt", "unit with spaces.cpp", "--pass", "INLINE" };
                if (loops)
                    args.push_back("--loops");
                auto run = runForge(args);
                auto doc = parseJson(run.out);
                const JsonValue* remarks = doc ? doc->get("remarks") : nullptr;
                CHECK(run.code == 0 && remarks && !remarks->arrVal.empty() && std::ranges::all_of(remarks->arrVal, [&](const JsonValue& remark) {
                          return remark.get("file") && remark.get("file")->strOr() == "src/unit with spaces.cpp" &&
                                 (!loops || (remark.get("qualifiedName") && remark.get("qualifiedName")->strOr() == "sample"));
                      }));
            }
        }

        writeFixture(file, "#include \"missing.h\"\n");
        auto broken = runForge({ command });
        CHECK(broken.code == 2);
        CHECK((broken.out + broken.err).find("missing.h") != std::string::npos);
    });
    removeAll(dir);
    return failures == before ? 0 : 1;
}
