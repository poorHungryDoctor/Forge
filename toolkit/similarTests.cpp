// Tests of similar.cpp, run by tests.cpp.
#include "tests.h"

// --- forge similar: compile database, IR command line, canonical tokens (similar design, "Input",
// "Canonical form"). ---

void compileCommandsAreReadFromTheArgumentsForm()
{
    // A relative "directory" is taken relative to the database file's directory (C:/db here):
    // clang-tidy 23.1.1 matches no file against one and skips the unit.
    auto commands = parseCompileCommands(
        R"([{"directory": "/b", "file": "a.cpp", "arguments": ["clang++", "-c", "a.cpp"]},)"
        R"( {"directory": "C:/b", "file": "d.cpp", "arguments": ["cl.exe", "/c", "d.cpp"], "output": "d.obj"},)"
        R"( {"directory": ".", "file": "m.c", "arguments": ["clang", "-c", "m.c"]},)"
        R"( {"directory": "obj/../build", "file": "../m.c", "arguments": ["clang", "-c", "../m.c"]}])",
        "C:/db");
    CHECK(commands.has_value());
    if (!commands)
        return;
    CHECK(commands->size() == 4);
    if (commands->size() != 4)
        return;
    CHECK((*commands)[0].directory == "/b");
    CHECK((*commands)[0].file == "a.cpp");
    CHECK((*commands)[0].arguments == std::vector<std::string>({ "clang++", "-c", "a.cpp" }));
    CHECK((*commands)[1].directory == "C:/b");
    CHECK((*commands)[1].arguments == std::vector<std::string>({ "cl.exe", "/c", "d.cpp" }));
    CHECK((*commands)[2].directory == "C:/db");
    CHECK((*commands)[3].directory == "C:/db/build");
    CHECK((*commands)[3].file == "../m.c");
}

void compileCommandsRejectWhatTheyCannotRead()
{
    auto shellForm = parseCompileCommands(
        R"([{"directory": "/b", "file": "a.cpp", "command": "clang++ -std=c++23 \"-DFOO=a b\" -c a.cpp"}])", "/db");
    CHECK(shellForm.has_value());
    if (shellForm && shellForm->size() == 1)
        CHECK((*shellForm)[0].arguments == std::vector<std::string>({ "clang++", "-std=c++23", "-DFOO=a b", "-c", "a.cpp" }));
    auto emptyCmd = parseCompileCommands(R"([{"directory": "/b", "file": "a.cpp", "command": "   "}])", "/db");
    CHECK(!emptyCmd.has_value());
    if (!emptyCmd) {
        CHECK(emptyCmd.error().find("\"command\"") != std::string::npos);
        CHECK(emptyCmd.error().find("a.cpp") != std::string::npos);
    }
    auto noCmdOrArgs = parseCompileCommands(R"([{"directory": "/b", "file": "a.cpp"}])", "/db");
    CHECK(!noCmdOrArgs.has_value());
    auto noFile = parseCompileCommands(R"([{"directory": "/b", "arguments": ["clang++"]}])", "/db");
    CHECK(!noFile.has_value());
    if (!noFile)
        CHECK(noFile.error().find("\"file\"") != std::string::npos);
    auto notArray = parseCompileCommands(R"({"directory": "/b"})", "/db");
    CHECK(!notArray.has_value());
    if (!notArray)
        CHECK(notArray.error().find("array") != std::string::npos);
    auto notJson = parseCompileCommands("[{", "/db");
    CHECK(!notJson.has_value());
    if (!notJson)
        CHECK(notJson.error().find("JSON") != std::string::npos);
}

// What each UnitFlags adds to a unit's own flags, in the order unitCompileArguments documents:
// asBuilt nothing, keeping the unit's optimization records; analysis -O2 only where the unit names
// no level, and line tables. The unit's file, last in its command, and the arguments after a "--"
// stay last.
void unitFlagsAddWhatEachCommandNeeds()
{
    const CompileCommand plain{ "/b", "a.c", { "clang", "-fsave-optimization-record", "-c", "a.c" } };
    CHECK(unitCompileArguments(plain, UnitOutput::object, UnitFlags::asBuilt, {}, "a.o") == Strings({ "-fsave-optimization-record", "-c", "-o", "a.o", "a.c" }));
    CHECK(unitCompileArguments(plain, UnitOutput::object, UnitFlags::analysis, {}, "a.o") == Strings({ "-c", "-O2", "-gline-tables-only", "-o", "a.o", "a.c" }));
    const CompileCommand atO0{ "/b", "a.c", { "clang", "-O0", "-c", "--", "a.c" } };
    CHECK(unitCompileArguments(atO0, UnitOutput::object, UnitFlags::analysis, {}, "a.o") == Strings({ "-O0", "-c", "-gline-tables-only", "-o", "a.o", "--", "a.c" }));
    // A file not last stays where the command has it.
    const CompileCommand defineLast{ "/b", "a.c", { "clang", "-c", "a.c", "-DX" } };
    CHECK(unitCompileArguments(defineLast, UnitOutput::object, UnitFlags::asBuilt, {}, "a.o") == Strings({ "a.c", "-DX", "-c", "-o", "a.o" }));
}

// Expected lists written by hand in the order unitCompileArguments and irStageArguments document.
// The command's own output and dependency-file options go; /O2 follows its /Od, since every unit is
// compared at one level; the file goes last; a response file that does not exist is a named error.
void irArgumentsForAClStyleCompiler()
{
    CompileCommand command{ "C:/b", "a.cpp", { "C:/x/CL.EXE", "/nologo", "/DFORGE_TESTS", "/Od", "-openmp", "/Fobuild/x.obj", "/Febuild/y.exe", "/clang:-MD", "/clang:-MFbuild/x.d", "/c", "a.cpp" } };
    Strings expected = { "/nologo", "/DFORGE_TESTS", "/Od", "/openmp", "/clang:-S", "/clang:-emit-llvm", "/O2", "/clang:-gline-tables-only",
                         "/clang:-fno-vectorize", "/clang:-fno-slp-vectorize", "/clang:-fno-unroll-loops", "/clang:-MD", "/clang:-MFdep.d", "/Foir.ll", "a.cpp" };
    CHECK(irArguments(command, true, "ir.ll", "dep.d") == expected);
    expected.insert(expected.end() - 4, "/clang:-fno-inline");
    CHECK(irArguments(command, false, "ir.ll", "dep.d") == expected);
    // The two stages the tokens come from: the front end keeps the command's flags and stops before
    // the optimiser; an optimiser run has none of them, and forces noinline where the whole compile
    // has -fno-inline.
    const Strings frontEnd = { "/nologo", "/DFORGE_TESTS", "/Od", "/openmp", "/c", "/clang:-emit-llvm", "/O2", "/clang:-gline-tables-only",
                               "/clang:-fno-vectorize", "/clang:-fno-slp-vectorize", "/clang:-fno-unroll-loops", "/clang:-Xclang",
                               "/clang:-disable-llvm-passes", "/clang:-MD", "/clang:-MFdep.d", "/Foa.bc", "a.cpp" };
    CHECK(irArguments(command, true, "a.bc", "dep.d", IrStage::FrontEnd) == frontEnd);
    CHECK(irArguments(command, false, "a.bc", "dep.d", IrStage::FrontEnd) == frontEnd);
    Strings optimise = { "--no-default-config", "/O2", "/clang:-S", "/clang:-emit-llvm", "/clang:-fno-vectorize", "/clang:-fno-slp-vectorize",
                         "/clang:-fno-unroll-loops", "/clang:-gline-tables-only", "a.bc", "/Foir.ll" };
    CHECK(irArguments(command, true, "ir.ll", "", IrStage::Optimise, "a.bc") == optimise);
    optimise.insert(optimise.end() - 2, { "/clang:-mllvm", "/clang:-force-attribute=noinline" });
    CHECK(irArguments(command, false, "ir.ll", "", IrStage::Optimise, "a.bc") == optimise);
    CHECK(!irArguments(CompileCommand{ "C:/b", "a.cpp", { "clang-cl", "@a.rsp", "a.cpp" } }, true, "ir.ll", "dep.d"));
}

void irArgumentsForAGccStyleCompiler()
{
    CompileCommand command{ "/b", "a.cpp", { "/usr/bin/clang++", "-std=c++23", "-DX", "-MD", "-MF", "a.d", "-c", "-o", "a.o", "-ob.o", "a.cpp" } };
    Strings expected = { "-std=c++23", "-DX", "-S", "-emit-llvm", "-O2", "-gline-tables-only", "-fno-vectorize", "-fno-slp-vectorize", "-fno-unroll-loops", "-MD", "-MF", "dep.d", "-o", "ir.ll", "a.cpp" };
    CHECK(irArguments(command, true, "ir.ll", "dep.d") == expected);
    expected.insert(expected.end() - 6, "-fno-inline");
    CHECK(irArguments(command, false, "ir.ll", "dep.d") == expected);
    const Strings frontEnd = { "-std=c++23", "-DX", "-c", "-emit-llvm", "-O2", "-gline-tables-only", "-fno-vectorize", "-fno-slp-vectorize",
                               "-fno-unroll-loops", "-Xclang", "-disable-llvm-passes", "-MD", "-MF", "dep.d", "-o", "a.bc", "a.cpp" };
    CHECK(irArguments(command, false, "a.bc", "dep.d", IrStage::FrontEnd) == frontEnd);
    const Strings optimise = { "--no-default-config", "-O2", "-S", "-emit-llvm", "-fno-vectorize", "-fno-slp-vectorize", "-fno-unroll-loops",
                               "-gline-tables-only", "-mllvm", "-force-attribute=noinline", "a.bc", "-o", "ir.ll" };
    CHECK(irArguments(command, false, "ir.ll", "", IrStage::Optimise, "a.bc") == optimise);
    CHECK(!irArguments(CompileCommand{ "/b", "a.cpp", { "clang++", "@a.rsp", "a.cpp" } }, true, "ir.ll", "dep.d"));
}

void irArgumentsDecideTheStyleFromTheCompilerName()
{
    // The output option, before the file.
    auto last = [](const char* compiler) {
        auto arguments = irArguments(CompileCommand{ "", "a.cpp", { compiler, "a.cpp" } }, true, "ir.ll", "dep.d");
        return arguments && arguments->size() > 1 ? (*arguments)[arguments->size() - 2] : std::string();
    };
    for (const char* compiler : { "C:/x/CL.EXE", "clang-cl.exe", "C:\\LLVM\\bin\\clang-cl", "cl" })
        CHECK(last(compiler) == "/Foir.ll");
    for (const char* compiler : { "/usr/bin/clang++", "g++", "clang" })
        CHECK(last(compiler) == "ir.ll");
}

// An argument that loads code (a plugin, -B's programs) from inside the command's top is never
// given clang: the unit is the named problem, whichever of clang's spellings carries it, relative
// paths taken under the command's directory, response files expanded as clang expands them. The
// same argument naming a file outside the top is passed as written. A configuration file, which
// could carry one unseen, is a problem wherever it is; with no top known, nothing may load. What
// locates only a program clang runs as a job (a sysroot's `as`, CUDA's ptxas, a linker) is passed
// from anywhere: `checkClangJobs` decides on the jobs.
void anArgumentThatLoadsCodeFromInsideTheTopIsNotPassed()
{
    const std::string top = slashes(makeTempDir());
    const std::string outside = slashes(makeTempDir());
    const std::string directory = top + "build";
    makeDirectory(directory);
    const std::string relativeOutside = slashes(pathToUtf8(std::filesystem::relative(pathFromUtf8(outside + "p.dll"), pathFromUtf8(directory))));
    auto command = [&](const char* compiler, const Strings& arguments, std::string known) {
        CompileCommand made{ directory, "a.c", { compiler }, std::move(known) };
        made.arguments.insert(made.arguments.end(), arguments.begin(), arguments.end());
        made.arguments.insert(made.arguments.end(), { "-c", "a.c" });
        return made;
    };
    auto object = [](const CompileCommand& made) { return unitCompileArguments(made, UnitOutput::object, UnitFlags::analysis, {}, "a.o"); };
    const std::string refused = "argument that loads code from inside the repository is not passed: ";
    struct Spelling {
        const char* compiler;
        Strings (*arguments)(const std::string& path);
        std::string_view inside;  // the path in the top
        std::string_view written; // the argument the problem names, with <path> for the path
    };
    const Spelling spellings[] = {
        { "clang", [](const std::string& p) { return Strings{ "-fplugin=" + p }; }, "plugins/p.dll", "-fplugin=<path>" },
        { "clang", [](const std::string& p) { return Strings{ "-Xclang", "-load", "-Xclang", p }; }, "plugins/p.dll", "-load <path>" },
        { "clang", [](const std::string& p) { return Strings{ "-Wp,-load," + p }; }, "plugins/p.dll", "-load <path>" },
        { "clang-cl", [](const std::string& p) { return Strings{ "/clang:-fpass-plugin=" + p }; }, "plugins/p.dll", "-fpass-plugin=<path>" },
        { "clang-cl", [](const std::string& p) { return Strings{ "/clang:-Xclang", "/clang:-load", "/clang:-Xclang", "/clang:" + p }; }, "plugins/p.dll", "-load <path>" },
        { "clang", [](const std::string& p) { return Strings{ "-B", p }; }, "tools/", "-B <path>" },
        { "clang", [](const std::string& p) { return Strings{ "-B" + p }; }, "tools/x-", "-B<path>" },
        { "clang", [](const std::string& p) { return Strings{ "-ccc-install-dir", p }; }, "tools", "-ccc-install-dir <path>" },
        { "clang", [](const std::string& p) { return Strings{ "--offload-arch-tool=" + p }; }, "tools/arch.exe", "--offload-arch-tool=<path>" },
        // Each carrier, and each option of the list not spelled above.
        { "clang", [](const std::string& p) { return Strings{ "-Xclang=-load", "-Xclang=" + p }; }, "plugins/p.dll", "-load <path>" },
        { "clang", [](const std::string& p) { return Strings{ "-Xpreprocessor", "-load", "-Xpreprocessor", p }; }, "plugins/p.dll", "-load <path>" },
        { "clang", [](const std::string& p) { return Strings{ "-Xanalyzer", "-load", "-Xanalyzer", p }; }, "plugins/p.dll", "-load <path>" },
        { "clang", [](const std::string& p) { return Strings{ "-Xarch_x86_64", "-fplugin=" + p }; }, "plugins/p.dll", "-fplugin=<path>" },
        { "clang", [](const std::string& p) { return Strings{ "-Xopenmp-target", "-fplugin=" + p }; }, "plugins/p.dll", "-fplugin=<path>" },
        { "clang", [](const std::string& p) { return Strings{ "-Xoffload-compiler", "-fplugin=" + p }; }, "plugins/p.dll", "-fplugin=<path>" },
        { "clang", [](const std::string& p) { return Strings{ "--prefix", p }; }, "tools/", "--prefix <path>" },
        { "clang", [](const std::string& p) { return Strings{ "--prefix=" + p }; }, "tools/", "--prefix=<path>" },
        { "clang", [](const std::string& p) { return Strings{ "--hipspv-pass-plugin=" + p }; }, "plugins/p.dll", "--hipspv-pass-plugin=<path>" },
    };
    for (const Spelling& spelling : spellings) {
        const std::string path = top + std::string(spelling.inside);
        std::string written(spelling.written);
        written.replace(written.find("<path>"), 6, path);
        const auto in = object(command(spelling.compiler, spelling.arguments(path), canonicalTop(top)));
        CHECK(!in && in.error() == refused + written);
        const Strings passed = spelling.arguments(outside + "p.dll");
        const auto out = object(command(spelling.compiler, passed, canonicalTop(top)));
        CHECK(out && !std::ranges::search(*out, passed).empty());
    }
    // A relative path under the command's directory; libclang's arguments (forge keys) are the same
    // strip's.
    const CompileCommand relative = command("clang", { "-fplugin=../plugins/p.dll" }, canonicalTop(top));
    const auto relativeIn = libClangArguments(relative);
    CHECK(!relativeIn && relativeIn.error() == refused + "-fplugin=../plugins/p.dll");
    const auto relativeOut = libClangArguments(command("clang", { "-fplugin=" + relativeOutside }, canonicalTop(top)));
    CHECK(relativeOut && std::ranges::count(*relativeOut, "-fplugin=" + relativeOutside) == 1);
    const auto noTop = object(command("clang", { "-fplugin=" + outside + "p.dll" }, ""));
    CHECK(!noTop && noTop.error() == refused + "-fplugin=" + outside + "p.dll");
    // What a job runs, from inside the top: the jobs are `checkClangJobs`'.
    for (const Strings& located : { Strings{ "--sysroot=" + top + "sysroot" }, Strings{ "--sysroot", top + "sysroot" }, Strings{ "--gcc-toolchain=" + top + "gcc" },
                                    Strings{ "--gcc-install-dir=" + top + "gcc/lib/gcc/x86_64-linux-gnu/13" }, Strings{ "--cuda-path=" + top + "cuda" },
                                    Strings{ "--ptxas-path=" + top + "ptxas.exe" }, Strings{ "-ccc-gcc-name", top + "gcc.exe" }, Strings{ "-fuse-ld=" + top + "ld.exe" },
                                    Strings{ "--ld-path=" + top + "ld.exe" }, Strings{ "-fthinlto-distributor=" + top + "d.exe" } })
        CHECK(object(command("clang", located, canonicalTop(top))));
    // Configuration files, whatever they hold.
    writeFixture(directory + "/a.cfg", "-fplugin=" + outside + "p.dll\n");
    const std::string configs = "configuration files are not supported; put their arguments in compile_commands.json: ";
    for (const Strings& named : { Strings{ "--config=a.cfg" }, Strings{ "--config", "a.cfg" }, Strings{ "--config-user-dir=" + outside }, Strings{ "--config-system-dir=" + outside } }) {
        const auto config = object(command("clang", named, canonicalTop(top)));
        CHECK(!config && config.error() == configs + (named.size() == 1 ? named[0] : named[0] + " " + named[1]));
    }
    // An option that takes the next argument, last in its list: clang would pair it with what
    // follows.
    for (const Strings& unpaired : { Strings{ "-Xclang" }, Strings{ "-Xarch_x86_64" }, Strings{ "-Xoffload-compiler" }, Strings{ "-B" } }) {
        CompileCommand last{ directory, "a.c", { "clang", "-c", "a.c" }, canonicalTop(top) };
        last.arguments.insert(last.arguments.end(), unpaired.begin(), unpaired.end());
        const auto checked = object(last);
        CHECK(!checked && checked.error() == unpaired[0] + " with no argument after it is not passed: forge cannot tell what clang pairs with it");
    }
    // A -load among -cc1 arguments when others go to an offload compile: clang puts those among the
    // host's, so forge cannot tell which one -load takes.
    const auto forwarded = object(command("clang", { "-Xclang", "-load", "-Xclang", outside + "p.dll", "-Xopenmp-target", "-Xclang=-DX" }, canonicalTop(top)));
    CHECK(!forwarded && forwarded.error() == "-load with -cc1 arguments forwarded to an offload compile is not passed: forge cannot tell which argument it loads");
    // A plugin or program on another machine, or behind a device path, is the repository's choice:
    // the loopback share of this machine's own drive too.
    const std::string loopback = "\\\\localhost\\" + std::string(1, top.empty() ? 'C' : top[0]) + "$" + (top.size() > 2 ? top.substr(2) : std::string()) + "plugins/p.dll";
    for (const std::string& remote : { std::string("\\\\host\\share\\p.dll"), std::string("//host/share/p.dll"), std::string("\\\\?\\C:\\p.dll"),
                                       std::string("\\\\.\\pipe\\p"), loopback }) {
        const auto plugin = object(command("clang", { "-fplugin=" + remote }, canonicalTop(top)));
        CHECK(!plugin && plugin.error() == "argument that loads code from another machine or a device is not passed: -fplugin=" + remote);
    }
    const auto share = object(command("clang", { "-B\\\\host\\share\\" }, canonicalTop(top)));
    CHECK(!share && share.error() == "argument that loads code from another machine or a device is not passed: -B\\\\host\\share\\");
    // clang-tidy takes the compiler's directory as clang's: its configuration and `offload-arch`.
    CHECK(checkCompilerPath(CompileCommand{ directory, "a.c", { "clang", "-c", "a.c" }, canonicalTop(top) }));
    CHECK(checkCompilerPath(CompileCommand{ directory, "a.c", { outside + "clang", "-c", "a.c" }, canonicalTop(top) }));
    for (const std::string& compiler : { top + "tools/clang", std::string("../tools/clang"), std::string("\\\\host\\share\\clang") }) {
        const auto inTop = checkCompilerPath(CompileCommand{ directory, "a.c", { compiler, "-c", "a.c" }, canonicalTop(top) });
        CHECK(!inTop && inTop.error() == "compiler inside the repository or on another machine is not given to clang-tidy, which reads configuration files and runs programs from its directory: " + compiler);
    }
    // A response file's arguments are the command's, checked and passed in its place; one passed on
    // to -cc1 is not forge's to read.
    writeFixture(directory + "/inside.rsp", "-DA\n-fplugin=" + top + "plugins/p.dll\n");
    writeFixture(directory + "/outside.rsp", "-DA -fplugin=" + outside + "p.dll");
    const auto inside = object(command("clang", { "@inside.rsp" }, canonicalTop(top)));
    CHECK(!inside && inside.error() == refused + "-fplugin=" + top + "plugins/p.dll");
    const auto expanded = object(command("clang", { "@outside.rsp" }, canonicalTop(top)));
    CHECK(expanded && !std::ranges::search(*expanded, Strings{ "-DA", "-fplugin=" + outside + "p.dll" }).empty() && std::ranges::none_of(*expanded, [](std::string_view argument) { return argument.starts_with('@'); }));
    const auto passedOn = object(command("clang", { "-Wp,@outside.rsp" }, canonicalTop(top)));
    CHECK(!passedOn && passedOn.error() == "response file passed on to clang's -cc1 is not supported: @outside.rsp");
    removeAll(top);
    removeAll(outside);
}

namespace {

// The tokens text splits into, as clang reports them: each an unknown argument (every case's tokens
// start with -zz), in order, from `clang -### --rsp-quoting=<quoting> @<file>`; clang quotes each
// in its message, which may add "; did you mean".
Strings clangSplit(const std::string& clang, const std::string& directory, std::string_view quoting, std::string_view text)
{
    writeFixture(directory + "case.rsp", text);
    writeFixture(directory + "a.c", "int x;\n");
    const Strings asked{ "-###", "--rsp-quoting=" + std::string(quoting), "-fsyntax-only", "@case.rsp", "a.c" };
    auto listed = runProcess(clang, asked, "", directory);
    Strings tokens;
    if (!listed)
        return tokens;
    for (std::string_view rest = listed->err; !rest.empty();) {
        const std::size_t newline = rest.find('\n');
        std::string_view line = rest.substr(0, newline);
        rest.remove_prefix(newline == std::string_view::npos ? rest.size() : newline + 1);
        const std::size_t named = line.find("unknown argument");
        if (named == std::string_view::npos)
            continue;
        line.remove_prefix(line.find('\'', named) + 1);
        const std::size_t mean = line.find("'; did you mean");
        tokens.emplace_back(line.substr(0, mean != std::string_view::npos ? mean : line.rfind('\'')));
    }
    return tokens;
}

} // namespace

// llvm's two splits of a command line, where they differ: quotes of either kind (GNU) or double
// alone (Windows); backslashes, which escape any character (GNU) or count only before a double
// quote, 2n of them n backslashes and the quote still a quote, 2n+1 n and a literal quote
// (Windows); "" inside quotes; a backslash at a token's end. Each is clang's own split, by -###
// with the pinned clang. clang tooling's split of a database's "command" off Windows, which has no
// clang to ask here, is its parser's: a space alone separates, single quotes escape nothing, and an
// empty quote is an empty argument.
void theCommandLineSplitsAreClangs()
{
    struct Case {
        std::string_view text;
        Strings gnu, windows;
    };
    const Case cases[] = {
        { R"(-zz'a -zzb')", { "-zza -zzb" }, { "-zz'a", "-zzb'" } },
        { R"(-zz\x -zz\\w)", { "-zzx", "-zz\\w" }, { "-zz\\x", "-zz\\\\w" } },
        { R"(-zz\\\\"u v" -zz\\\"q)", { "-zz\\\\u v", "-zz\\\"q" }, { "-zz\\\\u v", "-zz\\\"q" } },
        { R"("-zz""q" "-zz\y")", { "-zzq", "-zzy" }, { "-zz\"q", "-zz\\y" } },
        { R"(-zz\ -zzc -zzd\)", { "-zz -zzc", "-zzd\\" }, { "-zz\\", "-zzc", "-zzd\\" } },
        { "", {}, {} },
        { R"(-zz"a b)", { "-zza b" }, { "-zza b" } },
        { R"("-zz\\\"q")", { "-zz\\\"q" }, { "-zz\\\"q" } },
    };
    for (const Case& each : cases) {
        CHECK(tokenizeGnuCommandLine(each.text) == each.gnu);
        CHECK(tokenizeWindowsCommandLine(each.text) == each.windows);
    }
    CHECK(tokenizeToolingGnuCommand("clang  -DA='b\\c' \"-DB=\\\"x\\\"\" a\\ b.c\tc.c ''") == Strings({ "clang", "-DA=b\\c", "-DB=\"x\"", "a b.c\tc.c", "" }));
    // Text that ends inside a quote or after a backslash ends its argument there.
    CHECK(tokenizeToolingGnuCommand("a\"b c") == Strings({ "ab c" }));
    CHECK(tokenizeToolingGnuCommand("a'b c") == Strings({ "ab c" }));
    CHECK(tokenizeToolingGnuCommand("a b\\") == Strings({ "a", "b" }));
    // A NUL is a character of its argument to GNU's split, which `expandResponseFiles` then
    // refuses, and a space to Windows' (llvm's `isWhitespaceOrNull`).
    const std::string_view nul("-zza\0b c", 8);
    CHECK(tokenizeGnuCommandLine(nul) == Strings({ std::string("-zza\0b", 6), "c" }) && tokenizeWindowsCommandLine(nul) == Strings({ "-zza", "b", "c" }));
    auto clang = findPinnedClang(CompileCommand{ "", "a.c", { "clang" } });
    if (!clang) {
        skip("theCommandLineSplitsAreClangs: no pinned clang to compare with: " + clang.error());
        return;
    }
    const std::string directory = slashes(makeTempDir());
    for (const Case& each : cases) {
        CHECK(clangSplit(*clang, directory, "posix", each.text) == each.gnu);
        CHECK(clangSplit(*clang, directory, "windows", each.text) == each.windows);
    }
    removeAll(directory);
}

// A command's response files are expanded as clang expands them: by Windows' split in clang-cl's
// mode or under --rsp-quoting=windows and by GNU's otherwise, on any host; a nested one too, named
// under the command's directory, not under the file naming it; clang-tidy's by the host's split.
// A UTF-8 byte order mark is not an argument. A file that does not exist or that is already being
// expanded, a UTF-16 file, and clang-cl's /link in one, are named problems.
void responseFilesAreExpandedAsClangExpandsThem()
{
    const std::string directory = slashes(makeTempDir());
    makeDirectory(directory + "sub");
    writeFixture(directory + "quoted.rsp", "-DA='b c'");
    writeFixture(directory + "sub/outer.rsp", "-DOUTER @inner.rsp");
    writeFixture(directory + "inner.rsp", "-DDIRECTORY");
    writeFixture(directory + "sub/inner.rsp", "-DSUB");
    writeFixture(directory + "self.rsp", "-DSELF @self.rsp");
    writeFixture(directory + "link.rsp", "/link x.lib\n/DAFTER");
    writeFixture(directory + "marked.rsp", "\xEF\xBB\xBF-DMARKED");
    writeFixture(directory + "wide.rsp", std::string_view("\xFF\xFE-\0D\0", 6));
    auto expand = [&](Strings arguments, ResponseFileRule rule) { return expandResponseFiles(CompileCommand{ directory, "a.c", std::move(arguments) }, rule); };
    CHECK(expand({ "clang", "@quoted.rsp", "a.c" }, ResponseFileRule::driver) == Strings({ "clang", "-DA=b c", "a.c" }));
    CHECK(expand({ "clang", "--rsp-quoting=windows", "@quoted.rsp", "a.c" }, ResponseFileRule::driver) == Strings({ "clang", "--rsp-quoting=windows", "-DA='b", "c'", "a.c" }));
    CHECK(expand({ "clang-cl", "@quoted.rsp", "a.c" }, ResponseFileRule::driver) == Strings({ "clang-cl", "-DA='b", "c'", "a.c" }));
    CHECK(expand({ "clang", "--driver-mode=cl", "@quoted.rsp", "a.c" }, ResponseFileRule::driver) == Strings({ "clang", "--driver-mode=cl", "-DA='b", "c'", "a.c" }));
    CHECK(expand({ "clang-cl", "--rsp-quoting=posix", "@quoted.rsp", "a.c" }, ResponseFileRule::driver) == Strings({ "clang-cl", "--rsp-quoting=posix", "-DA=b c", "a.c" }));
#ifdef _WIN32
    CHECK(expand({ "clang", "@quoted.rsp", "a.c" }, ResponseFileRule::tooling) == Strings({ "clang", "-DA='b", "c'", "a.c" }));
#else
    CHECK(expand({ "clang-cl", "@quoted.rsp", "a.c" }, ResponseFileRule::tooling) == Strings({ "clang-cl", "-DA=b c", "a.c" }));
#endif
    CHECK(expand({ "clang", "@sub/outer.rsp", "-DLAST", "a.c" }, ResponseFileRule::driver) == Strings({ "clang", "-DOUTER", "-DDIRECTORY", "-DLAST", "a.c" }));
    CHECK(expand({ "clang", "@marked.rsp", "a.c" }, ResponseFileRule::driver) == Strings({ "clang", "-DMARKED", "a.c" }));
    const auto wide = expand({ "clang", "@wide.rsp", "a.c" }, ResponseFileRule::driver);
    CHECK(!wide && wide.error() == "response file wide.rsp is UTF-16; forge reads response files in UTF-8");
    const auto missing = expand({ "clang", "@none.rsp", "a.c" }, ResponseFileRule::driver);
    CHECK(!missing && missing.error() == "response file none.rsp does not exist, so clang would take @none.rsp as a file to compile");
    const auto recursive = expand({ "clang", "@self.rsp", "a.c" }, ResponseFileRule::driver);
    CHECK(!recursive && recursive.error().starts_with("response file self.rsp is already being expanded, from ") &&
          recursive.error().ends_with("self.rsp: clang refuses its recursive expansion"));
    const auto link = expand({ "clang-cl", "@link.rsp", "a.c" }, ResponseFileRule::driver);
    CHECK(!link && link.error() == "response file link.rsp holds /link, which clang-cl ends at the end of its line: forge cannot pass it as clang reads it");
    CHECK(expand({ "clang", "@link.rsp", "a.c" }, ResponseFileRule::driver) == Strings({ "clang", "/link", "x.lib", "/DAFTER", "a.c" }));
    // clang-cl marks the ends of lines whatever its split.
    const auto posixLink = expand({ "clang-cl", "--rsp-quoting=posix", "@link.rsp", "a.c" }, ResponseFileRule::driver);
    CHECK(!posixLink && posixLink.error() == "response file link.rsp holds /link, which clang-cl ends at the end of its line: forge cannot pass it as clang reads it");
    // clang reads an argument to its NUL, where forge would read the whole: in the database or in a
    // response file.
    const auto read = parseCompileCommands(R"([{"directory": "/b", "file": "a.c", "arguments": ["clang", "-fplugin=p.dll\u0000/../..", "a.c"]}])", "/b");
    CHECK(read && read->size() == 1);
    const auto nul = read ? expand((*read)[0].arguments, ResponseFileRule::tooling) : std::unexpected(std::string("unread"));
    CHECK(!nul && nul.error() == "argument holding a NUL character is not passed: clang would end it at the NUL, after -fplugin=p.dll");
    writeFixture(directory + "nul.rsp", std::string_view("-DA -fplugin=p.dll\0/..", 22));
    const auto nulFile = expand({ "clang", "@nul.rsp", "a.c" }, ResponseFileRule::driver);
    CHECK(!nulFile && nulFile.error() == "response file nul.rsp: argument holding a NUL character is not passed: clang would end it at the NUL, after -fplugin=p.dll");
#ifdef _WIN32
    // A name with a root and no drive is relative to llvm on Windows, so under the directory.
    writeFixture(directory + "rooted.rsp", "-DROOTED");
    CHECK(expand({ "clang", "@/rooted.rsp", "a.c" }, ResponseFileRule::driver) == Strings({ "clang", "-DROOTED", "a.c" }));
#endif
    // A database's "command" is split as clang tooling splits it on this host.
    const auto entries = parseCompileCommands(R"([{"directory": "/b", "file": "a.c", "command": "clang -DA='b c' a.c"}])", "/b");
#ifdef _WIN32
    CHECK(entries && entries->size() == 1 && (*entries)[0].arguments == Strings({ "clang", "-DA='b", "c'", "a.c" }));
#else
    CHECK(entries && entries->size() == 1 && (*entries)[0].arguments == Strings({ "clang", "-DA=b c", "a.c" }));
#endif
    removeAll(directory);
}

// Each kind of clang run forge makes on a database's arguments, as forge's own builders make it and
// `checkClangJobs` accepts it, is clang's own jobs alone by the pinned clang's -###: an object, IR
// and bitcode (forge buildtime, opt, cache gaps, similar), the IR stages, a preprocess (forge
// tokens --reference) and a syntax check (its read-back, libclang's arguments). It is so on a
// target whose own -c runs an assembler (xcore's `xcc`), and on a Linux target whose command asks
// for an external assembler with a --sysroot inside the top holding the gcc installation whose `as`
// clang then runs, in clang's and clang-cl's spellings: an object gets -fintegrated-as, the rest
// list no assembler and get nothing. A CUDA or HIP unit's IR is its host code's, by
// --cuda-host-only (the device code's, by --cuda-device-only, lists clang's jobs alone too); its
// object, and an OpenMP offload compile, are refused. A unit under -Werror gets no flag it would
// not use: the pinned LLVM makes IR for a `SPIR-V` Vulkan target, which has no assembler to
// integrate. A listing that fails for one unit (its file is missing) is not the verdict of another
// unit of its key.
void everyCompileRunsOnlyClangsOwnCompiler()
{
    auto clang = findPinnedClang(CompileCommand{ "", "a.c", { "clang" } });
    auto clangCl = findPinnedClang(CompileCommand{ "", "a.c", { "clang-cl" } });
    if (!clang || !clangCl) {
        skip("everyCompileRunsOnlyClangsOwnCompiler: no pinned clang to ask for its jobs");
        return;
    }
    const std::string top = slashes(makeTempDir());
    const std::string sysroot = top + "sysroot";
    std::error_code error;
    for (std::string_view directory : { "/usr/lib/gcc/x86_64-linux-gnu/13", "/usr/x86_64-linux-gnu/bin" })
        std::filesystem::create_directories(pathFromUtf8(sysroot + std::string(directory)), error);
    writeFixture(sysroot + "/usr/lib/gcc/x86_64-linux-gnu/13/crtbegin.o", "");
    writeFixture(sysroot + "/usr/x86_64-linux-gnu/bin/as", "");
    for (std::string_view file : { "a.c", "a.ll", "a.bc", "a.cu", "a.hip" })
        writeFixture(top + std::string(file), "int f(void) { return 0; }\n");
    // The jobs -### lists, one line each.
    auto jobs = [&](const std::string& driver, const Strings& arguments) {
        Strings asked{ "-###" };
        asked.insert(asked.end(), arguments.begin(), arguments.end());
        auto listed = runProcess(driver, asked, "", top);
        Strings lines;
        for (std::string_view rest = listed ? std::string_view(listed->err) : std::string_view(); !rest.empty();) {
            const std::size_t newline = rest.find('\n');
            if (rest.starts_with(" \""))
                lines.emplace_back(rest.substr(0, newline));
            rest.remove_prefix(newline == std::string_view::npos ? rest.size() : newline + 1);
        }
        return lines;
    };
    auto ownJobOnly = [&](const std::string& driver, const Strings& arguments) {
        const Strings listed = jobs(driver, arguments);
        return listed.size() == 1 && listed[0].find("\" \"-cc1\" ") != std::string::npos;
    };
    struct Built {
        std::expected<Strings, std::string> arguments;
        UnitOutput kind;
    };
    // The runs forge checks, as its builders make them for command.
    auto built = [](const CompileCommand& command) {
        return std::vector<Built>{
            { unitCompileArguments(command, UnitOutput::object, UnitFlags::asBuilt, {}, "a.o"), UnitOutput::object },
            { unitCompileArguments(command, UnitOutput::object, UnitFlags::analysis, {}, "a.o"), UnitOutput::object },
            { unitCompileArguments(command, UnitOutput::textIr, UnitFlags::analysis, {}, "a.s.ll"), UnitOutput::textIr },
            { irArguments(command, true, "a.s.ll", "a.d"), UnitOutput::textIr },
            { irArguments(command, true, "a.bc", "a.d", IrStage::FrontEnd), UnitOutput::bitcode },
        };
    };
    const CompileCommand commands[] = {
        { top, "a.c", { "clang", "--target=xcore", "-c", "a.c" }, canonicalTop(top) },
        { top, "a.c", { "clang", "--target=x86_64-linux-gnu", "-fno-integrated-as", "--sysroot=" + sysroot, "-c", "a.c" }, canonicalTop(top) },
        { top, "a.c", { "clang-cl", "--target=x86_64-linux-gnu", "/clang:-fno-integrated-as", "/clang:--sysroot=" + sysroot, "/c", "a.c" }, canonicalTop(top) },
    };
    for (const CompileCommand& command : commands) {
        const std::string& driver = isClStyle(command) ? *clangCl : *clang;
        // Without forge's own flags, an assembler runs.
        CHECK(jobs(driver, Strings(command.arguments.begin() + 1, command.arguments.end())).size() == 2);
        auto stripped = stripCompileOutputArgs(command);
        auto libClang = libClangArguments(command);
        CHECK(stripped && libClang);
        if (!stripped || !libClang)
            continue;
        const bool cl = stripped->clStyle;
        const std::string integrated = cl ? "/clang:-fintegrated-as" : "-fintegrated-as";
        for (Built& run : built(command)) {
            CHECK(run.arguments.has_value());
            if (!run.arguments)
                continue;
            CHECK(checkClangJobs(driver, *run.arguments, command, run.kind, {}));
            CHECK(std::ranges::count(*run.arguments, integrated) == (run.kind == UnitOutput::object ? 1 : 0));
            CHECK(ownJobOnly(driver, *run.arguments));
        }
        // The runs forge does not check, which get no flag: forge opt's stages, given the flags of
        // the command that steer them (its target); a preprocess; libclang's syntax check.
        Strings preprocess = stripped->arguments;
        preprocess.push_back(cl ? "/E" : "-E");
        preprocess.insert(preprocess.end(), stripped->tail.begin(), stripped->tail.end());
        Strings syntax = *libClang;
        syntax.insert(syntax.end(), { cl ? "/Zs" : "-fsyntax-only", "a.c" });
        for (const Strings& arguments : { irStageArguments(Strings{ command.arguments[1] }, cl, false, {}, "a.ll", "a.s.ll"),
                                          irStageArguments(Strings{ command.arguments[1] }, cl, true, {}, "a.ll", "a.s"), preprocess, syntax }) {
            CHECK(std::ranges::count(arguments, integrated) == 0);
            CHECK(ownJobOnly(driver, arguments));
        }
    }
    // CUDA and HIP, in clang's and clang-cl's spellings: IR of the host code, and no object; OpenMP
    // offload, whose device code --cuda-host-only drops but whose --offload-arch it leaves unused,
    // and HIP's object, which needs the bundlers.
    struct Offload {
        CompileCommand command;
        std::string_view hostOnly; // what IR gets, empty when it is refused
        std::string_view object;   // what the refusal of an object names
    };
    const Offload offloads[] = {
        { { top, "a.c", { "clang", "-x", "cuda", "-nocudainc", "-nocudalib", "--cuda-gpu-arch=sm_80", "-c", "a.c" }, canonicalTop(top) },
          "--cuda-host-only",
          "ptxas for it: CUDA's ptxas and fatbinary are outside the pinned LLVM" },
        { { top, "a.cu", { "clang-cl", "/clang:-nocudainc", "/clang:-nocudalib", "/clang:--cuda-gpu-arch=sm_80", "/c", "a.cu" }, canonicalTop(top) },
          "/clang:--cuda-host-only",
          "ptxas for it: CUDA's ptxas and fatbinary are outside the pinned LLVM" },
        { { top, "a.c", { "clang", "-x", "hip", "-nogpuinc", "-nogpulib", "--offload-arch=gfx90a", "-c", "a.c" }, canonicalTop(top) }, "--cuda-host-only", "llvm-offload-binary" },
        { { top, "a.hip", { "clang-cl", "/clang:-nogpuinc", "/clang:-nogpulib", "/clang:--offload-arch=gfx90a", "/c", "a.hip" }, canonicalTop(top) },
          "/clang:--cuda-host-only",
          "llvm-offload-binary" },
        { { top, "a.c", { "clang", "-fopenmp", "-fopenmp-targets=nvptx64-nvidia-cuda", "-nogpulib", "--offload-arch=sm_80", "-c", "a.c" }, canonicalTop(top) },
          "",
          "ptxas for it, a program other than its own compiler" },
    };
    for (const Offload& offload : offloads) {
        const std::string& driver = isClStyle(offload.command) ? *clangCl : *clang;
        for (Built& run : built(offload.command)) {
            CHECK(run.arguments.has_value());
            if (!run.arguments)
                continue;
            Strings asBuilt = *run.arguments;
            const auto checked = checkClangJobs(driver, *run.arguments, offload.command, run.kind, {});
            if (run.kind == UnitOutput::object || offload.hostOnly.empty()) {
                const std::string_view named = run.kind == UnitOutput::object ? offload.object : "llvm-offload-binary";
                CHECK(!checked && checked.error().starts_with("clang would run ") && checked.error().find(named) != std::string::npos);
                continue;
            }
            CHECK(checked && std::ranges::count(*run.arguments, offload.hostOnly) == 1);
            CHECK(ownJobOnly(driver, *run.arguments));
            // The device code's IR lists clang's jobs alone too.
            const std::string deviceOnly = isClStyle(offload.command) ? "/clang:--cuda-device-only" : "--cuda-device-only";
            asBuilt.insert(asBuilt.begin(), deviceOnly);
            CHECK(ownJobOnly(driver, asBuilt));
        }
    }
    // An nvptx object under -Werror: -fintegrated-as leaves ptxas and is unused, and the refusal is
    // of the plan as built.
    const CompileCommand nvptx{ top, "a.c", { "clang", "--target=nvptx64-nvidia-cuda", "-march=sm_80", "-Werror", "-c", "a.c" }, canonicalTop(top) };
    auto nvptxObject = unitCompileArguments(nvptx, UnitOutput::object, UnitFlags::asBuilt, {}, "a.o");
    CHECK(nvptxObject);
    if (nvptxObject) {
        const auto refused = checkClangJobs(*clang, *nvptxObject, nvptx, UnitOutput::object, {});
        CHECK(!refused && refused.error().starts_with("clang would run ") && refused.error().ends_with("ptxas for it, a program other than its own compiler, which forge does not run"));
    }
    // similar's whole compile of a CUDA unit is its host code's IR.
    const auto cudaIr = compileUnitIr(*clang, offloads[0].command, true, top + "cache");
    CHECK(cudaIr && cudaIr->ir.find("define") != std::string::npos && cudaIr->ir.find("target triple = \"nvptx") == std::string::npos);
    // and refuses OpenMP offload's.
    const auto openMpIr = compileUnitIr(*clang, offloads[4].command, true, top + "cache");
    CHECK(!openMpIr && openMpIr.error().starts_with("a.c: clang would run "));
    // Under -Werror: the IR of a target with no assembler forge could integrate.
    const CompileCommand spirv{ top, "a.c", { "clang", "--target=spirv64-unknown-vulkan", "-Werror", "-c", "a.c" }, canonicalTop(top) };
    const auto spirvIr = compileUnitIr(*clang, spirv, true, top + "cache");
    CHECK(spirvIr && spirvIr->ir.find("target triple = \"spirv64-unknown-vulkan\"") != std::string::npos);
    // A command whose last argument takes a value would take forge's first as it: `-I -c` leaves no
    // -c, and clang links, with the command's own linker.
    const CompileCommand dangling{ top, "a.c", { "clang", "--target=x86_64-linux-gnu", "--ld-path=" + top + "ld.exe", "-c", "a.c", "-I" }, canonicalTop(top) };
    auto danglingObject = unitCompileArguments(dangling, UnitOutput::object, UnitFlags::asBuilt, {}, "a.o");
    CHECK(danglingObject);
    if (danglingObject) {
        const auto swallowed = checkClangJobs(*clang, *danglingObject, dangling, UnitOutput::object, {});
        CHECK(!swallowed && swallowed.error() == "-I, the command's last argument, takes a value: clang would take forge's -c as it, so forge cannot pass the command");
    }
    // A preprocess (forge tokens --reference) of a language clang leaves to gcc lists gcc.
    const CompileCommand fortran{ top, "a.c", { "clang", "--target=x86_64-linux-gnu", "-x", "f95", "-c", "a.c" }, canonicalTop(top) };
    auto kept = stripCompileOutputArgs(fortran);
    CHECK(kept);
    if (kept) {
        Strings preprocess = kept->arguments;
        preprocess.push_back("-E");
        preprocess.insert(preprocess.end(), kept->tail.begin(), kept->tail.end());
        // clang names gcc as PATH finds it (measured, -###): the bare name with none on PATH, which
        // is how this machine and a Linux runner list it, and its full path on a Windows runner,
        // whose PATH has one. PATH is set here so that each case is the same on every machine.
        const std::string noGcc = slashes(makeTempDir());
        {
            const ScopedVariable path("PATH", noGcc);
            const auto gcc = checkClangJobs(*clang, preprocess, fortran, UnitOutput::none, {});
            CHECK(!gcc && gcc.error() == "clang would run gcc for it, a program other than its own compiler, which forge does not run");
        }
#ifdef _WIN32
        const std::string withGcc = slashes(makeTempDir());
        const std::string fakeGcc = fakeCompiler(withGcc, "gcc");
        writeFixture(withGcc + "a.c", "int x;\n");
        // Its own directory, so its own key: the verdicts are the process's, and PATH, which a run
        // does not change, is not part of a key.
        const CompileCommand fortranHere{ withGcc, "a.c", fortran.arguments, canonicalTop(withGcc) };
        auto keptHere = stripCompileOutputArgs(fortranHere);
        CHECK(keptHere);
        if (keptHere) {
            Strings preprocessHere = keptHere->arguments;
            preprocessHere.push_back("-E");
            preprocessHere.insert(preprocessHere.end(), keptHere->tail.begin(), keptHere->tail.end());
            const ScopedVariable path("PATH", pathToUtf8(pathFromUtf8(withGcc).make_preferred())); // clang searches PATH in Windows' spelling
            const auto gcc = checkClangJobs(*clang, preprocessHere, fortranHere, UnitOutput::none, {});
            const std::string_view lead = "clang would run ", tail = " for it, a program other than its own compiler, which forge does not run";
            CHECK(!gcc && gcc.error().starts_with(lead) && gcc.error().ends_with(tail));
            if (!gcc && gcc.error().starts_with(lead) && gcc.error().ends_with(tail)) {
                const std::string named = gcc.error().substr(lead.size(), gcc.error().size() - lead.size() - tail.size());
                std::error_code error;
                CHECK(std::filesystem::equivalent(pathFromUtf8(named), pathFromUtf8(fakeGcc), error));
            }
        }
        removeAll(withGcc);
#endif
        removeAll(noGcc);
    }
    // One unit's missing file, listed first, is its own problem; the next unit of its key compiles.
    for (const char* file : { "gone.c", "a.c" }) {
        const CompileCommand unit{ top, file, { "clang", "-DORDER", "-c", file }, canonicalTop(top) };
        auto arguments = unitCompileArguments(unit, UnitOutput::object, UnitFlags::asBuilt, {}, "a.o");
        CHECK(arguments);
        if (!arguments)
            continue;
        const auto checked = checkClangJobs(*clang, *arguments, unit, UnitOutput::object, std::array<std::string_view, 1>{ "a.o" });
        CHECK(std::string_view(file) == "a.c" ? checked.has_value() : !checked && checked.error().find("gone.c") != std::string::npos);
    }
    // A -### that lists no job proves nothing, and is refused: the echo child exits 0 and writes
    // nothing to stderr.
    {
        const ScopedVariable echo(childModeEnvVar, "echo");
        Strings arguments{ "-c", "a.c" };
        const auto silent = checkClangJobs(testExecutablePath(), arguments, CompileCommand{ top, "a.c", { "clang", "-c", "a.c" } }, UnitOutput::object, {});
        CHECK(!silent && silent.error() == "clang -### listed no job for it");
    }
    removeAll(top);
}

// The jobs of a compile are listed once for each key: units whose only difference is their file
// (its name and directory, of one extension) and forge's paths for them (output, dependency file)
// share one listing and its verdict, from one thread or many at once. A file of another extension,
// a file the unit's arguments do not end with, any other argument, and the unit's directory each
// make another key, told apart by comparison when their hashes agree. The pinned LLVM is a fake
// that counts its listings.
void aCompilesJobsAreListedOncePerKey()
{
    const std::string dir = slashes(makeTempDir());
    const ScopedVariable mode(childModeEnvVar, "compiler");
    const std::string clang = fakeCompiler(dir, "clang");
    makeDirectory(dir + "other");
    auto backslashed = [](std::string path) {
        std::ranges::replace(path, '/', '\\');
        return path;
    };
    auto listings = [&] { return std::ranges::count(readFile(clang + ".listings").value_or(""), '\n'); };
    // The check of a unit compiling file, its arguments, in directory.
    auto unitJobs = [&](ClangJobPlans& plans, std::string_view file, Strings arguments, std::string directory = {}) {
        CompileCommand unit{ directory.empty() ? dir : directory, std::string(file), { "clang" } };
        unit.arguments.insert(unit.arguments.end(), arguments.begin(), arguments.end());
        const std::string name = pathToUtf8(pathFromUtf8(file).filename());
        const std::string output = dir + "out/" + name + ".o";
        const std::string dependencies = dir + "out/" + name + ".d";
        auto built = unitCompileArguments(unit, UnitOutput::object, UnitFlags::asBuilt, {}, output, dependencies);
        if (!built)
            return std::expected<void, std::string>(std::unexpected(built.error()));
        return plans.check(clang, *built, unit, UnitOutput::object, std::array<std::string_view, 2>{ output, dependencies });
    };
    for (const bool oneBucket : { false, true }) {
        ClangJobPlans plans(oneBucket);
        std::error_code error;
        std::filesystem::remove(pathFromUtf8(clang + ".listings"), error);
        CHECK(unitJobs(plans, "src/a.c", { "-DX", "-c", "src/a.c" }) && unitJobs(plans, "lib/b.c", { "-DX", "-c", "lib/b.c" }) && listings() == 1);
        CHECK(unitJobs(plans, "c.cpp", { "-DX", "-c", "c.cpp" }) && listings() == 2);
        CHECK(unitJobs(plans, "d.c", { "-c", "d.c", "-DX" }) && unitJobs(plans, "e.c", { "-c", "e.c", "-DX" }) && listings() == 4);
        CHECK(unitJobs(plans, "f.c", { "-DY", "-c", "f.c" }) && listings() == 5);
        // The file as a CMake database spells it, after "--" and with backslashes, or relative.
        CHECK(unitJobs(plans, dir + "x/p.c", { "-DW", "-c", "--", backslashed(dir + "x/p.c") }) && unitJobs(plans, dir + "y/q.c", { "-DW", "-c", "--", backslashed(dir + "y/q.c") }) &&
              unitJobs(plans, dir + "z/r.c", { "-DW", "-c", "--", "z/r.c" }) && listings() == 6);
        CHECK(unitJobs(plans, "g.c", { "-DX", "-c", "g.c" }, dir + "other") && listings() == 7);
        // Many threads at once, one key.
        std::vector<std::thread> threads;
        std::atomic<int> accepted{ 0 };
        for (int t = 0; t < 8; ++t)
            threads.emplace_back([&, t] {
                const std::string file = "t" + std::string(1, static_cast<char>('0' + t)) + ".c";
                if (unitJobs(plans, file, { "-DT", "-c", file }))
                    ++accepted;
            });
        for (std::thread& thread : threads)
            thread.join();
        CHECK(accepted == 8 && listings() == 8);
        // In clang-cl's mode, by --driver-mode=, a file led by `/` could be read as an option
        // (`/Ik.c` as /I), so it stands for itself.
        CHECK(unitJobs(plans, "/u/j.c", { "--driver-mode=cl", "-c", "/u/j.c" }) && unitJobs(plans, "/Ik.c", { "--driver-mode=cl", "-c", "/Ik.c" }) && listings() == 10);
        // A refusal is the key's: both units get it, from the listing of the first, of its own
        // arguments alone (whether its last takes a value) and of its -fintegrated-as.
        writeFixture(clang + ".jobs", " \"as\" \"--64\"\n");
        const auto first = unitJobs(plans, "x/h.c", { "-DZ", "-c", "x/h.c" });
        const auto second = unitJobs(plans, "y/i.c", { "-DZ", "-c", "y/i.c" });
        CHECK(!first && !second && first.error() == second.error() && first.error().starts_with("clang would run as for it") && listings() == 13);
        std::filesystem::remove(pathFromUtf8(clang + ".jobs"), error);
    }
    removeAll(dir);
}

// One run's drivers: each command gets the one findPinnedClang finds for it, whatever driver the
// commands before it needed.
void pinnedClangsGiveEachCommandItsOwnDriver()
{
    PinnedClangs pinned;
    for (const CompileCommand& command : { CompileCommand{ "", "a.cpp", { "clang-cl", "a.cpp" } }, CompileCommand{ "", "a.c", { "clang", "a.c" } },
                                           CompileCommand{ "", "b.c", { "cl", "b.c" } } })
        CHECK(pinned.find(command) == findPinnedClang(command));
}

// Metadata every hand-written unit below shares. !1 is the unit itself, !2 a header, !3 a file of
// the same name in another directory; !10 and !11 are the unit's own functions, !12 and !13
// functions of the header and of the other directory, !14 a header function that gets inlined, !15
// an own function that gets inlined, !16 a lexical block of !10, !17 a member function whose record
// names no file, of the class !18 in the unit. The locations !30..!33 inline !14 into !10 at lines
// 7 and 9, and !40/!41 inline !15 into !10 at line 7.
const char* const irMetadata = R"IR(
!1 = !DIFile(filename: "unit.cpp", directory: "C:\\proj")
!2 = !DIFile(filename: "lib.h", directory: "C:\\proj")
!3 = !DIFile(filename: "unit.cpp", directory: "C:\\other")
!10 = distinct !DISubprogram(name: "f", scope: !1, file: !1, line: 3)
!11 = distinct !DISubprogram(name: "g", scope: !1, file: !1, line: 13)
!12 = distinct !DISubprogram(name: "inHeader", scope: !2, file: !2, line: 5)
!13 = distinct !DISubprogram(name: "elsewhere", scope: !3, file: !3, line: 5)
!14 = distinct !DISubprogram(name: "find", scope: !2, file: !2, line: 100)
!15 = distinct !DISubprogram(name: "helper", scope: !1, file: !1, line: 2)
!16 = distinct !DILexicalBlock(scope: !10, file: !1, line: 3)
!17 = distinct !DISubprogram(name: "member", scope: !18, line: 20)
!18 = !DICompositeType(tag: DW_TAG_structure_type, name: "S", file: !1, line: 19)
!20 = !DILocation(line: 4, scope: !10)
!21 = !DILocation(line: 5, scope: !10)
!22 = !DILocation(line: 14, scope: !11)
!23 = !DILocation(line: 15, scope: !11)
!24 = !DILocation(line: 6, scope: !12)
!25 = !DILocation(line: 6, scope: !13)
!26 = !DILocation(line: 6, scope: !16)
!27 = !DILocation(line: 21, scope: !17)
!30 = !DILocation(line: 7, scope: !10)
!31 = !DILocation(line: 100, scope: !14, inlinedAt: !30)
!32 = !DILocation(line: 9, scope: !10)
!33 = !DILocation(line: 101, scope: !14, inlinedAt: !32)
!40 = !DILocation(line: 3, scope: !15, inlinedAt: !30)
!41 = !DILocation(line: 4, scope: !15, inlinedAt: !30)
)IR";

// The unit's functions in canonical form; the unit is C:/proj/unit.cpp and body is the IR before
// irMetadata.
std::vector<IrFunction> readUnit(std::string_view body)
{
    auto functions = readIrFunctions(std::string(body) + irMetadata, "C:/proj/unit.cpp");
    CHECK(functions.has_value());
    if (!functions) {
        std::fprintf(stderr, "readIrFunctions: %s\n", functions.error().c_str());
        return {};
    }
    return std::move(*functions);
}

std::vector<std::string> tokenTexts(const IrFunction& function)
{
    std::vector<std::string> texts;
    for (const IrToken& token : function.tokens)
        texts.push_back(token.text);
    return texts;
}

std::vector<int> tokenLines(const IrFunction& function)
{
    std::vector<int> lines;
    for (const IrToken& token : function.tokens)
        lines.push_back(token.line);
    return lines;
}

// f and g are one computation: g lays its blocks out in the other order, numbers its values
// otherwise and compares against another constant. h and k are the same for a switch.
void blockOrderValueNumbersAndConstantsDoNotChangeTokens()
{
    auto functions = readUnit(R"IR(
define i32 @f(i32 %0) !dbg !10 {
  %2 = icmp slt i32 %0, 5, !dbg !20
  br i1 %2, label %3, label %4, !dbg !20

3:                                                ; preds = %1
  %5 = mul i32 %0, 3, !dbg !20
  ret i32 %5, !dbg !20

4:                                                ; preds = %1
  ret i32 0, !dbg !20
}

define i32 @g(i32 %0) !dbg !11 {
  %7 = icmp slt i32 %0, 700, !dbg !22
  br i1 %7, label %9, label %12, !dbg !22

12:                                               ; preds = %1
  ret i32 0, !dbg !22

9:                                                ; preds = %1
  %10 = mul i32 %0, 31, !dbg !22
  ret i32 %10, !dbg !22
}

define i32 @h(i32 %0) !dbg !10 {
  switch i32 %0, label %3 [
    i32 1, label %2
    i32 2, label %4
  ], !dbg !20

2:
  %5 = mul i32 %0, 3, !dbg !20
  ret i32 %5, !dbg !20

3:
  ret i32 0, !dbg !20

4:
  %6 = add i32 %0, 1, !dbg !20
  ret i32 %6, !dbg !20
}

define i32 @k(i32 %0) !dbg !10 {
  switch i32 %0, label %9 [
    i32 1, label %11
    i32 2, label %13
  ], !dbg !20

13:
  %6 = add i32 %0, 1, !dbg !20
  ret i32 %6, !dbg !20

9:
  ret i32 0, !dbg !20

11:
  %5 = mul i32 %0, 3, !dbg !20
  ret i32 %5, !dbg !20
}
)IR");
    CHECK(functions.size() == 4);
    if (functions.size() != 4)
        return;
    CHECK(functions[0].name == "f");
    CHECK(tokenTexts(functions[0]) == Strings({ "%v = icmp slt i32 %v, N", "br i1 %v, label %v, label %v", "%v = mul i32 %v, N", "ret i32 %v", "ret i32 N" }));
    CHECK(tokenTexts(functions[0]) == tokenTexts(functions[1]));
    CHECK(tokenTexts(functions[2]) == tokenTexts(functions[3]));
    CHECK(tokenTexts(functions[2]).size() == 6);
}

// A value or block the optimiser named is a value however it is spelled. clang numbers them all
// when it compiles a source file, but keeps the optimiser's names when its input is bitcode, as it
// is for forge similar's optimiser runs, some of them quoted because they hold a mangled name: f is
// g as the first prints it, g as the second. Only a struct, class or union name is a type.
void namedValuesAndBlocksAreValuesNotTypes()
{
    auto functions = readUnit(R"IR(
define i32 @f(ptr %0, i32 %1) !dbg !10 {
  %3 = getelementptr inbounds %"class.std::pair", ptr %0, i64 0, i32 1, !dbg !20
  %4 = load i32, ptr %3, align 4, !dbg !20
  %5 = icmp slt i32 %4, %1, !dbg !20
  br i1 %5, label %6, label %8, !dbg !20

6:                                                ; preds = %2
  %7 = mul i32 %4, 3, !dbg !20
  br label %8, !dbg !20

8:                                                ; preds = %6, %2
  %9 = phi i32 [ %7, %6 ], [ 0, %2 ], !dbg !20
  ret i32 %9, !dbg !20
}

define i32 @g(ptr %0, i32 %1) !dbg !11 {
  %.sroa.0.copyload = getelementptr inbounds %"class.std::pair", ptr %0, i64 0, i32 1, !dbg !22
  %"?value@@3HA.load" = load i32, ptr %.sroa.0.copyload, align 4, !dbg !22
  %cmp = icmp slt i32 %"?value@@3HA.load", %1, !dbg !22
  br i1 %cmp, label %"??$max@H@std@@YAHHH@Z.exit", label %"??$max@H@std@@YAHHH@Z.exit.thread", !dbg !22

"??$max@H@std@@YAHHH@Z.exit":                     ; preds = %2
  %mul = mul i32 %"?value@@3HA.load", 3, !dbg !22
  br label %"??$max@H@std@@YAHHH@Z.exit.thread", !dbg !22

"??$max@H@std@@YAHHH@Z.exit.thread":              ; preds = %"??$max@H@std@@YAHHH@Z.exit", %2
  %.0 = phi i32 [ %mul, %"??$max@H@std@@YAHHH@Z.exit" ], [ 0, %2 ], !dbg !22
  ret i32 %.0, !dbg !22
}
)IR");
    CHECK(functions.size() == 2);
    if (functions.size() != 2)
        return;
    CHECK(tokenTexts(functions[0]).size() == 8 && tokenTexts(functions[0])[0] == "%v = getelementptr inbounds %T, ptr %v, i64 N, i32 N");
    CHECK(tokenTexts(functions[0]) == tokenTexts(functions[1]));
}

void aReversedComparisonIsADifferentToken()
{
    auto functions = readUnit(R"IR(
define i1 @f(i32 %0) !dbg !10 {
  %2 = icmp slt i32 %0, 5, !dbg !20
  ret i1 %2, !dbg !20
}

define i1 @g(i32 %0) !dbg !11 {
  %2 = icmp sgt i32 %0, 5, !dbg !22
  ret i1 %2, !dbg !22
}
)IR");
    CHECK(functions.size() == 2);
    if (functions.size() == 2)
        CHECK(tokenTexts(functions[0]) != tokenTexts(functions[1]));
}

void lifetimeMarkersAreNotTokens()
{
    auto functions = readUnit(R"IR(
define void @f(ptr %0) !dbg !10 {
  call void @llvm.lifetime.start.p0(i64 8, ptr %0), !dbg !20
  %2 = load i32, ptr %0, align 4, !dbg !20
  invoke void @llvm.lifetime.end.p0(i64 8, ptr %0) to label %3 unwind label %4, !dbg !20

3:
  ret void, !dbg !20

4:
  ret void
}
)IR");
    CHECK(functions.size() == 1);
    if (functions.size() == 1)
        CHECK(tokenTexts(functions[0]) == Strings({ "%v = load i32, ptr %v, align N", "ret void" }));
}

// Code reached only by unwinding (the destructors a cleanup pad runs) is the compiler's, not the
// unit's computation: the walk does not follow unwind edges, and what it does not reach is not
// read.
void codeReachedOnlyByUnwindingIsNotRead()
{
    auto functions = readUnit(R"IR(
define void @f(ptr %0) !dbg !10 {
  invoke void @g(ptr %0) to label %2 unwind label %3, !dbg !20

2:
  %4 = load i32, ptr %0, align 4, !dbg !20
  ret void, !dbg !20

3:
  %5 = cleanuppad within none [], !dbg !20
  call void @h(ptr %0) [ "funclet"(token %5) ], !dbg !20
  cleanupret from %5 unwind to caller, !dbg !20
}
)IR");
    CHECK(functions.size() == 1);
    if (functions.size() == 1)
        CHECK(tokenTexts(functions[0]) == Strings({ "call g", "%v = load i32, ptr %v, align N", "ret void" }));
}

void aDirectCallKeepsItsLinkageNameAndAnIndirectOneDoesNot()
{
    auto functions = readUnit(R"IR(
define void @f(ptr %0) !dbg !10 {
  %2 = tail call i64 @"?trim@@YA_KXZ"(ptr noundef %0, i64 3), !dbg !20
  call void %0(ptr @global), !dbg !20
  %3 = invoke noundef i32 @_ZN3foo3barEv(ptr %0) to label %4 unwind label %5, !dbg !20

4:
  ret void, !dbg !20

5:
  ret void
}
)IR");
    CHECK(functions.size() == 1);
    if (functions.size() == 1)
        CHECK(tokenTexts(functions[0]) == Strings({ "call ?trim@@YA_KXZ", "call indirect", "call _ZN3foo3barEv", "ret void" }));
}

// A function is the unit's own when its file, the first its scope chain names, is the unit:
// member's record names none, and its class is in the unit.
void onlyTheUnitsOwnFunctionsAreRead()
{
    auto functions = readUnit(R"IR(
define void @inHeader() !dbg !12 {
  ret void, !dbg !24
}

define void @elsewhere() !dbg !13 {
  ret void, !dbg !25
}

define void @noDebugInfo() {
  ret void
}

define void @f() !dbg !10 {
  ret void, !dbg !26
}

define void @member() !dbg !17 {
  ret void, !dbg !27
}
)IR");
    CHECK(functions.size() == 2);
    if (functions.size() == 2)
        CHECK(functions[0].name == "f" && functions[1].name == "member");
}

void aWindowsPathMatchesWhateverItsCaseAndSeparators()
{
    std::string ir = std::string("define void @f() !dbg !10 {\n  ret void\n}\n") + irMetadata;
    auto slashes = readIrFunctions(ir, "C:\\proj\\unit.cpp");
    CHECK(slashes.has_value() && slashes->size() == 1);
#ifdef _WIN32
    auto lowered = readIrFunctions(ir, "c:/PROJ/Unit.cpp");
    CHECK(lowered.has_value() && lowered->size() == 1);
#endif
}

// Inlining (design "Canonical form" rule 5): f calls find (a header's) at lines 7 and 9 and inlines
// helper (this file's) at line 7.
void foreignInlinedCodeIsOneTokenPerCallSiteAndOwnInlinedCodeStaysExpanded()
{
    auto functions = readUnit(R"IR(
define i32 @f(ptr %0) !dbg !10 {
  %2 = load i32, ptr %0, align 4, !dbg !30
  %3 = add i32 %2, 1, !dbg !31
  %4 = mul i32 %3, 3, !dbg !31
  %5 = add i32 %4, 1, !dbg !33
  %6 = sub i32 %5, 2, !dbg !32
  %7 = xor i32 %6, %2, !dbg !40
  %8 = shl i32 %7, 1, !dbg !41
  ret i32 %8, !dbg !32
}
)IR");
    CHECK(functions.size() == 1);
    if (functions.size() != 1)
        return;
    CHECK(tokenTexts(functions[0]) ==
          Strings({ "%v = load i32, ptr %v, align N", "inl find", "inl find", "%v = sub i32 %v, N", "%v = xor i32 %v, %v", "%v = shl i32 %v, N", "ret i32 %v" }));
    CHECK(tokenLines(functions[0]) == std::vector<int>({ 7, 7, 9, 9, 3, 4, 9 }));
}

void malformedIrIsANamedError()
{
    auto expectError = [](std::string_view ir, std::string_view unitPath, std::string_view needle) {
        auto functions = readIrFunctions(ir, unitPath);
        CHECK(!functions.has_value());
        if (!functions)
            CHECK(functions.error().find(needle) != std::string::npos);
        else
            std::fprintf(stderr, "no error for %.*s\n", static_cast<int>(needle.size()), needle.data());
    };
    std::string unterminated = std::string("define void @f() !dbg !10 {\n  ret void, !dbg !20\n") + irMetadata;
    expectError(unterminated, "C:/proj/unit.cpp", "unterminated");
    std::string badInstruction = std::string("define void @f() !dbg !10 {\n  ret void, !dbg !99\n}\n") + irMetadata;
    expectError(badInstruction, "C:/proj/unit.cpp", "!99");
    std::string badFunction = std::string("define void @f() !dbg !98 {\n  ret void\n}\n") + irMetadata;
    expectError(badFunction, "C:/proj/unit.cpp", "!98");
    std::string notAFunction = std::string("define void @f() !dbg !20 {\n  ret void\n}\n") + irMetadata;
    expectError(notAFunction, "C:/proj/unit.cpp", "DISubprogram");
    std::string fine = std::string("define void @f() !dbg !10 {\n  ret void\n}\n") + irMetadata;
    expectError(fine, "C:/proj/nowhere.cpp", "nowhere.cpp");
    std::string badLine = std::string("define void @f() !dbg !10 {\n  ret void, !dbg !97\n}\n") + irMetadata + "!97 = !DILocation(line: 4x, scope: !10)\n";
    expectError(badLine, "C:/proj/unit.cpp", "4x");
}

// A metadata integer is its whole field: 0 when absent (LLVM leaves out a field that is 0), and a
// named error, not the number its digits begin, when it is not a decimal number up to INT_MAX.
void aMetadataIntegerIsItsWholeField()
{
    CHECK(metadataInteger("!DILocation(line: 2147483647, scope: !10)", "line") == 2147483647);
    CHECK(metadataInteger("!DILocation(line: 7, scope: !10)", "column") == 0);
    auto partial = metadataInteger("!DILocation(line: 12x, scope: !10)", "line");
    CHECK(!partial && partial.error().find("line: 12x") != std::string::npos);
    CHECK(!metadataInteger("!DILocation(line: 2147483648, scope: !10)", "line"));
}

// The subprogram of a define line is its `!dbg` attachment, never text inside a quoted name.
void aDefinitionsSubprogramIsItsAttachmentNotItsName()
{
    CHECK(definitionSubprogram(R"(define void @"f !dbg !9"() #0 !dbg !5 {)") == 5);
    CHECK(definitionSubprogram(R"(define void @"f !dbg !9"() #0 {)") == -1);
}

// The same function with every identifier renamed compiles to the same tokens; another algorithm
// does not (design "Canonical form"), through the real pinned clang and its cache.
void aRenamedFunctionHasTheSameTokensAndTheCacheFollowsItsFiles()
{
    std::string dir = makeTempDir();
    auto write = [&](const std::string& name, std::string_view text) {
        std::ofstream(dir + name, std::ios::binary) << text;
    };
    write("helper.h", "#define LIMIT 10\n");
    write("a.cpp", R"(#include "helper.h"
int scan(const int* items, int count)
{
    int total = 0;
    for (int index = 0; index < count; ++index) {
        if (items[index] > LIMIT)
            total += items[index] * 3;
        else
            total -= 1;
    }
    return total;
}

int walk(const int* values, int size)
{
    int sum = 0;
    for (int position = 0; position < size; ++position) {
        if (values[position] > LIMIT)
            sum += values[position] * 3;
        else
            sum -= 1;
    }
    return sum;
}

int hashAll(const int* items, int count)
{
    int state = 1;
    for (int index = 0; index < count; ++index)
        state = state * 31 + items[index];
    return state;
}
)");
    write("bad.cpp", "int broken( { return 0; }\n");
#ifdef _WIN32
    Strings flags = { "clang-cl.exe", "/nologo", "/clang:-std=c++23", "/O2", "/MT", "/EHsc", "/Z7", "/c" };
#else
    Strings flags = { "clang++", "-std=c++23", "-O2", "-c" };
#endif
    auto commandFor = [&](const std::string& file) {
        CompileCommand command{ dir, file, flags };
        command.arguments.push_back(file);
        return command;
    };
    CompileCommand command = commandFor("a.cpp");
    auto clang = findPinnedClang(command);
    CHECK(clang.has_value());
    if (!clang) {
        std::fprintf(stderr, "findPinnedClang: %s\n", clang.error().c_str());
        return;
    }
    auto first = compileUnitIr(*clang, command, true, dir);
    CHECK(first.has_value());
    if (!first) {
        std::fprintf(stderr, "compileUnitIr: %s\n", first.error().c_str());
        return;
    }
    CHECK(!first->fromCache);
    auto functions = readIrFunctions(first->ir, dir + "a.cpp");
    CHECK(functions.has_value());
    if (!functions) {
        std::fprintf(stderr, "readIrFunctions: %s\n", functions.error().c_str());
        return;
    }
    const IrFunction* scan = nullptr;
    const IrFunction* walk = nullptr;
    const IrFunction* hashAll = nullptr;
    for (const IrFunction& function : *functions) {
        if (function.name.find("scan") != std::string::npos)
            scan = &function;
        else if (function.name.find("walk") != std::string::npos)
            walk = &function;
        else if (function.name.find("hashAll") != std::string::npos)
            hashAll = &function;
    }
    CHECK(functions->size() == 3);
    CHECK(scan && walk && hashAll);
    if (scan && walk && hashAll) {
        CHECK(!scan->tokens.empty());
        CHECK(tokenTexts(*scan) == tokenTexts(*walk));
        CHECK(tokenTexts(*scan) != tokenTexts(*hashAll));
    }

    auto second = compileUnitIr(*clang, command, true, dir);
    CHECK(second.has_value() && second->fromCache);
    CHECK(second.has_value() && second->ir == first->ir);
    write("helper.h", "#define LIMIT 11\n");
    auto third = compileUnitIr(*clang, command, true, dir);
    CHECK(third.has_value() && !third->fromCache);
    auto fourth = compileUnitIr(*clang, command, true, dir);
    CHECK(fourth.has_value() && fourth->fromCache);
    auto notInlined = compileUnitIr(*clang, command, false, dir);
    CHECK(notInlined.has_value() && !notInlined->fromCache);

    auto bad = compileUnitIr(*clang, commandFor("bad.cpp"), true, dir);
    CHECK(!bad.has_value());
    if (!bad)
        CHECK(bad.error().find("error") != std::string::npos && bad.error().find("bad.cpp") != std::string::npos);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// A header that appears in an earlier include directory and shadows the one the unit read is a miss
// (keys design, "The cache": similar's key gains the include-directory listing). No file the
// previous compile read changed, so only the listing can tell.
void aHeaderThatShadowsAnIncludedOneIsACacheMissForSimilar()
{
    std::string dir = makeTempDir();
    std::filesystem::create_directories(dir + "first");
    std::filesystem::create_directories(dir + "second");
    std::ofstream(dir + "second/mode.h", std::ios::binary) << "#define LIMIT 10\n";
    std::ofstream(dir + "a.cpp", std::ios::binary) << "#include <mode.h>\nint limit() { return LIMIT; }\n";
#ifdef _WIN32
    Strings flags = { "clang-cl.exe", "/nologo", "/clang:-std=c++23", "/I" + dir + "first", "/I" + dir + "second", "/c" };
#else
    Strings flags = { "clang++", "-std=c++23", "-I" + dir + "first", "-I" + dir + "second", "-c" };
#endif
    CompileCommand command{ dir, "a.cpp", flags };
    command.arguments.push_back("a.cpp");
    auto clang = findPinnedClang(command);
    CHECK(clang.has_value());
    if (!clang)
        return;
    auto first = compileUnitIr(*clang, command, true, dir);
    CHECK(first.has_value() && !first->fromCache);
    auto second = compileUnitIr(*clang, command, true, dir);
    CHECK(second.has_value() && second->fromCache);
    std::ofstream(dir + "first/mode.h", std::ios::binary) << "#define LIMIT 11\n";
    auto shadowed = compileUnitIr(*clang, command, true, dir);
    CHECK(shadowed.has_value() && !shadowed->fromCache);
    CHECK(shadowed.has_value() && first.has_value() && shadowed->ir != first->ir);
    // A quoted include is looked up beside the including file first: a header placed there shadows
    // one found through an include directory although no listed directory changed.
    std::filesystem::create_directories(dir + "sub");
    std::ofstream(dir + "sub/use.h", std::ios::binary) << "#include \"mode.h\"\n";
    std::ofstream(dir + "b.cpp", std::ios::binary) << "#include \"sub/use.h\"\nint limit() { return LIMIT; }\n";
    command.file = "b.cpp";
    command.arguments.back() = "b.cpp";
    auto quoted = compileUnitIr(*clang, command, true, dir);
    CHECK(quoted.has_value() && !quoted->fromCache);
    std::ofstream(dir + "sub/mode.h", std::ios::binary) << "#define LIMIT 12\n";
    auto beside = compileUnitIr(*clang, command, true, dir);
    CHECK(beside.has_value() && !beside->fromCache);
    CHECK(beside.has_value() && quoted.has_value() && beside->ir != quoted->ir);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// --- forge similar: matching, groups and the command (similar design, "Matching", "Commands"). ---

// The left-maximal repeats of at least minLength tokens, found by looking at every substring: the
// reference leftMaximalRepeats must equal. The start and the end of the sequence count as a token
// no element equals.
std::vector<TokenRepeat> bruteForceRepeats(const std::vector<int>& sequence, std::size_t minLength)
{
    constexpr int outside = std::numeric_limits<int>::min();
    std::vector<TokenRepeat> found;
    for (std::size_t length = minLength; length < sequence.size(); ++length) {
        std::map<std::vector<int>, std::vector<std::size_t>> occurrences;
        for (std::size_t at = 0; at + length <= sequence.size(); ++at)
            occurrences[std::vector<int>(sequence.begin() + static_cast<std::ptrdiff_t>(at),
                                         sequence.begin() + static_cast<std::ptrdiff_t>(at + length))]
                .push_back(at);
        for (const auto& [text, positions] : occurrences) {
            if (positions.size() < 2)
                continue;
            std::set<int> before, after;
            for (std::size_t at : positions) {
                before.insert(at == 0 ? outside : sequence[at - 1]);
                after.insert(at + length == sequence.size() ? outside : sequence[at + length]);
            }
            if (before.size() >= 2 && after.size() >= 2)
                found.push_back(TokenRepeat{ length, positions });
        }
    }
    std::sort(found.begin(), found.end(), [](const TokenRepeat& a, const TokenRepeat& b) {
        return std::tie(a.length, a.positions) < std::tie(b.length, b.positions);
    });
    return found;
}

bool sameRepeats(const std::vector<TokenRepeat>& a, const std::vector<TokenRepeat>& b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].length != b[i].length || a[i].positions != b[i].positions)
            return false;
    return true;
}

// A fixed sequence first, so a failure of the random ones has a readable cousin: "1 2 3 4" twice is
// a repeat only where the tokens before it differ.
void repeatsOfAKnownSequenceAreTheLeftMaximalOnes()
{
    CHECK(sameRepeats(leftMaximalRepeats(std::vector<int>{ 1, 2, 3, 4, 9, 1, 2, 3, 4, 8 }, 4),
                      { TokenRepeat{ 4, { 0, 5 } } }));
    // The same four tokens, each time after a 7: the repeat is the five tokens, not the four.
    CHECK(sameRepeats(leftMaximalRepeats(std::vector<int>{ 7, 1, 2, 3, 4, 9, 7, 1, 2, 3, 4, 8 }, 4),
                      { TokenRepeat{ 5, { 0, 6 } } }));
    CHECK(leftMaximalRepeats(std::vector<int>{ 1, 2, 3, 9, 1, 2, 3, 8 }, 4).empty());
    CHECK(leftMaximalRepeats(std::vector<int>{}, 4).empty());
    CHECK(leftMaximalRepeats(std::vector<int>{ 5 }, 1).empty());
}

void repeatsMatchABruteForceReferenceOnRandomSequences()
{
    std::size_t compared = 0;
    for (unsigned seed = 1; seed <= 8; ++seed) {
        std::mt19937 random(seed);
        for (int round = 0; round < 40; ++round) {
            // A small alphabet makes repeats common; a negative value, unique to its place, plays
            // the separator between functions.
            int alphabet = 2 + static_cast<int>(random() % 3);
            std::size_t length = 8 + random() % 53;
            std::vector<int> sequence;
            int gaps = 0;
            for (std::size_t i = 0; i < length; ++i)
                sequence.push_back(random() % 8 == 0 ? -(++gaps) : static_cast<int>(random() % static_cast<unsigned>(alphabet)));
            for (std::size_t minLength : { std::size_t(2), similarMinTokens }) {
                auto expected = bruteForceRepeats(sequence, minLength);
                CHECK(sameRepeats(leftMaximalRepeats(sequence, minLength), expected));
                compared += expected.size();
            }
        }
    }
    // The comparison saw repeats: a reference with nothing to find would pass anything.
    CHECK(compared > 500);
}

// One function of tokens given as words, one per token, on consecutive lines from firstLine, or on
// the given lines.
IrFunction makeFunction(std::string_view words, std::vector<int> lines)
{
    IrFunction function{ "f", {} };
    std::size_t index = 0;
    for (std::size_t start = 0; start < words.size();) {
        std::size_t end = words.find(' ', start);
        if (end == std::string_view::npos)
            end = words.size();
        function.tokens.push_back(IrToken{ std::string(words.substr(start, end - start)), lines.at(index++) });
        start = end + 1;
    }
    return function;
}

IrFunction makeFunction(std::string_view words, int firstLine)
{
    std::vector<int> lines;
    for (std::size_t i = 0; i <= words.size(); ++i)
        lines.push_back(firstLine + static_cast<int>(i));
    return makeFunction(words, lines);
}

SimilarUnit makeUnit(std::string file, std::vector<IrFunction> functions)
{
    return SimilarUnit{ std::move(file), std::move(functions) };
}

// A token weighs -log2 of its share of its pass's tokens (design "Matching"), and a group's bits
// are the sum over its tokens.
void aGroupsBitsAreTheInformationOfItsTokens()
{
    // 12 tokens; A to D occur twice each, the other four once.
    std::vector<SimilarUnit> units = { makeUnit("a.cpp", { makeFunction("A B C D", 1) }),
                                       makeUnit("b.cpp", { makeFunction("A B C D", 11), makeFunction("u v w x", 21) }) };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 1);
    if (groups.size() != 1)
        return;
    CHECK(groups[0].tokens == 4);
    CHECK(std::fabs(groups[0].bits - 4 * -std::log2(2.0 / 12.0)) < 1e-9);
}

// A token that appears once outweighs one that appears often: of two groups of four tokens, the one
// whose tokens are rarer has more bits and comes first.
void aRareTokenOutweighsACommonOne()
{
    std::vector<SimilarUnit> units = {
        makeUnit("a.cpp", { makeFunction("p q r s", 1) }),
        makeUnit("b.cpp", { makeFunction("p q r s", 11) }),
        makeUnit("c.cpp", { makeFunction("m n o t", 21) }),
        makeUnit("d.cpp", { makeFunction("m n o t", 31) }),
        // m six more times, each time between two tokens that occur once.
        makeUnit("e.cpp", { makeFunction("m e1 m e2 m e3 m e4 m e5 m e6 m", 41) }),
    };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 2);
    if (groups.size() != 2)
        return;
    CHECK(groups[0].occurrences[0].file == "a.cpp");
    CHECK(groups[0].bits > groups[1].bits);
}

void aOneLineLoweringDoesNotOutrankDistributedEvidence()
{
    std::vector<SimilarUnit> units = {
        makeUnit("expressionA.cpp", { makeFunction("a b c d e f", { 1, 1, 1, 1, 1, 1 }) }),
        makeUnit("expressionB.cpp", { makeFunction("a b c d e f", { 11, 11, 11, 11, 11, 11 }) }),
        makeUnit("blockA.cpp", { makeFunction("p q r s", 21) }),
        makeUnit("blockB.cpp", { makeFunction("p q r s", 31) }),
    };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 2);
    if (groups.size() == 2) {
        CHECK(groups[0].occurrences[0].file == "blockA.cpp");
        CHECK(groups[1].occurrences[0].file == "expressionA.cpp" && groups[1].bits > 0);
    }
}

// A token with no source line (a phi, an alloca, a library call whose location the optimiser
// dropped) says nothing about which source is repeated, so it adds no bits; a group's bits are the
// least any of its occurrences carries. 8 tokens, each twice: each weighs -log2(2/8) = 2 bits, and
// the second occurrence has a line only on its first token.
void tokensWithoutALineAddNoBits()
{
    std::vector<SimilarUnit> units = { makeUnit("a.cpp", { makeFunction("A B C D", { 1, 2, 3, 4 }) }),
                                       makeUnit("b.cpp", { makeFunction("A B C D", { 11, 0, 0, 0 }) }) };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 1);
    if (groups.size() == 1)
        CHECK(std::fabs(groups[0].bits - 2.0) < 1e-9);
}

// Two occurrences in one file whose line sets share a line are one place compiled twice (a template
// instantiated twice, an own-file function inlined at two call sites), so they are one occurrence:
// sharing line 3, the pair is no group; on disjoint lines of the same file it is one.
void occurrencesSharingALineAreOnePlace()
{
    std::vector<SimilarUnit> sharing = { makeUnit("a.cpp", { makeFunction("A B C D", { 1, 2, 3, 4 }),
                                                             makeFunction("A B C D", { 3, 5, 6, 7 }) }) };
    CHECK(findSimilarGroups(sharing, sharing).empty());
    // The third shares line 10 with the first and line 6 with the second, so all three are one.
    std::vector<SimilarUnit> bridged = { makeUnit("a.cpp", { makeFunction("A B C D", { 1, 2, 3, 10 }), makeFunction("A B C D", { 5, 6, 7, 8 }),
                                                             makeFunction("A B C D", { 6, 10, 11, 12 }) }) };
    CHECK(findSimilarGroups(bridged, bridged).empty());
    std::vector<SimilarUnit> apart = { makeUnit("a.cpp", { makeFunction("A B C D", { 1, 2, 3, 4 }),
                                                           makeFunction("A B C D", { 11, 12, 13, 14 }) }) };
    auto groups = findSimilarGroups(apart, apart);
    CHECK(groups.size() == 1);
    if (groups.size() == 1)
        CHECK(groups[0].occurrences.size() == 2);
}

// A repeat never crosses the gap between two functions (design "Matching": a sentinel unique to
// each gap): the end of one function and the start of the next equal a third function's six tokens,
// but only three tokens of them are on each side.
void aRepeatDoesNotCrossFromOneFunctionToTheNext()
{
    std::vector<SimilarUnit> units = {
        makeUnit("a.cpp", { makeFunction("p q r s t a b c", 1), makeFunction("d e f u v w x y", 11) }),
        makeUnit("b.cpp", { makeFunction("a b c d e f g", 21) }),
    };
    CHECK(findSimilarGroups(units, units).empty());
}

// K = 4 tokens is a group, 3 is not; a repeat that extends left is one group, not one per suffix.
void aGroupNeedsAtLeastFourTokensAndIsReportedOnce()
{
    std::vector<SimilarUnit> four = { makeUnit("a.cpp", { makeFunction("w x y z", 1) }),
                                      makeUnit("b.cpp", { makeFunction("w x y z", 11) }) };
    auto groups = findSimilarGroups(four, four);
    CHECK(groups.size() == 1);
    if (groups.size() == 1)
        CHECK(groups[0].tokens == 4);
    std::vector<SimilarUnit> three = { makeUnit("a.cpp", { makeFunction("w x y", 1) }),
                                       makeUnit("b.cpp", { makeFunction("w x y", 11) }) };
    CHECK(findSimilarGroups(three, three).empty());

    // Seven tokens in two functions: the one repeat, not its six shorter suffixes of at least four.
    std::vector<SimilarUnit> seven = { makeUnit("a.cpp", { makeFunction("a b c d e f g", 1) }),
                                       makeUnit("b.cpp", { makeFunction("a b c d e f g", 11) }) };
    groups = findSimilarGroups(seven, seven);
    CHECK(groups.size() == 1);
    if (groups.size() != 1)
        return;
    CHECK(groups[0].tokens == 7);
    CHECK(groups[0].occurrences.size() == 2);
    if (groups[0].occurrences.size() == 2) {
        CHECK(groups[0].occurrences[0].file == "a.cpp" && groups[0].occurrences[0].first == 1 && groups[0].occurrences[0].last == 7);
        CHECK(groups[0].occurrences[1].file == "b.cpp" && groups[0].occurrences[1].first == 11 && groups[0].occurrences[1].last == 17);
    }
}

// Two places that carry the same file and the same lines are one occurrence (a template or an
// inlined function instantiated twice), so they are no group by themselves.
void occurrencesWithTheSameFileAndLinesAreOne()
{
    std::vector<SimilarUnit> same = { makeUnit("a.cpp", { makeFunction("k l m n", 10), makeFunction("k l m n", 10) }) };
    CHECK(findSimilarGroups(same, same).empty());

    std::vector<SimilarUnit> third = { makeUnit("a.cpp", { makeFunction("k l m n", 10), makeFunction("k l m n", 10) }),
                                       makeUnit("b.cpp", { makeFunction("k l m n", 20) }) };
    auto groups = findSimilarGroups(third, third);
    CHECK(groups.size() == 1);
    if (groups.size() == 1)
        CHECK(groups[0].occurrences.size() == 2);
}

// An occurrence is the non-zero lines of its tokens; one with none is dropped.
void anOccurrenceIsTheNonZeroLinesOfItsTokens()
{
    std::vector<SimilarUnit> none = { makeUnit("a.cpp", { makeFunction("a b c d", { 0, 0, 0, 0 }) }),
                                      makeUnit("b.cpp", { makeFunction("a b c d", { 0, 0, 0, 0 }) }) };
    CHECK(findSimilarGroups(none, none).empty());

    std::vector<SimilarUnit> some = { makeUnit("a.cpp", { makeFunction("a b c d", { 0, 6, 5, 0 }) }),
                                      makeUnit("b.cpp", { makeFunction("a b c d", { 0, 15, 16, 0 }) }) };
    auto groups = findSimilarGroups(some, some);
    CHECK(groups.size() == 1);
    if (groups.size() != 1 || groups[0].occurrences.size() != 2)
        return;
    CHECK(groups[0].occurrences[0].first == 5 && groups[0].occurrences[0].last == 6);
    CHECK(groups[0].occurrences[0].lines == std::vector<int>({ 5, 6 }));
    CHECK(groups[0].occurrences[1].first == 15 && groups[0].occurrences[1].last == 16);

    // One occurrence with no lines leaves one with lines: not a group.
    std::vector<SimilarUnit> one = { makeUnit("a.cpp", { makeFunction("a b c d", { 0, 0, 0, 0 }) }),
                                     makeUnit("b.cpp", { makeFunction("a b c d", { 0, 15, 16, 0 }) }) };
    CHECK(findSimilarGroups(one, one).empty());
}

// The same region found by both passes is one group; with different bits in the two corpora the
// higher is kept, whichever pass has it.
void aRegionFoundByBothPassesIsOneGroupWithTheHigherBits()
{
    std::vector<SimilarUnit> small = { makeUnit("a.cpp", { makeFunction("p q r s", 1) }),
                                       makeUnit("b.cpp", { makeFunction("p q r s", 11) }) };
    auto once = findSimilarGroups(small, small);
    CHECK(once.size() == 1);

    // Eight more tokens in the corpus make each of the four rarer: 16 tokens, not 8.
    std::vector<SimilarUnit> large = small;
    large.push_back(makeUnit("c.cpp", { makeFunction("f1 f2 f3 f4 f5 f6 f7 f8", 21) }));
    for (auto groupsOf : { findSimilarGroups(small, large), findSimilarGroups(large, small) }) {
        CHECK(groupsOf.size() == 1);
        if (groupsOf.size() == 1)
            CHECK(std::fabs(groupsOf[0].bits - 4 * -std::log2(2.0 / 16.0)) < 1e-9);
    }
}

SimilarOccurrence occurrenceAt(std::string file, std::vector<int> lines)
{
    int first = lines.front();
    int last = lines.back();
    return SimilarOccurrence{ std::move(file), first, last, std::move(lines) };
}

// A query range is covered by the occurrences with one of their lines in it, not by those whose
// first to last span reaches it (design "Commands").
void coverageIsByTheLineSetNotTheSpan()
{
    std::vector<SimilarGroup> groups = {
        SimilarGroup{ 10.0, 4, { occurrenceAt("a.cpp", { 10, 20 }), occurrenceAt("b.cpp", { 5, 6 }) } },
        SimilarGroup{ 30.0, 6, { occurrenceAt("a.cpp", { 14, 15 }), occurrenceAt("c.cpp", { 1, 2 }) } },
    };
    // Lines 12 to 13 lie inside 10..20 but hold none of its lines, and none of the second group's.
    CHECK(coveringGroups(groups, "a.cpp", 12, 13).empty());
    auto atTwenty = coveringGroups(groups, "a.cpp", 20, 20);
    CHECK(atTwenty.size() == 1);
    if (atTwenty.size() == 1) {
        CHECK(atTwenty[0].bits == 10.0 && atTwenty[0].tokens == 4);
        CHECK(atTwenty[0].others.size() == 1 && atTwenty[0].others[0].file == "b.cpp");
        CHECK(atTwenty[0].here.size() == 1 && atTwenty[0].here[0].file == "a.cpp" && atTwenty[0].here[0].first == 10);
    }
    // Lines 10 to 15 hold line 10 of the first group and lines 14 and 15 of the second.
    auto wide = coveringGroups(groups, "a.cpp", 10, 15);
    CHECK(wide.size() == 2);
    if (wide.size() == 2) {
        // Best first, whatever order the groups came in.
        CHECK(wide[0].bits == 30.0 && wide[1].bits == 10.0);
        CHECK(wide[0].others.size() == 1 && wide[0].others[0].file == "c.cpp");
        CHECK(wide[0].here.size() == 1 && wide[0].here[0].file == "a.cpp" && wide[0].here[0].first == 14);
    }
    CHECK(coveringGroups(groups, "z.cpp", 1, 100).empty());
    // Every occurrence of a group lies in the range: no other place to name, so no match.
    std::vector<SimilarGroup> within = { SimilarGroup{ 5.0, 4, { occurrenceAt("a.cpp", { 3, 4 }), occurrenceAt("a.cpp", { 6, 7 }) } } };
    CHECK(coveringGroups(within, "a.cpp", 1, 10).empty());
    auto one = coveringGroups(within, "a.cpp", 4, 4);
    CHECK(one.size() == 1);
    // A range holding two occurrences of a group lists both as here, in the order of occurrences.
    std::vector<SimilarGroup> twice = { SimilarGroup{ 5.0, 4, { occurrenceAt("a.cpp", { 3, 4 }), occurrenceAt("a.cpp", { 6, 7 }), occurrenceAt("b.cpp", { 1, 2 }) } } };
    auto both = coveringGroups(twice, "a.cpp", 1, 10);
    CHECK(both.size() == 1);
    if (both.size() == 1) {
        CHECK(both[0].here.size() == 2 && both[0].here[0].first == 3 && both[0].here[1].first == 6);
        CHECK(both[0].others.size() == 1 && both[0].others[0].file == "b.cpp");
    }
    auto elsewhere = coveringGroups(groups, "b.cpp", 6, 9);
    CHECK(elsewhere.size() == 1);
    if (elsewhere.size() == 1)
        CHECK(elsewhere[0].others.size() == 1 && elsewhere[0].others[0].file == "a.cpp" && elsewhere[0].others[0].first == 10);
}

// A group all of whose occurrences lie inside occurrences of a group with more bits is that group's
// own part, not a finding of its own (design "Commands", --all).
void aNestedGroupIsDroppedFromTheAudit()
{
    auto span = [](std::string file, int first, int last) {
        std::vector<int> lines;
        for (int line = first; line <= last; ++line)
            lines.push_back(line);
        return occurrenceAt(std::move(file), std::move(lines));
    };
    std::vector<SimilarGroup> groups = {
        SimilarGroup{ 20.0, 4, { span("a.cpp", 12, 20), span("b.cpp", 105, 110) } },  // inside the big one
        SimilarGroup{ 50.0, 9, { span("a.cpp", 10, 30), span("b.cpp", 100, 120) } },  // the big one
        SimilarGroup{ 20.0, 4, { span("a.cpp", 12, 20), span("c.cpp", 1, 5) } },     // c.cpp is outside it
        SimilarGroup{ 50.0, 9, { span("a.cpp", 12, 14), span("b.cpp", 101, 103) } },  // inside, equal bits
        SimilarGroup{ 10.0, 4, { span("a.cpp", 12, 14), span("a.cpp", 16, 18) } },    // both in one occurrence
    };
    auto kept = dropNestedGroups(groups);
    CHECK(kept.size() == 3);
    if (kept.size() != 3)
        return;
    CHECK(kept[0].bits == 50.0 && kept[1].bits == 50.0 && kept[2].bits == 20.0);
    CHECK(kept[2].occurrences[1].file == "c.cpp");
}

// --- The labelled fixtures in toolkit/fixtures/similar/, through the real pinned clang. ---

// A function or class in a fixture file: the lines from the one holding its signature to the first
// closing brace in the first column.
struct Region {
    std::string file;
    int first;
    int last;
};

Region regionOf(const std::string& directory, const std::string& file, std::string_view signature)
{
    auto text = readFile(directory + file);
    CHECK(text.has_value());
    Region region{ file, 0, 0 };
    if (!text)
        return region;
    int line = 0;
    for (std::size_t start = 0; start < text->size();) {
        std::size_t end = text->find('\n', start);
        if (end == std::string::npos)
            end = text->size();
        std::string_view row = std::string_view(*text).substr(start, end - start);
        ++line;
        if (region.first == 0 && row.find(signature) != std::string_view::npos)
            region.first = line;
        else if (region.first != 0 && row.starts_with('}')) {
            region.last = line;
            break;
        }
        start = end + 1;
    }
    CHECK(region.first != 0 && region.last != 0);
    return region;
}

// A repository of the fixtures with a compile database at its root, committed, in a temp directory.
struct SimilarRepo {
    std::string dir;
    std::string root;
};

SimilarRepo makeSimilarRepo()
{
    SimilarRepo repo;
    repo.dir = makeTempDir();
    std::string source = fixturesDirectory() + "similar/";
    for (const std::string& name : filesInDir(source)) {
        auto bytes = readFile(source + name);
        CHECK(bytes.has_value());
        if (bytes)
            writeFixture(repo.dir + name, *bytes);
    }
    writeFixture(repo.dir + ".gitignore", "build/\ncompile_commands.json\n");
    makeRepository(repo.dir, { "-A" }, "fixtures", __LINE__);
    repo.root = std::string(trim(runGit(repo.dir, { "rev-parse", "--show-toplevel" }, __LINE__)));
    return repo;
}

// Writes compile_commands.json at the repository root with one entry per .cpp file in it (and
// extra, for a unit written after the first run), compiled the way build.sh compiles forge. flag:
// one more compiler flag for every entry, or empty.
void writeSimilarDatabase(const SimilarRepo& repo, const std::vector<std::string>& extra, const std::string& flag = {})
{
    std::vector<std::string> files = extra;
    for (const std::string& name : filesInDir(repo.dir))
        if (name.ends_with(".cpp") && std::find(files.begin(), files.end(), name) == files.end())
            files.push_back(name);
    std::sort(files.begin(), files.end());
#ifdef _WIN32
    std::string flags = R"("clang-cl.exe", "/nologo", "/clang:-std=c++23", "/O2", "/MT", "/EHsc", "/Z7", "/c")";
#else
    std::string flags = R"("clang++", "-std=c++23", "-O2", "-c")";
#endif
    if (!flag.empty())
        flags += ", \"" + flag + "\"";
    std::string json = "[";
    for (std::size_t i = 0; i < files.size(); ++i)
        json += std::string(i == 0 ? "" : ",") + "\n  {\"directory\": \"" + repo.root + "\", \"file\": \"" + files[i] +
                "\", \"arguments\": [" + flags + ", \"" + files[i] + "\"]}";
    json += "\n]\n";
    writeFixture(repo.root + "/compile_commands.json", json);
}

// A JSON document from a command's stdout, or null after a failed check.
JsonValue parseOutput(const Result& result)
{
    auto value = parseJson(result.out);
    CHECK(value.has_value());
    return value ? std::move(*value) : JsonValue();
}

struct FoundOccurrence {
    std::string file;
    int first;
    int last;
};

std::vector<FoundOccurrence> occurrencesOf(const JsonValue& group)
{
    std::vector<FoundOccurrence> found;
    const JsonValue* list = group.get("occurrences");
    CHECK(list != nullptr && list->isArray());
    if (list == nullptr)
        return found;
    for (const JsonValue& occurrence : list->arrVal)
        found.push_back(FoundOccurrence{ occurrence.get("file")->strVal, static_cast<int>(occurrence.get("first")->intOr()),
                                         static_cast<int>(occurrence.get("last")->intOr()) });
    return found;
}

bool touches(const FoundOccurrence& occurrence, const Region& region)
{
    return occurrence.file == region.file && occurrence.first <= region.last && occurrence.last >= region.first;
}

bool touchesAny(const JsonValue& group, const Region& region)
{
    for (const FoundOccurrence& occurrence : occurrencesOf(group))
        if (touches(occurrence, region))
            return true;
    return false;
}

// Whether one group of `--all` has an occurrence in each region.
bool anyGroupHoldsBoth(const JsonValue& all, const Region& a, const Region& b)
{
    const JsonValue* groups = all.get("groups");
    if (groups == nullptr || !groups->isArray())
        return false;
    for (const JsonValue& group : groups->arrVal)
        if (touchesAny(group, a) && touchesAny(group, b))
            return true;
    return false;
}

// `forge similar` on one region, in the current directory: the matches of its one range.
std::vector<JsonValue> queryMatches(const Region& region, int line)
{
    std::string range = region.file + ":" + std::to_string(region.first) + "-" + std::to_string(region.last);
    Result run = runForge({ "similar", range });
    check(run.code == 0, "similar query exits 0", __FILE__, line);
    JsonValue document = parseOutput(run);
    const JsonValue* ranges = document.get("ranges");
    if (ranges == nullptr || !ranges->isArray() || ranges->arrVal.size() != 1) {
        check(false, "the query has one range", __FILE__, line);
        return {};
    }
    const JsonValue& entry = ranges->arrVal[0];
    check(entry.get("file") != nullptr && entry.get("file")->strVal == region.file, "range file", __FILE__, line);
    check(entry.get("first") != nullptr && entry.get("first")->intVal == region.first, "range first", __FILE__, line);
    check(entry.get("last") != nullptr && entry.get("last")->intVal == region.last, "range last", __FILE__, line);
    const JsonValue* matches = entry.get("matches");
    check(matches != nullptr && matches->isArray(), "range matches", __FILE__, line);
    // Each match names where in the range it is ("here") before the places elsewhere.
    for (const JsonValue& match : matches != nullptr ? matches->arrVal : std::vector<JsonValue>()) {
        const JsonValue* here = match.get("here");
        check(here != nullptr && here->isArray() && !here->arrVal.empty(), "a match has here occurrences", __FILE__, line);
    }
    check(run.out.find("\"tokens\":") != std::string::npos && run.out.find("\"here\":[", run.out.find("\"tokens\":")) <
                                                                  run.out.find("\"occurrences\":[", run.out.find("\"tokens\":")),
          "here comes before occurrences", __FILE__, line);
    return matches != nullptr ? matches->arrVal : std::vector<JsonValue>();
}

// Whether the match touches any of regions.
bool touchesAnyOf(const JsonValue& match, const std::vector<Region>& regions)
{
    return std::any_of(regions.begin(), regions.end(), [&](const Region& region) { return touchesAny(match, region); });
}

// The query on a member of a family (code that does the same work, written apart) has another
// member in its top match; and no control stands above the first match that has a given other
// member (design "Tests, written first").
void expectFamilyFound(const std::vector<Region>& family, const std::vector<Region>& controls, int line)
{
    for (std::size_t from = 0; from < family.size(); ++from) {
        std::vector<JsonValue> matches = queryMatches(family[from], line);
        std::vector<Region> others;
        for (std::size_t other = 0; other < family.size(); ++other)
            if (other != from)
                others.push_back(family[other]);
        const bool topIsPartner = !matches.empty() && touchesAnyOf(matches[0], others);
        if (!topIsPartner) {
            std::fprintf(stderr, "similar ranking for %s:%d-%d:\n", family[from].file.c_str(), family[from].first, family[from].last);
            for (std::size_t rank = 0; rank < std::min<std::size_t>(matches.size(), 3); ++rank) {
                std::fprintf(stderr, "  #%zu (%.1f bits):", rank + 1, matches[rank].get("bits")->numVal);
                for (const auto& match : occurrencesOf(matches[rank]))
                    std::fprintf(stderr, " %s:%d-%d", match.file.c_str(), match.first, match.last);
                std::fputc('\n', stderr);
            }
        }
        check(topIsPartner, "another member is in the top match", __FILE__, line);
        for (const Region& partner : others) {
            std::size_t found = 0;
            while (found < matches.size() && !touchesAny(matches[found], partner))
                ++found;
            check(found < matches.size(), "the partner has a match", __FILE__, line);
            for (std::size_t above = 0; above < found; ++above)
                check(!touchesAnyOf(matches[above], controls), "no control above the partner", __FILE__, line);
        }
    }
}

void thePinnedClangFindsTheLabelledPairsAndRanksNoControlAboveThem()
{
    SimilarRepo repo = makeSimilarRepo();
    writeSimilarDatabase(repo, {});

    // The line-split loops come in two styles that compile to different code (a ternary with
    // substr(pos, n), and find followed by remove_prefix), each style written in both files.
    std::vector<std::vector<Region>> families = {
        { regionOf(repo.dir, "lineSplitA.cpp", "countCommentLines("), regionOf(repo.dir, "lineSplitB.cpp", "sumWordLengths(") },
        { regionOf(repo.dir, "lineSplitA.cpp", "longestLine("), regionOf(repo.dir, "lineSplitB.cpp", "firstMarkedLine(") },
        { regionOf(repo.dir, "handleMemory.cpp", "struct Handle"), regionOf(repo.dir, "handleSeek.cpp", "class Handle") },
        { regionOf(repo.dir, "jsonlListings.cpp", "countSubagentFiles("), regionOf(repo.dir, "jsonlListings.cpp", "lastSessionFile(") },
        { regionOf(repo.dir, "scoreText.cpp", "scoreText("), regionOf(repo.dir, "scoreRenamed.cpp", "rankName("),
          regionOf(repo.dir, "scoreEdited.cpp", "matchPath(") },
    };
    std::vector<Region> controls = { regionOf(repo.dir, "controlRunText.cpp", "runText("),
                                     regionOf(repo.dir, "controlChecksum.cpp", "checksumBytes(") };

    withCurrentDirectory(repo.dir, [&] {
        Result all = runForge({ "similar", "--all" });
        CHECK(all.code == 0);
        CHECK(all.err.find("forge similar:") != std::string::npos);
        JsonValue document = parseOutput(all);
        for (const std::vector<Region>& family : families)
            for (std::size_t a = 0; a < family.size(); ++a)
                for (std::size_t b = a + 1; b < family.size(); ++b)
                    CHECK(anyGroupHoldsBoth(document, family[a], family[b]));
        for (const std::vector<Region>& family : families)
            expectFamilyFound(family, controls, __LINE__);

        const auto* groups = document.get("groups");
        CHECK(groups && !groups->arrVal.empty());
        if (!groups || groups->arrVal.empty())
            return;
        std::vector<const JsonValue*> crossFile;
        for (const JsonValue& group : groups->arrVal) {
            auto occurrences = occurrencesOf(group);
            if (!occurrences.empty() && std::any_of(occurrences.begin(), occurrences.end(), [&](const FoundOccurrence& occurrence) {
                    return occurrence.file != occurrences.front().file;
                }))
                crossFile.push_back(&group);
        }
        CHECK(crossFile.size() > 1 && crossFile.size() < groups->arrVal.size());
        if (crossFile.size() < 2)
            return;
        Result bounded = runForge({ "similar", "--all", "--cross-file", "--top", "1" });
        CHECK(bounded.code == 0 && bounded.err.find("clone index hit") != std::string::npos);
        JsonValue limited = parseOutput(bounded);
        CHECK(limited.get("total") && limited.get("total")->intOr() == static_cast<std::int64_t>(crossFile.size()));
        CHECK(limited.get("returned") && limited.get("returned")->intOr() == 1);
        CHECK(limited.get("truncated") && limited.get("truncated")->boolVal);
        const auto* kept = limited.get("groups");
        CHECK(kept && kept->arrVal.size() == 1);
        if (kept && kept->arrVal.size() == 1) {
            const JsonValue& first = kept->arrVal.front();
            CHECK(first.get("bits")->numVal == crossFile.front()->get("bits")->numVal);
            auto occurrences = occurrencesOf(first);
            CHECK(!occurrences.empty() && std::any_of(occurrences.begin(), occurrences.end(), [&](const FoundOccurrence& occurrence) {
                return occurrence.file != occurrences.front().file;
            }));
        }
        Result text = runForge({ "similar", "--all", "--cross-file", "--top=1", "--text" });
        CHECK(text.code == 0 && std::count(text.out.begin(), text.out.end(), '\n') == 2);
        CHECK(text.out.find(" bits, ") != std::string::npos && text.out.find(" <> ") != std::string::npos);
        CHECK(text.out.ends_with("Showing 1 of " + std::to_string(crossFile.size()) + " groups (truncated)\n"));

        Result scored = runForge({ "similar", "--all", "--min-bits=1000000000.5" });
        CHECK(scored.code == 0 && scored.out == "{\"groups\":[],\"total\":0,\"returned\":0,\"truncated\":false}\n");
    });
    removeAll(repo.dir);
}

void similarArgumentsAreCheckedAndNamed()
{
    Result noArguments = runForge({ "similar" });
    CHECK(noArguments.code == 2 && noArguments.err.find("forge similar:") != std::string::npos);
    Result badSyntax = runForge({ "similar", "a.cpp:one-two" });
    CHECK(badSyntax.code == 2 && badSyntax.err.find("a.cpp:one-two") != std::string::npos);
    Result noRange = runForge({ "similar", "a.cpp" });
    CHECK(noRange.code == 2 && noRange.err.find("a.cpp") != std::string::npos);
    Result backwards = runForge({ "similar", "a.cpp:9-3" });
    CHECK(backwards.code == 2 && backwards.err.find("a.cpp:9-3") != std::string::npos);
    Result zero = runForge({ "similar", "a.cpp:0-3" });
    CHECK(zero.code == 2 && zero.err.find("a.cpp:0-3") != std::string::npos);
    Result unknownFlag = runForge({ "similar", "--bogus" });
    CHECK(unknownFlag.code == 2 && unknownFlag.err.find("--bogus") != std::string::npos);
    Result mixed = runForge({ "similar", "--all", "a.cpp:1-2" });
    CHECK(mixed.code == 2 && mixed.err.find("forge similar:") != std::string::npos);
    Result both = runForge({ "similar", "--all", "--changed" });
    CHECK(both.code == 2);
    CHECK(noArguments.out.empty() && badSyntax.out.empty() && backwards.out.empty() && unknownFlag.out.empty());
    for (std::string_view flag : { "--top", "--min-bits" }) {
        Result missing = runForge({ "similar", "--all", flag });
        CHECK(missing.code == 2 && missing.out.empty() && missing.err.find(flag) != std::string::npos);
        Result negative = runForge({ "similar", "--all", flag, "-1" });
        CHECK(negative.code == 2 && negative.err.find(flag) != std::string::npos);
    }
    CHECK(runForge({ "similar", "--all", "--top", "18446744073709551616" }).code == 2);
    CHECK(runForge({ "similar", "--all", "--min-bits", "nan" }).code == 2);
    CHECK(runForge({ "similar", "--find", "helper", "--cross-file" }).code == 2);
    Result findNoTests = runForge({ "similar", "--find", "helper", "--no-tests" });
    CHECK(findNoTests.code == 2 && findNoTests.err.find("only for exact clone queries") != std::string::npos);
    CHECK(runForge({ "similar", "--like", "a.cpp:1-2", "--text" }).code == 2);

    Result help = runForge({ "similar", "--help" });
    CHECK(help.code == 0 && help.out.starts_with("usage: forge similar") && help.err.empty());
    CHECK(runForge({ "--help" }).out.find("similar") != std::string::npos);
}

void similarNeedsACompileDatabaseAtTheRepositoryRoot()
{
    std::string dir = makeTempDir();
    writeFixture(dir + "a.cpp", "int a() { return 1; }\n");
    runGit(dir, { "-c", "core.autocrlf=false", "init", "-q" }, __LINE__);
    withCurrentDirectory(dir, [&] {
        Result noDatabase = runForge({ "similar", "--all" });
        CHECK(noDatabase.code == 2);
        CHECK(noDatabase.err.find("compile_commands.json") != std::string::npos);
        CHECK(noDatabase.out.empty());

        // Single out-of-source build/*/compile_commands.json is auto-discovered; multiple
        // candidates fail loudly until --compile-commands disambiguates.
        JsonWriter db;
        db.beginArray()
            .beginObject()
            .key("directory")
            .string(dir)
            .key("file")
            .string(dir + "a.cpp")
            .key("arguments")
            .beginArray()
            .string("clang++")
            .string("-c")
            .string("a.cpp")
            .endArray()
            .endObject()
            .endArray();
        std::filesystem::create_directories(pathFromUtf8(dir + "build/release"));
        writeFixture(dir + "build/release/compile_commands.json", db.text() + "\n");
        Result singleBuild = runForge({ "traps", "--all" });
        CHECK(singleBuild.code == 0);

        std::filesystem::create_directories(pathFromUtf8(dir + "build/debug"));
        writeFixture(dir + "build/debug/compile_commands.json", db.text() + "\n");
        Result ambiguous = runForge({ "traps", "--all" });
        CHECK(ambiguous.code == 2);
        CHECK(ambiguous.err.find("multiple compile_commands.json") != std::string::npos);
        CHECK(ambiguous.err.find("--compile-commands") != std::string::npos);

        Result explicitFile = runForge({ "traps", "--all", "--compile-commands", "build/release/compile_commands.json" });
        CHECK(explicitFile.code == 0);
        Result explicitDir = runForge({ "odr", "--all", "--compile-commands=build/release" });
        CHECK(explicitDir.code == 0);
        Result missingExplicit = runForge({ "traps", "--all", "--compile-commands", "build/missing.json" });
        CHECK(missingExplicit.code == 2);
        CHECK(missingExplicit.err.find("missing.json") != std::string::npos);
    });
    removeAll(dir);
}

// The explicit file is checked against the database before anything is compiled, `--changed` skips
// a changed header with a note, a changed line is queried and not its whole file, and a unit that
// does not compile is named while the rest are still matched (design "Commands").
void similarChangedExplicitFilesAndBrokenUnits()
{
    SimilarRepo repo = makeSimilarRepo();
    writeSimilarDatabase(repo, {});

    withCurrentDirectory(repo.dir, [&] {
        Result notAUnit = runForge({ "similar", "trim.h:1-2" });
        CHECK(notAUnit.code == 2);
        CHECK(notAUnit.err.find("trim.h") != std::string::npos);
        CHECK(notAUnit.out.empty());

        Result clean = runForge({ "similar", "--changed" });
        CHECK(clean.code == 0);
        CHECK(clean.out.find("\"ranges\":[]") != std::string::npos);
        Result empty = runForge({ "similar", "--changed", "--top", "0", "--text" });
        CHECK(empty.code == 0 && empty.out == "Showing 0 of 0 matches\n");

        // One line of countCommentLines changes (an initial value, an integer constant, which the
        // tokens leave out), and a new header no unit includes appears.
        auto text = readFile(repo.dir + "lineSplitA.cpp");
        CHECK(text.has_value());
        if (!text)
            return;
        std::string edited = *text;
        std::string_view original = "std::size_t count = 0;";
        std::size_t at = edited.find(original);
        CHECK(at != std::string::npos);
        edited.replace(at, original.size(), "std::size_t count = 1;");
        int editedLine = 1 + static_cast<int>(std::count(edited.begin(), edited.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
        writeFixture(repo.dir + "lineSplitA.cpp", edited);
        writeFixture(repo.dir + "extra.h", "#pragma once\n");

        Result changed = runForge({ "similar", "--changed" });
        CHECK(changed.code == 0);
        CHECK(changed.err.find("extra.h") != std::string::npos);
        JsonValue document = parseOutput(changed);
        const JsonValue* ranges = document.get("ranges");
        CHECK(ranges != nullptr && ranges->isArray() && ranges->arrVal.size() == 1);
        if (ranges != nullptr && ranges->isArray() && ranges->arrVal.size() == 1) {
            const JsonValue& entry = ranges->arrVal[0];
            CHECK(entry.get("file")->strVal == "lineSplitA.cpp");
            CHECK(entry.get("first")->intVal == editedLine && entry.get("last")->intVal == editedLine);
            const JsonValue* matches = entry.get("matches");
            CHECK(matches != nullptr && matches->isArray() && !matches->arrVal.empty());
            if (matches) {
                Result counted = runForge({ "similar", "--changed", "--top", "0" });
                JsonValue counts = parseOutput(counted);
                CHECK(counted.code == 0 && counts.get("returned") && counts.get("returned")->intOr() == 0);
                CHECK(counts.get("total") && counts.get("total")->intOr() == static_cast<std::int64_t>(matches->arrVal.size()));
                CHECK(counts.get("truncated") && counts.get("truncated")->boolVal);

                std::string query = "lineSplitA.cpp:" + std::to_string(editedLine) + "-" + std::to_string(editedLine);
                Result limited = runForge({ "similar", query, query, "--top", "1" });
                JsonValue selection = parseOutput(limited);
                const auto* selectedRanges = selection.get("ranges");
                CHECK(limited.code == 0 && selectedRanges && selectedRanges->arrVal.size() == 2);
                CHECK(selection.get("total") && selection.get("total")->intOr() == static_cast<std::int64_t>(2 * matches->arrVal.size()));
                if (selectedRanges && selectedRanges->arrVal.size() == 2) {
                    CHECK(selectedRanges->arrVal[0].get("matches")->arrVal.size() == 1);
                    CHECK(selectedRanges->arrVal[1].get("matches")->arrVal.empty());
                }
            }
        }

        writeFixture(repo.dir + "bad.cpp", "int broken( { return 0; }\n");
        writeSimilarDatabase(repo, { "bad.cpp" });
        Result broken = runForge({ "similar", "--all" });
        CHECK(broken.code == 2);
        CHECK(broken.err.find("bad.cpp") != std::string::npos);
        CHECK(broken.out.starts_with("{\"groups\":[{"));
    });
    removeAll(repo.dir);
}

void similarExplainAlignsSourceAndIrForOnlyTheSelectedUnits()
{
    SimilarRepo repo = makeSimilarRepo();
    writeFixture(repo.dir + "explain left.cpp",
                 "extern \"C\" int leftCall(int);\n"
                 "int sampleLeft(int x)\n"
                 "{\n"
                 "    x ^= x >> 2;\n"
                 "    x += 3;\n"
                 "    short y = static_cast<short>(x);\n"
                 "    x = leftCall(y);\n"
                 "    x ^= x >> 1;\n"
                 "    return x;\n"
                 "}\n");
    writeFixture(repo.dir + "explain right.cpp",
                 "extern \"C\" int rightCall(int);\r\n"
                 "int sampleRight(int x)\r\n"
                 "{\r\n"
                 "    x ^= x >> 2;\r\n"
                 "    // only in the right copy\r\n"
                 "    x += 9;\r\n"
                 "    int y = static_cast<int>(x);\r\n"
                 "    x = rightCall(y);\r\n"
                 "    x ^= x >> 1;\r\n"
                 "    return x;\r\n"
                 "}");
    writeFixture(repo.dir + "explain broken.cpp", "int broken( { return 0; }\n");
    writeSimilarDatabase(repo, {});

    withCurrentDirectory(repo.dir, [&] {
        const std::string left = repo.root + "/explain left.cpp:4-10";
        const std::string_view right = "explain right.cpp:4-11";
        Result result = runForge({ "similar", "--explain", left, right });
        CHECK(result.code == 0 && result.err.empty());
        if (result.code != 0)
            return;
        JsonValue report = parseOutput(result);
        const JsonValue* source = report.get("source");
        const JsonValue* ir = report.get("ir");
        const JsonValue* candidates = report.get("candidates");
        const JsonValue* estimates = report.get("estimates");
        CHECK(source && source->isArray() && ir && ir->isArray() && candidates && candidates->isArray() && estimates);
        if (!source || !ir || !candidates || !estimates)
            return;
        auto hasRightRow = [](const JsonValue& rows, std::string_view kind, int line, std::string_view text) {
            return std::ranges::any_of(rows.arrVal, [&](const JsonValue& row) {
                const auto* side = row.get("right");
                const auto* number = side ? side->get("line") : nullptr;
                const auto* contents = side ? side->get("text") : nullptr;
                return row.get("kind") && row.get("kind")->strVal == kind && number && number->intVal == line &&
                       contents && contents->strVal == text;
            });
        };
        CHECK(hasRightRow(*source, "rightOnly", 5, "    // only in the right copy"));
        CHECK(hasRightRow(*source, "changed", 6, "    x += 9;"));
        CHECK(hasRightRow(*source, "same", 10, "    return x;"));
        auto hasCandidate = [&](std::string_view basis, std::string_view kind, std::string_view a, std::string_view b) {
            return std::ranges::any_of(candidates->arrVal, [&](const JsonValue& candidate) {
                auto is = [&](std::string_view key, std::string_view text) {
                    const auto* property = candidate.get(key);
                    return property && property->strVal == text;
                };
                return is("basis", basis) && is("kind", kind) && is("left", a) && is("right", b);
            });
        };
        CHECK(hasCandidate("source", "literal", "3", "9"));
        CHECK(hasCandidate("source", "type", "short", "int"));
        CHECK(hasRightRow(*ir, "changed", 8, "call rightCall"));
        CHECK(hasCandidate("ir", "callee", "leftCall", "rightCall"));
        CHECK(estimates->get("duplicateSourceLines") && estimates->get("duplicateSourceLines")->intVal == 3);
        CHECK(estimates->get("duplicateIrTokens") && estimates->get("duplicateIrTokens")->intVal > 0);

        Result warm = runForge({ "similar", "--explain", left, right });
        CHECK(warm.code == 0 && warm.out == result.out);
        Result overlap = runForge({ "similar", "--explain", left, "explain left.cpp:4-10" });
        CHECK(overlap.code == 0 && overlap.out.find("\"duplicateSourceLines\":null,\"duplicateIrTokens\":null,\"duplicateIrBits\":null") != std::string::npos);
        Result noIr = runForge({ "similar", "--explain", "explain right.cpp:5-5", "explain right.cpp:5-5" });
        CHECK(noIr.code == 0 && noIr.out.find("\"ir\":[]") != std::string::npos && noIr.out.find("no line-attributed canonical IR") != std::string::npos);
        Result outOfRange = runForge({ "similar", "--explain", left, "explain right.cpp:4-12" });
        CHECK(outOfRange.code == 2 && outOfRange.out.empty() && outOfRange.err.find("explain right.cpp") != std::string::npos);
        Result broken = runForge({ "similar", "--explain", left, "explain broken.cpp:1-1" });
        CHECK(broken.code == 2 && broken.out.empty() && broken.err.find("explain broken.cpp") != std::string::npos);
    });
    removeAll(repo.dir);
}

void similarBaseOnlyMatchesBranchCodeAgainstExistingCode()
{
    SimilarRepo repo = makeSimilarRepo();
    runGit(repo.dir, { "config", "core.autocrlf", "false" }, __LINE__);
    const std::string ancestor(trim(runGit(repo.dir, { "rev-parse", "HEAD" }, __LINE__)));
    runGit(repo.dir, { "checkout", "-qb", "upstream" }, __LINE__);
    runGit(repo.dir, { "rm", "-q", "lineSplitA.cpp" }, __LINE__);
    commitFiles(repo.dir, { "-A" }, "upstream removed the original", __LINE__);
    const std::string upstream(trim(runGit(repo.dir, { "rev-parse", "HEAD" }, __LINE__)));
    runGit(repo.dir, { "checkout", "-qb", "topic", ancestor }, __LINE__);
    auto source = readFile(repo.dir + "lineSplitA.cpp");
    CHECK(source.has_value());
    if (!source) {
        removeAll(repo.dir);
        return;
    }
    writeFixture(repo.dir + "new clone.cpp", "// New copy one\n" + *source);
    writeFixture(repo.dir + "another clone.cpp", "// New copy two\n" + *source);
    runGit(repo.dir, { "mv", "lineSplitA.cpp", "existing clone.cpp" }, __LINE__);
    commitFiles(repo.dir, { "-A" }, "add two copies and rename the original", __LINE__);
    writeSimilarDatabase(repo, {});
    const std::string head(trim(runGit(repo.dir, { "rev-parse", "HEAD" }, __LINE__)));

    withCurrentDirectory(repo.dir, [&] {
        Result result = runForge({ "similar", "--base", "upstream" });
        CHECK(result.code == 0);
        if (result.code != 0)
            return;
        JsonValue json = parseOutput(result);
        const auto* baseId = json.get("base");
        const auto* headId = json.get("head");
        const auto* ancestorId = json.get("mergeBase");
        CHECK(baseId && baseId->strVal == upstream);
        CHECK(headId && headId->strVal == head);
        CHECK(ancestorId && ancestorId->strVal == ancestor);
        const auto* groups = json.get("groups");
        CHECK(groups && groups->isArray() && !groups->arrVal.empty());
        bool found = false;
        if (groups) {
            for (const JsonValue& group : groups->arrVal) {
                const auto* here = group.get("here");
                CHECK(here && here->isArray() && !here->arrVal.empty());
                if (!here)
                    continue;
                bool newClone = false;
                for (const auto& occurrence : here->arrVal) {
                    const std::string& file = occurrence.get("file")->strVal;
                    CHECK(file == "new clone.cpp" || file == "another clone.cpp");
                    newClone |= file == "new clone.cpp";
                }
                for (const FoundOccurrence& occurrence : occurrencesOf(group)) {
                    CHECK(occurrence.file != "new clone.cpp" && occurrence.file != "another clone.cpp");
                    found |= newClone && occurrence.file == "existing clone.cpp";
                }
            }
        }
        CHECK(found);

        Result limited = runForge({ "similar", "--base", "upstream", "--cross-file", "--top", "1" });
        JsonValue triage = parseOutput(limited);
        CHECK(limited.code == 0 && triage.get("mergeBase") && triage.get("mergeBase")->strVal == ancestor);
        CHECK(triage.get("returned") && triage.get("returned")->intOr() == 1);
        const auto* kept = triage.get("groups");
        CHECK(kept && kept->arrVal.size() == 1 && !kept->arrVal[0].get("here")->arrVal.empty());

        Result warm = runForge({ "similar", "--base", "upstream" });
        CHECK(warm.code == 0 && warm.out == result.out);
        CHECK(warm.err.find("clone index hit") != std::string::npos);
        writeFixture(repo.dir + "build/similar/groups.index", "interrupted cache write");
        Result recovered = runForge({ "similar", "--base", "upstream" });
        CHECK(recovered.code == 0 && recovered.out == result.out);
        CHECK(recovered.err.find("clone index hit") == std::string::npos);

        Result noChanges = runForge({ "similar", "--base", "HEAD" });
        CHECK(noChanges.code == 0 && noChanges.out.find("\"groups\":[]") != std::string::npos);
        CHECK(noChanges.err.find("IR compiles") == std::string::npos);
        Result invalid = runForge({ "similar", "--base", "missing-ref" });
        CHECK(invalid.code == 2 && invalid.out.empty() && invalid.err.find("missing-ref") != std::string::npos);
        Result mixed = runForge({ "similar", "--base", "upstream", "--all" });
        CHECK(mixed.code == 2 && mixed.out.empty());

        runGit(repo.dir, { "update-index", "--assume-unchanged", "--", "new clone.cpp" }, __LINE__);
        Result hidden = runForge({ "similar", "--base", "upstream" });
        CHECK(hidden.code == 2 && hidden.out.empty() && hidden.err.find("assume-unchanged") != std::string::npos);
        runGit(repo.dir, { "update-index", "--no-assume-unchanged", "--", "new clone.cpp" }, __LINE__);

        writeFixture(repo.dir + "new clone.cpp", "// dirty\n" + *source);
        Result dirty = runForge({ "similar", "--base", "upstream" });
        CHECK(dirty.code == 2 && dirty.out.empty() && dirty.err.find("clean") != std::string::npos);

        writeFixture(repo.dir + "new clone.cpp", "int newCode() { return 7; }\n");
        writeFixture(repo.dir + "another clone.cpp", "int otherCode() { return 12; }\n");
        commitFiles(repo.dir, { "-A" }, "replace the clones with unrelated code", __LINE__);
        Result updated = runForge({ "similar", "--base", "upstream" });
        CHECK(updated.code == 0 && updated.out.find("\"groups\":[]") != std::string::npos);
        CHECK(updated.err.find("clone index hit") == std::string::npos);

        std::string edited = *source;
        const std::string original = "std::size_t count = 0;";
        std::size_t at = edited.find(original);
        CHECK(at != std::string::npos);
        if (at == std::string::npos)
            return;
        edited.replace(at, original.size(), "std::size_t count = 1;");
        int line = 1 + static_cast<int>(std::count(source->begin(), source->begin() + static_cast<std::ptrdiff_t>(at), '\n'));
        writeFixture(repo.dir + "existing clone.cpp", edited);
        commitFiles(repo.dir, { "-A" }, "change one line of the renamed clone", __LINE__);
        Result modified = runForge({ "similar", "--base", "upstream" });
        CHECK(modified.code == 0);
        if (modified.code != 0)
            return;
        auto modifiedJson = parseOutput(modified);
        const auto* modifiedGroups = modifiedJson.get("groups");
        CHECK(modifiedGroups && !modifiedGroups->arrVal.empty());
        if (modifiedGroups)
            for (const auto& group : modifiedGroups->arrVal)
                for (const auto& foundHere : group.get("here")->arrVal) {
                    CHECK(foundHere.get("file")->strVal == "existing clone.cpp");
                    CHECK(foundHere.get("first")->intVal <= line && foundHere.get("last")->intVal >= line);
                }
    });
    removeAll(repo.dir);
}

void floatAndHexConstantsAreNormalizedInCanonicalTokens()
{
    auto functions = readUnit(R"IR(
define double @f(double %0) !dbg !10 {
  %2 = fmul double %0, 1.500000e+00, !dbg !20
  %3 = fadd double %2, 0x3FF8000000000000, !dbg !20
  ret double %3, !dbg !20
}

define double @g(double %0) !dbg !11 {
  %2 = fmul double %0, -3.250000e+02, !dbg !22
  %3 = fadd double %2, 0x4000000000000000, !dbg !22
  ret double %3, !dbg !22
}
)IR");
    CHECK(functions.size() == 2);
    if (functions.size() == 2) {
        CHECK(tokenTexts(functions[0]) == tokenTexts(functions[1]));
        CHECK(tokenTexts(functions[0])[0] == "%v = fmul double %v, N");
        CHECK(tokenTexts(functions[0])[1] == "%v = fadd double %v, N");
    }
}

void irBpeCompressesFrequentIdiomsAndLeavesRareClonesIntact()
{
    // Build a corpus with an idiom (10, 11) repeated 12 times across functions plus a rare 2-copy
    // 6-token clone (20..25). IR-BPE (minFreq = 8) must merge (10, 11) and leave (20..25)
    // untouched.
    std::vector<int> corpus;
    int sep = 0;
    for (int f = 0; f < 12; ++f) {
        corpus.push_back(-(++sep));
        for (int k = 0; k < 4; ++k) {
            corpus.push_back(10);
            corpus.push_back(11);
        }
        corpus.push_back(30 + f);
    }
    for (int c = 0; c < 2; ++c) {
        corpus.push_back(-(++sep));
        for (int t = 20; t <= 25; ++t)
            corpus.push_back(t);
    }
    corpus.push_back(-(++sep));

    IrBpeModel m1 = trainIrBpe(corpus, 45, 8, 64);
    IrBpeModel m2 = trainIrBpe(corpus, 45, 8, 64);
    CHECK(!m1.merges.empty());
    CHECK(m1.merges == m2.merges); // deterministic
    CHECK((m1.merges[0] == std::pair<int, int>(10, 11)));

    std::vector<int> idiomSlice = { 10, 11, 10, 11, 10, 11, 10, 11 };
    std::vector<int> idiomLines = { 1, 1, 2, 2, 3, 3, 4, 4 };
    auto compressedIdiom = applyIrBpe(m1, idiomSlice, idiomLines);
    CHECK(compressedIdiom.size() <= 2); // 8 tokens of ubiquitous boilerplate collapsed to <=2 idiom tokens

    std::vector<int> rareSlice = { 20, 21, 22, 23, 24, 25 };
    std::vector<int> rareLines = { 10, 11, 12, 13, 14, 15 };
    auto compressedRare = applyIrBpe(m1, rareSlice, rareLines);
    CHECK(compressedRare.size() == 6); // 2-copy clone completely untouched
}

// forge similar's tokens come from one front-end run per unit and an optimiser run on its bitcode
// for each pass, the -fno-inline pass by forcing noinline in the optimiser. They must be the tokens
// of a whole compile of each pass (compileUnitIr: the command's flags, and -fno-inline in the front
// end); that the two agree is LLVM's behaviour, which an upgrade of the pinned clang could change.
// Every fixture, both passes; the two use separate cache roots because their slots have the same
// names. (On this repository's 44 units the IR of the two differed in nothing but the number ending
// ten references to global names, and all 88 token files were identical, 2026-12-08.)
void theTokensAreThoseOfAWholeCompile()
{
    SimilarRepo repo = makeSimilarRepo();
    writeSimilarDatabase(repo, {});
    auto json = readFile(repo.root + "/compile_commands.json");
    CHECK(json.has_value());
    auto commands = parseCompileCommands(json ? *json : std::string(), repo.root);
    CHECK(commands.has_value());
    std::size_t compared = 0;
    for (std::size_t c = 0; commands && c < commands->size(); ++c) {
        const CompileCommand& command = (*commands)[c];
        auto clang = findPinnedClang(command);
        CHECK(clang.has_value());
        if (!clang)
            break;
        const std::string unitPath = repo.root + "/" + command.file;
        for (bool inlined : { true, false }) {
            auto whole = compileUnitIr(*clang, command, inlined, repo.dir + "whole/");
            auto tokens = compileUnitTokens(*clang, command, inlined, repo.dir + "tokens/", unitPath);
            CHECK(whole.has_value() && tokens.has_value());
            if (!whole || !tokens)
                continue;
            auto reference = readIrFunctions(whole->ir, unitPath);
            bool same = reference.has_value() && reference->size() == tokens->functions.size();
            for (std::size_t f = 0; same && f < reference->size(); ++f) {
                const IrFunction& a = (*reference)[f];
                const IrFunction& b = tokens->functions[f];
                same = a.name == b.name && tokenTexts(a) == tokenTexts(b) && tokenLines(a) == tokenLines(b);
                compared += a.tokens.size();
            }
            CHECK(same);
        }
    }
    CHECK(compared > 500); // 618 as built and 658 with -fno-inline on Windows: the loop read real units
    bool bitcodeLeft = false;
    for (const std::string& name : filesInDir(repo.dir + "tokens/build/similar/"))
        bitcodeLeft = bitcodeLeft || name.ends_with(".bc");
    CHECK(!bitcodeLeft);
    removeAll(repo.dir);
}

// A unit built for link-time optimisation is read like any other: -flto picks another pipeline in
// the real build, and the optimiser runs here take no flag of the unit. (A whole compile of such a
// unit wrote no IR, so a database with -flto could not be scanned at all.) The flag is still part
// of the key, so the units compile again.
void aUnitBuiltForLtoIsScanned()
{
    SimilarRepo repo = makeSimilarRepo();
    withCurrentDirectory(repo.dir, [&] {
        writeSimilarDatabase(repo, {});
        Result plain = runForge({ "similar", "--all" });
        writeSimilarDatabase(repo, {}, "-flto");
        Result lto = runForge({ "similar", "--all" });
        CHECK(plain.code == 0 && lto.code == 0);
        CHECK(!plain.out.empty() && lto.out == plain.out);
        CHECK(lto.err.find(": 0 of ") != std::string::npos);
        bool bitcodeLeft = false;
        for (const std::string& name : filesInDir(repo.dir + "build/similar/"))
            bitcodeLeft = bitcodeLeft || name.ends_with(".bc");
        CHECK(!bitcodeLeft);
    });
    removeAll(repo.dir);
}

// --no-tests drops the groups that lie entirely in test code, and only those. The fixtures gain a
// routine that two test files alone have (two, so that --cross-file keeps its groups) and two test
// copies of a control, named to sort before it, so that a group of the three starts with two places
// in test code. The test tells test code by these four names, not by `isTestPath`.
void noTestsDropsOnlyTheGroupsEntirelyInTestCode()
{
    SimilarRepo repo = makeSimilarRepo();
    const std::string onlyInTests = "#include <cstdint>\n#include <span>\n\n"
                                    "std::uint64_t mixWords(std::span<const std::uint64_t> words)\n{\n"
                                    "    std::uint64_t state = 0x9E3779B97F4A7C15ull;\n"
                                    "    for (std::uint64_t word : words) {\n"
                                    "        state = (state ^ word) * 0xBF58476D1CE4E5B9ull;\n"
                                    "        state ^= state >> 31;\n"
                                    "    }\n"
                                    "    return state;\n}\n";
    auto control = readFile(repo.dir + "controlRunText.cpp");
    CHECK(control.has_value());
    makeDirectory(repo.dir + "tests");
    writeFixture(repo.dir + "tests/mixWords.cpp", onlyInTests);
    writeFixture(repo.dir + "test_mixWords.cpp", onlyInTests);
    writeFixture(repo.dir + "aRunText_test.cpp", control.value_or(""));
    writeFixture(repo.dir + "bRunText.test.cpp", control.value_or(""));
    writeSimilarDatabase(repo, { "tests/mixWords.cpp" });
    const std::vector<std::string> testFiles = { "tests/mixWords.cpp", "test_mixWords.cpp", "aRunText_test.cpp", "bRunText.test.cpp" };
    auto inTests = [&](std::string_view file) { return std::find(testFiles.begin(), testFiles.end(), file) != testFiles.end(); };
    Region copy = regionOf(repo.dir, "aRunText_test.cpp", "runText(");

    withCurrentDirectory(repo.dir, [&] {
        Result all = runForge({ "similar", "--all" });
        CHECK(all.code == 0);
        JsonValue document = parseOutput(all);
        const JsonValue* groups = document.get("groups");
        CHECK(groups != nullptr && groups->isArray());
        if (groups == nullptr || !groups->isArray())
            return;
        auto written = [](const JsonValue& group) {
            std::string row = std::to_string(group.get("bits")->numVal) + " " + std::to_string(group.get("tokens")->intOr());
            for (const FoundOccurrence& occurrence : occurrencesOf(group))
                row += " " + occurrence.file + ":" + std::to_string(occurrence.first) + "-" + std::to_string(occurrence.last);
            return row;
        };
        std::vector<std::string> kept;
        std::size_t onlyTestsInTwoFiles = 0, keptInTwoFiles = 0, keptStartingWithTwoTests = 0;
        for (const JsonValue& group : groups->arrVal) {
            auto occurrences = occurrencesOf(group);
            bool twoFiles = std::any_of(occurrences.begin(), occurrences.end(), [&](const FoundOccurrence& occurrence) {
                return occurrence.file != occurrences.front().file;
            });
            if (std::all_of(occurrences.begin(), occurrences.end(), [&](const FoundOccurrence& occurrence) { return inTests(occurrence.file); })) {
                onlyTestsInTwoFiles += twoFiles;
                continue;
            }
            kept.push_back(written(group));
            keptInTwoFiles += twoFiles;
            keptStartingWithTwoTests += occurrences.size() > 2 && inTests(occurrences[0].file) && inTests(occurrences[1].file);
        }
        // The fixtures have what the option must tell apart.
        CHECK(onlyTestsInTwoFiles > 0 && keptStartingWithTwoTests > 0 && kept.size() > keptStartingWithTwoTests);

        Result filtered = runForge({ "similar", "--all", "--no-tests" });
        CHECK(filtered.code == 0);
        JsonValue remaining = parseOutput(filtered);
        CHECK(remaining.get("total") && remaining.get("total")->intOr() == static_cast<std::int64_t>(kept.size()));
        std::vector<std::string> got;
        if (const JsonValue* list = remaining.get("groups"); list != nullptr && list->isArray())
            for (const JsonValue& group : list->arrVal)
                got.push_back(written(group));
        CHECK(got == kept);

        Result both = runForge({ "similar", "--all", "--no-tests", "--cross-file", "--top", "0" });
        JsonValue counted = parseOutput(both);
        CHECK(both.code == 0 && counted.get("total") && counted.get("total")->intOr() == static_cast<std::int64_t>(keptInTwoFiles));

        // A --text row shows two of a group's places. With --no-tests one of them is outside test
        // code, also for a group whose first two places are in it, and for a range in a test file.
        // Gives the rows of a --text output and how many of them show a place outside test code.
        auto rowsAndOutside = [&](std::string_view output) {
            std::pair<std::size_t, std::size_t> counts{};
            auto fileOf = [](std::string_view place) { return place.substr(0, place.rfind(':')); };
            for (std::size_t start = 0; start < output.size();) {
                std::size_t end = std::min(output.find('\n', start), output.size());
                std::string_view row = output.substr(start, end - start);
                start = end + 1;
                std::size_t left = row.find(" tokens: "), middle = row.find(" <> "), close = row.rfind(" (");
                if (left == std::string_view::npos || middle == std::string_view::npos || close == std::string_view::npos)
                    continue;
                left += std::string_view(" tokens: ").size();
                ++counts.first;
                counts.second += !inTests(fileOf(row.substr(left, middle - left))) || !inTests(fileOf(row.substr(middle + 4, close - middle - 4)));
            }
            return counts;
        };
        Result rows = runForge({ "similar", "--all", "--no-tests", "--text" });
        CHECK(rows.code == 0 && rowsAndOutside(rows.out) == std::pair(kept.size(), kept.size()));
        Result ranged = runForge({ "similar", copy.file + ":" + std::to_string(copy.first) + "-" + std::to_string(copy.last), "--no-tests", "--text" });
        auto [rangeRows, rangeOutside] = rowsAndOutside(ranged.out);
        CHECK(ranged.code == 0 && rangeRows > 0 && rangeOutside == rangeRows);
    });
    removeAll(repo.dir);
}

// The groups do not depend on how many threads score the repeats. The corpus is pseudo-random over
// twelve token texts, so each pair of them occurs often enough for IR-BPE to merge (about 80 times
// against its minimum of 8), four-token runs repeat by chance with two to a few occurrences, and a
// fifth of the tokens carry no line; every part of the scoring is exercised. One worker, two and
// seven must give the same groups in the same order, bits compared exactly.
void theGroupsDoNotDependOnTheWorkerCount()
{
    std::uint64_t state = 0x9E3779B97F4A7C15ull;
    auto next = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    auto corpus = [&] {
        std::vector<SimilarUnit> units;
        for (int u = 0; u < 6; ++u) {
            std::vector<IrFunction> functions;
            for (int f = 0; f < 40; ++f) {
                IrFunction function{ "f" + std::to_string(f), {} };
                const int length = 20 + static_cast<int>(next() % 60);
                for (int t = 0; t < length; ++t) {
                    std::string text = "t" + std::to_string(next() % 12);
                    function.tokens.push_back(IrToken{ std::move(text), next() % 5 == 0 ? 0 : f * 100 + t / 3 + 1 });
                }
                functions.push_back(std::move(function));
            }
            units.push_back(makeUnit("u" + std::to_string(u) + ".cpp", std::move(functions)));
        }
        return units;
    };
    const std::vector<SimilarUnit> inlined = corpus();
    const std::vector<SimilarUnit> separate = corpus();
    auto same = [](const std::vector<SimilarGroup>& a, const std::vector<SimilarGroup>& b) {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const SimilarGroup& x, const SimilarGroup& y) {
            return x.bits == y.bits && x.tokens == y.tokens &&
                   std::equal(x.occurrences.begin(), x.occurrences.end(), y.occurrences.begin(), y.occurrences.end(),
                              [](const SimilarOccurrence& p, const SimilarOccurrence& q) {
                                  return std::tie(p.file, p.first, p.last, p.lines) == std::tie(q.file, q.first, q.last, q.lines);
                              });
        });
    };
    const std::vector<SimilarGroup> one = findSimilarGroups(inlined, separate, 1);
    CHECK(one.size() > 100);
    CHECK(same(one, findSimilarGroups(inlined, separate, 2)));
    CHECK(same(one, findSimilarGroups(inlined, separate, 7)));
    CHECK(same(one, findSimilarGroups(inlined, separate)));
}

void dominantLineClusterPreventsGiantInlinedBoundingBoxes()
{
    // Simulate a repeat with 5 tokens at lines 10-14 and 1 stray caller line at 700 (gap > 50).
    std::vector<SimilarUnit> units = {
        makeUnit("a.cpp", { makeFunction("p q r s t u", { 10, 11, 12, 13, 14, 700 }) }),
        makeUnit("b.cpp", { makeFunction("p q r s t u", { 20, 21, 22, 23, 24, 900 }) }),
    };
    auto groups = findSimilarGroups(units, units);
    CHECK(groups.size() == 1);
    if (groups.size() == 1 && groups[0].occurrences.size() == 2) {
        CHECK(groups[0].occurrences[0].first == 10 && groups[0].occurrences[0].last == 14);
        CHECK(groups[0].occurrences[1].first == 20 && groups[0].occurrences[1].last == 24);
    }
}

void dropNestedGroupsCollapsesOffByOneJitterOverlaps()
{
    auto span = [](std::string file, int first, int last) {
        std::vector<int> lines;
        for (int line = first; line <= last; ++line)
            lines.push_back(line);
        return occurrenceAt(std::move(file), std::move(lines));
    };
    std::vector<SimilarGroup> groups = {
        SimilarGroup{ 300.0, 40, { span("a.cpp", 10, 20), span("b.cpp", 100, 110) } },
        SimilarGroup{ 280.0, 38, { span("a.cpp", 10, 21), span("b.cpp", 100, 111) } }, // off-by-1 jitter
        SimilarGroup{ 200.0, 30, { span("a.cpp", 40, 50), span("b.cpp", 200, 210) } }, // disjoint
    };
    auto kept = dropNestedGroups(groups);
    CHECK(kept.size() == 2);
    if (kept.size() == 2) {
        CHECK(kept[0].bits == 300.0);
        CHECK(kept[1].bits == 200.0);
    }
}

void relativeIncludeDirectoryAndBinaryTokenCacheWork()
{
    std::string dir = makeTempDir();
    std::string sub = dir + "sub/";
    std::filesystem::create_directories(pathFromUtf8(sub + "inc"));
    writeFixture(sub + "inc/cfg.h", "#define SCALE 7\n");
    writeFixture(sub + "u.cpp", R"(#include "cfg.h"
int compute(int x) { return x * SCALE + 3; }
)");
#ifdef _WIN32
    Strings flags = { "clang-cl.exe", "/nologo", "/clang:-std=c++23", "/Iinc", "/c", "u.cpp" };
#else
    Strings flags = { "clang++", "-std=c++23", "-Iinc", "-c", "u.cpp" };
#endif
    CompileCommand command{ sub, "u.cpp", flags };
    auto clang = findPinnedClang(command);
    CHECK(clang.has_value());
    if (!clang) {
        removeAll(dir);
        return;
    }
    // Run from a different working directory than command.directory: relative -Iinc must still
    // resolve.
    auto first = compileUnitTokens(*clang, command, true, dir, sub + "u.cpp");
    CHECK(first.has_value() && !first->fromCache && !first->functions.empty());
    // Binary .tok cache must exist and the huge intermediate .ll must be removed.
    bool sawTok = false;
    bool sawLl = false;
    for (const std::string& name : filesInDir(dir + "build/similar/")) {
        if (name.ends_with(".tok"))
            sawTok = true;
        if (name.ends_with(".ll"))
            sawLl = true;
    }
    CHECK(sawTok && !sawLl);

    auto second = compileUnitTokens(*clang, command, true, dir, sub + "u.cpp");
    CHECK(second.has_value() && second->fromCache);
    if (first && second && !first->functions.empty() && !second->functions.empty())
        CHECK(tokenTexts(first->functions[0]) == tokenTexts(second->functions[0]));

    // Updating the relatively-included header invalidates the .tok cache.
    writeFixture(sub + "inc/cfg.h", "#define SCALE 9\n");
    auto third = compileUnitTokens(*clang, command, true, dir, sub + "u.cpp");
    CHECK(third.has_value() && !third->fromCache);
    removeAll(dir);
}

// The compile flags of a unit for forge similar's end-to-end tests, without the source.
Strings similarFlags()
{
#ifdef _WIN32
    return { "clang-cl.exe", "/nologo", "/clang:-std=c++23", "/c" };
#else
    return { "clang++", "-std=c++23", "-c" };
#endif
}

// Two database entries of one source have a cache slot each. Keyed by the source alone, two entries
// compiled at once wrote the same files ("clang wrote no IR", 2026-12-08), and compiling one entry
// evicted the other.
void entriesOfOneSourceHaveACacheSlotEach()
{
    std::string dir = makeTempDir();
    writeFixture(dir + "u.cpp", "int compute(int x) { return x * 7 + 3; }\n");
    CompileCommand first{ dir, "u.cpp", similarFlags() };
    first.arguments.push_back("u.cpp");
    CompileCommand second = first;
    second.arguments.insert(second.arguments.begin() + 1, "-DSECOND");
    auto clang = findPinnedClang(first);
    CHECK(clang.has_value());
    if (clang) {
        CHECK(compileUnitTokens(*clang, first, true, dir, dir + "u.cpp").has_value());
        CHECK(compileUnitTokens(*clang, second, true, dir, dir + "u.cpp").has_value());
        auto again = compileUnitTokens(*clang, first, true, dir, dir + "u.cpp");
        CHECK(again.has_value() && again->fromCache);
    }
    removeAll(dir);
}

// Every entry of a source the database lists twice is analyzed: code only the second entry's -D
// compiles finds its clone, and code both entries compile is one occurrence, not one per entry.
void everyEntryOfASourceListedTwiceIsAnalyzed()
{
    std::string dir = makeTempDir();
    const std::string loopA = "{ int s = 0; for (int i = 0; i < n; ++i) s += (v[i] * 3) ^ (s >> 2); return s; }\n";
    const std::string loopB = "{ long t = 1; for (int j = n - 1; j >= 0; --j) t = t * 31 + v[j] / 7; return static_cast<int>(t); }\n";
    writeFixture(dir + "twice.cpp", "#ifdef SECOND\nint scaledSum(const int* v, int n) " + loopA + "#endif\nint mixedSum(const int* v, int n) " + loopB);
    writeFixture(dir + "other.cpp", "int weightedTotal(const int* v, int n) " + loopA + "int blendedTotal(const int* v, int n) " + loopB);
    makeRepository(dir, { "twice.cpp", "other.cpp" }, "twice", __LINE__);
    std::string root(trim(runGit(dir, { "rev-parse", "--show-toplevel" }, __LINE__)));
    JsonWriter db;
    db.beginArray();
    for (auto [file, define] : { std::pair{ "twice.cpp", "-DFIRST" }, std::pair{ "twice.cpp", "-DSECOND" }, std::pair{ "other.cpp", "-DFIRST" } }) {
        db.beginObject().key("directory").string(root).key("file").string(file).key("arguments").beginArray();
        for (const std::string& flag : similarFlags())
            db.string(flag);
        db.string(define).string(file).endArray().endObject();
    }
    db.endArray();
    writeFixture(dir + "compile_commands.json", db.text());
    withCurrentDirectory(dir, [&] {
        Result all = runForge({ "similar", "--all" });
        CHECK(all.code == 0 && all.err.find("forge similar: 3 units, 6 IR compiles") != std::string::npos);
        JsonValue document = parseOutput(all);
        const JsonValue* groups = document.get("groups");
        CHECK(groups != nullptr && groups->isArray());
        if (groups == nullptr || !groups->isArray())
            return;
        bool secondOnly = false;
        bool bothOnce = false;
        for (const JsonValue& group : groups->arrVal) {
            std::set<std::tuple<std::string, std::int64_t, std::int64_t>> places;
            std::size_t twiceAtLine4 = 0;
            for (const JsonValue& occurrence : group.get("occurrences")->arrVal) {
                const std::string& file = occurrence.get("file")->strVal;
                const std::int64_t first = occurrence.get("first")->intOr(0);
                places.emplace(file, first, occurrence.get("last")->intOr(0));
                secondOnly = secondOnly || (file == "twice.cpp" && first == 2);
                twiceAtLine4 += file == "twice.cpp" && first == 4 ? 1 : 0;
            }
            CHECK(places.size() == group.get("occurrences")->arrVal.size());
            bothOnce = bothOnce || twiceAtLine4 == 1;
        }
        CHECK(secondOnly);
        CHECK(bothOnce);
    });
    removeAll(dir);
}

void proactiveIntentSearchExtractsPolyglotFunctionsAndRanksByBm25()
{
    std::string cppHeader = R"(// Escapes Windows command line arguments per MSVC argv rules.
inline std::wstring quoteWinCommandArg(std::wstring_view arg)
{
    return escapeBackslashes(arg);
}
)";
    std::string jsFile = R"(// Formats elapsed milliseconds as human readable duration.
export function formatDurationMs(ms) {
    return renderFixed(ms / 1000.0);
}
)";
    std::string pyFile = R"(def parse_unsigned_int(text):
    """Parse a base-10 unsigned integer from ASCII digits."""
    return int(strip_digits(text))
)";
    auto cppFns = extractFileFunctions("include/win.hpp", cppHeader);
    auto jsFns = extractFileFunctions("ui/time.ts", jsFile);
    auto pyFns = extractFileFunctions("scripts/num.py", pyFile);
    CHECK(cppFns.size() == 1 && cppFns[0].name == "quoteWinCommandArg" && cppFns[0].lang == "cpp");
    CHECK(!cppFns.empty() && cppFns[0].comment.find("MSVC argv") != std::string::npos);
    CHECK(!cppFns.empty() && !cppFns[0].calls.empty() && cppFns[0].calls[0] == "escapeBackslashes");
    CHECK(jsFns.size() == 1 && jsFns[0].name == "formatDurationMs" && jsFns[0].lang == "js");
    CHECK(pyFns.size() == 1 && pyFns[0].name == "parse_unsigned_int" && pyFns[0].lang == "py");
    CHECK(!pyFns.empty() && pyFns[0].comment.find("base-10 unsigned integer") != std::string::npos);

    std::vector<IndexedFunction> all;
    all.insert(all.end(), cppFns.begin(), cppFns.end());
    all.insert(all.end(), jsFns.begin(), jsFns.end());
    all.insert(all.end(), pyFns.begin(), pyFns.end());

    auto hitWin = searchFunctionsByIntent(all, "escape windows command line argv", 5);
    CHECK(!hitWin.empty() && hitWin[0].fn.name == "quoteWinCommandArg");
    auto hitPy = searchFunctionsByIntent(all, "parse unsigned integer ascii", 5);
    CHECK(!hitPy.empty() && hitPy[0].fn.name == "parse_unsigned_int");

    // End-to-end CLI `--find` without compile_commands.json
    std::string dir = makeTempDir();
    std::filesystem::create_directories(pathFromUtf8(dir + "include"));
    writeFixture(dir + "include/win.hpp", cppHeader);
    writeFixture(dir + "num.py", pyFile);
    withCurrentDirectory(dir, [&] {
        Result found = runForge({ "similar", "--find", "escape windows argv", "--top", "3" });
        CHECK(found.code == 0);
        JsonValue doc = parseOutput(found);
        const JsonValue* results = doc.get("results");
        CHECK(results != nullptr && results->isArray() && !results->arrVal.empty());
        if (results && !results->arrVal.empty())
            CHECK(results->arrVal[0].get("name")->strVal == "quoteWinCommandArg");

        // The JSON says which filler words were dropped and which synonyms were searched, and marks
        // each result in test code.
        Result request = runForge({ "similar", "--find", "I need to escape windows argv" });
        JsonValue requestDoc = parseOutput(request);
        const JsonValue* dropped = requestDoc.get("dropped");
        CHECK(request.code == 0 && dropped && dropped->isArray() && dropped->arrVal.size() == 2 &&
              dropped->arrVal[0].strOr() == "need" && dropped->arrVal[1].strOr() == "to");
        const JsonValue* expanded = requestDoc.get("expanded");
        const JsonValue* argv = expanded ? expanded->get("argv") : nullptr;
        CHECK(argv && argv->isArray() && argv->arrVal.size() == 2 && argv->arrVal[0].strOr() == "arg" &&
              argv->arrVal[1].strOr() == "arguments");
        const JsonValue* requestHits = requestDoc.get("results");
        const JsonValue* test = requestHits && !requestHits->arrVal.empty() ? requestHits->arrVal[0].get("test") : nullptr;
        CHECK(test && test->isBool() && !test->boolVal);

        Result pyOnly = runForge({ "similar", "--find", "unsigned integer", "--lang", "py" });
        CHECK(pyOnly.code == 0);
        JsonValue pyDoc = parseOutput(pyOnly);
        const JsonValue* pyRes = pyDoc.get("results");
        CHECK(pyRes != nullptr && pyRes->isArray() && pyRes->arrVal.size() == 1);
        if (pyRes && !pyRes->arrVal.empty())
            CHECK(pyRes->arrVal[0].get("lang")->strVal == "py");

        Result badLang = runForge({ "similar", "--find", "x", "--lang", "rust" });
        CHECK(badLang.code == 2);

        std::filesystem::create_directories(pathFromUtf8("nested/vendor"));
        writeFixture("nested/vendor/dep.hpp", cppHeader);
        writeFixture("include/generated.hpp", cppHeader);
        Result unfiltered = runForge({ "similar", "--find", "escape windows argv" });
        JsonValue unfilteredDoc = parseOutput(unfiltered);
        const auto* indexedAll = unfilteredDoc.get("indexedFiles");
        CHECK(unfiltered.code == 0 && indexedAll && indexedAll->intOr() == 4);

        Result excluded = runForge({ "similar", "--exclude", "vendor/", "--find", "escape windows argv",
                                     "--exclude=include/gen*.hpp", "--lang", "cpp" });
        CHECK(excluded.code == 0);
        JsonValue filtered = parseOutput(excluded);
        const auto* indexed = filtered.get("indexedFiles");
        CHECK(indexed && indexed->intOr() == 1);
        const auto* remaining = filtered.get("results");
        CHECK(remaining && remaining->isArray() && remaining->arrVal.size() == 1);
        if (remaining && remaining->arrVal.size() == 1) {
            const auto* file = remaining->arrVal[0].get("file");
            CHECK(file && file->strOr() == "include/win.hpp");
        }

        CHECK(runForge({ "similar", "--find", "x", "--exclude", "--lang", "cpp" }).code == 2);
        CHECK(runForge({ "similar", "--all", "--exclude", "vendor/" }).code == 2);
    });
    // Outside a repository there is no cache directory to keep an index in.
    CHECK(!std::filesystem::exists(pathFromUtf8(dir + "build")));
    removeAll(dir);
}

// `--find` ranks a function whose name the query (whitespace removed) matches, case-insensitively,
// before every function matched only by BM25: exact, then prefix, then substring, then in-order
// subsequence, each by fewest gaps, earliest start, shortest name, then a misspelling within the
// edit bound, by fewest edits; a query under three characters matches no subsequence. A query that
// names nothing ranks by BM25 alone, with each word in no function replaced by the nearest that is.
void findRanksNameMatchesBeforeBm25()
{
    std::vector<IndexedFunction> functions;
    for (auto [file, first, name, comment] : std::initializer_list<std::tuple<const char*, int, const char*, const char*>>{
             { "c.cpp", 1, "readAll", "scan scan scan the whole input" },
             { "b.cpp", 10, "searchCachedNames", "" },
             { "b.cpp", 1, "rescan", "" },
             { "a.cpp", 10, "scanLines", "" },
             { "d.cpp", 1, "scoreAnything", "" },
             { "a.cpp", 1, "scan", "" },
             { "f.cpp", 1, "scam", "" },
             { "d.cpp", 10, "quiz", "" },
             { "e.cpp", 1, "parseUnsignedInt64", "Parses a decimal unsigned count." } }) {
        IndexedFunction fn;
        fn.file = file;
        fn.first = first;
        fn.last = first + 3;
        fn.lang = "cpp";
        fn.name = name;
        fn.signature = std::string(name) + "(const char* text)";
        fn.comment = comment;
        functions.push_back(std::move(fn));
    }
    FindNotes notes;
    const auto& corrected = notes.corrected;
    auto ranked = [&](std::string_view query) {
        std::vector<std::pair<std::string, int>> order; // name, tier (5 for BM25 alone)
        for (const SimilarFindHit& hit : searchFunctionsByIntent(functions, query, 10, &notes))
            order.emplace_back(hit.fn.name, hit.nameMatch ? static_cast<int>(hit.nameMatch->tier) : 5);
        return order;
    };
    using Order = std::vector<std::pair<std::string, int>>;
    // scoreAnything skips 3 letters between s and n, searchCachedNames 9; scam is one edit away.
    Order scan = { { "scan", 0 }, { "scanLines", 1 }, { "rescan", 2 }, { "scoreAnything", 3 }, { "searchCachedNames", 3 }, { "scam", 4 }, { "readAll", 5 } };
    CHECK(ranked("scan") == scan);
    CHECK(ranked("SCAN") == scan);
    // Several words are a description, not an abbreviation: joined, they still name a function they
    // spell out, but their letters scattered through a longer name are not a match.
    // BM25 has no term "sc" or "an", so `readAll` goes too.
    const Order spelled = { { "scan", 0 }, { "scanLines", 1 }, { "rescan", 2 }, { "scam", 4 } };
    CHECK(ranked("sc an") == spelled);
    auto first = [&](std::string_view query) {
        Order order = ranked(query);
        return order.empty() ? std::pair<std::string, int>() : order.front();
    };
    const Order abbreviated = { { "parseUnsignedInt64", 3 } };
    CHECK(ranked("prsUInt64") == abbreviated);
    CHECK(ranked("qz").empty());
    const Order quiz = { { "quiz", 3 } };
    CHECK(ranked("qiz") == quiz);
    CHECK(first("re") == std::make_pair(std::string("rescan"), 1));
    // Transposed letters are one edit (a dropped letter is a subsequence); four letters allow one,
    // so qxyz is not quiz.
    CHECK(first("scma") == std::make_pair(std::string("scam"), 4));
    CHECK(ranked("qxyz").empty() && corrected.empty());
    // Names nothing: BM25 alone, best first.
    const Order whole = { { "readAll", 5 } };
    CHECK(ranked("whole input") == whole);
    // A word in no function is scored as the nearest word that is; a word that is stays itself.
    const Order unsigned64 = { { "parseUnsignedInt64", 5 } };
    CHECK(ranked("unsinged integer") == unsigned64);
    const std::map<std::string, std::vector<std::string>> unsinged = { { "unsinged", { "unsigned" } } };
    CHECK(corrected == unsinged);
    CHECK(first("parses decimal") == std::make_pair(std::string("parseUnsignedInt64"), 5) && corrected.empty());
    // `forge nudge` asks with a new function's name and comment: longer than any name, it names
    // nothing and ranks by BM25. Without a comment the query is the name itself, which matches.
    auto nudged = searchFunctionsByIntent(functions, "parseCount Parses a count.", 10);
    CHECK(!nudged.empty() && nudged.front().fn.name == "parseUnsignedInt64");
    CHECK(std::none_of(nudged.begin(), nudged.end(), [](const SimilarFindHit& hit) { return hit.nameMatch.has_value(); }));
    for (std::size_t i = 1; i < nudged.size(); ++i)
        CHECK(nudged[i - 1].score >= nudged[i].score);
    CHECK(first("scanLines ") == std::make_pair(std::string("scanLines"), 0));

    // Signatures are searched: types alone find a function whose name and comment share no word
    // with them.
    functions.clear();
    for (auto [name, signature, comment] : std::initializer_list<std::tuple<const char*, const char*, const char*>>{
             { "joinWords", "std::string joinWords(std::span<const std::string> words)", "Joins words." },
             { "readCount", "std::optional<std::uint64_t> readCount(std::string_view text)", "Reads the count." },
             { "writeIndent", "void writeIndent(int depth)", "Writes indentation." } }) {
        IndexedFunction fn;
        fn.file = "g.cpp";
        fn.name = name;
        fn.signature = signature;
        fn.comment = comment;
        functions.push_back(std::move(fn));
    }
    CHECK(first("std::optional<std::uint64_t> std::string_view") == std::make_pair(std::string("readCount"), 5));
    CHECK(corrected.empty());
}

// Functions named name in file, with comment, no signature and no calls, for `--find` fixtures.
std::vector<IndexedFunction> findFixture(std::initializer_list<std::tuple<const char*, const char*, const char*>> rows)
{
    std::vector<IndexedFunction> functions;
    for (auto [file, name, comment] : rows) {
        IndexedFunction fn;
        fn.file = file;
        fn.first = 1;
        fn.last = 4;
        fn.lang = "cpp";
        fn.name = name;
        fn.comment = comment;
        functions.push_back(std::move(fn));
    }
    return functions;
}

// `--find` scores a query word and its synonyms in toolkit/synonyms.txt (read load fetch slurp,
// write save store emit) as one concept, by the best member a function has: a function holding two
// members scores as one holding one, and listing a synonym in the query adds nothing. The concept's
// document frequency counts the functions having any member, so a rare member (read, in one
// function) weighs as much as a common one (fetch, in two). Every word of a group finds the others,
// but a function matching a query word ranks before one matching only its synonyms. A thesaurus
// word is never corrected to a near spelling, and `expanded` lists only the synonyms some function
// has.
void findScoresAQueryWordAndItsSynonymsAsOneConcept()
{
    const auto functions = findFixture({ { "src/a.cpp", "loadFetch", "" },
                                         { "src/b.cpp", "loadThing", "" },
                                         { "src/c.cpp", "fetchOther", "" },
                                         { "src/d.cpp", "readBytes", "" },
                                         { "src/e.cpp", "saveState", "" },
                                         { "src/f.cpp", "probeSlurmJob", "" } });
    FindNotes notes;
    auto scores = [&](std::string_view query) {
        std::map<std::string, double> byName;
        for (const SimilarFindHit& hit : searchFunctionsByIntent(functions, query, 10, &notes))
            byName[hit.fn.name] = hit.score;
        return byName;
    };
    auto load = scores("load");
    CHECK(load.contains("loadFetch") && load.contains("fetchOther") &&
          std::fabs(load["loadFetch"] - load["fetchOther"]) < 1e-9);
    CHECK(load.contains("readBytes") && load.contains("loadThing") && !load.contains("saveState"));
    CHECK(std::fabs(load["readBytes"] - load["fetchOther"]) < 1e-9);
    auto loadFetch = scores("load fetch");
    CHECK(loadFetch.contains("loadFetch") && std::fabs(loadFetch["loadFetch"] - load["loadFetch"]) < 1e-9);

    // The first word of a group finds the last, and the last the first.
    CHECK(scores("read").contains("fetchOther"));
    // fetchAll scores higher (fetch in its name, a shorter function), but only takeAll has read.
    const auto literalFirst = findFixture({ { "src/a.cpp", "fetchAll", "" }, { "src/b.cpp", "takeAll", "Read all." } });
    auto read = searchFunctionsByIntent(literalFirst, "read", 10);
    CHECK(read.size() == 2 && read[0].fn.name == "takeAll" && read[0].score < read[1].score);
    auto slurp = scores("slurp");
    CHECK(slurp.contains("readBytes") && !slurp.contains("probeSlurmJob"));
    CHECK(notes.corrected.empty());
    const std::map<std::string, std::vector<std::string>> slurpExpanded = { { "slurp", { "fetch", "load", "read" } } };
    CHECK(notes.expanded == slurpExpanded);
    CHECK(scores("write").contains("saveState"));
    const std::map<std::string, std::vector<std::string>> writeExpanded = { { "write", { "save" } } };
    CHECK(notes.expanded == writeExpanded);
}

// `--find` says of each result which of the query's concepts it matches and which it does not, by
// the scorer's own test: a member in any field, the declaration's comment included, or a literal
// word's prefix. Filler words are not concepts. `coverage` is the matched concepts' share of the
// query's inverse document frequencies, so missing a rare word costs more than missing a common
// one. The concepts no function matches are listed once, whatever the limit.
void findReportsTheConceptsEachResultMatchesAndMisses()
{
    auto functions = findFixture({ { "src/mail.cpp", "scanAddresses", "" },
                                   { "src/net.cpp", "sendPacket", "" },
                                   { "src/net.cpp", "sendReply", "" },
                                   { "src/net.cpp", "sendFrame", "" },
                                   { "src/io.cpp", "readBytes", "" },
                                   { "src/io.cpp", "escapeJson", "" } });
    // email is only in the declaration's comment.
    functions[0].declared = FunctionDeclaration{ "src/mail.h", 3, "Finds email addresses." };
    FindNotes notes;
    using Facts = std::pair<std::vector<std::string>, std::vector<std::string>>; // matched, missing
    auto facts = [&](std::string_view query, std::size_t limit = 10) {
        std::map<std::string, Facts> byName;
        for (const SimilarFindHit& hit : searchFunctionsByIntent(functions, query, limit, &notes))
            byName[hit.fn.name] = { hit.matched, hit.missing };
        return byName;
    };
    auto coverage = [&](std::string_view query, std::string_view name) {
        for (const SimilarFindHit& hit : searchFunctionsByIntent(functions, query, 10, &notes))
            if (hit.fn.name == name)
                return hit.coverage;
        return -1.0;
    };
    const std::string request = "I need a routine to send an email";
    auto email = facts(request);
    CHECK(email["scanAddresses"] == Facts({ "email" }, { "send" }));
    CHECK(email["sendPacket"] == Facts({ "send" }, { "email" }));
    CHECK(notes.unmatched.empty());
    // BM25's inverse document frequency of a concept n of the 6 functions have.
    auto idf = [](double n) { return std::log((6.0 - n + 0.5) / (n + 0.5) + 1.0); };
    CHECK(std::fabs(coverage(request, "scanAddresses") - idf(1) / (idf(1) + idf(3))) < 1e-9);
    CHECK(std::fabs(coverage(request, "sendPacket") - idf(3) / (idf(1) + idf(3))) < 1e-9);
    // Matched through a synonym (read for load); image is in no function.
    CHECK(facts("load an image")["readBytes"] == Facts({ "load" }, { "image" }));
    CHECK(notes.unmatched == std::vector<std::string>{ "image" });
    CHECK(coverage("load an image", "readBytes") > 0.0 && coverage("load an image", "readBytes") < 0.5);
    // One result shown, but each concept is in some function.
    CHECK(facts("send an email", 1).size() == 1 && notes.unmatched.empty());
    // A prefix, a corrected word (by the word scored), and one concept named twice.
    CHECK(facts("escap")["escapeJson"] == Facts({ "escap" }, {}) && coverage("escap", "escapeJson") == 1.0);
    CHECK(facts("sned")["sendFrame"] == Facts({ "send" }, {}));
    CHECK(facts("read load")["readBytes"] == Facts({ "load/read" }, {}));
}

// `--find` leaves a request's filler words (toolkit/synonyms.txt's filler: line) out of BM25 while
// another word remains, never from the name tiers, and ranks BM25 hits in test code (`isTestPath`)
// after the others; a name match keeps its place even in test code.
void findDropsFillerWordsAndRanksTestCodeAfterHelpers()
{
    const auto functions = findFixture({ { "src/a.cpp", "loadThing", "" },
                                         { "src/b.cpp", "scheduleJobs", "Runs the nightly routine." },
                                         { "src/c.cpp", "formatInto", "" },
                                         { "tests/io_test.cpp", "loadEveryLoad", "Load, load and load again." },
                                         { "tests/io_test.cpp", "load", "" } });
    FindNotes notes;
    auto names = [&](std::string_view query) {
        std::vector<std::pair<std::string, bool>> order; // name, in test code
        for (const SimilarFindHit& hit : searchFunctionsByIntent(functions, query, 10, &notes))
            order.emplace_back(hit.fn.name, hit.test);
        return order;
    };
    using Order = std::vector<std::pair<std::string, bool>>;
    // By BM25 alone the two test functions score higher: `load` is shorter, `loadEveryLoad` says
    // load more often.
    Order request = names("I need a routine to load");
    CHECK(request.size() == 3 && request[0] == std::make_pair(std::string("loadThing"), false) && request[1].second &&
          request[2].second);
    const std::vector<std::string> dropped = { "need", "routine", "to" };
    CHECK(notes.dropped == dropped);
    const Order load = { { "load", true }, { "loadThing", false }, { "loadEveryLoad", true } };
    CHECK(names("load") == load);
    const Order routine = { { "scheduleJobs", false } };
    CHECK(names("routine") == routine && notes.dropped.empty());
    auto formatInto = searchFunctionsByIntent(functions, "format into", 10, &notes);
    CHECK(!formatInto.empty() && formatInto[0].fn.name == "formatInto" && formatInto[0].nameMatch &&
          formatInto[0].nameMatch->tier == 0);
}

// synonyms.txt parses (every word a term `--find` can match), and a malformed thesaurus is a named
// error giving the line.
void thesaurusParsesAndRejectsMalformedGroups()
{
    auto compiled = parseThesaurus(std::string_view(synonymWordsText, synonymWordsSize));
    CHECK(compiled.has_value());
    if (compiled) {
        CHECK(compiled->synonyms.at("make") ==
              (std::vector<std::string>{ "build", "cmake", "compile", "create", "link", "ninja" }));
        CHECK(compiled->filler.contains("routine") && !compiled->filler.contains("is"));
    }
    auto parsed = parseThesaurus("# comment\nread load  # trailing\n\nfiller: the to\n");
    CHECK(parsed && parsed->synonyms.size() == 2 && parsed->filler.size() == 2);
    for (std::string_view bad : { "utf-8 utf8\n", "read Load\n", "x read\n", "read\n", "read load\nfiller: read\n" }) {
        auto rejected = parseThesaurus(bad);
        CHECK(!rejected && rejected.error().starts_with("line "));
    }
}

// For C and C++ `extractFileFunctions` also returns each function declaration, a prototype ending
// in ';', that stands at file scope or in a namespace, `extern "C"` block or class body, with the
// comment above it and in `memberOf` the class whose body holds it (none for a friend); a
// definition's `memberOf` is the class it is written against (`X::name`). A statement in a function
// body, an object initialised with literals or by a call, a call with no return type before it, and
// a type alias are not declarations; nor is anything in JS/TS.
void findExtractsDeclarationsOutsideFunctionBodies()
{
    const std::string header = R"(#pragma once
#include <string>

namespace lib {

// Escapes text for a JSON document.
std::string escapeText(std::string_view text,
                       bool ascii = false);

/* Reads the whole file. */
std::string slurp(const char* path);

int undocumented(int value);

const std::string banner("hello");
int counted = countThings(value);
static const Widget fallback(1, 2);
using Callback = std::function<void(int)>;
std::filesystem::remove(path);
extern "C" __declspec(allocate(".CRT$XLF")) const Callback entry = onLoad;

struct Widget : Base {
public:
    // Draws the widget.
    void draw(int scale) const;
    friend Widget makeWidget(int size);
};

} // namespace lib

extern "C" {
// Opens a handle.
int openHandle(const char* name);
}

inline int twice(int x)
{
    std::string local(name);
    int y(x);
    return helper(x);
}
)";
    using Row = std::tuple<std::string, bool, std::string, int, int, std::string>; // name, declaration, memberOf, first, last, comment
    std::vector<Row> got;
    auto functions = extractFileFunctions("include/lib.h", header);
    for (const IndexedFunction& fn : functions)
        got.emplace_back(fn.name, fn.declaration, fn.memberOf, fn.first, fn.last, fn.comment);
    const std::vector<Row> expected = { { "escapeText", true, "", 7, 8, "Escapes text for a JSON document." },
                                        { "slurp", true, "", 11, 11, "Reads the whole file." },
                                        { "undocumented", true, "", 13, 13, "" },
                                        { "draw", true, "Widget", 25, 25, "Draws the widget." },
                                        { "makeWidget", true, "", 26, 26, "" },
                                        { "openHandle", true, "", 33, 33, "Opens a handle." },
                                        { "twice", false, "", 36, 41, "" } };
    CHECK(got == expected);
    CHECK(!functions.empty() && functions[0].signature == "std::string escapeText(std::string_view text, bool ascii = false)" &&
          functions[0].calls.empty());
    auto source = extractFileFunctions("src/widget.cpp", "#include \"lib.h\"\n\nvoid lib::Widget::draw(int scale) const\n{\n    paint(scale);\n}\n");
    CHECK(source.size() == 1 && source[0].name == "draw" && !source[0].declaration && source[0].memberOf == "Widget");
    CHECK(extractFileFunctions("ui/greet.ts", "export declare function greet(name: string): void;\n").empty());
}

// A definition is read wherever a declaration could stand: in a namespace inside a namespace and in
// a class body inside both, with `memberOf` the class. What a function body holds two braces down
// is not: a local class's method, a loop. A function one brace down in a JS function still is. A
// constructor is named by its own line, not by the member initializer list on the next. Measured on
// a library written as `namespace A { namespace B {`, 881 C/C++ files, 2026-12-08: reading only the
// first brace level gave 622 functions and none of its 28 definitions of one method; of 3,514
// results for one query, 108 were constructors named after a base class or a member.
void findExtractsDefinitionsInNestedNamespacesAndClasses()
{
    const std::string source = R"(namespace outer
{
    namespace inner
    {
        // Sums the modes.
        int Shape::countModes(int order)
        {
            if (order > 0) {
                return tally(order);
            }
            return 0;
        }

        class Box
        {
        public:
            int width() const { return w; }
            // Scales the box.
            void scale(int factor)
            {
                w *= factor;
            }

        private:
            int w = 0;
        };

        void outside()
        {
            struct Local {
                int inside() { return 1; }
            };
            for (int i = 0; i < 3; ++i) {
                run(i);
            }
        }

        Box::Box(int width)
            : w(width)
        {
        }
    }
}
)";
    using Row = std::tuple<std::string, bool, std::string, int, int, std::string>; // name, declaration, memberOf, first, last, comment
    std::vector<Row> got;
    for (const IndexedFunction& fn : extractFileFunctions("src/shape.cpp", source))
        got.emplace_back(fn.name, fn.declaration, fn.memberOf, fn.first, fn.last, fn.comment);
    const std::vector<Row> expected = { { "countModes", false, "Shape", 6, 12, "Sums the modes." },
                                        { "width", false, "Box", 17, 17, "" },
                                        { "scale", false, "Box", 19, 22, "Scales the box." },
                                        { "outside", false, "", 28, 36, "" },
                                        { "Box", false, "Box", 38, 41, "" } };
    CHECK(got == expected);
    auto nested = extractFileFunctions("ui/app.js", "function outer() {\n  function inner(a) {\n    return a;\n  }\n}\n");
    CHECK(nested.size() == 2 && nested[0].name == "outer" && nested[1].name == "inner");
}

// A C/C++ header is read from its statement, the text since the last ';', '{' or '}', however many
// lines that is: a parameter list of five lines; a constructor with five lines of member
// initializers (a qualified base, a space before a '(', a cast to a const type), named by its own
// name and without the list in its signature (the `::` of a trailing return type starts no list);
// one whose list follows a comment line, and one whose list a preprocessor line splits after a
// ','; a constructor in its class body with nothing before
// its name, defined and declared, like a destructor, also in a specialisation (`class Stack<Item, Fixed>` is Stack)
// and in a class a macro declares, where only the initializer list tells it from a macro. A brace
// inside parentheses ends no statement: a `= {}` default argument, a lambda with a body, a braced
// temporary in a member initializer with a member call after it.
// What is not the header is left out: the continuation lines of a `#define` (which define no
// function either), a function-like macro on the line above, what stands before a blank line, and
// a requires-clause, whose template line stays the function's first. A `for (...) call(x);` where
// the scan believes declarations stand declares nothing. Parentheses that do not balance (one
// opened in each branch of an `#if`) cost that function and not the next. What a brace opens is
// read the same way: a macro call two lines above `namespace outer {` does not make it a body.
// In a declaration, the '=' of a template parameter's default and the brace of a `= {}` default
// argument are not an object's initializer; a braced temporary is (`Widget spare(Options{})`), and
// a typedef of a function type declares no function.
// Measured on the library
// of the test above, 2026-12-09, against 4,233 out-of-class definitions found by a separate
// script: four lines before the body gave 3,241 of them, 170 under the name of a base class or a
// member, and missed 822; the statement gives all 4,233.
void findReadsACppHeaderFromItsWholeStatement()
{
    const std::string source = R"(#define DEFINE_GETTER(type, name) \
    type get##name() const \
    { \
        return m_##name; \
    }
#define AS_INDEX(value) \
    static_cast<int>(value) + offset(value)
int clampIndex(int value)
{
    return AS_INDEX(value);
}

LIBRARY_BEGIN

// Solves the system.
template <typename Scalar>
void Solver::solve(
    const Matrix<Scalar>& matrix,
    const Vector<Scalar>& rhs,
    Vector<Scalar>& solution,
    int maxIterations,
    double tolerance = defaultTolerance())
{
    iterate(matrix, rhs);
}

Widget::Widget(int width, std::function<void(int)> notify)
    : Base(width),
      geometry::Shape(width, width),
      m_notify(std::move(notify)),
      m_width (width),
      m_cache(static_cast<const Cache&>(sharedCache()))
{
    reset();
}

Probe::Probe(int id)
    // The caller has checked the id.
    : m_id(id)
{
}

Sensor::Sensor(int port) :
    m_port(port),
#ifdef WITH_LOG
    m_log(nullptr),
#endif
    m_ready(false)
{
}

auto Solver::residual(int row) const -> std::vector<double>
{
    return {};
}

Lens::Lens(int focal)
    : m_options(Options{}.withFocal(focal)), m_focal(focal)
{
}

class Gauge
{
    int m_limit = 0;
    Gauge(int limit) : m_limit(limit) {}
    Gauge(const Gauge& other) = delete;
    template <typename Scale,
              typename = std::enable_if_t<std::is_arithmetic_v<Scale>>>
    Scale scaled(Scale factor) const;
    typedef void Visit(const Gauge& gauge);
    void reset(Options options = {});
    ~Gauge() { release(); }
};
Widget spare(Options{});

template <typename Item>
class Stack<Item, Fixed>
{
    Stack() { reset(); }
};

REGISTERED_CLASS(Meter)
{
    Meter(int unit) : m_unit(unit) {}
};

DEPRECATED("use Gauge")
std::vector<int>
legacyLimits(int count)
{
    return {};
}

// Halves a value.
template <std::integral T>
    requires(!std::same_as<T, bool>)
T half(T value)
{
    return value / 2;
}

Report makeReport(std::string_view name, Options options = {})
{
    return {};
}

void forEachRow(const Table& table, const Visit& visit = [](const Row& row) { touch(row); })
{
    visit(table.front());
}

for (int row : rows)
    total.add(weigh(row));

#ifdef WIDE_API
int openChannel(int port,
#else
int openChannel(
#endif
    int flags)
{
    return flags;
}

int closeChannel(int port)
{
    return port;
}

#if defined(_MSC_VER)
DISABLE_WARNINGS_PUSH(4800)
#endif

namespace outer {
namespace inner {

int deepHelper(int value)
{
    return value;
}

} // namespace inner
} // namespace outer
)";
    // The 1-based line that starts with marker.
    auto lineOf = [&](std::string_view marker) {
        std::size_t at = source.find("\n" + std::string(marker));
        CHECK(at != std::string::npos);
        return static_cast<int>(std::count(source.begin(), source.begin() + static_cast<std::ptrdiff_t>(std::min(at, source.size())), '\n')) + 2;
    };
    using Row = std::tuple<std::string, bool, std::string, int, int, std::string>; // name, declaration, memberOf, first, last, comment
    std::vector<Row> got;
    std::map<std::string, std::string> signatures;
    for (const IndexedFunction& fn : extractFileFunctions("src/solver.cpp", source)) {
        got.emplace_back(fn.name, fn.declaration, fn.memberOf, fn.first, fn.last, fn.comment);
        signatures[fn.name + (fn.declaration ? " declared" : "")] = fn.signature;
    }
    const std::vector<Row> expected = {
        { "clampIndex", false, "", lineOf("int clampIndex"), lineOf("int clampIndex") + 3, "" },
        { "solve", false, "Solver", lineOf("template <typename Scalar>"), lineOf("template <typename Scalar>") + 9, "Solves the system." },
        { "Widget", false, "Widget", lineOf("Widget::Widget"), lineOf("Widget::Widget") + 8, "" },
        { "Probe", false, "Probe", lineOf("Probe::Probe"), lineOf("Probe::Probe") + 4, "" },
        { "Sensor", false, "Sensor", lineOf("Sensor::Sensor"), lineOf("Sensor::Sensor") + 7, "" },
        { "residual", false, "Solver", lineOf("auto Solver::residual"), lineOf("auto Solver::residual") + 3, "" },
        { "Lens", false, "Lens", lineOf("Lens::Lens"), lineOf("Lens::Lens") + 3, "" },
        { "Gauge", false, "Gauge", lineOf("    Gauge(int limit)"), lineOf("    Gauge(int limit)"), "" },
        { "Gauge", true, "Gauge", lineOf("    Gauge(const Gauge& other)"), lineOf("    Gauge(const Gauge& other)"), "" },
        { "scaled", true, "Gauge", lineOf("    template <typename Scale,"), lineOf("    template <typename Scale,") + 2, "" },
        { "reset", true, "Gauge", lineOf("    void reset(Options"), lineOf("    void reset(Options"), "" },
        { "~Gauge", false, "Gauge", lineOf("    ~Gauge()"), lineOf("    ~Gauge()"), "" },
        { "Stack", false, "Stack", lineOf("    Stack()"), lineOf("    Stack()"), "" },
        { "Meter", false, "", lineOf("    Meter(int unit)"), lineOf("    Meter(int unit)"), "" },
        { "legacyLimits", false, "", lineOf("std::vector<int>"), lineOf("std::vector<int>") + 4, "" },
        { "half", false, "", lineOf("template <std::integral T>"), lineOf("template <std::integral T>") + 5, "Halves a value." },
        { "makeReport", false, "", lineOf("Report makeReport"), lineOf("Report makeReport") + 3, "" },
        { "forEachRow", false, "", lineOf("void forEachRow"), lineOf("void forEachRow") + 3, "" },
        { "closeChannel", false, "", lineOf("int closeChannel"), lineOf("int closeChannel") + 3, "" },
        { "deepHelper", false, "", lineOf("int deepHelper"), lineOf("int deepHelper") + 3, "" },
    };
    CHECK(got == expected);
    CHECK(signatures["solve"] == "template <typename Scalar> void Solver::solve( const Matrix<Scalar>& matrix, const Vector<Scalar>& rhs, "
                                 "Vector<Scalar>& solution, int maxIterations, double tolerance = defaultTolerance())");
    CHECK(signatures["Widget"] == "Widget::Widget(int width, std::function<void(int)> notify)");
    CHECK(signatures["Probe"] == "Probe::Probe(int id)");
    CHECK(signatures["Sensor"] == "Sensor::Sensor(int port)");
    CHECK(signatures["residual"] == "auto Solver::residual(int row) const -> std::vector<double>");
    CHECK(signatures["Gauge"] == "Gauge(int limit)");
    CHECK(signatures["Gauge declared"] == "Gauge(const Gauge& other) = delete");
    CHECK(signatures["legacyLimits"] == "std::vector<int> legacyLimits(int count)");
    CHECK(signatures["half"] == "T half(T value)");
    CHECK(signatures["makeReport"] == "Report makeReport(std::string_view name, Options options = {})");
    CHECK(signatures["forEachRow"] == "void forEachRow(const Table& table, const Visit& visit = [](const Row& row) { touch(row); })");
}

// `attachDeclarations` gives a C/C++ definition the declaration with its name, class and parameter
// types (names and default arguments left out) when it is the only definition with them and that
// declaration the only commented one, or the only one; the definition keeps its own comment, and
// the declaration's is searched too. Two definitions with one identity, two commented declarations,
// a same-named function in another class or with other types: nothing attached. Declarations are
// not returned, and one with no definition is counted.
void findAttachesADeclarationToTheOneDefinitionItDeclares()
{
    std::vector<IndexedFunction> all;
    for (auto [file, text] : std::initializer_list<std::pair<const char*, const char*>>{
             { "lib/text.h", "#pragma once\n\n"
                             "// Escapes text for a JSON document.\n"
                             "std::string escapeText(std::string_view text, bool ascii = false);\n\n"
                             "// Formats a count of items.\n"
                             "std::string format(int count);\n"
                             "// Formats a ratio as a percentage.\n"
                             "std::string format(double ratio);\n\n"
                             "// Hashes bytes with FNV-1a.\n"
                             "std::uint64_t hashBytes(std::string_view bytes);\n\n"
                             "// Opens the device.\n"
                             "int openDevice(const char* name);\n\n"
                             "int plainHelper(int value);\n\n"
                             "// Parses a version string.\n"
                             "int parseVersion(std::string_view text);\n\n"
                             "struct Writer {\n"
                             "    // Writes a number to the stream.\n"
                             "    void put(int value);\n"
                             "};\n"
                             "// Rounds a ratio.\n"
                             "int roundRatio(double ratio);\n" },
             { "lib/fwd.h", "std::uint64_t hashBytes(std::string_view);\n" },
             { "lib/clampA.h", "// Clamps a value to its range.\nint clampValue(int value);\n" },
             { "lib/clampB.h", "// Clamps a value to its range.\nint clampValue(int value);\n" },
             { "lib/text.cpp", "std::string escapeText(std::string_view input, bool ascii)\n{\n    return {};\n}\n\n"
                               "std::string format(int n)\n{\n    return {};\n}\n\n"
                               "std::string format(double r)\n{\n    return {};\n}\n\n"
                               "// Mixes each byte into the state.\n"
                               "std::uint64_t hashBytes(std::string_view data)\n{\n    return 0;\n}\n\n"
                               "int plainHelper(int v)\n{\n    return v;\n}\n\n"
                               "void Writer::put(int v)\n{\n}\n\n"
                               "void put(int value)\n{\n}\n\n"
                               "int clampValue(int value)\n{\n    return value;\n}\n\n"
                               "int roundRatio(float ratio)\n{\n    return 0;\n}\n" },
             { "a/version.cpp", "int parseVersion(std::string_view text)\n{\n    return 1;\n}\n" },
             { "b/version.cpp", "int parseVersion(std::string_view text)\n{\n    return 2;\n}\n" } }) {
        auto functions = extractFileFunctions(file, text);
        all.insert(all.end(), functions.begin(), functions.end());
    }
    DeclarationCounts counts;
    const auto definitions = attachDeclarations(all, &counts);
    // file:first of each definition, and file:line and comment of its declaration, "-" when none.
    std::map<std::string, std::string> declared;
    for (const IndexedFunction& fn : definitions)
        declared[fn.file + ":" + std::to_string(fn.first)] =
            fn.declared ? fn.declared->file + ":" + std::to_string(fn.declared->line) + " " + fn.declared->comment : "-";
    const std::map<std::string, std::string> expected = { { "lib/text.cpp:1", "lib/text.h:4 Escapes text for a JSON document." },
                                                          { "lib/text.cpp:6", "lib/text.h:7 Formats a count of items." },
                                                          { "lib/text.cpp:11", "lib/text.h:9 Formats a ratio as a percentage." },
                                                          { "lib/text.cpp:17", "lib/text.h:12 Hashes bytes with FNV-1a." },
                                                          { "lib/text.cpp:22", "lib/text.h:17 " },
                                                          { "lib/text.cpp:27", "lib/text.h:24 Writes a number to the stream." },
                                                          { "lib/text.cpp:31", "-" },
                                                          { "lib/text.cpp:35", "-" },
                                                          { "lib/text.cpp:40", "-" },
                                                          { "a/version.cpp:1", "-" },
                                                          { "b/version.cpp:1", "-" } };
    CHECK(declared == expected);
    CHECK(definitions.size() == expected.size() &&
          std::none_of(definitions.begin(), definitions.end(), [](const IndexedFunction& fn) { return fn.declaration; }));
    auto hashBytes = std::find_if(definitions.begin(), definitions.end(), [](const IndexedFunction& fn) { return fn.name == "hashBytes"; });
    CHECK(hashBytes != definitions.end() && hashBytes->comment == "Mixes each byte into the state.");
    // escapeText, format twice, hashBytes twice, openDevice, plainHelper, parseVersion, put,
    // clampValue twice, roundRatio; parseVersion, clampValue twice, lib/fwd.h's hashBytes and
    // roundRatio (defined for float, declared for double) are refused.
    CHECK(counts.declarations == 12 && counts.attached == 6 && counts.refused == 5 && counts.undefined == 1);
    // An attached declaration's comment is searched: no definition has "stream" but in `declared`.
    // A refused one (clampValue's "range") and one without a definition ("device") are not.
    auto stream = searchFunctionsByIntent(definitions, "stream", 10);
    CHECK(stream.size() == 1 && stream[0].fn.file == "lib/text.cpp" && stream[0].fn.first == 27);
    CHECK(searchFunctionsByIntent(definitions, "range", 10).empty() && searchFunctionsByIntent(definitions, "device", 10).empty());

    // The declaration's comment does not count in the function's length: for a word both functions
    // have, the one with a declaration scores as the one without, and the file order (a.cpp first)
    // decides. Counted, it would rank below (README: `lowered`, 1 to 9).
    auto twins = findFixture({ { "b.cpp", "foldInputText", "" }, { "a.cpp", "foldInputText", "" } });
    for (IndexedFunction& fn : twins)
        fn.signature = "std::string foldInputText(std::string_view source)";
    twins[1].declared = FunctionDeclaration{ "fold.h", 3, "Returns text with its ASCII capitals in lower case." };
    auto source = searchFunctionsByIntent(twins, "source", 10);
    CHECK(source.size() == 2 && source[0].fn.file == "a.cpp" && std::fabs(source[0].score - source[1].score) < 1e-9);
    auto capitals = searchFunctionsByIntent(twins, "capitals", 10);
    CHECK(capitals.size() == 1 && capitals[0].fn.file == "a.cpp");
}

// `forge similar --find` searches a definition by its declaration's comment and gives the
// declaration's file, line and comment in "declared", its own comment unchanged, and counts
// declarations on stderr; a changed header alone is read again and its new comment replaces the
// old.
void findSearchesTheDeclarationsCommentAndRereadsAChangedHeader()
{
    std::string dir = makeTempDir();
    auto age = [&](const std::string& name) { // an hour before any index write
        std::filesystem::last_write_time(pathFromUtf8(dir + name), std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    };
    writeFixture(dir + "lib.h", "#pragma once\n\n// Escapes text for a JSON document.\nstd::string escapeText(std::string_view text);\n");
    writeFixture(dir + "lib.cpp", "// Writes each byte, escaped.\nstd::string escapeText(std::string_view input)\n{\n    return {};\n}\n");
    makeRepository(dir, { "-A" }, "fixtures", __LINE__);
    age("lib.h");
    age("lib.cpp");
    // The first result's name and its declared file, line and comment.
    auto first = [](const Result& found) {
        JsonValue doc = parseOutput(found);
        const JsonValue* results = doc.get("results");
        if (found.code != 0 || !results || !results->isArray() || results->arrVal.empty())
            return std::string("none");
        const JsonValue& hit = results->arrVal[0];
        const JsonValue* declared = hit.get("declared");
        const std::string name(hit.get("name")->strOr());
        if (!declared)
            return name + " undeclared";
        return name + " " + std::string(declared->get("file")->strOr()) + ":" + std::to_string(declared->get("line")->intOr()) + " " +
               std::string(declared->get("comment")->strOr()) + " own:" + std::string(hit.get("comment")->strOr());
    };
    withCurrentDirectory(dir, [&] {
        Result cold = runForge({ "similar", "--find", "json document" });
        CHECK(first(cold) == "escapeText lib.h:4 Escapes text for a JSON document. own:Writes each byte, escaped.");
        CHECK(cold.err.find("1 functions, 1 declarations (1 attached, 0 refused, 0 without a definition)") != std::string::npos);
        writeFixture(dir + "lib.h", "#pragma once\n\n// Quotes a cell of a CSV table.\nstd::string escapeText(std::string_view text);\n");
        age("lib.h");
        Result changed = runForge({ "similar", "--find", "csv cell" });
        CHECK(changed.err.find("(1 re-read, 1 from the index)") != std::string::npos);
        CHECK(first(changed) == "escapeText lib.h:4 Quotes a cell of a CSV table. own:Writes each byte, escaped.");
        CHECK(first(runForge({ "similar", "--find", "json document" })) == "none");
    });
    removeAll(dir);
}

// `forge similar --find` keeps each file's functions in build/similar/functions.index and re-reads
// only files new or changed in size or modification time, or modified too close to the index's
// write for the time to tell (git's racily clean case) until a later run sees them older; it drops
// files that are gone, ignores an index it cannot trust, and leaves `git status` clean.
void findIndexReusesUnchangedFilesAndRereadsTheRest()
{
    std::string dir = makeTempDir();
    auto age = [&](const std::string& name) { // an hour before any index write
        std::filesystem::last_write_time(pathFromUtf8(dir + name), std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    };
    writeFixture(dir + "alpha.cpp", "// Quotes a shell word.\nint alphaQuote(int x)\n{\n    return x;\n}\n");
    writeFixture(dir + "beta.py", "def beta_count(text):\n    \"\"\"Counts words.\"\"\"\n    return 0\n");
    writeFixture(dir + "gamma.cpp", "int gammaSum(int a, int b)\n{\n    return a + b;\n}\n");
    makeRepository(dir, { "-A" }, "fixtures", __LINE__);
    for (const char* name : { "alpha.cpp", "beta.py", "gamma.cpp" })
        age(name);
    const std::string index = dir + "build/similar/functions.index";
    auto find = [](std::vector<std::string_view> extra = {}) {
        std::vector<std::string_view> args = { "similar", "--find", "alpha quote beta count gamma sum delta" };
        args.insert(args.end(), extra.begin(), extra.end());
        Result result = runForge(args);
        CHECK(result.code == 0);
        return result;
    };
    auto counted = [](const Result& result, std::string_view counts) { return result.err.find(counts) != std::string::npos; };

    withCurrentDirectory(dir, [&] {
        Result cold = find();
        CHECK(counted(cold, "indexed 3 files (3 re-read, 0 from the index)"));
        CHECK(std::filesystem::exists(pathFromUtf8(index)));
        CHECK(runGit(dir, { "status", "--porcelain", "--untracked-files=all" }, __LINE__).empty());
        Result warm = find();
        CHECK(counted(warm, "(0 re-read, 3 from the index)") && warm.out == cold.out);
        // A filtered run lists fewer files but drops none of the others from the index.
        CHECK(counted(find({ "--lang", "py" }), "indexed 1 files (0 re-read, 1 from the index)"));
        CHECK(counted(find(), "(0 re-read, 3 from the index)"));

        writeFixture(dir + "alpha.cpp", "// Quotes a shell word.\nint alphaQuoted(int x)\n{\n    return x;\n}\n");
        age("alpha.cpp");
        Result changed = find();
        CHECK(counted(changed, "(1 re-read, 2 from the index)"));
        CHECK(changed.out.find("\"alphaQuoted\"") != std::string::npos && changed.out.find("\"alphaQuote\"") == std::string::npos);

        std::filesystem::remove(pathFromUtf8(dir + "gamma.cpp"));
        CHECK(counted(find(), "indexed 2 files (0 re-read, 2 from the index)"));
        CHECK(readFile(index).value_or("gammaSum").find("gammaSum") == std::string::npos);

        // Same size, same modification time, new content: trusted only when the time is older than
        // the index's write by more than the timestamp can blur.
        writeFixture(dir + "delta.cpp", "int deltaOne(int x)\n{\n    return x;\n}\n");
        CHECK(counted(find(), "(1 re-read, 2 from the index)"));
        auto written = std::filesystem::last_write_time(pathFromUtf8(dir + "delta.cpp"));
        writeFixture(dir + "delta.cpp", "int deltaTwo(int x)\n{\n    return x;\n}\n");
        std::filesystem::last_write_time(pathFromUtf8(dir + "delta.cpp"), written);
        Result racy = find();
        CHECK(counted(racy, "(1 re-read, 2 from the index)") && racy.out.find("\"deltaTwo\"") != std::string::npos);
        CHECK(counted(find(), "(1 re-read, 2 from the index)"));
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        CHECK(counted(find(), "(1 re-read, 2 from the index)"));
        Result settled = find();
        CHECK(counted(settled, "(0 re-read, 3 from the index)") && settled.out == racy.out);

        // A truncated, altered or other-version index is rebuilt, never trusted: a later tag, and
        // FSF1, written before declarations were indexed.
        std::string good = readFile(index).value_or("");
        CHECK(good.size() > 32 && good.starts_with("FSF"));
        std::string altered = good;
        if (std::size_t at = altered.find("beta_count"); at != std::string::npos)
            altered[at + 9] = 'u';
        auto retagged = [&](char version) {
            std::string body = good.substr(0, good.size() - 16);
            body[3] = version;
            Hasher hash;
            hash.add(body);
            return body + hash.hex();
        };
        for (const std::string& bad : { good.substr(0, good.size() / 2), altered, retagged(static_cast<char>(good[3] + 1)), retagged('1') }) {
            writeFixture(index, bad);
            Result rebuilt = find();
            CHECK(counted(rebuilt, "(3 re-read, 0 from the index)") && rebuilt.out == settled.out);
            CHECK(counted(find(), "(0 re-read, 3 from the index)"));
        }
        Result exact = runForge({ "similar", "--find", "AlphaQuoted" });
        JsonValue doc = parseOutput(exact);
        const JsonValue* results = doc.get("results");
        CHECK(results && results->isArray() && !results->arrVal.empty());
        if (results && !results->arrVal.empty()) {
            const JsonValue* match = results->arrVal[0].get("match");
            CHECK(match && match->strOr() == "exact" && results->arrVal[0].get("name")->strOr() == "alphaQuoted");
        }
        // A misspelling: a typo match with its distance, and every word it rewrote, in JSON and on
        // stderr; --text gives one line per hit.
        Result typo = runForge({ "similar", "--find", "alphaQuotde" });
        JsonValue typoDoc = parseOutput(typo);
        const JsonValue* typoResults = typoDoc.get("results");
        CHECK(typoResults && typoResults->isArray() && !typoResults->arrVal.empty());
        if (typoResults && !typoResults->arrVal.empty()) {
            const JsonValue& top = typoResults->arrVal[0];
            CHECK(top.get("match") && top.get("match")->strOr() == "typo" && top.get("distance") &&
                  top.get("distance")->intOr() == 1 && top.get("name")->strOr() == "alphaQuoted");
        }
        const JsonValue* rewritten = typoDoc.get("corrected");
        CHECK(rewritten && rewritten->get("quotde") && rewritten->get("quotde")->isArray() &&
              rewritten->get("quotde")->arrVal.size() == 1 && rewritten->get("quotde")->arrVal[0].strOr() == "quoted");
        CHECK(typo.err.find("quotde -> quoted") != std::string::npos);
        Result text = runForge({ "similar", "--find", "alphaQuotde", "--text" });
        CHECK(text.code == 0 && text.out.starts_with("alpha.cpp:2: int alphaQuoted(int x)  [typo 1 1.00]\n"));
        CHECK(text.err.find("quotde -> quoted") != std::string::npos);
        // A word no function has: missing from each result, unmatched for the query, on stderr too.
        Result zebra = runForge({ "similar", "--find", "alpha zebra" });
        JsonValue zebraDoc = parseOutput(zebra);
        const JsonValue* unmatched = zebraDoc.get("unmatched");
        CHECK(unmatched && unmatched->isArray() && unmatched->arrVal.size() == 1 && unmatched->arrVal[0].strOr() == "zebra");
        const JsonValue* zebraResults = zebraDoc.get("results");
        CHECK(zebraResults && zebraResults->isArray() && !zebraResults->arrVal.empty());
        if (zebraResults && !zebraResults->arrVal.empty()) {
            const JsonValue& top = zebraResults->arrVal[0];
            const JsonValue* matched = top.get("matched");
            const JsonValue* missing = top.get("missing");
            CHECK(matched && matched->isArray() && matched->arrVal.size() == 1 && matched->arrVal[0].strOr() == "alpha");
            CHECK(missing && missing->isArray() && missing->arrVal.size() == 1 && missing->arrVal[0].strOr() == "zebra");
            CHECK(top.get("coverage") && top.get("coverage")->doubleOr() > 0.0 && top.get("coverage")->doubleOr() < 0.5);
        }
        CHECK(zebra.err.find("unmatched zebra (no function has them)") != std::string::npos);
        Result zebraText = runForge({ "similar", "--find", "alpha zebra", "--text" });
        CHECK(zebraText.out.starts_with("alpha.cpp:2: int alphaQuoted(int x)  [bm25 0.") &&
              zebraText.out.find(" missing zebra]\n") != std::string::npos);
        // --top caps --find's results (1..10000); clone-triage filters stay refused with --find.
        Result one = runForge({ "similar", "--find", "alpha", "--top", "1" });
        JsonValue oneDoc = parseOutput(one);
        const JsonValue* oneResults = one.code == 0 ? oneDoc.get("results") : nullptr;
        CHECK(oneResults && oneResults->isArray() && oneResults->arrVal.size() == 1);
        CHECK(runForge({ "similar", "--find", "alpha", "--top", "0" }).code == 2);
        CHECK(runForge({ "similar", "--find", "alpha", "--min-bits", "3" }).code == 2);
        JsonValue bm25 = parseOutput(settled);
        const JsonValue* plain = bm25.get("results");
        CHECK(plain && plain->isArray() && !plain->arrVal.empty());
        if (plain)
            for (const JsonValue& hit : plain->arrVal)
                CHECK(hit.get("match") && hit.get("match")->strOr() == "bm25");
    });
    removeAll(dir);
}

void likeModeRanksEditedAndReorderedFunctionsByIrShingles()
{
    // Two functions sharing most IR 4-shingles (with an inserted block in the middle) vs an
    // unrelated control function.
    std::vector<SimilarUnit> units = {
        makeUnit("a.cpp", { IrFunction{ "orig", { { "t1", 10 }, { "t2", 11 }, { "t3", 12 }, { "t4", 13 }, { "t5", 14 }, { "t6", 15 }, { "t7", 16 }, { "t8", 17 } } } }),
        makeUnit("b.cpp", { IrFunction{ "edited", { { "t1", 30 }, { "t2", 31 }, { "t3", 32 }, { "t4", 33 }, { "extra", 34 }, { "t5", 35 }, { "t6", 36 }, { "t7", 37 }, { "t8", 38 } } },
                            IrFunction{ "other", { { "z1", 50 }, { "z2", 51 }, { "z3", 52 }, { "z4", 53 }, { "z5", 54 }, { "z6", 55 }, { "z7", 56 }, { "z8", 57 } } } }),
    };
    auto hits = findLikeFunctions(units, "a.cpp", 10, 17, 5);
    CHECK(hits.size() == 1);
    if (!hits.empty()) {
        CHECK(hits[0].file == "b.cpp" && hits[0].function == "edited");
        CHECK(hits[0].similarity > 0.15 && hits[0].sharedShingles == 2);
    }

    // End-to-end `--like` on the real scoreText / scoreRenamed / scoreEdited fixtures
    SimilarRepo repo = makeSimilarRepo();
    writeSimilarDatabase(repo, {});
    Region scoreReg = regionOf(repo.dir, "scoreText.cpp", "scoreText(");
    withCurrentDirectory(repo.dir, [&] {
        std::string arg = scoreReg.file + ":" + std::to_string(scoreReg.first) + "-" + std::to_string(scoreReg.last);
        Result likeRun = runForge({ "similar", "--like", arg, "--top", "5" });
        CHECK(likeRun.code == 0);
        JsonValue doc = parseOutput(likeRun);
        const JsonValue* ranges = doc.get("ranges");
        CHECK(ranges && ranges->isArray() && ranges->arrVal.size() == 1);
        if (ranges && ranges->arrVal.size() == 1) {
            const JsonValue* sim = ranges->arrVal[0].get("similar");
            CHECK(sim && sim->isArray() && !sim->arrVal.empty());
            if (sim && !sim->arrVal.empty()) {
                std::string topFile = sim->arrVal[0].get("match")->get("file")->strVal;
                CHECK(topFile == "scoreRenamed.cpp" || topFile == "scoreEdited.cpp");
            }
        }
    });
    removeAll(repo.dir);
}

void dropNestedGroupsMidpointBucketMatchesNaiveOracle()
{
    auto naiveDrop = [](std::vector<SimilarGroup> groups) {
        std::sort(groups.begin(), groups.end(), [](const SimilarGroup& a, const SimilarGroup& b) {
            if (a.bits != b.bits)
                return a.bits > b.bits;
            if (a.tokens != b.tokens)
                return a.tokens > b.tokens;
            const auto& ao = a.occurrences.front();
            const auto& bo = b.occurrences.front();
            return std::tie(ao.file, ao.first, ao.last) < std::tie(bo.file, bo.first, bo.last);
        });
        auto holds = [](const SimilarOccurrence& big, const SimilarOccurrence& small) {
            if (big.file != small.file)
                return false;
            if (big.first <= small.first && small.last <= big.last)
                return true;
            int overlapStart = std::max(big.first, small.first);
            int overlapEnd = std::min(big.last, small.last);
            if (overlapEnd < overlapStart)
                return false;
            return (overlapEnd - overlapStart + 1) * 2 >= (small.last - small.first + 1);
        };
        std::vector<SimilarGroup> kept;
        for (SimilarGroup& g : groups) {
            bool nested = false;
            for (const SimilarGroup& k : kept) {
                if (k.bits <= g.bits)
                    continue;
                bool allHeld = std::all_of(g.occurrences.begin(), g.occurrences.end(), [&](const SimilarOccurrence& o) {
                    return std::any_of(k.occurrences.begin(), k.occurrences.end(),
                                       [&](const SimilarOccurrence& big) { return holds(big, o); });
                });
                if (allHeld) {
                    nested = true;
                    break;
                }
            }
            if (!nested)
                kept.push_back(std::move(g));
        }
        return kept;
    };

    std::mt19937 rng(424242);
    const std::vector<std::string> files = { "a.cpp", "b.cpp", "c.cpp" };
    std::vector<SimilarGroup> input;
    input.reserve(260);
    // Include boundary-crossing even/odd spans around bucket edges (63/64/65) and wide >1200-line
    // spans.
    input.push_back(SimilarGroup{ 500.0, 40, { { "a.cpp", 1, 1500, {} }, { "b.cpp", 10, 1400, {} } } });
    input.push_back(SimilarGroup{ 300.0, 20, { { "a.cpp", 60, 67, {} }, { "b.cpp", 120, 127, {} } } });
    input.push_back(SimilarGroup{ 250.0, 18, { { "a.cpp", 64, 67, {} }, { "b.cpp", 124, 127, {} } } });
    input.push_back(SimilarGroup{ 240.0, 18, { { "a.cpp", 62, 65, {} }, { "b.cpp", 122, 125, {} } } });
    for (int i = 0; i < 256; ++i) {
        double bits = 10.0 + static_cast<double>(rng() % 400);
        int tokens = 4 + static_cast<int>(rng() % 50);
        int occCount = 2 + static_cast<int>(rng() % 3);
        SimilarGroup g{ bits, tokens, {} };
        for (int o = 0; o < occCount; ++o) {
            const std::string& f = files[rng() % files.size()];
            int start = 1 + static_cast<int>(rng() % 220);
            int span = (i % 29 == 0) ? (1100 + static_cast<int>(rng() % 300)) : (static_cast<int>(rng() % 24));
            g.occurrences.push_back(SimilarOccurrence{ f, start, start + span, {} });
        }
        input.push_back(std::move(g));
    }

    auto expected = naiveDrop(input);
    auto actual = dropNestedGroups(input);
    CHECK(actual.size() == expected.size());
    std::size_t n = std::min(actual.size(), expected.size());
    for (std::size_t i = 0; i < n; ++i) {
        CHECK(actual[i].bits == expected[i].bits && actual[i].tokens == expected[i].tokens &&
              actual[i].occurrences.size() == expected[i].occurrences.size());
        for (std::size_t j = 0; j < std::min(actual[i].occurrences.size(), expected[i].occurrences.size()); ++j) {
            CHECK(actual[i].occurrences[j].file == expected[i].occurrences[j].file &&
                  actual[i].occurrences[j].first == expected[i].occurrences[j].first &&
                  actual[i].occurrences[j].last == expected[i].occurrences[j].last);
        }
    }
}

void persistentManifestAndShingleIndexHitRecoverAndInvalidate()
{
    SimilarRepo repo = makeSimilarRepo();
    std::filesystem::create_directories(repo.dir + "incFirst");
    std::filesystem::create_directories(repo.dir + "incSecond");
    writeFixture(repo.dir + "incSecond/tune.h", "#define TUNE_VAL 10\n");
    writeFixture(repo.dir + "incUse.cpp",
                 "#include <tune.h>\nint tunedA(int x) { int s = 0; for (int i = 0; i < x; ++i) s += (i * TUNE_VAL) ^ (s >> 1); return s; }\n"
                 "int tunedB(int y) { int t = 0; for (int j = 0; j < y; ++j) t += (j * TUNE_VAL) ^ (t >> 1); return t; }\n");
    std::vector<std::string> files;
    for (const std::string& name : filesInDir(repo.dir))
        if (name.ends_with(".cpp"))
            files.push_back(name);
    std::sort(files.begin(), files.end());
#ifdef _WIN32
    std::string flags = R"("clang-cl.exe", "/nologo", "/clang:-std=c++23", "/O2", "/MT", "/EHsc", "/Z7", "/IincFirst", "/IincSecond", "/c")";
#else
    std::string flags = R"("clang++", "-std=c++23", "-O2", "-IincFirst", "-IincSecond", "-c")";
#endif
    std::string db = "[";
    for (std::size_t i = 0; i < files.size(); ++i)
        db += std::string(i == 0 ? "" : ",") + "\n  {\"directory\": \"" + repo.root + "\", \"file\": \"" + files[i] +
              "\", \"arguments\": [" + flags + ", \"" + files[i] + "\"]}";
    db += "\n]\n";
    writeFixture(repo.root + "/compile_commands.json", db);

    Region scoreReg = regionOf(repo.dir, "scoreText.cpp", "scoreText(");
    std::string likeArg = scoreReg.file + ":" + std::to_string(scoreReg.first) + "-" + std::to_string(scoreReg.last);

    withCurrentDirectory(repo.dir, [&] {
        // 1. Cold --all populates manifest.bin and two-section groups.index; warm --all hits manifest + allSection.
        Result allCold = runForge({ "similar", "--all" });
        CHECK(allCold.code == 0);
        CHECK(std::filesystem::exists(repo.dir + "build/similar/manifest.bin"));
        Result allWarm = runForge({ "similar", "--all" });
        CHECK(allWarm.code == 0 && allWarm.out == allCold.out);
        CHECK(allWarm.err.find("clone index hit") != std::string::npos);

        // 2. Corrupted groups.index recovers cleanly even while manifest.bin is valid.
        writeFixture(repo.dir + "build/similar/groups.index", "truncated");
        Result allRecovered = runForge({ "similar", "--all" });
        CHECK(allRecovered.code == 0 && allRecovered.out == allCold.out);
        CHECK(allRecovered.err.find("clone index hit") == std::string::npos);

        // 3. Cold --like populates shingles.index; warm --like hits manifest + shingles.index with identical JSON.
        Result likeCold = runForge({ "similar", "--like", likeArg, "--top", "5" });
        CHECK(likeCold.code == 0);
        CHECK(std::filesystem::exists(repo.dir + "build/similar/shingles.index"));
        Result likeWarm = runForge({ "similar", "--like", likeArg, "--top", "5" });
        CHECK(likeWarm.code == 0 && likeWarm.out == likeCold.out);
        CHECK(likeWarm.err.find("shingle index hit") != std::string::npos);

        // 4. Corrupted shingles.index recovers cleanly with identical JSON.
        writeFixture(repo.dir + "build/similar/shingles.index", "corrupt shingles");
        Result likeRecovered = runForge({ "similar", "--like", likeArg, "--top", "5" });
        CHECK(likeRecovered.code == 0 && likeRecovered.out == likeCold.out);
        CHECK(likeRecovered.err.find("shingle index hit") == std::string::npos);

        // Steps 5 and 6 read the summary's cache count, not "clone index hit": the canonical tokens
        // leave out integer constants, so a TUNE_VAL edit recompiles to the same tokens and the
        // token-keyed group index rightly hits again. A stale manifest would answer N of N.
        const std::string jobs = std::to_string(files.size() * 2);
        const std::string allFromCache = ": " + jobs + " of " + jobs + " compiles came from the cache";

        // 5. Dropping a shadowing header in incFirst invalidates manifest.bin even without touching any .cpp.
        writeFixture(repo.dir + "incFirst/tune.h", "#define TUNE_VAL 99\n");
        Result afterShadow = runForge({ "similar", "--all" });
        CHECK(afterShadow.code == 0 && afterShadow.out == allCold.out);
        CHECK(afterShadow.err.find(allFromCache) == std::string::npos);

        // 6. A same-length overwrite of a header right after a run recompiles exactly the unit that
        // includes it (its two passes).
        Result warmBeforeEdit = runForge({ "similar", "--all" });
        CHECK(warmBeforeEdit.code == 0 && warmBeforeEdit.err.find(allFromCache) != std::string::npos);
        writeFixture(repo.dir + "incFirst/tune.h", "#define TUNE_VAL 77\n");
        Result afterRapidEdit = runForge({ "similar", "--all" });
        CHECK(afterRapidEdit.code == 0 && afterRapidEdit.out == allCold.out);
        CHECK(afterRapidEdit.err.find(": " + std::to_string(files.size() * 2 - 2) + " of " + jobs +
                                      " compiles came from the cache") != std::string::npos);
    });
    removeAll(repo.dir);
}

// --- Source trees, also for the parser, scanner and match tests. ---

void writeSourceFile(const std::string& dir, std::string_view name, std::string_view text)
{
    if (const std::size_t slash = name.rfind('/'); slash != std::string_view::npos)
        std::filesystem::create_directories(dir + std::string(name.substr(0, slash)));
    writeFixture(dir + std::string(name), text);
}

// A temp directory holding files (name, text), committed as a repository unless plain.
std::string makeSourceTree(std::initializer_list<std::pair<std::string_view, std::string_view>> files, bool plain)
{
    std::string dir = makeTempDir();
    for (const auto& [name, text] : files)
        writeSourceFile(dir, name, text);
    if (!plain)
        makeRepository(dir, { "-A" }, "sources", __LINE__);
    return dir;
}

// A run's stderr less its line that the files were listed by walking below the working directory
// (`SourceSession::walkNote`), for a test of something else in a tree that is not a repository;
// aRunOutsideGitSaysItWalkedTheTree checks that line.
std::string unwalked(std::string_view err)
{
    std::string kept;
    for (std::string_view line : splitLines(err))
        if (!line.starts_with("forge tokens: git did not list the files (") && !line.starts_with("forge similar: git did not list the files ("))
            kept.append(line).push_back('\n');
    return kept;
}

int runSimilarTests()
{
    int before = checks;
    int beforeFailed = failures;
    aGroupsBitsAreTheInformationOfItsTokens();
    aRareTokenOutweighsACommonOne();
    aOneLineLoweringDoesNotOutrankDistributedEvidence();
    aRepeatDoesNotCrossFromOneFunctionToTheNext();
    occurrencesSharingALineAreOnePlace();
    tokensWithoutALineAddNoBits();
    aGroupNeedsAtLeastFourTokensAndIsReportedOnce();
    occurrencesWithTheSameFileAndLinesAreOne();
    anOccurrenceIsTheNonZeroLinesOfItsTokens();
    aRegionFoundByBothPassesIsOneGroupWithTheHigherBits();
    coverageIsByTheLineSetNotTheSpan();
    aNestedGroupIsDroppedFromTheAudit();
    similarArgumentsAreCheckedAndNamed();
    anArgumentThatLoadsCodeFromInsideTheTopIsNotPassed();
    theCommandLineSplitsAreClangs();
    responseFilesAreExpandedAsClangExpandsThem();
    everyCompileRunsOnlyClangsOwnCompiler();
    aCompilesJobsAreListedOncePerKey();
    similarNeedsACompileDatabaseAtTheRepositoryRoot();
    thePinnedClangFindsTheLabelledPairsAndRanksNoControlAboveThem();
    similarChangedExplicitFilesAndBrokenUnits();
    similarExplainAlignsSourceAndIrForOnlyTheSelectedUnits();
    similarBaseOnlyMatchesBranchCodeAgainstExistingCode();
    floatAndHexConstantsAreNormalizedInCanonicalTokens();
    irBpeCompressesFrequentIdiomsAndLeavesRareClonesIntact();
    namedValuesAndBlocksAreValuesNotTypes();
    theTokensAreThoseOfAWholeCompile();
    aUnitBuiltForLtoIsScanned();
    noTestsDropsOnlyTheGroupsEntirelyInTestCode();
    theGroupsDoNotDependOnTheWorkerCount();
    dominantLineClusterPreventsGiantInlinedBoundingBoxes();
    dropNestedGroupsCollapsesOffByOneJitterOverlaps();
    dropNestedGroupsMidpointBucketMatchesNaiveOracle();
    relativeIncludeDirectoryAndBinaryTokenCacheWork();
    entriesOfOneSourceHaveACacheSlotEach();
    everyEntryOfASourceListedTwiceIsAnalyzed();
    proactiveIntentSearchExtractsPolyglotFunctionsAndRanksByBm25();
    findRanksNameMatchesBeforeBm25();
    findScoresAQueryWordAndItsSynonymsAsOneConcept();
    findReportsTheConceptsEachResultMatchesAndMisses();
    findDropsFillerWordsAndRanksTestCodeAfterHelpers();
    thesaurusParsesAndRejectsMalformedGroups();
    findExtractsDeclarationsOutsideFunctionBodies();
    findExtractsDefinitionsInNestedNamespacesAndClasses();
    findReadsACppHeaderFromItsWholeStatement();
    findAttachesADeclarationToTheOneDefinitionItDeclares();
    findSearchesTheDeclarationsCommentAndRereadsAChangedHeader();
    findIndexReusesUnchangedFilesAndRereadsTheRest();
    likeModeRanksEditedAndReorderedFunctionsByIrShingles();
    persistentManifestAndShingleIndexHitRecoverAndInvalidate();
    std::fprintf(stderr, "similar: %d checks, %d failures\n", checks - before, failures - beforeFailed);
    return failures == beforeFailed ? 0 : 1;
}
