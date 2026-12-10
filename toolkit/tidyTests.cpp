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
    if (command == "tidy")
        tidyResolvesARelativeDatabaseDirectory();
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
