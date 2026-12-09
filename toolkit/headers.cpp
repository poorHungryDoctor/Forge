// forge headers: audit C/C++ unused direct #includes and heavy header blast-radius via libclang.
#include "forge.h"

#include "libclang.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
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
           "                     [--top <N>] [-j|--jobs <N>] [--heavy <name>...] [--text]\n"
           "\n"
           "Audit C/C++ header weight, heavy-header blast radius, and possibly unused direct\n"
           "#include directives using libclang " +
           std::string(clangFormatVersion) +
           ". Findings are read-only and advisory.\n"
           "\n"
           "  --all            Analyze all units in compile_commands.json (default).\n"
           "  --changed        Analyze units changed from HEAD plus untracked units.\n"
           "  --base <rev>     Analyze units changed between the merge base and HEAD.\n"
           "  <path>...        Analyze specific source files relative to the working\n"
           "                   directory.\n"
           "  --top <N>        Max rows per section in --text output (1..1000, default 20).\n"
           "  -j, --jobs <N>   Parse worker count (default: available hardware threads).\n"
           "  --heavy <name>   Add a header name to the heavy blast-radius watchlist\n"
           "                   (repeatable).\n"
           "  --compile-commands <p>\n"
           "                   Explicit compile_commands.json path or build directory.\n"
           "  --text           Show a human-readable summary instead of compact JSON.\n"
           "  -h, --help       Show this help.\n"
           "\n"
           "To suppress an advisory unused-include report for an #include line, add\n"
           "    `// IWYU pragma: keep` or `// forge-headers: keep` on that line.\n"
           "Needs compile_commands.json at the repository root (or working directory\n"
           "outside Git) and libclang " +
           std::string(clangFormatVersion) +
           " in the toolchain cache (bash\n"
           "toolkit/fetchLlvm.sh).\n"
           "A unit that fails to parse is named on stderr and in JSON `failed`; the rest\n"
           "still run.\n"
           "Exit 0 on complete analysis, 2 on bad arguments or when any unit failed to\n"
           "parse.\n";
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
        } else if (auto jobs = parseJobsOption(args, i)) {
            if (!*jobs || **jobs > 1024)
                return std::unexpected(std::string(arg.substr(0, arg.find('='))) + " requires an integer in 1..1024");
            opts.jobs = **jobs;
        } else if (arg == "--heavy") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--heavy requires a header name");
            opts.extraHeavy.emplace_back(args[++i]);
        } else if (arg.starts_with("--heavy=")) {
            const std::string_view val = arg.substr(8);
            if (val.empty())
                return std::unexpected("--heavy requires a header name");
            opts.extraHeavy.emplace_back(val);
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

constexpr std::size_t noIndex = std::numeric_limits<std::size_t>::max();

// A place in a file: the 1-based line and column of libclang's expansion location, so code a macro
// produces sits where the macro is used.
struct Position {
    unsigned line = 0;
    unsigned column = 0;
    auto operator<=>(const Position&) const = default;
};

// What one unit includes and uses, from its one parse (README "forge headers").
//
// Directives come from libclang's detailed preprocessing record, which lists every #include the
// preprocessor met, in translation order, including one whose file an include guard or #pragma once
// then skipped. clang_getInclusions lists each time the parse entered a file, in the order it did,
// with the #include that entered it. Pairing the two tells an entered #include from a skipped one
// and places each in the entry of its file that holds it.
//
// Uses come from the record's macro expansions and one walk of every cursor: each names an entity,
// a declared name, and says whether it needs the entity's definition or a declaration suffices.
struct UnitModel {
    // A file the unit names; files[0] is the unit's own file.
    struct File {
        std::string key;  // normalizeHeaderKey(path): the file's identity across units
        std::string path; // as libclang names it, '/' separators
        std::string rel;  // relative to the repository root; empty outside it
        std::uint64_t bytes = 0;
        std::vector<std::size_t> entries;   // the times the parse entered it, in order
        std::vector<std::size_t> instances; // the #includes met that name it, in order
    };
    // An #include line, held once however many times its file was entered.
    struct Directive {
        std::size_t from = 0;
        std::size_t to = 0;
        unsigned line = 0;
    };
    // An #include as the parse met it: once in each entry of the file holding it.
    struct Instance {
        std::size_t directive = 0;
        std::size_t entry = 0;
        std::size_t child = noIndex; // the entry it began; noIndex when its file was skipped
    };
    // One time the parse entered a file; entries[0] is the unit's own file. Its #includes cut it
    // into slots: slot k holds what comes after its k-th #include and before the next.
    struct Entry {
        std::size_t file = 0;
        std::size_t parent = noIndex;
        std::size_t instance = noIndex;     // the instance that began it
        std::vector<std::size_t> instances; // the instances met in it, in order
    };
    // A declared name: a canonical declaration, or a macro name. A member other than a nested class
    // or enum is none: using one is a complete use of its class, whose definition declares it.
    struct Entity {
        std::string name;
        std::vector<std::size_t> places; // its declarations, a macro's #defines
        bool record = false;             // a class, struct or union
    };
    // A declaration of an entity in slot `slot` of entry `entry`. definition: it defines the
    // entity.
    struct Place {
        std::size_t entity = 0;
        std::size_t entry = 0;
        std::size_t slot = 0;
        Position at;
        bool definition = false;
    };
    // A name the code in slot `slot` of entry `entry` refers to, first at `at`. complete: it needs
    // the entity's definition (a complete type, a macro's #define), not only a declaration.
    struct Use {
        std::size_t entity = 0;
        std::size_t entry = 0;
        std::size_t slot = 0;
        Position at;
        bool complete = false;
    };
    std::vector<File> files;
    std::vector<Directive> directives;
    std::vector<Instance> instances;
    std::vector<Entry> entries;
    std::vector<Entity> entities;
    std::vector<Place> places;
    std::vector<Use> uses;
    // Why replaying this unit's includes would not be exact; empty when it is.
    std::string problem;
};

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
    UnitModel model;
};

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

// Whether kind declares a class, struct, union or class template: what its members belong to.
bool isClassScopeKind(CXCursorKind kind)
{
    return isRecordKind(kind) || kind == CXCursor_ClassTemplate || kind == CXCursor_ClassTemplatePartialSpecialization;
}

// Whether a declaration of kind outside a class declares a name another file can use.
bool isEntityKind(CXCursorKind kind)
{
    switch (kind) {
    case CXCursor_StructDecl:
    case CXCursor_UnionDecl:
    case CXCursor_ClassDecl:
    case CXCursor_EnumDecl:
    case CXCursor_FunctionDecl:
    case CXCursor_VarDecl:
    case CXCursor_TypedefDecl:
    case CXCursor_Namespace:
    case CXCursor_FunctionTemplate:
    case CXCursor_ClassTemplate:
    case CXCursor_ClassTemplatePartialSpecialization:
    case CXCursor_NamespaceAlias:
    case CXCursor_TypeAliasDecl:
    case CXCursor_TypeAliasTemplateDecl:
    case CXCursor_ConceptDecl:
        return true;
    default:
        return false;
    }
}

// Builds the UnitModel of one parsed unit (the struct's comment says what it holds).
class UnitModelBuilder
{
public:
    // tu: the parsed unit; root: the repository root, for project-relative paths.
    UnitModelBuilder(const LibClangApi& lib, CXTranslationUnit tu, std::string_view root)
        : lib_(lib), tu_(tu), root_(root), entityIndex_(0, CursorHash{ &lib }, CursorEqual{ &lib })
    {
    }

    UnitModel build() &&
    {
        readInclusions();
        if (model_.problem.empty())
            readRecord();
        if (model_.problem.empty())
            checkEntries();
        if (model_.problem.empty())
            readCode();
        return std::move(model_);
    }

private:
    struct CursorHash {
        const LibClangApi* lib;
        std::size_t operator()(const CXCursor& cursor) const { return lib->clang_hashCursor(cursor); }
    };
    struct CursorEqual {
        const LibClangApi* lib;
        bool operator()(const CXCursor& a, const CXCursor& b) const { return lib->clang_equalCursors(a, b) != 0; }
    };
    // Where something is: its entry, the slot of that entry, and the line and column.
    struct Located {
        std::size_t entry = 0;
        std::size_t slot = 0;
        Position at;
    };
    // An entry clang_getInclusions reports, in the order the parse made them: the file entered, the
    // file and line of the #include that entered it, and its depth (0: the unit's own file).
    struct Inclusion {
        std::size_t file = noIndex;
        std::size_t from = noIndex;
        unsigned line = 0;
        unsigned depth = 0;
    };
    // A use's identity: the first use of each is kept.
    struct UseKey {
        std::size_t entity, entry, slot;
        bool complete;
        bool operator==(const UseKey&) const = default;
    };
    struct UseKeyHash {
        std::size_t operator()(const UseKey& key) const
        {
            std::size_t hash = key.entity * 0x9E3779B97F4A7C15ULL;
            hash ^= key.entry + 0x9E3779B97F4A7C15ULL + (hash << 6) + (hash >> 2);
            hash ^= key.slot + 0x9E3779B97F4A7C15ULL + (hash << 6) + (hash >> 2);
            return hash ^ static_cast<std::size_t>(key.complete);
        }
    };

    void fail(std::string why)
    {
        if (model_.problem.empty())
            model_.problem = std::move(why);
    }

    std::size_t fileOf(CXFile handle)
    {
        if (handle == nullptr)
            return noIndex;
        if (auto it = byHandle_.find(handle); it != byHandle_.end())
            return it->second;
        std::string path = slashes(cxFileName(lib_, handle, false));
        std::string key = normalizeHeaderKey(path);
        auto [it, added] = byKey_.emplace(key, model_.files.size());
        if (added) {
            UnitModel::File file;
            if (auto rel = compilePathUnderRoot(path, root_))
                file.rel = normalizeRelPath(*rel);
            std::error_code ec;
            const auto size = std::filesystem::file_size(pathFromUtf8(path), ec);
            file.bytes = ec ? 0 : static_cast<std::uint64_t>(size);
            file.key = std::move(key);
            file.path = std::move(path);
            model_.files.push_back(std::move(file));
        }
        byHandle_.emplace(handle, it->second);
        return it->second;
    }

    void readInclusions()
    {
        auto collect = [&](CXFile included, CXSourceLocation* stack, unsigned depth) {
            Inclusion inclusion{ fileOf(included), noIndex, 0, depth };
            if (depth > 0) {
                CXFile from = nullptr;
                lib_.clang_getExpansionLocation(stack[0], &from, &inclusion.line, nullptr, nullptr);
                inclusion.from = fileOf(from);
            }
            inclusions_.push_back(inclusion);
        };
        lib_.clang_getInclusions(
            tu_,
            [](CXFile included, CXSourceLocation* stack, unsigned depth, CXClientData data) {
                (*static_cast<decltype(collect)*>(data))(included, stack, depth);
            },
            &collect);
        if (inclusions_.empty() || inclusions_[0].depth != 0 || inclusions_[0].file != 0)
            fail("libclang did not report the unit's own file first");
    }

    // The record comes first among the unit cursor's children, in translation order. `open` is the
    // stack of entries the preprocessor is inside; a record entry belongs to the innermost one of
    // its file, in the slot after the #includes met there so far. The record orders entries by
    // place, so a macro naming the file of an #include (`#include HEADER`, as in MSVC's <limits>)
    // comes after the #include but belongs before it, in the file holding it.
    void readRecord()
    {
        model_.entries.push_back({});
        model_.files[0].entries.push_back(0);
        std::vector<std::size_t> open{ 0 };
        std::size_t next = 1;
        std::map<std::pair<std::size_t, unsigned>, std::size_t> directiveAt;
        visitCursorChildren(lib_, lib_.clang_getTranslationUnitCursor(tu_), [&](CXCursor cursor) {
            const CXCursorKind kind = lib_.clang_getCursorKind(cursor);
            if (kind != CXCursor_InclusionDirective && kind != CXCursor_MacroDefinition &&
                kind != CXCursor_MacroExpansion)
                return CXChildVisit_Break;
            CXFile handle = nullptr;
            unsigned line = 0, column = 0;
            lib_.clang_getExpansionLocation(lib_.clang_getCursorLocation(cursor), &handle, &line, &column, nullptr);
            const std::size_t file = fileOf(handle);
            if (file == noIndex) {
                // The compiler's predefined text: macros only, unless the command line forces an
                // include, which the model does not place.
                if (kind == CXCursor_InclusionDirective)
                    fail("an #include forced from the command line");
                return CXChildVisit_Continue;
            }
            std::size_t entry = open.back();
            const auto beganAt = [&](std::size_t e) {
                const UnitModel::Directive& began = model_.directives[model_.instances[model_.entries[e].instance].directive];
                return began.from == file && began.line == line;
            };
            if (kind == CXCursor_MacroExpansion && open.size() > 1 && beganAt(open.back())) {
                entry = model_.entries[open.back()].parent;
            } else {
                while (open.size() > 1 && model_.entries[open.back()].file != file)
                    open.pop_back();
                entry = open.back();
                if (model_.entries[entry].file != file) {
                    fail("the record places a directive in " + model_.files[file].path + ":" + std::to_string(line) +
                         ", which no entry holds open");
                    return CXChildVisit_Break;
                }
            }
            const std::vector<std::size_t>& met = model_.entries[entry].instances;
            const bool onInclude = !met.empty() && model_.directives[model_.instances[met.back()].directive].line == line;
            const Located where{ entry, met.size() - (onInclude ? 1 : 0), { line, column } };
            if (kind == CXCursor_MacroDefinition) {
                const std::size_t entity = macroEntity(takeCxString(lib_, lib_.clang_getCursorSpelling(cursor)));
                addPlace(entity, where, true);
                macroDefinitions_[entity] = model_.places.size() - 1;
                definitionCursors_.emplace(model_.places.size() - 1, cursor);
                return CXChildVisit_Continue;
            }
            if (kind == CXCursor_MacroExpansion) {
                expandMacro(takeCxString(lib_, lib_.clang_getCursorSpelling(cursor)), where);
                return CXChildVisit_Continue;
            }
            const std::size_t target = fileOf(lib_.clang_getIncludedFile(cursor));
            if (target == noIndex) {
                fail("an #include in " + model_.files[file].path + ":" + std::to_string(line) + " names no file");
                return CXChildVisit_Break;
            }
            auto [at, added] = directiveAt.emplace(std::pair{ file, line }, model_.directives.size());
            if (added)
                model_.directives.push_back({ file, target, line });
            const std::size_t instance = model_.instances.size();
            model_.instances.push_back({ at->second, entry, noIndex });
            model_.entries[entry].instances.push_back(instance);
            model_.files[target].instances.push_back(instance);
            if (next < inclusions_.size() && inclusions_[next].from == file && inclusions_[next].line == line) {
                if (inclusions_[next].file != target || inclusions_[next].depth != open.size()) {
                    fail("libclang entered " + model_.files[file].path + ":" + std::to_string(line) +
                         " differently from the record");
                    return CXChildVisit_Break;
                }
                const std::size_t child = model_.entries.size();
                model_.entries.push_back({ target, entry, instance, {} });
                model_.instances[instance].child = child;
                model_.files[target].entries.push_back(child);
                open.push_back(child);
                ++next;
            }
            return CXChildVisit_Continue;
        });
        if (model_.problem.empty() && next != inclusions_.size())
            fail(std::to_string(inclusions_.size() - next) + " file entries match no #include in the record, the first " +
                 model_.files[inclusions_[next].file].path);
    }

    // Replaying an edit predicts where each file is entered: a file guarded by #pragma once or an
    // include guard at the first #include naming it, any other at every one. A file entered some
    // other way breaks that prediction.
    void checkEntries()
    {
        for (std::size_t f = 1; f < model_.files.size(); ++f) {
            const UnitModel::File& file = model_.files[f];
            if (file.entries.empty())
                continue;
            const bool once = file.entries.size() == 1 && !file.instances.empty() &&
                              model_.instances[file.instances[0]].child == file.entries[0];
            if (!once && file.entries.size() != file.instances.size())
                fail(file.path + " was entered at " + std::to_string(file.entries.size()) + " of the " +
                     std::to_string(file.instances.size()) + " #includes naming it: neither the first only nor every one");
        }
        if (!model_.files[0].instances.empty())
            fail("the unit's own file is included");
    }

    // The entity of the macro called name, made on first sight: every #define of a name is a place
    // of one entity.
    std::size_t macroEntity(std::string name)
    {
        auto [it, added] = macroByName_.emplace(name, model_.entities.size());
        if (added) {
            model_.entities.push_back({ std::move(name), {}, false });
            cursors_.push_back(lib_.clang_getNullCursor());
        }
        return it->second;
    }

    // The identifiers in the body of the #define at place, but its parameters: the macros its
    // expansion may expand in turn.
    const std::vector<std::string>& bodyNames(std::size_t place)
    {
        auto [it, added] = bodies_.try_emplace(place);
        if (!added)
            return it->second;
        const auto cursor = definitionCursors_.find(place);
        if (cursor == definitionCursors_.end())
            return it->second;
        CXToken* tokens = nullptr;
        unsigned count = 0;
        lib_.clang_tokenize(tu_, lib_.clang_getCursorExtent(cursor->second), &tokens, &count);
        std::vector<std::string> parameters;
        unsigned i = 1; // tokens[0] is the macro's name
        if (lib_.clang_Cursor_isMacroFunctionLike(cursor->second) != 0) {
            for (++i; i < count; ++i) {
                std::string spelling = takeCxString(lib_, lib_.clang_getTokenSpelling(tu_, tokens[i]));
                if (spelling == ")") {
                    ++i;
                    break;
                }
                if (lib_.clang_getTokenKind(tokens[i]) == CXToken_Identifier)
                    parameters.push_back(std::move(spelling));
            }
        }
        for (; i < count; ++i) {
            if (lib_.clang_getTokenKind(tokens[i]) != CXToken_Identifier)
                continue;
            std::string spelling = takeCxString(lib_, lib_.clang_getTokenSpelling(tu_, tokens[i]));
            if (std::find(parameters.begin(), parameters.end(), spelling) == parameters.end())
                it->second.push_back(std::move(spelling));
        }
        if (tokens != nullptr)
            lib_.clang_disposeTokens(tu_, tokens, count);
        return it->second;
    }

    // Records the expansion of the macro called name at where: a complete use of it and, as
    // libclang records no expansion inside another, of every macro its body names that is defined
    // by then, through their bodies in turn. A name that stringizing or pasting keeps from
    // expanding counts too, which errs toward keeping an #include.
    void expandMacro(const std::string& name, const Located& where)
    {
        std::vector<std::string> pending{ name };
        std::unordered_set<std::size_t> seen;
        while (!pending.empty()) {
            const auto found = macroByName_.find(pending.back());
            pending.pop_back();
            if (found == macroByName_.end() || !seen.insert(found->second).second)
                continue;
            addUse(found->second, where, true);
            if (const auto definition = macroDefinitions_.find(found->second); definition != macroDefinitions_.end())
                for (const std::string& inner : bodyNames(definition->second))
                    pending.push_back(inner);
        }
    }

    // Whether cursor lies in the first entry of file, which the parse entered more than once.
    // libclang encodes a file location as the start of its file entry plus the offset in the file
    // (`int_data`), and the end of a cursor's extent is a file location in the entry holding it,
    // where its start may lie inside a macro's text; clang_getLocationForOffset gives the first
    // entry's start. It scans every entry of the parse, so it runs once per file.
    bool inFirstEntry(CXCursor cursor, std::size_t file, CXFile handle)
    {
        auto [start, added] = firstEntryStart_.try_emplace(file, 0U);
        if (added)
            start->second = lib_.clang_getLocationForOffset(tu_, handle, 0).int_data;
        const CXSourceLocation end = lib_.clang_getRangeEnd(lib_.clang_getCursorExtent(cursor));
        CXFile endFile = nullptr;
        unsigned offset = 0;
        lib_.clang_getExpansionLocation(end, &endFile, nullptr, nullptr, &offset);
        return endFile == handle && end.int_data == start->second + offset;
    }

    // Where cursor's expansion lies, or nothing for the compiler's own text. In a file the parse
    // entered more than once, code in a later entry than the first is counted and skipped.
    std::optional<Located> locate(CXCursor cursor)
    {
        CXFile handle = nullptr;
        unsigned line = 0, column = 0;
        lib_.clang_getExpansionLocation(lib_.clang_getCursorLocation(cursor), &handle, &line, &column, nullptr);
        const std::size_t file = fileOf(handle);
        if (file == noIndex)
            return std::nullopt;
        const std::vector<std::size_t>& entries = model_.files[file].entries;
        if (entries.empty()) {
            fail("code in " + model_.files[file].path + ", which the parse never entered");
            return std::nullopt;
        }
        if (entries.size() > 1 && !inFirstEntry(cursor, file, handle)) {
            if (unplaced_++ == 0)
                unplacedFile_ = file;
            return std::nullopt;
        }
        const std::vector<std::size_t>& met = model_.entries[entries[0]].instances;
        const auto slot = std::partition_point(met.begin(), met.end(), [&](std::size_t instance) {
            return model_.directives[model_.instances[instance].directive].line < line;
        });
        return Located{ entries[0], static_cast<std::size_t>(slot - met.begin()), { line, column } };
    }

    // The entity of cursor's canonical declaration, made on first sight.
    std::size_t entityOf(CXCursor cursor)
    {
        const CXCursor canonical = lib_.clang_getCanonicalCursor(cursor);
        auto [it, added] = entityIndex_.emplace(canonical, model_.entities.size());
        if (added) {
            model_.entities.push_back({ takeCxString(lib_, lib_.clang_getCursorSpelling(canonical)), {}, isRecordKind(lib_.clang_getCursorKind(canonical)) });
            cursors_.push_back(canonical);
        }
        return it->second;
    }

    void addPlace(std::size_t entity, const Located& where, bool definition)
    {
        model_.entities[entity].places.push_back(model_.places.size());
        model_.places.push_back({ entity, where.entry, where.slot, where.at, definition });
        if (definition)
            defined_.insert(entity);
    }

    void addUse(std::size_t entity, const Located& where, bool complete)
    {
        auto [it, added] = useIndex_.emplace(UseKey{ entity, where.entry, where.slot, complete }, model_.uses.size());
        if (added)
            model_.uses.push_back({ entity, where.entry, where.slot, where.at, complete });
        else if (where.at < model_.uses[it->second].at)
            model_.uses[it->second].at = where.at;
    }

    // The entity a reference to cursor names. An instantiation stands for the template or partial
    // specialization it is made from, whose definition it needs; an explicit specialization the
    // code defines stands for itself.
    std::size_t referencedEntity(CXCursor cursor, int depth = 0)
    {
        const CXCursor canonical = lib_.clang_getCanonicalCursor(cursor);
        const auto it = entityIndex_.find(canonical);
        if (it != entityIndex_.end() && defined_.contains(it->second))
            return it->second;
        const CXCursor pattern = lib_.clang_getSpecializedCursorTemplate(canonical);
        if (depth < 8 && lib_.clang_Cursor_isNull(pattern) == 0 && lib_.clang_equalCursors(pattern, canonical) == 0)
            return referencedEntity(pattern, depth + 1);
        return it != entityIndex_.end() ? it->second : entityOf(canonical);
    }

    // Records a use of the declaration target. A function's local is no other file's business; a
    // member is reached through its class, whose definition declares it.
    void useOf(CXCursor target, const Located& where, bool complete, int depth = 0)
    {
        if (lib_.clang_Cursor_isNull(target) != 0 || depth > 16)
            return;
        const CXCursorKind kind = lib_.clang_getCursorKind(target);
        if (kind == CXCursor_ParmDecl || kind == CXCursor_TemplateTypeParameter ||
            kind == CXCursor_NonTypeTemplateParameter || kind == CXCursor_TemplateTemplateParameter ||
            kind == CXCursor_LabelStmt)
            return;
        const CXCursor parent = lib_.clang_getCursorSemanticParent(target);
        const CXCursorKind parentKind = lib_.clang_getCursorKind(parent);
        if (isFunctionKind(parentKind))
            return;
        if (isClassScopeKind(parentKind) || parentKind == CXCursor_EnumDecl) {
            useOf(parent, where, true, depth + 1);
            if (!isClassScopeKind(kind) && kind != CXCursor_EnumDecl)
                return;
        }
        addUse(referencedEntity(target), where, complete);
    }

    // Records the complete uses a value of type needs: its class or enum and, as what a template
    // needs of its arguments is not known here, each class or enum argument.
    void completeUses(CXType type, const Located& where, int depth = 0)
    {
        type = lib_.clang_getCanonicalType(type);
        while (type.kind == CXType_ConstantArray || type.kind == CXType_IncompleteArray ||
               type.kind == CXType_VariableArray || type.kind == CXType_DependentSizedArray)
            type = lib_.clang_getCanonicalType(lib_.clang_getArrayElementType(type));
        if (type.kind != CXType_Record && type.kind != CXType_Enum)
            return; // a pointer or reference needs only a declaration
        useOf(lib_.clang_getTypeDeclaration(type), where, true);
        const int arguments = depth < 8 ? lib_.clang_Type_getNumTemplateArguments(type) : 0;
        for (int i = 0; i < arguments; ++i)
            completeUses(lib_.clang_Type_getTemplateArgumentAsType(type, static_cast<unsigned>(i)), where, depth + 1);
    }

    void declaration(CXCursor cursor, CXCursor parent, CXCursorKind kind, const Located& where)
    {
        if (kind == CXCursor_ParmDecl) {
            if (lib_.clang_isCursorDefinition(parent) != 0)
                completeUses(lib_.clang_getCursorType(cursor), where);
            return;
        }
        if (kind == CXCursor_TemplateTypeParameter || kind == CXCursor_NonTypeTemplateParameter ||
            kind == CXCursor_TemplateTemplateParameter)
            return;
        const bool definition = lib_.clang_isCursorDefinition(cursor) != 0;
        if (definition && (kind == CXCursor_VarDecl || kind == CXCursor_FieldDecl))
            completeUses(lib_.clang_getCursorType(cursor), where);
        if (definition && isFunctionKind(kind))
            completeUses(lib_.clang_getResultType(lib_.clang_getCursorType(cursor)), where);

        const CXCursor semantic = lib_.clang_getCursorSemanticParent(cursor);
        const CXCursorKind semanticKind = lib_.clang_getCursorKind(semantic);
        if (isFunctionKind(semanticKind))
            return; // a local: no other file names it
        const bool member = isClassScopeKind(semanticKind) || semanticKind == CXCursor_EnumDecl;
        if (member && lib_.clang_equalCursors(semantic, lib_.clang_getCursorLexicalParent(cursor)) == 0)
            useOf(semantic, where, true); // defined outside its class, which must be complete there
        if ((member && !isClassScopeKind(kind) && kind != CXCursor_EnumDecl) || !isEntityKind(kind))
            return;
        const std::size_t entity = entityOf(cursor);
        // A function or variable declared again takes on the earlier declaration's default
        // arguments, linkage and attributes: it uses that declaration.
        if ((isFunctionKind(kind) || kind == CXCursor_VarDecl) &&
            lib_.clang_equalCursors(cursor, lib_.clang_getCanonicalCursor(cursor)) == 0)
            addUse(entity, where, false);
        addPlace(entity, where, definition);
    }

    void reference(CXCursor cursor, CXCursor parent, CXCursorKind kind, const Located& where)
    {
        switch (kind) {
        case CXCursor_CXXBaseSpecifier:
            completeUses(lib_.clang_getCursorType(cursor), where);
            return;
        case CXCursor_NamespaceRef: {
            // Only `using namespace` and a namespace alias need the namespace itself; a name a
            // qualifier leads to is declared inside it, so needing the name covers the namespace.
            const CXCursorKind parentKind = lib_.clang_getCursorKind(parent);
            if (parentKind == CXCursor_UsingDirective || parentKind == CXCursor_NamespaceAlias)
                useOf(lib_.clang_getCursorReferenced(cursor), where, false);
            return;
        }
        case CXCursor_OverloadedDeclRef: {
            // Not knowing which overload the code will take, it needs each.
            const unsigned count = lib_.clang_getNumOverloadedDecls(cursor);
            for (unsigned i = 0; i < count; ++i)
                useOf(lib_.clang_getOverloadedDecl(cursor, i), where, false);
            return;
        }
        case CXCursor_TypeRef:
        case CXCursor_TemplateRef: {
            // Naming a type in a declaration needs only its declaration; anywhere else (an
            // expression, a qualifier) the type must be complete, through any alias.
            const bool complete = lib_.clang_isDeclaration(lib_.clang_getCursorKind(parent)) == 0;
            useOf(lib_.clang_getCursorReferenced(cursor), where, complete);
            if (complete && kind == CXCursor_TypeRef)
                completeUses(lib_.clang_getCursorType(cursor), where);
            return;
        }
        case CXCursor_MemberRef:
            useOf(lib_.clang_getCursorReferenced(cursor), where, false);
            return;
        default:
            break;
        }
        if (lib_.clang_isExpression(kind) == 0)
            return;
        useOf(lib_.clang_getCursorReferenced(cursor), where, false);
        completeUses(lib_.clang_getCursorType(cursor), where); // a value of class type
    }

    void readCode()
    {
        visitCursorChildren(lib_, lib_.clang_getTranslationUnitCursor(tu_), [&](CXCursor cursor, CXCursor parent) {
            const CXCursorKind kind = lib_.clang_getCursorKind(cursor);
            if (kind >= CXCursor_FirstPreprocessing && kind <= CXCursor_LastPreprocessing)
                return CXChildVisit_Continue;
            if (lib_.clang_isStatement(kind) != 0)
                return CXChildVisit_Recurse;
            if (const auto where = locate(cursor)) {
                if (lib_.clang_isDeclaration(kind) != 0)
                    declaration(cursor, parent, kind, *where);
                else
                    reference(cursor, parent, kind, *where);
            }
            return CXChildVisit_Recurse;
        });
        // An entity the walk never met declared (one the compiler declares) is placed where its
        // cursor points; with no file it is the compiler's own, and uses of it are dropped.
        for (std::size_t e = 0; e < model_.entities.size(); ++e) {
            if (!model_.entities[e].places.empty() || lib_.clang_Cursor_isNull(cursors_[e]) != 0)
                continue;
            if (const auto where = locate(cursors_[e]))
                addPlace(e, *where, lib_.clang_isCursorDefinition(cursors_[e]) != 0);
        }
        std::erase_if(model_.uses, [&](const UnitModel::Use& use) { return model_.entities[use.entity].places.empty(); });
        if (unplaced_ > 0)
            fail(std::to_string(unplaced_) + " declarations or uses lie in a later entry of " +
                 model_.files[unplacedFile_].path + " or another file entered more than once, where libclang cannot place them");
    }

    const LibClangApi& lib_;
    CXTranslationUnit tu_;
    std::string_view root_;
    UnitModel model_;
    std::vector<Inclusion> inclusions_;
    std::unordered_map<CXFile, std::size_t> byHandle_;
    std::unordered_map<std::string, std::size_t> byKey_;
    std::unordered_map<CXCursor, std::size_t, CursorHash, CursorEqual> entityIndex_;
    std::vector<CXCursor> cursors_; // each entity's canonical cursor; null for a macro
    std::unordered_set<std::size_t> defined_;  // entities with a definition among their places
    std::unordered_map<std::string, std::size_t> macroByName_;
    std::unordered_map<std::size_t, std::size_t> macroDefinitions_;    // macro entity -> its latest #define
    std::unordered_map<std::size_t, CXCursor> definitionCursors_;      // #define place -> its cursor
    std::unordered_map<std::size_t, std::vector<std::string>> bodies_; // #define place -> bodyNames
    std::unordered_map<UseKey, std::size_t, UseKeyHash> useIndex_;
    std::unordered_map<std::size_t, unsigned> firstEntryStart_; // file -> inFirstEntry's start
    std::size_t unplaced_ = 0;
    std::size_t unplacedFile_ = 0;
};

// The model of tu; root: the repository root, for project-relative paths.
UnitModel buildUnitModel(const LibClangApi& lib, CXTranslationUnit tu, std::string_view root)
{
    return UnitModelBuilder(lib, tu, root).build();
}

void analyzeHeaderUnit(const LibClangApi& lib, CXIndex index, const DatabaseUnit& unit, std::string_view root,
                       const std::unordered_set<std::string>& heavyWatchlist, UnitHeaderReport& report)
{
    report = UnitHeaderReport{};
    report.unitFile = unit.file;

    auto arguments = libClangApiArguments(lib, unit.command);
    if (!arguments) {
        report.error = arguments.error();
        return;
    }
    const std::string source =
        isAbsolutePath(unit.command.file) ? unit.command.file : joinPath(unit.command.directory, unit.command.file);

    CXTranslationUnit tu = nullptr;
    struct TuGuard {
        const LibClangApi* lib;
        CXTranslationUnit* tu;
        ~TuGuard()
        {
            if (*tu != nullptr)
                lib->clang_disposeTranslationUnit(*tu);
        }
    } guard{ &lib, &tu };

    void* rawTu = nullptr;
    auto errors = parseLibClangTuErrors(*lib.module, index, source, *arguments, rawTu,
                                        CXTranslationUnit_DetailedPreprocessingRecord);
    tu = static_cast<CXTranslationUnit>(rawTu);
    if (!errors || !errors->empty()) {
        if (!errors) {
            report.error = errors.error();
        } else {
            for (const LibClangError& error : *errors)
                report.error += (report.error.empty() ? "" : "\n") + formatLibClangError(error);
        }
        return;
    }

    report.model = buildUnitModel(lib, tu, root);
    const UnitModel& model = report.model;
    const std::string sourceText = readFile(source).value_or(std::string());
    const std::vector<std::string_view> sourceLines = splitLines(sourceText);

    // The exact file graph: an edge for every #include, entered or skipped.
    std::unordered_map<std::string, HeaderNodeMeta> fileMeta;
    std::unordered_map<std::string, std::unordered_set<std::string>> edges;
    for (const UnitModel::File& file : model.files)
        fileMeta[file.key] = HeaderNodeMeta{ file.path, file.rel, file.bytes, file.rel.empty(), !file.rel.empty() };
    for (const UnitModel::Directive& directive : model.directives)
        edges[model.files[directive.from].key].insert(model.files[directive.to].key);

    // Each watched heavy header -> the (project header, line) pairs whose #include, entered or
    // skipped, leads to it: from each #include naming it, up its entries to the nearest project
    // header other than the unit's file.
    std::unordered_map<std::string, std::set<std::pair<std::string, unsigned>>> heavyViaInUnit;
    for (const UnitModel::Instance& instance : model.instances) {
        const std::string& childKey = model.files[model.directives[instance.directive].to].key;
        std::string matchedName;
        if (!matchesHeavyHeader(childKey, heavyWatchlist, matchedName))
            continue;
        unsigned line = model.directives[instance.directive].line;
        for (std::size_t entry = instance.entry; entry != 0;) {
            const UnitModel::Entry& at = model.entries[entry];
            if (!model.files[at.file].rel.empty()) {
                heavyViaInUnit[childKey].emplace(model.files[at.file].rel, line);
                break;
            }
            line = model.directives[model.instances[at.instance].directive].line;
            entry = at.parent;
        }
    }

    // 2. Walk the syntax tree for every file referenced from the main file.
    std::vector<DirectInclude> directIncludes;
    std::unordered_set<std::string> referencedFiles;
    for (const UnitModel::Directive& directive : model.directives) {
        if (directive.from != 0)
            continue;
        const UnitModel::File& to = model.files[directive.to];
        const std::string spelling = extractIncludeSpelling(sourceLines, directive.line, to.path);
        directIncludes.push_back(DirectInclude{ spelling, to.path, to.key, directive.line,
                                                spelling.starts_with('<') || to.rel.empty(),
                                                lineHasKeepPragma(sourceLines, directive.line) });
    }

    auto markLocationFile = [&](CXSourceLocation loc) {
        CXFile expFile = nullptr;
        lib.clang_getExpansionLocation(loc, &expFile, nullptr, nullptr, nullptr);
        if (expFile) {
            const std::string p = cxFileName(lib, expFile, false);
            if (!p.empty())
                referencedFiles.insert(normalizeHeaderKey(p));
        }
        CXFile spellFile = nullptr;
        lib.clang_getSpellingLocation(loc, &spellFile, nullptr, nullptr, nullptr);
        if (spellFile && spellFile != expFile) {
            const std::string p = cxFileName(lib, spellFile, false);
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
                const std::string sp = takeCxString(lib, lib.clang_getTypeSpelling(type));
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
        const LibClangApi* lib;
        std::function<void(CXCursor)> markCursor;
        std::function<void(CXType)> markType;
    };
    WalkCtx walkCtx{ &lib, markCursor, markType };

    visitCursorChildren(lib, lib.clang_getTranslationUnitCursor(tu), [&](CXCursor cursor) {
        const WalkCtx* ctx = &walkCtx;
        const CXSourceLocation loc = ctx->lib->clang_getCursorLocation(cursor);
        if (ctx->lib->clang_Location_isFromMainFile(loc) == 0)
            return CXChildVisit_Continue;

        const CXCursorKind kind = ctx->lib->clang_getCursorKind(cursor);
        if (kind == CXCursor_InclusionDirective)
            return CXChildVisit_Continue;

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
    });

    // 3. Compute transitive closures for the TU and each direct include.
    std::vector<std::string> allIncluded;
    for (std::size_t f = 1; f < model.files.size(); ++f) {
        if (model.files[f].entries.empty())
            continue;
        allIncluded.push_back(model.files[f].key);
        ++report.transitiveFileCount;
        report.transitiveBytes += model.files[f].bytes;
    }
    report.directIncludeCount = directIncludes.size();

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
    std::vector<std::pair<std::string, std::string>> notReplayed; // (unit, why its #includes cannot be replayed)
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
        if (!rep.model.problem.empty())
            out.notReplayed.push_back({ rep.unitFile, rep.model.problem });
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

void writeHeadersJson(Sink out, const HeadersAnalysis& analysis, std::span<const FailedUnit> failed)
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
    json.endArray().key("notReplayed").beginArray();
    for (const auto& [unit, problem] : analysis.notReplayed)
        json.beginObject().key("unit").string(unit).key("problem").string(problem).endObject();
    json.endArray();
    writeFailedUnitsJson(json, failed);
    json.endObject();
    say(out, json.text() + "\n");
}

void writeHeadersText(Sink out, const HeadersAnalysis& analysis, std::size_t top, std::size_t failedUnits)
{
    std::ostringstream text;
    text << "forge headers: " << analysis.unitsAnalyzed << " unit" << (analysis.unitsAnalyzed == 1 ? "" : "s") << ", "
         << analysis.directIncludesChecked << " direct #includes, " << analysis.unusedIncludes.size()
         << " possibly unused, " << analysis.heavyHeaders.size() << " heavy headers tracked (advisory)";
    if (failedUnits > 0)
        text << ", " << failedUnits << " failed to parse";
    text << "\n";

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

    if (!analysis.notReplayed.empty()) {
        text << "\nUnits whose #includes cannot be replayed (" << analysis.notReplayed.size() << "):\n";
        for (const auto& [unit, problem] : analysis.notReplayed)
            text << "  " << unit << ": " << problem << "\n";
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

    auto setup = prepareLibClangCommand(opts.targets, opts.jobs, "forge headers", err,
                                        LibClangProgressTiming::beforeLoad);
    if (!setup)
        return headersFailure(err, setup.error());
    if (setup->units.empty()) {
        HeadersAnalysis empty;
        opts.text ? writeHeadersText(out, empty, opts.top, 0) : writeHeadersJson(out, empty, {});
        return 0;
    }

    const auto watchlist = buildHeavyWatchlist(opts.extraHeavy);
    const std::vector<const DatabaseUnit*>& unitPointers = setup->units;
    std::vector<UnitHeaderReport> reports(unitPointers.size());
    std::atomic<std::size_t> next{ 0 };
    std::vector<std::thread> threads;
    threads.reserve(setup->jobs);
    for (std::size_t worker = 0; worker < setup->jobs; ++worker) {
        threads.emplace_back([&] {
            CXIndex index = setup->lib->clang_createIndex(0, 0);
            for (;;) {
                const std::size_t current = next.fetch_add(1, std::memory_order_relaxed);
                if (current >= unitPointers.size())
                    break;
                analyzeHeaderUnit(*setup->lib, index, *unitPointers[current], setup->position.root, watchlist,
                                  reports[current]);
                // The uses serve only while the unit is analysed; the aggregate keeps the include
                // structure, a small part of the memory.
                UnitModel& model = reports[current].model;
                model.entities = {};
                model.places = {};
                model.uses = {};
            }
            setup->lib->clang_disposeIndex(index);
        });
    }
    for (std::thread& thread : threads)
        thread.join();

    std::vector<FailedUnit> failed;
    std::vector<UnitHeaderReport> parsedReports;
    for (UnitHeaderReport& rep : reports) {
        if (rep.error.empty())
            parsedReports.push_back(std::move(rep));
        else
            failed.push_back({ rep.unitFile, std::move(rep.error) });
    }

    const HeadersAnalysis analysis = aggregateHeaderReports(parsedReports);
    opts.text ? writeHeadersText(out, analysis, opts.top, failed.size()) : writeHeadersJson(out, analysis, failed);
    reportFailedUnits("forge headers", failed, reports.size(), err);
    return failed.empty() ? 0 : 2;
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

// The per-unit reports for every unit of the compile database in the working directory, in its
// order.
std::vector<UnitHeaderReport> analyzeFixtureUnits()
{
    HeadersSinkBuffer err;
    CompileTargets targets;
    targets.all = true;
    auto setup = prepareLibClangCommand(targets, 1, "forge headers", err.sink(), LibClangProgressTiming::none);
    std::vector<UnitHeaderReport> reports;
    if (!setup)
        return reports;
    reports.resize(setup->units.size());
    const auto watchlist = buildHeavyWatchlist({});
    CXIndex index = setup->lib->clang_createIndex(0, 0);
    for (std::size_t i = 0; i < setup->units.size(); ++i)
        analyzeHeaderUnit(*setup->lib, index, *setup->units[i], setup->position.root, watchlist, reports[i]);
    setup->lib->clang_disposeIndex(index);
    return reports;
}

// The report of the unit whose file is `unit`, or null.
const UnitHeaderReport* fixtureUnit(const std::vector<UnitHeaderReport>& reports, std::string_view unit)
{
    for (const UnitHeaderReport& report : reports)
        if (report.unitFile == unit)
            return &report;
    return nullptr;
}

// The index of the model's file named `name` (its last path component), or noIndex.
std::size_t modelFile(const UnitModel& model, std::string_view name)
{
    for (std::size_t f = 0; f < model.files.size(); ++f)
        if (headerBasename(model.files[f].path) == name)
            return f;
    return noIndex;
}

// The uses the code of the file named `file` makes of the entity called `name`.
std::vector<UnitModel::Use> modelUses(const UnitModel& model, std::string_view file, std::string_view name)
{
    std::vector<UnitModel::Use> found;
    for (const UnitModel::Use& use : model.uses)
        if (model.entries[use.entry].file == modelFile(model, file) && model.entities[use.entity].name == name)
            found.push_back(use);
    return found;
}

// The instance of the #include at `file`:`line`, or null.
const UnitModel::Instance* modelInstance(const UnitModel& model, std::string_view file, unsigned line)
{
    const std::size_t from = modelFile(model, file);
    for (const UnitModel::Instance& instance : model.instances) {
        const UnitModel::Directive& directive = model.directives[instance.directive];
        if (directive.from == from && directive.line == line)
            return &instance;
    }
    return nullptr;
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
            "--changed", "--top", "15", "-j", "2", "--heavy", "custom/heavy.h", "--text" });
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

    // 5. One unit that cannot parse: the other is analysed, the failure is named in JSON and on
    //    stderr, and the run exits 2 even in --text mode.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture({ { "good.cpp", "#include <vector>\nint f() { return 1; }\n" },
                                  { "bad.cpp", "int broken( {\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 2>{ "--all", "--jobs=1" }, out.sink(), err.sink()) == 2);
        auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            CHECK_HEADERS(doc->get("unitsAnalyzed") && doc->get("unitsAnalyzed")->intOr(-1) == 1);
            CHECK_HEADERS(libClangReportNamesFailure(*doc, "bad.cpp"));
        }
        CHECK_HEADERS(err.text.find("forge headers: bad.cpp: ") != std::string::npos);
        CHECK_HEADERS(err.text.find("1 of 2 units failed to parse") != std::string::npos);

        HeadersSinkBuffer textOut, textErr;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 2>{ "--all", "--text" }, textOut.sink(), textErr.sink()) == 2);
        CHECK_HEADERS(textOut.text.find("1 unit,") != std::string::npos);
        CHECK_HEADERS(textErr.text.find("forge headers: bad.cpp: ") != std::string::npos);

        HeadersSinkBuffer badOut, badErr;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "bad.cpp" }, badOut.sink(), badErr.sink()) == 2);
        CHECK_HEADERS(badErr.text.find("every unit failed to parse") != std::string::npos);
    }

    // 6. The exact include graph. main.cpp meets 7 #includes; the guard of g.h and the #pragma once
    //    of p.h skip four of them, which keep their edges, a.h -> g.h among them, and only three
    //    enter a file. h.h, entered at the first and third of its three #includes, breaks the
    //    replay rule and is named.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture(
            { { "main.cpp", "#include \"g.h\"\n#include \"p.h\"\n#include \"a.h\"\n#include \"g.h\"\n#include \"p.h\"\n"
                            "int main() { return 0; }\n" },
              { "again.cpp", "#include \"h.h\"\n#include \"h.h\"\n#undef H_H\n#include \"h.h\"\n" } },
            { { "g.h", "#ifndef G_H\n#define G_H\nstruct G {};\n#endif\n" },
              { "p.h", "#pragma once\nstruct P {};\n" },
              { "a.h", "#include \"g.h\"\n#include \"p.h\"\n" },
              { "h.h", "#ifndef H_H\n#define H_H\nextern int h;\n#endif\n" } });
        const std::vector<UnitHeaderReport> reports = analyzeFixtureUnits();
        const UnitHeaderReport* main = fixtureUnit(reports, "main.cpp");
        CHECK_HEADERS(main != nullptr && main->error.empty());
        if (main != nullptr) {
            const UnitModel& model = main->model;
            CHECK_HEADERS(model.problem.empty());
            CHECK_HEADERS(model.files.size() == 4 && model.directives.size() == 7 && model.instances.size() == 7 &&
                          model.entries.size() == 4);
            const UnitModel::Instance* aToG = modelInstance(model, "a.h", 1);
            CHECK_HEADERS(aToG != nullptr && aToG->child == noIndex &&
                          model.directives[aToG->directive].to == modelFile(model, "g.h"));
            const UnitModel::Instance* aToP = modelInstance(model, "a.h", 2);
            CHECK_HEADERS(aToP != nullptr && aToP->child == noIndex &&
                          model.directives[aToP->directive].to == modelFile(model, "p.h"));
            const UnitModel::Instance* first = modelInstance(model, "main.cpp", 1);
            CHECK_HEADERS(first != nullptr && first->child != noIndex &&
                          model.entries[first->child].file == modelFile(model, "g.h"));
            const UnitModel::Instance* again = modelInstance(model, "main.cpp", 4);
            CHECK_HEADERS(again != nullptr && again->child == noIndex);
        }
        const UnitHeaderReport* irregular = fixtureUnit(reports, "again.cpp");
        CHECK_HEADERS(irregular != nullptr &&
                      irregular->model.problem.find("h.h was entered at 2 of the 3 #includes") != std::string::npos);
    }

    // 7. Uses. A pointer parameter needs only a declaration of ns::Widget, a member access its
    //    definition. Expanding W_TWICE expands W_BASE, which its body names. A macro naming the
    //    file of an #include belongs before the #include, in the file holding it.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture({ { "pointer.cpp", "#include \"w.h\"\nint f(ns::Widget* w);\n" },
                                  { "member.cpp", "#include \"w.h\"\nint g(ns::Widget* w) { return w->x + W_TWICE; }\n" },
                                  { "computed.cpp", "#define W_HEADER \"w.h\"\n#include W_HEADER\nns::Widget made;\n" } },
                                { { "w.h", "#pragma once\nnamespace ns { struct Widget { int x; }; }\n"
                                           "#define W_BASE 7\n#define W_TWICE (W_BASE * 2)\n" } });
        const std::vector<UnitHeaderReport> reports = analyzeFixtureUnits();
        const UnitHeaderReport* pointer = fixtureUnit(reports, "pointer.cpp");
        CHECK_HEADERS(pointer != nullptr && pointer->model.problem.empty());
        if (pointer != nullptr) {
            const auto uses = modelUses(pointer->model, "pointer.cpp", "Widget");
            CHECK_HEADERS(uses.size() == 1 && !uses[0].complete);
        }
        const UnitHeaderReport* member = fixtureUnit(reports, "member.cpp");
        CHECK_HEADERS(member != nullptr && member->model.problem.empty());
        if (member != nullptr) {
            const UnitModel& model = member->model;
            const auto widget = modelUses(model, "member.cpp", "Widget");
            CHECK_HEADERS(widget.size() == 2 && widget[0].complete != widget[1].complete);
            const auto twice = modelUses(model, "member.cpp", "W_TWICE");
            const auto base = modelUses(model, "member.cpp", "W_BASE");
            CHECK_HEADERS(twice.size() == 1 && twice[0].complete && base.size() == 1 && base[0].complete);
            const std::size_t defined = widget.empty() ? noIndex : widget[0].entity;
            CHECK_HEADERS(defined != noIndex && std::any_of(model.entities[defined].places.begin(),
                                                            model.entities[defined].places.end(), [&](std::size_t p) {
                                                                return model.places[p].definition &&
                                                                       model.entries[model.places[p].entry].file ==
                                                                           modelFile(model, "w.h");
                                                            }));
        }
        const UnitHeaderReport* computed = fixtureUnit(reports, "computed.cpp");
        CHECK_HEADERS(computed != nullptr && computed->model.problem.empty());
        if (computed != nullptr) {
            const UnitModel& model = computed->model;
            const UnitModel::Instance* include = modelInstance(model, "computed.cpp", 2);
            CHECK_HEADERS(include != nullptr && include->child != noIndex);
            const auto header = modelUses(model, "computed.cpp", "W_HEADER");
            CHECK_HEADERS(header.size() == 1 && header[0].slot == 0);
            const auto made = modelUses(model, "computed.cpp", "Widget");
            CHECK_HEADERS(std::any_of(made.begin(), made.end(), [](const UnitModel::Use& use) { return use.complete; }));
        }
    }

#undef CHECK_HEADERS
    std::fprintf(stderr, "headers: %d checks, %d failures\n", checks, failures);
    return failures;
}
#endif
