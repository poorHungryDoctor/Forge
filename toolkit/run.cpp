// forge run: compile a single-file C or C++ script, or an inline snippet, once with the pinned
// clang into a per-user content-addressed cache, then run the cached binary; .py scripts go to uv
// run.
#include "forge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#ifdef FORGE_TESTS
#include <chrono>
#include <thread>
#endif

namespace {

// Exit codes forge run gives for its own failures. A script's exit code passes through unchanged, so
// these can only be told apart from a script that happens to return them by the stderr message;
// they follow env(1)'s and docker run's convention (125: the runner failed, 126: the command cannot
// run), which is the only reason for these values.
constexpr int runFailed = 125;
constexpr int compileFailed = 126;

// How many times a compiler was started, read by the tests: a cache hit must not start one.
std::atomic<int> compileCount{ 0 };

enum class Language {
    c,
    cpp,
    python
};

struct RunOptions {
    bool help = false;
    bool rebuild = false;
    bool printCache = false;
    bool snippet = false;   // --cpp or --c: code holds the snippet, script is empty
    std::string script;     // the script's path as given
    std::string code;       // the snippet
    Language language = Language::cpp;
    std::vector<std::string> scriptArguments;
};

// The compiler flags a script's directives ask for, after validation.
struct Directives {
    std::string standard;
    std::string optimization = "O2";
    std::vector<std::string> libraries;
    std::vector<std::string> defines;
};

// A located compiler. checked: whether its --version already reported clangFormatVersion
// (selectTool checks it; the pinned toolchain path is trusted until a cache miss needs it to
// compile).
struct Compiler {
    std::string path;
    bool checked = false;
};

std::string runHelp()
{
    const std::string version(clangFormatVersion);
    return "usage: forge run [--rebuild] [--print-cache]\n"
           "                 <script.cpp | script.c | script.py> [args...]\n"
           "       forge run [--rebuild] [--print-cache] --cpp <code> [args...]\n"
           "       forge run [--rebuild] [--print-cache] --c <code> [args...]\n"
           "\n"
           "Compile a single-file C++ or C script once with the pinned clang " +
           version +
           "\n"
           "(clang-cl with the static CRT on Windows, clang++ or clang on Linux), cache the\n"
           "binary by content, and run it. Arguments after the script or code pass to it\n"
           "unchanged; it reads and writes forge's own stdin, stdout and stderr, and its\n"
           "exit code is forge's.\n"
           "\n"
           "  --rebuild        Compile even when the cache holds the binary.\n"
           "  --print-cache    Build if needed, print the cached binary's path,\n"
           "                   and do not run it.\n"
           "  --cpp <code>     Run C++ code as the body of\n"
           "                   int main(int argc, char** argv), after\n"
           "                   #include <cstdio> <cstdlib> <string> <vector> <print>.\n"
           "  --c <code>       Run C code as the body of\n"
           "                   int main(int argc, char** argv), after\n"
           "                   #include <stdio.h> <stdlib.h> <string.h>.\n"
           "\n"
           "Scripts: .cpp (or no extension) is C++, .c is C, and .py runs through `uv run`\n"
           "(uv on PATH; no cache, directives or --rebuild). A first line starting with #!\n"
           "(#!/usr/bin/env -S forge run) is blanked before compiling, so diagnostics keep\n"
           "the script's line numbers.\n"
           "\n"
           "Directives: `// forge: key=value ...` lines in the comment block at the top of\n"
           "            the script:\n"
           "  std=c++23        language standard (default c++23 for C++, c17 for C)\n"
           "  opt=O2           O0, O1, O2 or O3 (default O2)\n"
           "  libs=a,b         libraries to link (a.lib on Windows, -la on Linux)\n"
           "  defines=X,Y=1    preprocessor macros\n"
           "Any other key is an error. A script is one file, so #include \"local.h\" does not\n"
           "find headers beside it, and only the script's own bytes are in the cache key.\n"
           "\n"
#ifdef _WIN32
           "Cache: %LOCALAPPDATA%\\Forge\\scripts\\<key>.exe.\n"
#else
           "Cache: $XDG_CACHE_HOME/forge/scripts/<key> (or ~/.cache/...).\n"
#endif
           "The key hashes the compiled text, every compiler flag, and the compiler's path,\n"
           "size and modification time; pass --rebuild after a Visual Studio or system\n"
           "library update, which the key does not cover.\n"
           "\n"
           "Exit: the script's own exit code; 125 when forge run fails (usage, directive,\n"
           "missing compiler, cache); 126 when the script does not compile (the compiler's\n"
           "messages on stderr).\n"
           "bash toolkit/fetchLlvm.sh puts LLVM " +
           version + " in the per-user toolchain cache.\n";
}

// The language a script's extension names, or a named error. path: as given.
std::expected<Language, std::string> scriptLanguage(std::string_view path)
{
    const std::string extension = lowered(pathToUtf8(pathFromUtf8(path).extension()));
    if (extension == ".c")
        return Language::c;
    if (extension == ".cpp" || extension.empty())
        return Language::cpp;
    if (extension == ".py")
        return Language::python;
    return std::unexpected("unsupported script type '" + extension + "' (forge run takes .cpp, .c, .py, or no extension for C++)");
}

std::expected<RunOptions, std::string> parseRunArgs(std::span<const std::string_view> args)
{
    RunOptions options;
    std::size_t i = 0;
    for (; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--help" || arg == "-h") {
            options.help = true;
            return options;
        }
        if (arg == "--rebuild")
            options.rebuild = true;
        else if (arg == "--print-cache")
            options.printCache = true;
        else if (arg == "--cpp" || arg == "--c") {
            if (i + 1 >= args.size())
                return std::unexpected(std::string(arg) + " needs the code");
            options.snippet = true;
            options.language = arg == "--cpp" ? Language::cpp : Language::c;
            options.code = args[++i];
            ++i;
            break;
        } else if (arg.starts_with("-"))
            return std::unexpected("unknown option " + std::string(arg));
        else {
            auto language = scriptLanguage(arg);
            if (!language)
                return std::unexpected(language.error());
            options.script = arg;
            options.language = *language;
            ++i;
            break;
        }
    }
    if (!options.snippet && options.script.empty())
        return std::unexpected("no script given (forge run <script> [args...], or --cpp <code>)");
    for (; i < args.size(); ++i)
        options.scriptArguments.emplace_back(args[i]);
    if (options.language == Language::python && (options.rebuild || options.printCache))
        return std::unexpected("--rebuild and --print-cache apply to C and C++ scripts; .py scripts have no forge cache");
    return options;
}

// Whether text is a non-empty list of bytes that are ASCII letters, digits or in punctuation, and
// does not start with '-' (so no value can become a compiler or linker option).
bool plainWord(std::string_view text, std::string_view punctuation)
{
    if (text.empty() || text.front() == '-')
        return false;
    for (char c : text)
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') && punctuation.find(c) == std::string_view::npos)
            return false;
    return true;
}

// The parts of text between commas.
std::vector<std::string_view> commaList(std::string_view text)
{
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    for (std::size_t comma; (comma = text.find(',', start)) != std::string_view::npos; start = comma + 1)
        parts.push_back(text.substr(start, comma - start));
    parts.push_back(text.substr(start));
    return parts;
}

// Reads the `// forge: key=value ...` lines of the comment block at the top of source: after an
// optional #! first line, the leading lines that are blank or start with "//"; the first other line
// ends it. source: the script, byte order mark removed. language: picks the default std. name: the
// script's name for errors. Returns the directives, or a named error for an unknown key, a repeated
// key, or a bad value.
std::expected<Directives, std::string> parseDirectives(std::string_view source, Language language, std::string_view name)
{
    Directives directives;
    directives.standard = language == Language::c ? "c17" : "c++23";
    std::vector<std::string_view> seen;
    const std::vector<std::string_view> lines = splitLines(source);
    for (std::size_t number = 1; number <= lines.size(); ++number) {
        std::string_view text = trim(lines[number - 1]);
        if (number == 1 && text.starts_with("#!"))
            continue;
        if (text.empty())
            continue;
        if (!text.starts_with("//"))
            break;
        text = trim(text.substr(2));
        if (!text.starts_with("forge:"))
            continue;
        const std::string where = std::string(name) + ":" + std::to_string(number) + ": ";
        text = text.substr(6);
        while (!(text = trim(text)).empty()) {
            const std::size_t end = std::min(text.find_first_of(" \t"), text.size());
            const std::string_view token = text.substr(0, end);
            text = text.substr(end);
            const std::size_t equals = token.find('=');
            if (equals == std::string_view::npos || equals == 0 || equals + 1 == token.size())
                return std::unexpected(where + "malformed directive '" + std::string(token) + "' (want key=value)");
            const std::string_view key = token.substr(0, equals);
            const std::string_view value = token.substr(equals + 1);
            if (std::find(seen.begin(), seen.end(), key) != seen.end())
                return std::unexpected(where + "directive '" + std::string(key) + "' given twice");
            seen.push_back(key);
            const std::string bad = where + "bad " + std::string(key) + " value '" + std::string(value) + "'";
            if (key == "std") {
                if (!plainWord(value, "+"))
                    return std::unexpected(bad);
                directives.standard = value;
            } else if (key == "opt") {
                if (value != "O0" && value != "O1" && value != "O2" && value != "O3")
                    return std::unexpected(bad + " (O0, O1, O2 or O3)");
                directives.optimization = value;
            } else if (key == "libs") {
                for (std::string_view library : commaList(value)) {
                    if (!plainWord(library, "_.+-"))
                        return std::unexpected(bad);
                    directives.libraries.emplace_back(library);
                }
            } else if (key == "defines") {
                for (std::string_view define : commaList(value)) {
                    const std::string_view macro = define.substr(0, define.find('='));
                    if (!plainWord(macro, "_") || (macro.front() >= '0' && macro.front() <= '9'))
                        return std::unexpected(bad);
                    directives.defines.emplace_back(define);
                }
            } else
                return std::unexpected(where + "unknown directive '" + std::string(key) + "' (forge run supports std, opt, libs, defines)");
        }
    }
    return directives;
}

// text as the body of a C string literal, for #line.
std::string quotedForLine(std::string_view text)
{
    std::string quoted = "\"";
    for (char c : text) {
        if (c == '"' || c == '\\')
            quoted += '\\';
        quoted += c;
    }
    return quoted + "\"";
}

// The translation unit forge compiles. body: the script or snippet, byte order mark removed. name:
// what diagnostics and __FILE__ call it. A #! first line becomes an empty line and #line 1 starts
// the numbering at the script's own first line, so a diagnostic's line is the script's line.
std::string translationUnit(std::string_view body, std::string_view name, Language language, bool snippet)
{
    std::string text;
    if (snippet)
        text = language == Language::c ? "#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n"
                                       : "#include <cstdio>\n#include <cstdlib>\n#include <string>\n#include <vector>\n#include <print>\n";
    if (snippet)
        text += "int main(int argc, char** argv)\n{\n";
    text += "#line 1 " + quotedForLine(name) + "\n";
    if (body.starts_with("#!"))
        body = body.substr(std::min(body.find('\n'), body.size()));
    text += body;
    if (snippet)
        text += "\n}\n";
    return text;
}

#ifdef _WIN32
constexpr std::string_view executableSuffix = ".exe";
constexpr std::string_view objectSuffix = ".obj";
#else
constexpr std::string_view executableSuffix = "";
constexpr std::string_view objectSuffix = ".o";
#endif

// Where the pinned compiler would be, else the first clangFormatVersion one selectTool finds, else
// a named error that says how to get it. Running the pinned path's --version on every run would
// cost a process start on each cache hit, so its version is checked only before it compiles.
std::expected<Compiler, std::string> findCompiler(Language language)
{
#ifdef _WIN32
    (void)language;
    const std::string tool = "clang-cl";
#else
    const std::string tool = language == Language::c ? "clang" : "clang++";
#endif
    const std::string directory = toolchainDirectory(toolchainCacheRoot());
    if (!directory.empty()) {
        const std::string pinned = slashes(joinPath(directory, tool + std::string(executableSuffix)));
        std::error_code error;
        if (std::filesystem::is_regular_file(pathFromUtf8(pinned), error))
            return Compiler{ pinned, false };
    }
    auto selected = selectTool(tool, findToolCandidates(tool));
    if (!selected)
        return std::unexpected(selected.error() + "; bash toolkit/fetchLlvm.sh puts LLVM " + std::string(clangFormatVersion) +
                               " in the per-user toolchain cache");
    return Compiler{ *selected, true };
}

// The compiler arguments for a script, without its source and output paths: before (ahead of the
// source) and after (behind the output: the libraries). Windows matches build.sh's static-CRT
// clang-cl style.
struct CompilerArguments {
    std::vector<std::string> before;
    std::vector<std::string> after;
};

CompilerArguments compilerArguments(const Directives& directives, Language language)
{
    CompilerArguments arguments;
#ifdef _WIN32
    arguments.before = { "--no-default-config", "/nologo", "/clang:-std=" + directives.standard, "/clang:-" + directives.optimization, "/MT", "/clang:-fuse-ld=lld" };
    if (language == Language::cpp)
        arguments.before.push_back("/EHsc");
    for (const std::string& define : directives.defines)
        arguments.before.push_back("/D" + define);
    if (!directives.libraries.empty())
        arguments.after.push_back("/link");
    for (const std::string& library : directives.libraries)
        arguments.after.push_back(library + ".lib");
#else
    (void)language;
    arguments.before = { "--no-default-config", "-std=" + directives.standard, "-" + directives.optimization, "-pthread" };
    for (const std::string& define : directives.defines)
        arguments.before.push_back("-D" + define);
    for (const std::string& library : directives.libraries)
        arguments.after.push_back("-l" + library);
#endif
    return arguments;
}

// The cache key: a forge Hasher (FNV-1a, 64 bits) over the format tag, the compiler's path, size
// and modification time, every argument, and the translation unit (which holds the script's bytes
// and its absolute path). The compiler's stat stands in for its --version output: --version reports
// only properties of that binary (version, default target, install directory), so any change to
// them changes the binary's size or time, while running --version would cost a process start on
// every hit. A collision runs another cached script; for two different inputs its chance is about
// 2^-64 (and two inputs that differ in one byte cannot collide: each FNV-1a step is a bijection on
// the state).
std::expected<std::string, std::string> cacheKey(const Compiler& compiler, const CompilerArguments& arguments, std::string_view unit)
{
    std::error_code error;
    const std::filesystem::path path = pathFromUtf8(compiler.path);
    const auto size = std::filesystem::file_size(path, error);
    if (error)
        return std::unexpected("cannot stat " + compiler.path + ": " + error.message());
    const auto time = std::filesystem::last_write_time(path, error);
    if (error)
        return std::unexpected("cannot stat " + compiler.path + ": " + error.message());
    Hasher hasher;
    hasher.add(std::string_view("forge run 1"));
    hasher.add(compiler.path);
    hasher.add(static_cast<std::uint64_t>(size));
    hasher.add(static_cast<std::uint64_t>(time.time_since_epoch().count()));
    for (const auto* list : { &arguments.before, &arguments.after }) {
        hasher.add(static_cast<std::uint64_t>(list->size()));
        for (const std::string& argument : *list)
            hasher.add(argument);
    }
    hasher.add(unit);
    return hasher.hex();
}

// <cache root>\Forge\scripts on Windows (beside forge seek's Forge\seek), <cache
// root>/forge/scripts on POSIX, or a named error when the cache root is unset.
std::expected<std::string, std::string> defaultScriptsDirectory()
{
    const std::string root = toolchainCacheRoot();
#ifdef _WIN32
    if (root.empty())
        return std::unexpected("cannot find the script cache: %LOCALAPPDATA% is not set");
    return root + "\\Forge\\scripts";
#else
    if (root.empty())
        return std::unexpected("cannot find the script cache: neither $XDG_CACHE_HOME nor $HOME is set");
    return root + "/forge/scripts";
#endif
}

// A name no other process or thread picks: 64 random bits.
std::string uniqueSuffix()
{
    static thread_local std::mt19937_64 generator{ std::random_device{}() };
    char buffer[17];
    std::snprintf(buffer, sizeof buffer, "%016llx", static_cast<unsigned long long>(generator()));
    return buffer;
}

// Why a compile failed: the exit code forge run gives for it (compileFailed or runFailed) and the
// reason.
struct CompileFailure {
    int code;
    std::string message;
};

// Compiles unit into binary, the cache path for key: an executable, or with object an object file.
// The source and binary are written under temporary names in directory, and the binary is renamed
// into place, so a concurrent run sees no binary or a whole one. A rename that fails because
// another run already put the same key's binary there (Windows cannot replace a running executable)
// keeps that one: equal keys mean equal inputs. The compiler's own output goes to err.
std::expected<void, CompileFailure> compileScript(const Compiler& compiler, const CompilerArguments& arguments, std::string_view unit,
                                                  Language language, const std::string& directory, std::string_view key,
                                                  const std::string& binary, bool object, std::string_view name, Sink err)
{
    auto fail = [](int code, std::string message) { return std::unexpected(CompileFailure{ code, std::move(message) }); };
    if (!compiler.checked) {
        auto version = runProcess(compiler.path, std::vector<std::string>{ "--version" }, "");
        if (!version)
            return fail(runFailed, version.error());
        const std::string reported = parseToolVersion(version->out);
        if (reported != clangFormatVersion)
            return fail(runFailed, compiler.path + " is clang " + (reported.empty() ? "of unknown version" : reported) + ", not " +
                                       std::string(clangFormatVersion) + "; bash toolkit/fetchLlvm.sh puts LLVM " +
                                       std::string(clangFormatVersion) + " in the per-user toolchain cache");
    }

    std::error_code error;
    std::filesystem::create_directories(pathFromUtf8(directory), error);
    if (error)
        return fail(runFailed, "cannot create " + directory + ": " + error.message());
    const std::string stem = joinPath(directory, std::string(key) + "." + uniqueSuffix());
    const std::string source = stem + (language == Language::c ? ".c" : ".cpp");
    const std::string temporary = stem + ".tmp" + std::string(object ? objectSuffix : executableSuffix);
    {
        std::ofstream file(pathFromUtf8(source), std::ios::binary);
        file.write(unit.data(), static_cast<std::streamsize>(unit.size()));
        if (!file.flush())
            return fail(runFailed, "cannot write " + source);
    }

    std::vector<std::string> command = arguments.before;
    command.push_back(source);
#ifdef _WIN32
    if (object)
        command.push_back("/c");
    command.push_back((object ? "/Fo" : "/Fe") + temporary);
#else
    if (object)
        command.push_back("-c");
    command.push_back("-o");
    command.push_back(temporary);
#endif
    command.insert(command.end(), arguments.after.begin(), arguments.after.end());
    ++compileCount;
    auto result = runProcess(compiler.path, command, "", directory);
    std::filesystem::remove(pathFromUtf8(source), error);
    if (!result)
        return fail(runFailed, result.error());
    say(err, result->out);
    say(err, result->err);
    if (result->exitCode != 0) {
        std::filesystem::remove(pathFromUtf8(temporary), error);
        return fail(compileFailed, std::string(name) + " did not compile (" + compiler.path + " exited " + std::to_string(result->exitCode) + ")");
    }
    std::filesystem::rename(pathFromUtf8(temporary), pathFromUtf8(binary), error);
    if (error) {
        std::error_code ignored;
        std::filesystem::remove(pathFromUtf8(temporary), ignored);
        if (!std::filesystem::is_regular_file(pathFromUtf8(binary), ignored))
            return fail(runFailed, "cannot move the binary to " + binary + ": " + error.message());
    }
    return {};
}

// forge run with its cache in scriptsDirectory (the tests pass their own).
int runScript(std::span<const std::string_view> args, Sink out, Sink err, std::expected<std::string, std::string> scriptsDirectory)
{
    auto options = parseRunArgs(args);
    if (!options) {
        say(err, "forge run: " + options.error() + "\n");
        say(err, "usage: forge run [--rebuild] [--print-cache] <script> [args...]; forge run --help for more\n");
        return runFailed;
    }
    if (options->help) {
        sayHelp(out, runHelp());
        return 0;
    }
    if (options->language == Language::python) {
        std::vector<std::string> command{ "run", options->script };
        command.insert(command.end(), options->scriptArguments.begin(), options->scriptArguments.end());
        auto code = runProcessInherited("uv", command);
        if (!code) {
            say(err, "forge run: " + code.error() + " (.py scripts run through uv: https://docs.astral.sh/uv/)\n");
            return runFailed;
        }
        return *code;
    }

    auto fail = [&](const std::string& message) {
        say(err, "forge run: " + message + "\n");
        return runFailed;
    };
    std::string body;
    std::string name = "<inline>";
    if (options->snippet)
        body = options->code;
    else {
        auto bytes = readFile(options->script);
        if (!bytes)
            return fail(bytes.error());
        body = std::move(*bytes);
        std::error_code error;
        const auto absolute = std::filesystem::absolute(pathFromUtf8(options->script), error);
        name = error ? options->script : pathToUtf8(absolute.lexically_normal());
    }
    if (body.starts_with("\xEF\xBB\xBF"))
        body.erase(0, 3);
    auto directives = parseDirectives(body, options->language, options->snippet ? std::string_view(name) : std::string_view(options->script));
    if (!directives)
        return fail(directives.error());
    auto compiler = findCompiler(options->language);
    if (!compiler)
        return fail(compiler.error());
    if (!scriptsDirectory)
        return fail(scriptsDirectory.error());

    const CompilerArguments arguments = compilerArguments(*directives, options->language);
    const std::string unit = translationUnit(body, name, options->language, options->snippet);
    auto key = cacheKey(*compiler, arguments, unit);
    if (!key)
        return fail(key.error());
    const std::string binary = slashes(joinPath(*scriptsDirectory, *key + std::string(executableSuffix)));
    std::error_code error;
    if (options->rebuild || !std::filesystem::is_regular_file(pathFromUtf8(binary), error)) {
        if (auto compiled = compileScript(*compiler, arguments, unit, options->language, *scriptsDirectory, *key, binary, false, name, err);
            !compiled) {
            say(err, "forge run: " + compiled.error().message + "\n");
            return compiled.error().code;
        }
    }
    if (options->printCache) {
        say(out, binary + "\n");
        return 0;
    }
    auto code = runProcessInherited(binary, options->scriptArguments);
    if (!code)
        return fail(code.error());
    return *code;
}

} // namespace

int runCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    return runScript(args, out, err, defaultScriptsDirectory());
}

std::expected<std::string, std::string> cachedObject(std::string_view source, std::span<const std::string> flags, std::string_view name,
                                                     Sink err)
{
    auto compiler = findCompiler(Language::c);
    if (!compiler)
        return std::unexpected(compiler.error());
    auto directory = defaultScriptsDirectory();
    if (!directory)
        return std::unexpected(directory.error());
    const CompilerArguments arguments{ std::vector<std::string>(flags.begin(), flags.end()), {} };
    auto key = cacheKey(*compiler, arguments, source);
    if (!key)
        return std::unexpected(key.error());
    const std::string object = slashes(joinPath(*directory, *key + std::string(objectSuffix)));
    std::error_code error;
    if (std::filesystem::is_regular_file(pathFromUtf8(object), error))
        return object;
    if (auto compiled = compileScript(*compiler, arguments, source, Language::c, *directory, *key, object, true, name, err); !compiled)
        return std::unexpected(compiled.error().message);
    return object;
}

#ifdef FORGE_TESTS
namespace {

struct RunSinkBuffer {
    std::string text;
    static void write(void* context, std::string_view value) { static_cast<RunSinkBuffer*>(context)->text += value; }
    Sink sink() { return Sink{ this, &RunSinkBuffer::write }; }
};

// A fresh temporary directory, removed with everything in it when the owner goes.
struct RunTestDirectory {
    std::filesystem::path path;
    RunTestDirectory() : path(std::filesystem::temp_directory_path() / ("forge-run-test-" + uniqueSuffix()))
    {
        std::filesystem::create_directories(path);
    }
    ~RunTestDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    std::string file(std::string_view name, std::string_view text) const
    {
        const std::filesystem::path file = path / name;
        std::ofstream(file, std::ios::binary).write(text.data(), static_cast<std::streamsize>(text.size()));
        return pathToUtf8(file);
    }
};

} // namespace

int runRunTests()
{
    int failures = 0;
    auto check = [&](bool ok, const char* expression, int line) {
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "run test failed at line %d: %s\n", line, expression);
        }
    };
#define CHECK_RUN(...) check(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__, __LINE__)

    // Directives: the four keys parse; anything else, a repeat or a bad value is a named error; the
    // block ends at the first line that is not a comment.
    {
        auto parsed = parseDirectives("#!/usr/bin/env -S forge run\n// note\n\n// forge: std=c++20 opt=O1\n//forge: libs=ws2_32,m defines=A,B=2\nint x;\n// forge: bogus=1\n",
                                      Language::cpp, "s.cpp");
        CHECK_RUN(parsed && parsed->standard == "c++20" && parsed->optimization == "O1" &&
                  parsed->libraries == std::vector<std::string>{ "ws2_32", "m" } && parsed->defines == std::vector<std::string>{ "A", "B=2" });
        auto defaults = parseDirectives("int main() {}\n", Language::c, "s.c");
        CHECK_RUN(defaults && defaults->standard == "c17" && defaults->optimization == "O2");
        auto unknown = parseDirectives("// x\n// forge: std=c++23 link=foo\n", Language::cpp, "s.cpp");
        CHECK_RUN(!unknown && unknown.error().find("s.cpp:2: unknown directive 'link'") != std::string::npos);
        CHECK_RUN(!parseDirectives("// forge: opt=O2 opt=O3\n", Language::cpp, "s.cpp"));
        CHECK_RUN(!parseDirectives("// forge: opt=Ofast\n", Language::cpp, "s.cpp"));
        CHECK_RUN(!parseDirectives("// forge: libs=/DEBUG\n", Language::cpp, "s.cpp"));
        CHECK_RUN(!parseDirectives("// forge: libs=-fplugin\n", Language::cpp, "s.cpp"));
        CHECK_RUN(!parseDirectives("// forge: defines=1X\n", Language::cpp, "s.cpp"));
        CHECK_RUN(!parseDirectives("// forge: std\n", Language::cpp, "s.cpp"));
    }

    // Arguments: options before the script, everything after it passes through; usage errors are
    // 125.
    {
        auto parsed = parseRunArgs(std::array<std::string_view, 5>{ "--rebuild", "s.c", "--rebuild", "-x", "" });
        CHECK_RUN(parsed && parsed->rebuild && !parsed->printCache && parsed->script == "s.c" && parsed->language == Language::c &&
                  parsed->scriptArguments == std::vector<std::string>{ "--rebuild", "-x", "" });
        auto snippet = parseRunArgs(std::array<std::string_view, 3>{ "--c", "return 1;", "a" });
        CHECK_RUN(snippet && snippet->snippet && snippet->code == "return 1;" && snippet->scriptArguments.size() == 1);
        CHECK_RUN(!parseRunArgs(std::array<std::string_view, 1>{ "--cpp" }));
        CHECK_RUN(!parseRunArgs(std::array<std::string_view, 1>{ "s.rs" }));
        CHECK_RUN(!parseRunArgs(std::array<std::string_view, 2>{ "--print-cache", "s.py" }));
        RunSinkBuffer out, err;
        CHECK_RUN(runCommand(std::array<std::string_view, 1>{ "--bogus" }, out.sink(), err.sink()) == runFailed);
        CHECK_RUN(err.text.find("unknown option --bogus") != std::string::npos);
        RunSinkBuffer helpOut, helpErr;
        CHECK_RUN(runCommand(std::array<std::string_view, 1>{ "--help" }, helpOut.sink(), helpErr.sink()) == 0);
        CHECK_RUN(helpOut.text.starts_with("usage: forge run") && helpErr.text.empty());
    }

    auto compiler = findCompiler(Language::cpp);
    if (!compiler) {
        std::fprintf(stderr, "run tests: skipping the compile tests: %s\n", compiler.error().c_str());
        return failures;
    }

    RunTestDirectory directory;
    const std::string cache = pathToUtf8(directory.path / "cache");
    auto runIn = [&](std::vector<std::string_view> args, RunSinkBuffer& out, RunSinkBuffer& err) { return runScript(args, out.sink(), err.sink(), cache); };
    auto runQuiet = [&](std::vector<std::string_view> args) {
        RunSinkBuffer out, err;
        const int code = runIn(std::move(args), out, err);
        if (!err.text.empty())
            std::fprintf(stderr, "%s", err.text.c_str());
        return code;
    };

    // Arguments reach the script byte for byte and its exit code is forge's; a hit starts no
    // compiler.
    {
        const std::string script = directory.file("args.cpp", "#include <cstring>\n"
                                                              "int main(int argc, char** argv)\n"
                                                              "{\n"
                                                              "    return argc == 4 && !std::strcmp(argv[1], \"a b\") && !std::strcmp(argv[2], \"\") &&\n"
                                                              "                   !std::strcmp(argv[3], \"q\\\"uote\\\\\") ? 42 : 1;\n"
                                                              "}\n");
        const int before = compileCount;
        CHECK_RUN(runQuiet({ script, "a b", "", "q\"uote\\" }) == 42);
        CHECK_RUN(compileCount == before + 1);
        CHECK_RUN(runQuiet({ script, "a b", "", "q\"uote\\" }) == 42);
        CHECK_RUN(compileCount == before + 1);
        CHECK_RUN(runQuiet({ script, "x" }) == 1);
        CHECK_RUN(runQuiet({ "--rebuild", script, "a b", "", "q\"uote\\" }) == 42);
        CHECK_RUN(compileCount == before + 2);

        // A source change and a directive change each compile again, into another cache entry.
        RunSinkBuffer first, firstErr;
        CHECK_RUN(runIn({ "--print-cache", script }, first, firstErr) == 0);
        CHECK_RUN(std::filesystem::is_regular_file(pathFromUtf8(trim(first.text))));
        directory.file("args.cpp", "int main() { return 3; }\n");
        CHECK_RUN(runQuiet({ script }) == 3);
        CHECK_RUN(compileCount == before + 3);
        directory.file("args.cpp", "// forge: opt=O0\nint main() { return 3; }\n");
        CHECK_RUN(runQuiet({ script }) == 3);
        CHECK_RUN(compileCount == before + 4);
        RunSinkBuffer second, secondErr;
        CHECK_RUN(runIn({ "--print-cache", script }, second, secondErr) == 0);
        CHECK_RUN(compileCount == before + 4 && second.text != first.text);
    }

    // The full exit code: Windows passes all 32 bits, POSIX the low 8.
    {
        const std::string script = directory.file("negative.c", "int main(void) { return -2; }\n");
#ifdef _WIN32
        CHECK_RUN(runQuiet({ script }) == -2);
#else
        CHECK_RUN(runQuiet({ script }) == 254);
#endif
    }

    // A #! line is blanked, so it compiles and a diagnostic names the script's own line 3.
    {
        const std::string script = directory.file("shebang.cpp", "#!/usr/bin/env -S forge run\n"
                                                                 "int main() {\n"
                                                                 "    static_assert(sizeof(int) == 0, \"forge-run-marker\");\n"
                                                                 "}\n");
        RunSinkBuffer out, err;
        CHECK_RUN(runIn({ script }, out, err) == compileFailed);
        CHECK_RUN(err.text.find("shebang.cpp(3,") != std::string::npos || err.text.find("shebang.cpp:3:") != std::string::npos);
        CHECK_RUN(err.text.find("forge-run-marker") != std::string::npos && err.text.find("did not compile") != std::string::npos);
        directory.file("shebang.cpp", "#!/usr/bin/env -S forge run\nint main() { return 5; }\n");
        CHECK_RUN(runQuiet({ script }) == 5);
    }

    // Snippets run as main's body with the documented includes; arguments follow the code.
    {
        CHECK_RUN(runQuiet({ "--cpp", "std::vector<std::string> v(argv + 1, argv + argc); return v.size() == 2 && v[1] == \"y\" ? 7 : 1;", "x", "y" }) == 7);
        CHECK_RUN(runQuiet({ "--c", "return strlen(argv[1]) == 3 ? 6 : 1;", "abc" }) == 6);
    }

    // An unknown directive stops the run before any compile.
    {
        const std::string script = directory.file("directive.cpp", "// forge: std=c++23 link=foo\nint main() {}\n");
        const int before = compileCount;
        RunSinkBuffer out, err;
        CHECK_RUN(runIn({ script }, out, err) == runFailed);
        CHECK_RUN(err.text.find("unknown directive 'link'") != std::string::npos && compileCount == before);
    }

    // The key covers the compiler arguments themselves, not only the directive text that picks
    // them, so a forge that changes how it compiles does not reuse binaries built the old way.
    {
        const CompilerArguments arguments = compilerArguments(Directives{ "c++23", "O2", {}, {} }, Language::cpp);
        CompilerArguments before = arguments;
        before.before.push_back("-DX");
        CompilerArguments after = arguments;
        after.after.push_back("x");
        const auto base = cacheKey(*compiler, arguments, "unit");
        CHECK_RUN(base && base != cacheKey(*compiler, before, "unit") && base != cacheKey(*compiler, after, "unit") &&
                  base != cacheKey(*compiler, arguments, "unit2"));
    }

    // --rebuild while the cached binary runs: on Windows the running executable cannot be replaced,
    // so the rebuild keeps it (equal key, equal inputs) instead of failing; on POSIX the rename
    // wins. The script writes a started file, then waits for a release file the test writes only
    // after the rebuild, so the binary is running for the whole rebuild however long it takes (it
    // gives up after 60 s so a broken test cannot hang). A C version that polled for the file
    // without sleeping was blocked by Windows Defender as malware (Windows error 225) on the
    // development machine.
    {
        const std::string script = directory.file("busy.cpp", "#include <chrono>\n#include <filesystem>\n#include <fstream>\n#include <thread>\n"
                                                              "int main(int argc, char** argv)\n"
                                                              "{\n"
                                                              "    if (argc != 3 || !std::ofstream(argv[1]))\n"
                                                              "        return 1;\n"
                                                              "    for (int wait = 0; !std::filesystem::exists(argv[2]); ++wait) {\n"
                                                              "        if (wait == 600)\n"
                                                              "            return 2;\n"
                                                              "        std::this_thread::sleep_for(std::chrono::milliseconds(100));\n"
                                                              "    }\n"
                                                              "    return 8;\n"
                                                              "}\n");
        const std::string started = pathToUtf8(directory.path / "started");
        const std::string release = pathToUtf8(directory.path / "release");
        RunSinkBuffer path, pathErr;
        CHECK_RUN(runIn({ "--print-cache", script }, path, pathErr) == 0);
        int busy = -1;
        std::jthread running([&] { busy = runQuiet({ script, started, release }); });
        for (int wait = 0; wait < 600 && !std::filesystem::exists(pathFromUtf8(started)); ++wait)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        RunSinkBuffer out, err;
        CHECK_RUN(runIn({ "--rebuild", "--print-cache", script }, out, err) == 0);
        directory.file("release", "");
        running.join();
        CHECK_RUN(busy == 8 && out.text == path.text);
    }

    // Concurrent first runs of one script all succeed and leave one whole binary.
    {
        const std::string script = directory.file("race.cpp", "int main() { return 9; }\n");
        std::vector<int> codes(3, -1);
        {
            std::vector<std::jthread> threads;
            for (int& code : codes)
                threads.emplace_back([&] { code = runQuiet({ script }); });
        }
        CHECK_RUN(codes == std::vector<int>(3, 9));
        CHECK_RUN(runQuiet({ script }) == 9);
    }

    // .py goes to uv run with its arguments, and uv's exit code (the script's) is forge's.
    if (auto uv = runProcess("uv", std::vector<std::string>{ "--version" }, ""); !uv || uv->exitCode != 0)
        std::fprintf(stderr, "run tests: skipping the .py test: uv is not on PATH\n");
    else {
        const std::string script = directory.file("exit.py", "import sys\nsys.exit(int(sys.argv[1]) + len(sys.argv))\n");
        CHECK_RUN(runQuiet({ script, "40" }) == 42);
    }
#undef CHECK_RUN
    return failures;
}
#endif
