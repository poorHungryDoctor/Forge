// forge headers: audit C/C++ unused direct #includes and heavy header blast-radius via libclang.
#include "forge.h"

#include <clang-c/Index.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef FORGE_TESTS
#include <cstdio>
#include <fstream>
#endif

namespace {

struct HeadersOptions {
    CompileTargets targets;
    bool help = false;
    bool text = false;
    std::size_t top = 20;
    std::size_t jobs = 0;
    std::vector<std::string> extraHeavy;
};

std::string headersHelp()
{
    return "usage: forge headers [--all | --changed | --base <rev> | <path>...]\n"
           "                     [--top <N>] [--jobs <N>] [--heavy <name>...] [--text]\n"
           "\n"
           "Audit C/C++ header weight, heavy-header blast radius, and possibly unused direct\n"
           "#include directives using libclang " +
           std::string(clangFormatVersion) +
           ". Findings are read-only and advisory.\n"
           "\n"
           "  --all            Analyze all units in compile_commands.json (default).\n"
           "  --changed        Analyze units changed from HEAD plus untracked units.\n"
           "  --base <rev>     Analyze units changed between the merge base and HEAD.\n"
           "  <path>...        Analyze specific source files relative to the working directory.\n"
           "  --top <N>        Max rows per section in --text output (1..1000, default 20).\n"
           "  --jobs <N>       Parse worker count (default: available hardware threads).\n"
           "  --heavy <name>   Add a header name to the heavy blast-radius watchlist (repeatable).\n"
           "  --text           Show a human-readable summary instead of compact JSON.\n"
           "  -h, --help       Show this help.\n"
           "\n"
           "Add `// IWYU pragma: keep` or `// forge-headers: keep` on an #include line to suppress\n"
           "an advisory unused-include report for that line.\n"
           "Needs compile_commands.json at the repository root (or working directory outside Git)\n"
           "and libclang " +
           std::string(clangFormatVersion) +
           " in the toolchain cache (bash toolkit/fetchLlvm.sh).\n"
           "Exit 0 on complete analysis, 2 on bad arguments or parse errors.\n";
}

std::expected<HeadersOptions, std::string> parseHeadersArgs(std::span<const std::string_view> args)
{
    HeadersOptions opts;
    for (std::string_view arg : args) {
        if (arg == "-h" || arg == "--help") {
            opts.help = true;
            return opts;
        }
    }

    auto parseBounded = [](std::string_view flag, std::string_view raw, std::uint64_t lo,
                           std::uint64_t hi) -> std::expected<std::size_t, std::string> {
        auto v = parseUnsignedInt64(raw);
        if (!v || *v < lo || *v > hi || *v > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
            return std::unexpected(std::string(flag) + " requires an integer in " + std::to_string(lo) + ".." +
                                   std::to_string(hi));
        return static_cast<std::size_t>(*v);
    };

    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--all") {
            opts.targets.all = true;
        } else if (arg == "--changed") {
            opts.targets.changed = true;
        } else if (arg == "--base") {
            if (opts.targets.base || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--base requires exactly one local revision");
            opts.targets.base = args[++i];
        } else if (arg == "--text") {
            opts.text = true;
        } else if (arg == "--top") {
            if (i + 1 >= args.size())
                return std::unexpected("--top requires an integer in 1..1000");
            auto v = parseBounded("--top", args[++i], 1, 1000);
            if (!v)
                return std::unexpected(v.error());
            opts.top = *v;
        } else if (arg.starts_with("--top=")) {
            auto v = parseBounded("--top", arg.substr(6), 1, 1000);
            if (!v)
                return std::unexpected(v.error());
            opts.top = *v;
        } else if (arg == "--jobs") {
            if (i + 1 >= args.size())
                return std::unexpected("--jobs requires a positive integer");
            auto v = parseBounded("--jobs", args[++i], 1, 1024);
            if (!v)
                return std::unexpected(v.error());
            opts.jobs = *v;
        } else if (arg.starts_with("--jobs=")) {
            auto v = parseBounded("--jobs", arg.substr(7), 1, 1024);
            if (!v)
                return std::unexpected(v.error());
            opts.jobs = *v;
        } else if (arg == "--heavy") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--heavy requires a header name");
            opts.extraHeavy.emplace_back(args[++i]);
        } else if (arg.starts_with("--heavy=")) {
            const std::string_view val = arg.substr(8);
            if (val.empty())
                return std::unexpected("--heavy requires a header name");
            opts.extraHeavy.emplace_back(val);
        } else if (arg.starts_with('-')) {
            return std::unexpected("unknown option " + std::string(arg));
        } else {
            opts.targets.paths.emplace_back(arg);
        }
    }

    if (opts.targets.conflicting())
        return std::unexpected("give --changed, --base, --all, or file paths, not a mix");
    if (!opts.targets.changed && !opts.targets.all && !opts.targets.base && opts.targets.paths.empty())
        opts.targets.all = true;
    return opts;
}

std::string lowerAscii(std::string_view text)
{
    std::string out(text);
    for (char& ch : out)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

std::string normalizeHeaderKey(std::string_view raw)
{
    std::string normalized = slashes(pathToUtf8(pathFromUtf8(raw).lexically_normal()));
#ifdef _WIN32
    return lowerAscii(normalized);
#else
    return normalized;
#endif
}

std::string normalizeRelPath(std::string_view raw)
{
    return slashes(pathToUtf8(pathFromUtf8(raw).lexically_normal()));
}

std::string headerBasename(std::string_view normalizedPath)
{
    const auto slash = normalizedPath.rfind('/');
    return std::string(slash == std::string_view::npos ? normalizedPath : normalizedPath.substr(slash + 1));
}

bool matchesHeavyHeader(std::string_view normalizedPath, const std::unordered_set<std::string>& watchlist,
                        std::string& matchedName)
{
    const std::string lowPath = lowerAscii(normalizedPath);
    const std::string base = headerBasename(lowPath);
    if (watchlist.contains(base)) {
        matchedName = base;
        return true;
    }
    for (const std::string& pattern : watchlist) {
        if (pattern.find('/') != std::string::npos &&
            (lowPath == pattern || (lowPath.size() > pattern.size() &&
                                    lowPath.ends_with("/" + pattern)))) {
            matchedName = pattern;
            return true;
        }
    }
    return false;
}

std::unordered_set<std::string> buildHeavyWatchlist(std::span<const std::string> extra)
{
    static constexpr std::array<std::string_view, 28> defaults{
        "regex", "iostream", "filesystem", "chrono", "format", "sstream",
        "fstream", "thread", "future", "random", "locale", "iomanip",
        "algorithm", "ranges", "valarray", "complex", "mutex", "condition_variable",
        "shared_mutex", "windows.h", "winsock2.h", "dbghelp.h", "d3d11.h", "d3d12.h",
        "dxgi.h", "winrt/base.h", "cuda_runtime.h", "clang-c/index.h"
    };
    std::unordered_set<std::string> set;
    for (std::string_view name : defaults)
        set.emplace(name);
    for (const std::string& raw : extra) {
        std::string cleaned = lowerAscii(slashes(raw));
        while (!cleaned.empty() && (cleaned.front() == '<' || cleaned.front() == '"'))
            cleaned.erase(cleaned.begin());
        while (!cleaned.empty() && (cleaned.back() == '>' || cleaned.back() == '"'))
            cleaned.pop_back();
        if (!cleaned.empty())
            set.insert(std::move(cleaned));
    }
    return set;
}

// Whether `childKey` is a known standard-library, Windows SDK, or C-wrapper implementation header
// owned by `parentKey`, so referencing a declaration in `childKey` counts as using `#include
// <parent>`. `directEdge` is true when `childKey` was reached directly from `parentKey` in the
// include graph (used for libstdc++/libc++ `bits/` internal headers).
bool isImplementationChildOf(std::string_view parentKey, std::string_view childKey, bool directEdge = false)
{
    const std::string pLow = lowerAscii(parentKey);
    const std::string cLow = lowerAscii(childKey);
    const std::string pBase = headerBasename(pLow);
    const std::string cBase = headerBasename(cLow);

    // libstdc++ / libc++ internal subdirectories when directly included by this header, or named
    // specifically for this header (e.g. __vector/*, __msvc_chrono.hpp).
    if (directEdge && (cLow.find("/bits/") != std::string::npos || cLow.find("/detail/") != std::string::npos ||
                       cLow.find("/internal/") != std::string::npos))
        return true;
    if (cLow.find("/__" + pBase + "/") != std::string::npos || cBase.starts_with("__" + pBase) ||
        cBase.starts_with("__msvc_" + pBase))
        return true;

    // Windows umbrella header <windows.h> -> core Win32 API sub-headers in Windows Kits um/ or
    // shared/.
    if (pBase == "windows.h") {
        const bool inWinSdk = cLow.find("/windows kits/") != std::string::npos ||
                              cLow.find("/um/") != std::string::npos || cLow.starts_with("um/") ||
                              cLow.find("/shared/") != std::string::npos || cLow.starts_with("shared/");
        if (inWinSdk && (cBase.ends_with("api.h") || cBase.ends_with("api2.h") || cBase.ends_with("api3.h") ||
                         cBase.ends_with("apiset.h") || cBase.starts_with("win") || cBase.starts_with("minwin") ||
                         cBase == "basetsd.h" || cBase == "ntdef.h" || cBase == "guiddef.h" ||
                         cBase == "excpt.h" || cBase == "rpc.h" || cBase == "rpcdce.h"))
            return true;
    }

    // C++ `<c*>` wrapper -> `<*.h>` or corecrt/ucrt counterpart.
    if (pBase.size() > 1 && pBase[0] == 'c' && pBase.find('.') == std::string::npos) {
        const std::string stem = pBase.substr(1);
        if (cBase == stem + ".h" || cBase == "corecrt_" + stem + ".h" || cBase == "vcruntime_" + stem + ".h")
            return true;
        if (pBase == "cstdint" && (cBase == "stdint.h" || cBase == "inttypes.h"))
            return true;
        if (pBase == "cstdio" && (cBase == "stdio.h" || cBase == "corecrt_stdio_config.h" || cBase == "corecrt_wstdio.h"))
            return true;
        if (pBase == "cstring" && (cBase == "string.h" || cBase == "corecrt_memory.h" || cBase == "corecrt_wstring.h"))
            return true;
        if (pBase == "cstdlib" && (cBase == "stdlib.h" || cBase == "corecrt_malloc.h" || cBase == "corecrt_search.h"))
            return true;
        if (pBase == "cmath" && (cBase == "math.h" || cBase == "corecrt_math.h" || cBase == "corecrt_math_defines.h"))
            return true;
        if (pBase == "cstddef" && (cBase == "stddef.h" || cBase == "vcruntime.h"))
            return true;
        if (pBase == "ctime" && (cBase == "time.h" || cBase == "corecrt_wtime.h"))
            return true;
        if (pBase == "cctype" && (cBase == "ctype.h" || cBase == "corecrt_wctype.h"))
            return true;
        if (pBase == "cwchar" && (cBase == "wchar.h" || cBase == "corecrt_wio.h" || cBase == "corecrt_wstdlib.h"))
            return true;
    }

    // MSVC STL companion x* and __msvc_* headers.
    if (cBase == "x" + pBase || cBase == "x" + pBase + ".h" || cBase == "x" + pBase + "_abi.h")
        return true;
    if (pBase == "string_view" && (cBase == "xstring" || cBase == "__msvc_string_view.hpp"))
        return true;
    if (pBase == "string" && (cBase == "xstring" || cBase == "__msvc_string_view.hpp"))
        return true;
    if (pBase == "filesystem" && cBase == "xfilesystem_abi.h")
        return true;
    if (pBase == "chrono" && cBase == "__msvc_chrono.hpp")
        return true;
    if (pBase == "charconv" && (cBase == "xcharconv.h" || cBase == "xcharconv_ryu.h" || cBase == "xcharconv_tables.h"))
        return true;
    if ((pBase == "map" || pBase == "set") && cBase == "xtree")
        return true;
    if ((pBase == "unordered_map" || pBase == "unordered_set") && cBase == "xhash")
        return true;
    if (pBase == "utility" && (cBase == "type_traits" || cBase == "xutility"))
        return true;
    if (pBase == "algorithm" && cBase == "xutility")
        return true;
    if (pBase == "iterator" && (cBase == "xutility" || cBase == "__msvc_iter_core.hpp"))
        return true;
    if (pBase == "vector" && (cBase == "xmemory" || cBase == "xutility"))
        return true;
    if ((pBase == "iostream" || pBase == "istream" || pBase == "ostream" || pBase == "sstream" ||
         pBase == "fstream" || pBase == "iomanip" || pBase == "ios") &&
        (cBase == "ios" || cBase == "istream" || cBase == "ostream" || cBase == "streambuf" ||
         cBase == "xiosbase" || cBase == "xlocnum" || cBase == "xlocale" || cBase == "iosfwd" ||
         cBase == "__msvc_ostream.hpp" || cBase == "__msvc_filebuf.hpp"))
        return true;
    if (pBase == "thread" && (cBase == "xthreads.h" || cBase == "xtimec.h"))
        return true;
    if (pBase == "mutex" && (cBase == "xthreads.h" || cBase == "xcall_once.h"))
        return true;
    if (pBase == "condition_variable" && (cBase == "mutex" || cBase == "xthreads.h"))
        return true;
    if (pBase == "atomic" && cBase == "xatomic.h")
        return true;
    if (pBase == "new" && cBase == "vcruntime_new.h")
        return true;
    if (pBase == "exception" && cBase == "vcruntime_exception.h")
        return true;
    if (pBase == "typeinfo" && cBase == "vcruntime_typeinfo.h")
        return true;
    if (pBase == "type_traits" && cBase == "xtr1common")
        return true;
    return false;
}

#define FORGE_HEADERS_LIBCLANG_FUNCTIONS(X) \
    X(clang_createIndex)                    \
    X(clang_disposeIndex)                   \
    X(clang_disposeTranslationUnit)         \
    X(clang_getTranslationUnitCursor)       \
    X(clang_visitChildren)                  \
    X(clang_getInclusions)                  \
    X(clang_getIncludedFile)                \
    X(clang_getFileName)                    \
    X(clang_getCursorKind)                  \
    X(clang_getCursorSpelling)              \
    X(clang_getCursorLocation)              \
    X(clang_getCursorReferenced)            \
    X(clang_getCanonicalCursor)             \
    X(clang_getCursorType)                  \
    X(clang_getPointeeType)                 \
    X(clang_getArrayElementType)            \
    X(clang_Type_getNamedType)              \
    X(clang_getTypeSpelling)                \
    X(clang_getCanonicalType)               \
    X(clang_getTypeDeclaration)             \
    X(clang_getNumOverloadedDecls)          \
    X(clang_getOverloadedDecl)              \
    X(clang_Cursor_isNull)                  \
    X(clang_isDeclaration)                  \
    X(clang_Location_isFromMainFile)        \
    X(clang_Location_isInSystemHeader)      \
    X(clang_getExpansionLocation)           \
    X(clang_getSpellingLocation)            \
    X(clang_getCString)                     \
    X(clang_disposeString)

struct HeadersLibClang {
    LibClangModuleHandle module;
    std::string resourceDirectory;
#define FORGE_HEADERS_LC_FIELD(fn) decltype(&::fn) fn{};
    FORGE_HEADERS_LIBCLANG_FUNCTIONS(FORGE_HEADERS_LC_FIELD)
#undef FORGE_HEADERS_LC_FIELD
};

std::string takeHeadersString(const HeadersLibClang& lib, CXString value)
{
    const char* raw = lib.clang_getCString(value);
    std::string result = raw ? raw : "";
    lib.clang_disposeString(value);
    return result;
}

std::string headersFileName(const HeadersLibClang& lib, CXFile file)
{
    return file ? takeHeadersString(lib, lib.clang_getFileName(file)) : std::string();
}

std::expected<std::unique_ptr<HeadersLibClang>, std::string> loadHeadersLibClang(std::string_view path,
                                                                                 std::string_view version)
{
    auto lib = std::make_unique<HeadersLibClang>();
    std::vector<LibClangSymbolSlot> slots;
#define FORGE_HEADERS_LC_SLOT(fn) slots.push_back({ #fn, reinterpret_cast<void**>(&lib->fn) });
    FORGE_HEADERS_LIBCLANG_FUNCTIONS(FORGE_HEADERS_LC_SLOT)
#undef FORGE_HEADERS_LC_SLOT
    auto opened = openLibClangModule(path, version, slots);
    if (!opened)
        return std::unexpected(opened.error());
    lib->resourceDirectory = std::string(libClangResourceDirectory(**opened));
    lib->module = std::move(*opened);
    return lib;
}

struct DirectInclude {
    std::string spelling;
    std::string resolvedPath;
    std::string key;
    unsigned line = 0;
    bool isSystem = false;
    bool keepPragma = false;
};

struct HeaderNodeMeta {
    std::string resolvedPath;
    std::string projectRelPath;
    std::uint64_t bytes = 0;
    bool isSystem = false;
    bool isProject = false;
};

struct UnitHeaderReport {
    std::string unitFile;
    std::string error;
    std::size_t directIncludeCount = 0;
    std::size_t transitiveFileCount = 0;
    std::uint64_t transitiveBytes = 0;

    struct UnusedFinding {
        std::string spelling;
        std::string resolvedPath;
        std::size_t transitiveFiles = 0;
        std::uint64_t transitiveBytes = 0;
        unsigned line = 0;
        bool isSystem = false;
    };
    std::vector<UnusedFinding> unused;

    struct HeavyPresence {
        std::string name;
        std::string resolvedPath;
        std::size_t transitiveFiles = 0;
        std::uint64_t transitiveBytes = 0;
        std::vector<std::pair<std::string, unsigned>> viaProjectHeaders; // (relPath, line)
        bool isSystem = false;
        bool referenced = false;
    };
    std::map<std::string, HeavyPresence> heavyHeaders; // keyed by matched heavy name
};

std::uint64_t cachedFileSize(const std::string& path, std::unordered_map<std::string, std::uint64_t>& sizeCache)
{
    if (auto it = sizeCache.find(path); it != sizeCache.end())
        return it->second;
    std::error_code ec;
    const auto sz = std::filesystem::file_size(pathFromUtf8(path), ec);
    const std::uint64_t result = ec ? 0 : static_cast<std::uint64_t>(sz);
    sizeCache.emplace(path, result);
    return result;
}

std::string extractIncludeSpelling(std::span<const std::string_view> lines, unsigned lineNum, std::string_view fallback)
{
    if (lineNum == 0 || lineNum > lines.size())
        return std::string(fallback);
    const std::string_view line = lines[lineNum - 1];
    const auto inc = line.find("include");
    if (inc == std::string_view::npos)
        return std::string(fallback);
    const std::string_view rest = trim(line.substr(inc + 7));
    if (rest.starts_with('<')) {
        if (const auto close = rest.find('>'); close != std::string_view::npos)
            return std::string(rest.substr(0, close + 1));
    } else if (rest.starts_with('"')) {
        if (const auto close = rest.find('"', 1); close != std::string_view::npos)
            return std::string(rest.substr(0, close + 1));
    }
    return std::string(fallback);
}

bool lineHasKeepPragma(std::span<const std::string_view> lines, unsigned lineNum)
{
    if (lineNum == 0 || lineNum > lines.size())
        return false;
    const std::string low = lowerAscii(lines[lineNum - 1]);
    return low.find("iwyu pragma: keep") != std::string::npos ||
           low.find("forge-headers: keep") != std::string::npos ||
           low.find("forge: keep") != std::string::npos;
}

std::unordered_set<std::string> computeTransitiveClosure(
    const std::string& startKey,
    const std::unordered_map<std::string, std::unordered_set<std::string>>& edges)
{
    std::unordered_set<std::string> visited;
    std::queue<std::string> queue;
    visited.insert(startKey);
    queue.push(startKey);
    while (!queue.empty()) {
        std::string cur = std::move(queue.front());
        queue.pop();
        auto it = edges.find(cur);
        if (it == edges.end())
            continue;
        for (const std::string& next : it->second) {
            if (visited.insert(next).second)
                queue.push(next);
        }
    }
    return visited;
}

void analyzeHeaderUnit(const HeadersLibClang& lib, CXIndex index, const DatabaseUnit& unit, std::string_view root,
                       const std::unordered_set<std::string>& heavyWatchlist, UnitHeaderReport& report)
{
    report = UnitHeaderReport{};
    report.unitFile = unit.file;

    std::vector<std::string> arguments = libClangArguments(unit.command);
    arguments.erase(std::remove(arguments.begin(), arguments.end(), std::string("-DFORGE_KEYS")), arguments.end());
    arguments.push_back("-resource-dir=" + lib.resourceDirectory);
    const std::string source =
        isAbsolutePath(unit.command.file) ? unit.command.file : joinPath(unit.command.directory, unit.command.file);

    CXTranslationUnit tu = nullptr;
    struct TuGuard {
        const HeadersLibClang* lib;
        CXTranslationUnit* tu;
        ~TuGuard()
        {
            if (*tu != nullptr)
                lib->clang_disposeTranslationUnit(*tu);
        }
    } guard{ &lib, &tu };

    void* rawTu = nullptr;
    auto ok = parseLibClangTu(*lib.module, index, source, arguments, rawTu, CXTranslationUnit_DetailedPreprocessingRecord);
    tu = static_cast<CXTranslationUnit>(rawTu);
    if (!ok) {
        report.error = ok.error();
        return;
    }

    const std::string mainKey = normalizeHeaderKey(source);
    const std::string sourceText = readFile(source).value_or(std::string());
    const std::vector<std::string_view> sourceLines = splitLines(sourceText);

    std::unordered_map<std::string, std::uint64_t> sizeCache;
    std::unordered_map<std::string, HeaderNodeMeta> fileMeta;
    std::unordered_map<std::string, std::unordered_set<std::string>> edges;
    // Maps included heavy header key -> set of (projectHeaderRelPath, line) introducing it.
    std::unordered_map<std::string, std::set<std::pair<std::string, unsigned>>> heavyViaInUnit;

    auto registerFile = [&](const std::string& rawPath, bool isSystem) -> std::string {
        const std::string key = normalizeHeaderKey(rawPath);
        auto it = fileMeta.find(key);
        if (it == fileMeta.end()) {
            HeaderNodeMeta meta;
            meta.resolvedPath = slashes(rawPath);
            meta.bytes = cachedFileSize(rawPath, sizeCache);
            meta.isSystem = isSystem;
            if (!isSystem) {
                if (auto rel = compilePathUnderRoot(rawPath, root)) {
                    meta.isProject = true;
                    meta.projectRelPath = *rel;
                }
            }
            fileMeta.emplace(key, std::move(meta));
        } else if (isSystem) {
            it->second.isSystem = true;
        }
        return key;
    };

    // 1. Collect complete inclusion graph via clang_getInclusions.
    struct InclusionCtx {
        const HeadersLibClang* lib;
        std::string_view root;
        const std::string* mainKey;
        std::unordered_map<std::string, HeaderNodeMeta>* fileMeta;
        std::unordered_map<std::string, std::unordered_set<std::string>>* edges;
        std::unordered_map<std::string, std::set<std::pair<std::string, unsigned>>>* heavyVia;
        const std::unordered_set<std::string>* watchlist;
        std::function<std::string(const std::string&, bool)> registerFile;
    };
    InclusionCtx incCtx{ &lib, root, &mainKey, &fileMeta, &edges, &heavyViaInUnit, &heavyWatchlist, registerFile };

    lib.clang_getInclusions(
        tu,
        [](CXFile includedFile, CXSourceLocation* inclusionStack, unsigned includeLen, CXClientData clientData) {
            auto* ctx = static_cast<InclusionCtx*>(clientData);
            const std::string incPath = headersFileName(*ctx->lib, includedFile);
            if (incPath.empty())
                return;
            if (includeLen == 0) {
                ctx->registerFile(incPath, false);
                return;
            }
            CXFile parentFile = nullptr;
            unsigned parentLine = 0;
            ctx->lib->clang_getExpansionLocation(inclusionStack[0], &parentFile, &parentLine, nullptr, nullptr);
            const std::string parentPath = headersFileName(*ctx->lib, parentFile);
            const bool isSys =
                ctx->lib->clang_Location_isInSystemHeader(inclusionStack[0]) != 0 ||
                !compilePathUnderRoot(incPath, ctx->root).has_value();
            const std::string childKey = ctx->registerFile(incPath, isSys);
            if (!parentPath.empty()) {
                const bool parentSys = !compilePathUnderRoot(parentPath, ctx->root).has_value();
                const std::string parentKey = ctx->registerFile(parentPath, parentSys);
                (*ctx->edges)[parentKey].insert(childKey);
            }

            // Track if this is a watched heavy header introduced via a project header.
            std::string matchedName;
            if (matchesHeavyHeader(childKey, *ctx->watchlist, matchedName)) {
                for (unsigned k = 0; k < includeLen; ++k) {
                    CXFile ancFile = nullptr;
                    unsigned ancLine = 0;
                    ctx->lib->clang_getExpansionLocation(inclusionStack[k], &ancFile, &ancLine, nullptr, nullptr);
                    const std::string ancPath = headersFileName(*ctx->lib, ancFile);
                    if (ancPath.empty())
                        continue;
                    const std::string ancKey = normalizeHeaderKey(ancPath);
                    if (ancKey == *ctx->mainKey)
                        break;
                    if (auto rel = compilePathUnderRoot(ancPath, ctx->root)) {
                        (*ctx->heavyVia)[childKey].emplace(normalizeRelPath(*rel), ancLine);
                        break; // Nearest project header that introduced this heavy header.
                    }
                }
            }
        },
        &incCtx);

    // 2. Walk the syntax tree to collect direct #includes in main file AND every referenced file
    // from main file.
    std::vector<DirectInclude> directIncludes;
    std::unordered_set<std::string> referencedFiles;

    auto markLocationFile = [&](CXSourceLocation loc) {
        CXFile expFile = nullptr;
        lib.clang_getExpansionLocation(loc, &expFile, nullptr, nullptr, nullptr);
        if (expFile) {
            const std::string p = headersFileName(lib, expFile);
            if (!p.empty())
                referencedFiles.insert(normalizeHeaderKey(p));
        }
        CXFile spellFile = nullptr;
        lib.clang_getSpellingLocation(loc, &spellFile, nullptr, nullptr, nullptr);
        if (spellFile && spellFile != expFile) {
            const std::string p = headersFileName(lib, spellFile);
            if (!p.empty())
                referencedFiles.insert(normalizeHeaderKey(p));
        }
    };

    auto markCursor = [&](CXCursor target) {
        if (lib.clang_Cursor_isNull(target))
            return;
        markLocationFile(lib.clang_getCursorLocation(target));
        const CXCursor canonical = lib.clang_getCanonicalCursor(target);
        if (!lib.clang_Cursor_isNull(canonical))
            markLocationFile(lib.clang_getCursorLocation(canonical));
    };

    auto markType = [&](CXType type) {
        for (int hops = 0; hops < 8 && type.kind != CXType_Invalid; ++hops) {
            const CXCursor decl = lib.clang_getTypeDeclaration(type);
            if (!lib.clang_Cursor_isNull(decl))
                markCursor(decl);
            else if (type.kind == CXType_Unexposed || type.kind == CXType_Elaborated) {
                // Clang 16+ represents `using ::uint64_t;` in <cstdint>/<cstddef> as UsingType,
                // which libclang exposes as CXType_Unexposed with no declaration cursor.
                const std::string sp = takeHeadersString(lib, lib.clang_getTypeSpelling(type));
                auto hasStdIntType = [](std::string_view s) {
                    static constexpr std::array<std::string_view, 12> names{
                        "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t", "uint16_t",
                        "uint32_t", "uint64_t", "intptr_t", "uintptr_t", "intmax_t", "uintmax_t"
                    };
                    for (std::string_view n : names)
                        if (s == n || s.ends_with("::" + std::string(n)))
                            return true;
                    return false;
                };
                if (hasStdIntType(sp)) {
                    referencedFiles.insert("stdint.h");
                } else if (sp == "size_t" || sp.ends_with("::size_t") || sp == "ptrdiff_t" ||
                           sp.ends_with("::ptrdiff_t") || sp == "nullptr_t" || sp.ends_with("::nullptr_t")) {
                    referencedFiles.insert("stddef.h");
                }
            }
            const CXType canon = lib.clang_getCanonicalType(type);
            if (canon.kind != CXType_Invalid) {
                const CXCursor canonDecl = lib.clang_getTypeDeclaration(canon);
                if (!lib.clang_Cursor_isNull(canonDecl))
                    markCursor(canonDecl);
            }
            if (type.kind == CXType_Elaborated) {
                type = lib.clang_Type_getNamedType(type);
            } else if (type.kind == CXType_Pointer || type.kind == CXType_LValueReference ||
                       type.kind == CXType_RValueReference || type.kind == CXType_MemberPointer) {
                type = lib.clang_getPointeeType(type);
            } else if (type.kind == CXType_ConstantArray || type.kind == CXType_IncompleteArray ||
                       type.kind == CXType_VariableArray || type.kind == CXType_DependentSizedArray) {
                type = lib.clang_getArrayElementType(type);
            } else {
                break;
            }
        }
    };

    struct WalkCtx {
        const HeadersLibClang* lib;
        std::string_view root;
        const std::string* mainKey;
        const std::vector<std::string_view>* sourceLines;
        std::vector<DirectInclude>* directIncludes;
        std::unordered_map<std::string, std::unordered_set<std::string>>* edges;
        std::function<std::string(const std::string&, bool)> registerFile;
        std::function<void(CXCursor)> markCursor;
        std::function<void(CXType)> markType;
    };
    WalkCtx walkCtx{ &lib, root, &mainKey, &sourceLines, &directIncludes, &edges, registerFile, markCursor, markType };

    lib.clang_visitChildren(
        lib.clang_getTranslationUnitCursor(tu),
        [](CXCursor cursor, CXCursor, CXClientData data) -> CXChildVisitResult {
            auto* ctx = static_cast<WalkCtx*>(data);
            const CXSourceLocation loc = ctx->lib->clang_getCursorLocation(cursor);
            if (ctx->lib->clang_Location_isFromMainFile(loc) == 0)
                return CXChildVisit_Continue;

            const CXCursorKind kind = ctx->lib->clang_getCursorKind(cursor);
            if (kind == CXCursor_InclusionDirective) {
                CXFile incFile = ctx->lib->clang_getIncludedFile(cursor);
                if (incFile) {
                    const std::string incPath = headersFileName(*ctx->lib, incFile);
                    if (!incPath.empty()) {
                        unsigned line = 0;
                        ctx->lib->clang_getExpansionLocation(loc, nullptr, &line, nullptr, nullptr);
                        const std::string rawSpelling =
                            takeHeadersString(*ctx->lib, ctx->lib->clang_getCursorSpelling(cursor));
                        const std::string spelling = extractIncludeSpelling(*ctx->sourceLines, line, rawSpelling);
                        const bool isSys = spelling.starts_with('<') ||
                                           !compilePathUnderRoot(incPath, ctx->root).has_value();
                        const std::string key = ctx->registerFile(incPath, isSys);
                        (*ctx->edges)[*ctx->mainKey].insert(key);
                        ctx->directIncludes->push_back(DirectInclude{
                            spelling, slashes(incPath), key, line, isSys,
                            lineHasKeepPragma(*ctx->sourceLines, line) });
                    }
                }
                return CXChildVisit_Continue;
            }

            if (kind == CXCursor_MacroExpansion) {
                ctx->markCursor(ctx->lib->clang_getCursorReferenced(cursor));
                return CXChildVisit_Continue;
            }

            if (kind == CXCursor_OverloadedDeclRef) {
                const unsigned n = ctx->lib->clang_getNumOverloadedDecls(cursor);
                for (unsigned i = 0; i < n; ++i)
                    ctx->markCursor(ctx->lib->clang_getOverloadedDecl(cursor, i));
                return CXChildVisit_Recurse;
            }

            const CXCursor ref = ctx->lib->clang_getCursorReferenced(cursor);
            if (!ctx->lib->clang_Cursor_isNull(ref))
                ctx->markCursor(ref);

            if (ctx->lib->clang_isDeclaration(kind) != 0)
                ctx->markCursor(ctx->lib->clang_getCanonicalCursor(cursor));

            const CXType type = ctx->lib->clang_getCursorType(cursor);
            if (type.kind != CXType_Invalid)
                ctx->markType(type);

            return CXChildVisit_Recurse;
        },
        &walkCtx);

    // 3. Compute transitive closures for the TU and each direct include.
    const auto allIncluded = computeTransitiveClosure(mainKey, edges);
    report.directIncludeCount = directIncludes.size();
    for (const std::string& k : allIncluded) {
        if (k == mainKey)
            continue;
        ++report.transitiveFileCount;
        if (auto it = fileMeta.find(k); it != fileMeta.end())
            report.transitiveBytes += it->second.bytes;
    }

    std::vector<std::unordered_set<std::string>> directClosures;
    directClosures.reserve(directIncludes.size());
    std::unordered_map<std::string, std::size_t> reachCount;
    for (const DirectInclude& inc : directIncludes) {
        auto closure = computeTransitiveClosure(inc.key, edges);
        for (const std::string& f : closure)
            ++reachCount[f];
        directClosures.push_back(std::move(closure));
    }

    // Also check known implementation-header ownership even when #pragma once skipped an edge (e.g.
    // <cstdint> -> stdint.h, <string_view> -> xstring, <windows.h> -> fileapi.h).
    auto headerOwnsReferenced = [&](const std::string& headerKey,
                                    const std::unordered_set<std::string>* exclusiveCheckClosure) -> bool {
        if (referencedFiles.contains(headerKey))
            return true;
        for (const std::string& ref : referencedFiles) {
            if (isImplementationChildOf(headerKey, ref, false))
                return true;
        }
        // Direct implementation children of headerKey (e.g. libstdc++ <vector> ->
        // bits/stl_vector.h).
        if (auto edgeIt = edges.find(headerKey); edgeIt != edges.end()) {
            for (const std::string& child : edgeIt->second) {
                if (isImplementationChildOf(headerKey, child, true) && referencedFiles.contains(child))
                    return true;
                if (isImplementationChildOf(headerKey, child, true)) {
                    if (auto grandIt = edges.find(child); grandIt != edges.end()) {
                        for (const std::string& grand : grandIt->second) {
                            if (isImplementationChildOf(headerKey, grand, true) && referencedFiles.contains(grand))
                                return true;
                        }
                    }
                }
            }
        }
        // Any file reachable exclusively through this direct include (e.g. umbrella project
        // headers).
        if (exclusiveCheckClosure) {
            for (const std::string& f : *exclusiveCheckClosure) {
                if (reachCount[f] == 1 && referencedFiles.contains(f))
                    return true;
            }
        }
        return false;
    };

    for (std::size_t i = 0; i < directIncludes.size(); ++i) {
        const DirectInclude& inc = directIncludes[i];
        if (inc.keepPragma)
            continue;
        if (!headerOwnsReferenced(inc.key, &directClosures[i])) {
            std::uint64_t bytes = 0;
            for (const std::string& f : directClosures[i]) {
                if (auto it = fileMeta.find(f); it != fileMeta.end())
                    bytes += it->second.bytes;
            }
            report.unused.push_back(UnitHeaderReport::UnusedFinding{
                inc.spelling, inc.resolvedPath, directClosures[i].size(), bytes, inc.line, inc.isSystem });
        }
    }

    // 4. Heavy header blast-radius records for this TU.
    for (const std::string& k : allIncluded) {
        if (k == mainKey)
            continue;
        std::string matchedName;
        if (!matchesHeavyHeader(k, heavyWatchlist, matchedName))
            continue;
        const auto closure = computeTransitiveClosure(k, edges);
        std::uint64_t bytes = 0;
        for (const std::string& f : closure) {
            if (auto it = fileMeta.find(f); it != fileMeta.end())
                bytes += it->second.bytes;
        }
        const bool isRef = headerOwnsReferenced(k, nullptr);
        const auto metaIt = fileMeta.find(k);
        auto& entry = report.heavyHeaders[matchedName];
        if (entry.name.empty()) {
            entry.name = matchedName;
            entry.resolvedPath = metaIt != fileMeta.end() ? metaIt->second.resolvedPath : k;
            entry.isSystem = metaIt != fileMeta.end() ? metaIt->second.isSystem : true;
        }
        entry.referenced = entry.referenced || isRef;
        entry.transitiveFiles = std::max(entry.transitiveFiles, closure.size());
        entry.transitiveBytes = std::max(entry.transitiveBytes, bytes);
        if (auto viaIt = heavyViaInUnit.find(k); viaIt != heavyViaInUnit.end()) {
            for (const auto& via : viaIt->second) {
                if (std::find(entry.viaProjectHeaders.begin(), entry.viaProjectHeaders.end(), via) ==
                    entry.viaProjectHeaders.end())
                    entry.viaProjectHeaders.push_back(via);
            }
        }
    }
}

struct UnusedIncludeEntry {
    std::string unit;
    std::string spelling;
    std::string resolvedPath;
    std::size_t transitiveFiles = 0;
    std::uint64_t transitiveBytes = 0;
    unsigned line = 0;
    bool isSystem = false;
};

struct HeavyViaSummary {
    std::string header;
    unsigned line = 0;
    std::size_t units = 0;
};

struct HeavyHeaderSummary {
    std::string header;
    std::string resolvedPath;
    bool isSystem = true;
    std::size_t includedByUnits = 0;
    std::size_t referencedByUnits = 0;
    std::size_t wastedUnits = 0;
    std::size_t transitiveFiles = 0;
    std::uint64_t transitiveBytes = 0;
    std::uint64_t blastRadiusBytes = 0;
    std::vector<HeavyViaSummary> viaProjectHeaders;
};

struct UnitWeightSummary {
    std::string unit;
    std::size_t directIncludes = 0;
    std::size_t transitiveFiles = 0;
    std::uint64_t transitiveBytes = 0;
    std::size_t unusedDirectIncludes = 0;
};

struct HeadersAnalysis {
    std::size_t unitsAnalyzed = 0;
    std::size_t directIncludesChecked = 0;
    std::vector<UnusedIncludeEntry> unusedIncludes;
    std::vector<HeavyHeaderSummary> heavyHeaders;
    std::vector<UnitWeightSummary> heaviestUnits;
};

HeadersAnalysis aggregateHeaderReports(const std::vector<UnitHeaderReport>& unitReports)
{
    HeadersAnalysis out;
    out.unitsAnalyzed = unitReports.size();

    struct HeavyAccum {
        std::string header;
        std::string resolvedPath;
        bool isSystem = true;
        std::size_t includedByUnits = 0;
        std::size_t referencedByUnits = 0;
        std::size_t transitiveFiles = 0;
        std::uint64_t transitiveBytes = 0;
        std::map<std::pair<std::string, unsigned>, std::size_t> viaCounts;
    };
    std::map<std::string, HeavyAccum> heavyMap;

    for (const UnitHeaderReport& rep : unitReports) {
        out.directIncludesChecked += rep.directIncludeCount;
        for (const auto& u : rep.unused) {
            out.unusedIncludes.push_back(UnusedIncludeEntry{
                rep.unitFile, u.spelling, u.resolvedPath, u.transitiveFiles, u.transitiveBytes, u.line, u.isSystem });
        }
        out.heaviestUnits.push_back(UnitWeightSummary{
            rep.unitFile, rep.directIncludeCount, rep.transitiveFileCount, rep.transitiveBytes, rep.unused.size() });
        for (const auto& [name, h] : rep.heavyHeaders) {
            auto& acc = heavyMap[name];
            if (acc.header.empty()) {
                acc.header = name;
                acc.resolvedPath = h.resolvedPath;
                acc.isSystem = h.isSystem;
            }
            ++acc.includedByUnits;
            if (h.referenced)
                ++acc.referencedByUnits;
            acc.transitiveFiles = std::max(acc.transitiveFiles, h.transitiveFiles);
            acc.transitiveBytes = std::max(acc.transitiveBytes, h.transitiveBytes);
            for (const auto& via : h.viaProjectHeaders)
                ++acc.viaCounts[via];
        }
    }

    std::sort(out.unusedIncludes.begin(), out.unusedIncludes.end(),
              [](const UnusedIncludeEntry& a, const UnusedIncludeEntry& b) {
                  if (a.transitiveBytes != b.transitiveBytes)
                      return a.transitiveBytes > b.transitiveBytes;
                  if (a.unit != b.unit)
                      return a.unit < b.unit;
                  return a.line < b.line;
              });

    for (auto& [name, acc] : heavyMap) {
        (void)name;
        HeavyHeaderSummary s;
        s.header = acc.header;
        s.resolvedPath = acc.resolvedPath;
        s.isSystem = acc.isSystem;
        s.includedByUnits = acc.includedByUnits;
        s.referencedByUnits = acc.referencedByUnits;
        s.wastedUnits = acc.includedByUnits >= acc.referencedByUnits ? (acc.includedByUnits - acc.referencedByUnits) : 0;
        s.transitiveFiles = acc.transitiveFiles;
        s.transitiveBytes = acc.transitiveBytes;
        s.blastRadiusBytes = acc.transitiveBytes * acc.includedByUnits;
        for (const auto& [viaKey, count] : acc.viaCounts)
            s.viaProjectHeaders.push_back(HeavyViaSummary{ viaKey.first, viaKey.second, count });
        std::sort(s.viaProjectHeaders.begin(), s.viaProjectHeaders.end(),
                  [](const HeavyViaSummary& a, const HeavyViaSummary& b) {
                      if (a.units != b.units)
                          return a.units > b.units;
                      if (a.header != b.header)
                          return a.header < b.header;
                      return a.line < b.line;
                  });
        out.heavyHeaders.push_back(std::move(s));
    }
    std::sort(out.heavyHeaders.begin(), out.heavyHeaders.end(),
              [](const HeavyHeaderSummary& a, const HeavyHeaderSummary& b) {
                  if (a.wastedUnits != b.wastedUnits)
                      return a.wastedUnits > b.wastedUnits;
                  if (a.blastRadiusBytes != b.blastRadiusBytes)
                      return a.blastRadiusBytes > b.blastRadiusBytes;
                  return a.header < b.header;
              });

    std::sort(out.heaviestUnits.begin(), out.heaviestUnits.end(),
              [](const UnitWeightSummary& a, const UnitWeightSummary& b) {
                  if (a.transitiveBytes != b.transitiveBytes)
                      return a.transitiveBytes > b.transitiveBytes;
                  return a.unit < b.unit;
              });
    return out;
}

std::string formatBytesShort(std::uint64_t bytes)
{
    std::ostringstream s;
    if (bytes >= 1024ULL * 1024ULL)
        s << std::fixed << std::setprecision(1) << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << " MB";
    else if (bytes >= 1024ULL)
        s << std::fixed << std::setprecision(0) << (static_cast<double>(bytes) / 1024.0) << " KB";
    else
        s << bytes << " B";
    return s.str();
}

void writeHeadersJson(Sink out, const HeadersAnalysis& analysis)
{
    JsonWriter json;
    json.beginObject()
        .key("tool")
        .string("headers")
        .key("unitsAnalyzed")
        .integer(analysis.unitsAnalyzed)
        .key("directIncludesChecked")
        .integer(analysis.directIncludesChecked)
        .key("unusedIncludeCount")
        .integer(analysis.unusedIncludes.size())
        .key("heavyHeaderCount")
        .integer(analysis.heavyHeaders.size())
        .key("unusedIncludes")
        .beginArray();
    for (const UnusedIncludeEntry& u : analysis.unusedIncludes) {
        json.beginObject()
            .key("unit")
            .string(u.unit)
            .key("line")
            .integer(u.line)
            .key("spelling")
            .string(u.spelling)
            .key("resolvedPath")
            .string(u.resolvedPath)
            .key("system")
            .boolean(u.isSystem)
            .key("transitiveFiles")
            .integer(u.transitiveFiles)
            .key("transitiveBytes")
            .integer(u.transitiveBytes)
            .endObject();
    }
    json.endArray().key("heavyHeaders").beginArray();
    for (const HeavyHeaderSummary& h : analysis.heavyHeaders) {
        json.beginObject()
            .key("header")
            .string(h.header)
            .key("resolvedPath")
            .string(h.resolvedPath)
            .key("system")
            .boolean(h.isSystem)
            .key("includedByUnits")
            .integer(h.includedByUnits)
            .key("referencedByUnits")
            .integer(h.referencedByUnits)
            .key("wastedUnits")
            .integer(h.wastedUnits)
            .key("transitiveFiles")
            .integer(h.transitiveFiles)
            .key("transitiveBytes")
            .integer(h.transitiveBytes)
            .key("blastRadiusBytes")
            .integer(h.blastRadiusBytes)
            .key("viaProjectHeaders")
            .beginArray();
        for (const HeavyViaSummary& v : h.viaProjectHeaders) {
            json.beginObject()
                .key("header")
                .string(v.header)
                .key("line")
                .integer(v.line)
                .key("units")
                .integer(v.units)
                .endObject();
        }
        json.endArray().endObject();
    }
    json.endArray().key("heaviestUnits").beginArray();
    for (const UnitWeightSummary& u : analysis.heaviestUnits) {
        json.beginObject()
            .key("unit")
            .string(u.unit)
            .key("directIncludes")
            .integer(u.directIncludes)
            .key("transitiveFiles")
            .integer(u.transitiveFiles)
            .key("transitiveBytes")
            .integer(u.transitiveBytes)
            .key("unusedDirectIncludes")
            .integer(u.unusedDirectIncludes)
            .endObject();
    }
    json.endArray().endObject();
    say(out, json.text() + "\n");
}

void writeHeadersText(Sink out, const HeadersAnalysis& analysis, std::size_t top)
{
    std::ostringstream text;
    text << "forge headers: " << analysis.unitsAnalyzed << " unit" << (analysis.unitsAnalyzed == 1 ? "" : "s") << ", "
         << analysis.directIncludesChecked << " direct #includes, " << analysis.unusedIncludes.size()
         << " possibly unused, " << analysis.heavyHeaders.size() << " heavy headers tracked (advisory)\n";

    if (!analysis.unusedIncludes.empty()) {
        text << "\nPossibly unused direct #includes (" << analysis.unusedIncludes.size() << "):\n";
        const std::size_t limit = std::min(top, analysis.unusedIncludes.size());
        for (std::size_t i = 0; i < limit; ++i) {
            const UnusedIncludeEntry& u = analysis.unusedIncludes[i];
            text << "  " << u.unit << ":" << u.line << "  " << u.spelling << "  (+" << u.transitiveFiles << " file"
                 << (u.transitiveFiles == 1 ? "" : "s") << ", " << formatBytesShort(u.transitiveBytes) << ")\n";
        }
        if (analysis.unusedIncludes.size() > limit)
            text << "  ... " << (analysis.unusedIncludes.size() - limit) << " more (pass --top N)\n";
    } else {
        text << "\nNo unused direct #includes flagged.\n";
    }

    if (!analysis.heavyHeaders.empty()) {
        text << "\nHeavy header blast-radius (" << analysis.heavyHeaders.size() << "):\n";
        text << "  Header               Units   Used  Wasted   Files   Size    Blast    Via project headers\n";
        const std::size_t limit = std::min(top, analysis.heavyHeaders.size());
        for (std::size_t i = 0; i < limit; ++i) {
            const HeavyHeaderSummary& h = analysis.heavyHeaders[i];
            const std::string unitFrac =
                std::to_string(h.includedByUnits) + "/" + std::to_string(analysis.unitsAnalyzed);
            text << "  " << std::left << std::setw(20) << h.header << std::right << std::setw(6) << unitFrac
                 << std::setw(7) << h.referencedByUnits << std::setw(8) << h.wastedUnits << std::setw(8)
                 << h.transitiveFiles << std::setw(8) << formatBytesShort(h.transitiveBytes) << std::setw(9)
                 << formatBytesShort(h.blastRadiusBytes) << "  ";
            if (h.viaProjectHeaders.empty()) {
                text << "(direct)";
            } else {
                const std::size_t viaLimit = std::min<std::size_t>(3, h.viaProjectHeaders.size());
                for (std::size_t j = 0; j < viaLimit; ++j) {
                    if (j)
                        text << ", ";
                    text << h.viaProjectHeaders[j].header << ":" << h.viaProjectHeaders[j].line << " ("
                         << h.viaProjectHeaders[j].units << ")";
                }
            }
            text << "\n";
        }
    }

    if (!analysis.heaviestUnits.empty()) {
        text << "\nHeaviest translation units:\n";
        text << "  Unit                                    Direct   Files      Size  Unused\n";
        const std::size_t limit = std::min(top, analysis.heaviestUnits.size());
        for (std::size_t i = 0; i < limit; ++i) {
            const UnitWeightSummary& u = analysis.heaviestUnits[i];
            text << "  " << std::left << std::setw(40) << u.unit << std::right << std::setw(6) << u.directIncludes
                 << std::setw(8) << u.transitiveFiles << std::setw(10) << formatBytesShort(u.transitiveBytes)
                 << std::setw(8) << u.unusedDirectIncludes << "\n";
        }
    }

    say(out, text.str());
}

int headersFailure(Sink err, std::string_view message)
{
    std::string output = "forge headers: ";
    for (std::size_t i = 0; i < message.size(); ++i) {
        output += message[i];
        if (message[i] == '\n' && i + 1 < message.size())
            output += "forge headers: ";
    }
    output += '\n';
    say(err, output);
    return 2;
}

} // namespace

int headersCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto parsed = parseHeadersArgs(args);
    if (!parsed)
        return headersFailure(err, parsed.error());
    const HeadersOptions& opts = *parsed;
    if (opts.help) {
        sayHelp(out, headersHelp());
        return 0;
    }

    auto position = compileTargetPosition(opts.targets);
    if (!position)
        return headersFailure(err, position.error());
    auto database = readDatabaseUnits(position->root);
    if (!database)
        return headersFailure(err, database.error());
    auto selected = selectCompileUnits(*database, *position, opts.targets, "forge headers", err);
    if (!selected)
        return headersFailure(err, selected.error());

    const std::size_t jobs = std::max<std::size_t>(
        1, std::min(opts.jobs == 0 ? std::thread::hardware_concurrency() : opts.jobs,
                    selected->empty() ? std::size_t{ 1 } : selected->size()));
    say(err, "forge headers: analyzing " + std::to_string(selected->size()) + " translation unit" +
                 (selected->size() == 1 ? "" : "s") + " with " + std::to_string(jobs) + " job" +
                 (jobs == 1 ? "" : "s") + "\n");
    if (selected->empty()) {
        HeadersAnalysis empty;
        opts.text ? writeHeadersText(out, empty, opts.top) : writeHeadersJson(out, empty);
        return 0;
    }

    const std::string libraryPath = libClangPath(toolchainCacheRoot());
    if (libraryPath.empty())
        return headersFailure(err, "toolchain cache environment variable is unset; bash toolkit/fetchLlvm.sh puts LLVM " +
                                       std::string(clangFormatVersion) + " in the toolchain cache");
    auto library = loadHeadersLibClang(libraryPath, clangFormatVersion);
    if (!library)
        return headersFailure(err, library.error());

    const auto watchlist = buildHeavyWatchlist(opts.extraHeavy);
    std::vector<const DatabaseUnit*> unitPointers(*selected);
    std::vector<UnitHeaderReport> reports(unitPointers.size());
    std::atomic<std::size_t> next{ 0 };
    std::vector<std::thread> threads;
    threads.reserve(jobs);
    for (std::size_t worker = 0; worker < jobs; ++worker) {
        threads.emplace_back([&] {
            CXIndex index = (*library)->clang_createIndex(0, 0);
            for (;;) {
                const std::size_t current = next.fetch_add(1, std::memory_order_relaxed);
                if (current >= unitPointers.size())
                    break;
                analyzeHeaderUnit(**library, index, *unitPointers[current], position->root, watchlist,
                                  reports[current]);
            }
            (*library)->clang_disposeIndex(index);
        });
    }
    for (std::thread& thread : threads)
        thread.join();

    for (const UnitHeaderReport& rep : reports) {
        if (!rep.error.empty())
            return headersFailure(err, rep.error);
    }

    const HeadersAnalysis analysis = aggregateHeaderReports(reports);
    opts.text ? writeHeadersText(out, analysis, opts.top) : writeHeadersJson(out, analysis);
    return 0;
}

#ifdef FORGE_TESTS
namespace {

struct HeadersSinkBuffer {
    std::string text;
    static void write(void* context, std::string_view value)
    {
        static_cast<HeadersSinkBuffer*>(context)->text += value;
    }
    Sink sink() { return Sink{ this, &HeadersSinkBuffer::write }; }
};

void writeHeadersTestFile(const std::filesystem::path& path, std::string_view content)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string jsonEscapeHeaders(std::string_view raw)
{
    JsonWriter w;
    w.string(raw);
    return w.text();
}

} // namespace

int runHeadersTests()
{
    int checks = 0;
    int failures = 0;
    auto check = [&](bool ok, const char* expr, int line) {
        ++checks;
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "headers test failed at line %d: %s\n", line, expr);
        }
    };
#define CHECK_HEADERS(expr) check(static_cast<bool>(expr), #expr, __LINE__)

    // 1. CLI argument parsing.
    {
        auto help = parseHeadersArgs(std::array<std::string_view, 1>{ "--help" });
        CHECK_HEADERS(help && help->help);

        auto parsed = parseHeadersArgs(std::array<std::string_view, 8>{
            "--changed", "--top", "15", "--jobs", "2", "--heavy", "custom/heavy.h", "--text" });
        CHECK_HEADERS(parsed && parsed->targets.changed && parsed->top == 15 && parsed->jobs == 2 &&
                      parsed->text && parsed->extraHeavy.size() == 1 && parsed->extraHeavy[0] == "custom/heavy.h");

        auto conflict = parseHeadersArgs(std::array<std::string_view, 2>{ "--all", "--changed" });
        CHECK_HEADERS(!conflict);

        auto badTop = parseHeadersArgs(std::array<std::string_view, 2>{ "--top", "0" });
        CHECK_HEADERS(!badTop);

        auto unknown = parseHeadersArgs(std::array<std::string_view, 1>{ "--bogus" });
        CHECK_HEADERS(!unknown);
    }

    // 2. Implementation-child and heavy-header watchlist rules.
    {
        CHECK_HEADERS(isImplementationChildOf("include/cstdint", "include/stdint.h"));
        CHECK_HEADERS(isImplementationChildOf("include/filesystem", "include/xfilesystem_abi.h"));
        CHECK_HEADERS(isImplementationChildOf("include/string_view", "include/xstring"));
        CHECK_HEADERS(isImplementationChildOf("um/windows.h", "um/fileapi.h"));
        CHECK_HEADERS(isImplementationChildOf("/usr/include/c++/13/vector", "/usr/include/c++/13/bits/stl_vector.h", true));
        CHECK_HEADERS(!isImplementationChildOf("include/filesystem", "include/vector"));

        const std::vector<std::string> extra{ "<my/heavy.hpp>" };
        const auto watch = buildHeavyWatchlist(extra);
        std::string matched;
        CHECK_HEADERS(matchesHeavyHeader("/usr/include/c++/13/filesystem", watch, matched) && matched == "filesystem");
        CHECK_HEADERS(matchesHeavyHeader("C:/proj/deps/my/heavy.hpp", watch, matched) && matched == "my/heavy.hpp");
        CHECK_HEADERS(!matchesHeavyHeader("C:/proj/src/small.h", watch, matched));
    }

    // 3. Help text output via headersCommand.
    {
        HeadersSinkBuffer out, err;
        const std::array<std::string_view, 1> args{ "--help" };
        CHECK_HEADERS(headersCommand(args, out.sink(), err.sink()) == 0);
        CHECK_HEADERS(err.text.empty());
        CHECK_HEADERS(out.text.find("usage: forge headers") != std::string::npos);
        CHECK_HEADERS(out.text.find("--heavy") != std::string::npos);
    }

    // 4. End-to-end libclang test with temp compile_commands.json:
    //    - flags unused.h in a.cpp
    //    - preserves used.h, macro.h, and keep.h (via pragma) in a.cpp
    //    - flags heavy_dep.h blast radius via common.h across a.cpp (unused) and b.cpp (used)
    {
        const std::string libraryPath = libClangPath(toolchainCacheRoot());
        if (!libraryPath.empty()) {
            namespace fs = std::filesystem;
            const fs::path tmpDir =
                fs::temp_directory_path() / ("forge-headers-test-" + std::to_string(std::hash<std::string>{}(__FILE__) ^
                                                                                    static_cast<std::size_t>(std::time(nullptr))));
            std::error_code ec;
            fs::remove_all(tmpDir, ec);
            fs::create_directories(tmpDir, ec);

            writeHeadersTestFile(tmpDir / "heavy_dep.h",
                                 "#pragma once\n"
                                 "struct HeavyWidget { int payload[16]; };\n"
                                 "inline int heavyCompute(int x) { return x * 3; }\n");
            writeHeadersTestFile(tmpDir / "common.h",
                                 "#pragma once\n"
                                 "#include \"heavy_dep.h\"\n"
                                 "inline int commonBase(int x) { return x + 1; }\n");
            writeHeadersTestFile(tmpDir / "used.h",
                                 "#pragma once\n"
                                 "int usedHelper(int x);\n");
            writeHeadersTestFile(tmpDir / "macro.h",
                                 "#pragma once\n"
                                 "#define FORGE_TEST_MAGIC 7\n");
            writeHeadersTestFile(tmpDir / "unused.h",
                                 "#pragma once\n"
                                 "int neverReferencedHelper(int x);\n");
            writeHeadersTestFile(tmpDir / "kept.h",
                                 "#pragma once\n"
                                 "int keptByPragma(int x);\n");

            writeHeadersTestFile(tmpDir / "a.cpp",
                                 "#include \"common.h\"\n"
                                 "#include \"used.h\"\n"
                                 "#include \"macro.h\"\n"
                                 "#include \"unused.h\"\n"
                                 "#include \"kept.h\" // forge-headers: keep\n"
                                 "int usedHelper(int x) { return commonBase(x) + FORGE_TEST_MAGIC; }\n");
            writeHeadersTestFile(tmpDir / "b.cpp",
                                 "#include \"common.h\"\n"
                                 "int runHeavy(int x) { return heavyCompute(x); }\n");

            const std::string dirUtf8 = slashes(pathToUtf8(tmpDir));
            const std::string cc =
                "[\n"
                "  {\"directory\": " +
                jsonEscapeHeaders(dirUtf8) +
                ", \"file\": \"a.cpp\", \"arguments\": [\"clang++\", \"-std=c++23\", \"-c\", \"a.cpp\"]},\n"
                "  {\"directory\": " +
                jsonEscapeHeaders(dirUtf8) +
                ", \"file\": \"b.cpp\", \"arguments\": [\"clang++\", \"-std=c++23\", \"-c\", \"b.cpp\"]}\n"
                "]\n";
            writeHeadersTestFile(tmpDir / "compile_commands.json", cc);

            const fs::path prevCwd = fs::current_path(ec);
            fs::current_path(tmpDir, ec);
            {
                HeadersSinkBuffer out, err;
                const std::array<std::string_view, 5> args{ "--all", "--jobs", "1", "--heavy", "heavy_dep.h" };
                const int rc = headersCommand(args, out.sink(), err.sink());
                CHECK_HEADERS(rc == 0);
                CHECK_HEADERS(out.text.find("\"tool\":\"headers\"") != std::string::npos);
                CHECK_HEADERS(out.text.find("\"unitsAnalyzed\":2") != std::string::npos);
                CHECK_HEADERS(out.text.find("\"unusedIncludeCount\":1") != std::string::npos);
                CHECK_HEADERS(out.text.find("\"spelling\":\"\\\"unused.h\\\"\"") != std::string::npos);
                CHECK_HEADERS(out.text.find("used.h") == std::string::npos ||
                              out.text.find("\"spelling\":\"\\\"used.h\\\"\"") == std::string::npos);
                CHECK_HEADERS(out.text.find("\"spelling\":\"\\\"macro.h\\\"\"") == std::string::npos);
                CHECK_HEADERS(out.text.find("\"spelling\":\"\\\"kept.h\\\"\"") == std::string::npos);
                CHECK_HEADERS(out.text.find("\"header\":\"heavy_dep.h\"") != std::string::npos);
                CHECK_HEADERS(out.text.find("\"includedByUnits\":2") != std::string::npos);
                CHECK_HEADERS(out.text.find("\"referencedByUnits\":1") != std::string::npos);
                CHECK_HEADERS(out.text.find("\"wastedUnits\":1") != std::string::npos);
                CHECK_HEADERS(out.text.find("\"header\":\"common.h\"") != std::string::npos);

                HeadersSinkBuffer textOut, textErr;
                const std::array<std::string_view, 6> textArgs{
                    "--all", "--jobs", "1", "--heavy", "heavy_dep.h", "--text"
                };
                CHECK_HEADERS(headersCommand(textArgs, textOut.sink(), textErr.sink()) == 0);
                CHECK_HEADERS(textOut.text.find("Possibly unused direct #includes (1):") != std::string::npos);
                CHECK_HEADERS(textOut.text.find("unused.h") != std::string::npos);
                CHECK_HEADERS(textOut.text.find("Heavy header blast-radius") != std::string::npos);
                CHECK_HEADERS(textOut.text.find("heavy_dep.h") != std::string::npos);
                CHECK_HEADERS(textOut.text.find("common.h:2") != std::string::npos);
            }
            fs::current_path(prevCwd, ec);
            fs::remove_all(tmpDir, ec);
        }
    }

#undef CHECK_HEADERS
    std::fprintf(stderr, "headers: %d checks, %d failures\n", checks, failures);
    return failures;
}
#endif
