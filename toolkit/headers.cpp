// forge headers: find removable C/C++ #includes exactly, by replaying them against what each file
// uses.
#include "forge.h"

#include "libclang.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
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
#include <tuple>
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
    std::string costs; // --costs <file>: `forge buildtime --out` JSON
    std::string cut;   // --cut <header>
    bool pch = false;
};

std::string headersHelp()
{
    return "usage: forge headers [--all | --changed | --base <rev> | <path>...]\n"
           "                     [--top <N>] [-j|--jobs <N>] [--heavy <name>...]\n"
           "                     [--costs <file> [--pch]] [--cut <header>] [--text]\n"
           "\n"
           "Find the C/C++ #includes that can go, without recompiling: each unit is parsed\n"
           "once with libclang " +
           std::string(clangFormatVersion) +
           ", and deleting each project #include is replayed\n"
           "against the names every file uses. Each that can go is `unused`, no code after\n"
           "it in its file using what it brings in, or `alsoThrough` the #include named,\n"
           "which brings that in too. Also reports #includes needed only by other project\n"
           "files, headers that do not compile alone with what gives them the missing name,\n"
           "what each #include alone brings in, which ones forward declarations can replace,\n"
           "heavy-header blast radius and the heaviest units. Edits no source file.\n" +
           std::string(codeLoadsHelp) +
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
           "  --costs <file>   Weigh each header by its parse time per unit from the JSON\n"
           "                   `forge buildtime --out` writes, instead of by bytes.\n"
           "  --cut <header>   The fewest project #include lines to delete so no unit\n"
           "                   reaches the header (a minimum cut), with what each drops.\n"
           "  --pch            With --costs: the headers to precompile, the set closed\n"
           "                   under #include that saves the most parse time net of every\n"
           "                   unit loading it.\n"
           "  --compile-commands <p>\n"
           "                   Explicit compile_commands.json path or build directory.\n"
           "  --text           Show a human-readable summary instead of compact JSON.\n"
           "  -h, --help       Show this help.\n"
           "\n"
           "An #include line with `// IWYU pragma: keep` or `// forge-headers: keep` is\n"
           "never reported. A unit whose #includes cannot be replayed exactly is listed in\n"
           "JSON `notReplayed` with the reason, and its #includes are left unjudged. So is\n"
           "an #include whose deletion changes what an #if decides (`changesConditions`),\n"
           "and one only system headers need (`unjudged`), where the replay's known false\n"
           "needs arise.\n"
           "A header where an #if would decide otherwise standing alone is not judged\n"
           "alone (`unjudgedAlone`), but keeps an #include it would miss a name without.\n"
           "Needs compile_commands.json at the repository root (or working directory\n"
           "outside Git) and libclang " +
           std::string(clangFormatVersion) +
           " in the toolchain cache (bash\n"
           "toolkit/fetchLlvm.sh).\n"
           "A unit that fails to parse is named on stderr and in JSON `failed`; the rest\n"
           "still run.\n"
           "Exit 0 on complete analysis, 2 on bad arguments or when any unit failed to\n"
           "parse.\n"
           "\n" +
           resultCacheHelp("headers", "--heavy") +
           "The key also covers the working directory, through which a file libclang\n"
           "names by a relative path is read.\n";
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
        } else if (arg == "--costs") {
            if (!opts.costs.empty() || i + 1 >= args.size() || args[i + 1].empty())
                return std::unexpected("--costs requires one file written by forge buildtime --out");
            opts.costs = args[++i];
        } else if (arg == "--cut") {
            if (!opts.cut.empty() || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--cut requires one header name");
            opts.cut = args[++i];
        } else if (arg == "--pch") {
            opts.pch = true;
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
    if (opts.pch && opts.costs.empty())
        return std::unexpected("--pch needs --costs <file>: the parse time a header saves comes from forge buildtime");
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

// A header name as given (`<vector>`, `"a/b.h"`), lowercased, with forward slashes and without its
// delimiters, as matchesHeavyHeader takes it.
std::string headerPattern(std::string_view raw)
{
    std::string cleaned = lowerAscii(slashes(std::string(raw)));
    while (!cleaned.empty() && (cleaned.front() == '<' || cleaned.front() == '"'))
        cleaned.erase(cleaned.begin());
    while (!cleaned.empty() && (cleaned.back() == '>' || cleaned.back() == '"'))
        cleaned.pop_back();
    return cleaned;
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
        std::string cleaned = headerPattern(raw);
        if (!cleaned.empty())
            set.insert(std::move(cleaned));
    }
    return set;
}

// Each header's parse time per unit in ms, keyed by normalizeHeaderKey of its path, from the JSON
// `forge buildtime --out` writes: its self time summed over the units that parsed it (`selfMs`),
// divided by their number (`units`). A header the trace leaves out costs 0: clang records only
// events of at least 500 microseconds unless told otherwise (`-ftime-trace-granularity`).
using HeaderCosts = std::unordered_map<std::string, double>;

// path: the --costs file; root: what its relative header paths are under.
std::expected<HeaderCosts, std::string> readHeaderCosts(const std::string& path, std::string_view root)
{
    const auto text = readFile(path);
    if (!text)
        return std::unexpected("cannot read --costs " + path);
    const auto doc = parseJson(*text);
    const JsonValue* headers = doc ? doc->get("headers") : nullptr;
    const JsonValue* summary = doc ? doc->get("summary") : nullptr;
    const JsonValue* unique = summary != nullptr ? summary->get("headersUnique") : nullptr;
    if (headers == nullptr || !headers->isArray() || unique == nullptr)
        return std::unexpected("--costs " + path + " is not forge buildtime --out JSON (no headers or summary.headersUnique)");
    if (static_cast<std::int64_t>(headers->arrVal.size()) != unique->intOr(-1))
        return std::unexpected("--costs " + path + " lists " + std::to_string(headers->arrVal.size()) + " of its " +
                               std::to_string(unique->intOr(-1)) + " headers; costs need every header (forge buildtime --top " +
                               std::to_string(unique->intOr(-1)) + " --out <file>)");
    HeaderCosts costs;
    for (const JsonValue& header : headers->arrVal) {
        const JsonValue* file = header.get("path");
        const JsonValue* self = header.get("selfMs");
        const JsonValue* units = header.get("units");
        if (file == nullptr || !file->isString() || self == nullptr || !self->isNumber() || units == nullptr ||
            units->intOr(0) <= 0)
            return std::unexpected("--costs " + path + " has a header without path, selfMs and units");
        const std::string name(file->strOr(""));
        costs[normalizeHeaderKey(isAbsolutePath(name) ? name : joinPath(root, name))] =
            self->doubleOr() / static_cast<double>(units->intOr(1));
    }
    return costs;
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
        std::string forward;             // a declaration that can stand in for its definition (forwardDeclaration)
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
    // condition: a macro an #if, #ifdef, #ifndef or #elif tests, which decides what the
    // preprocessor keeps rather than needing a declaration.
    struct Use {
        std::size_t entity = 0;
        std::size_t entry = 0;
        std::size_t slot = 0;
        Position at;
        bool complete = false;
        bool condition = false;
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
    // Whether files and directives hold every #include line and file the unit meets, whatever the
    // problem.
    bool graphComplete = true;
};

struct UnitHeaderReport {
    std::string unitFile;
    std::string error;
    std::size_t directIncludeCount = 0;
    std::size_t transitiveFileCount = 0;
    std::uint64_t transitiveBytes = 0;

    struct HeavyPresence {
        std::string name;
        std::string resolvedPath;
        std::size_t entry = 0; // the unit's first entry of it
        std::size_t transitiveFiles = 0;
        std::uint64_t transitiveBytes = 0;
        std::vector<std::pair<std::string, unsigned>> viaProjectHeaders; // (relPath, line)
        bool isSystem = false;
        bool referenced = true; // project code needs it; left true when the unit cannot be judged
    };
    std::map<std::string, HeavyPresence> heavyHeaders; // keyed by matched heavy name

    // Each #include of a project file, by directive, as written with its delimiters, and whether a
    // keep pragma marks it; empty and 0 for the others.
    std::vector<std::string> written;
    std::vector<char> kept;

    // A project #include as this unit judged it.
    struct Verdict {
        std::size_t directive = 0; // in model
        bool neededHere = false;   // code in its own file needs it
        std::map<std::size_t, unsigned> neededBy; // other file -> first line whose code needs it
        // file -> first #if line whose decision deleting it would change, which the replay does not
        // evaluate again: the #include is then left unjudged
        std::map<std::size_t, unsigned> conditions;
        // When only its own file needs it and only for declarations: the lines declaring them, and
        // forwardLeftOut when one of them is no class, struct or union forwardDeclaration can
        // write.
        std::vector<std::string> forward;
        bool forwardLeftOut = false;
        // When it can go: whether code in its own file uses a name it brings in, which is then met
        // through another #include too, and the first such #include (noIndex for none).
        bool usedHere = false;
        std::size_t alsoThrough = noIndex;
    };
    std::vector<Verdict> verdicts; // empty when model.problem is set
    std::size_t lateUses = 0;      // uses no declaration before them meets (judgeIncludes)

    // A project header the parse entered once whose own code, standing alone, misses a declaration
    // the unit gives it, by the entry giving it.
    struct Gap {
        std::size_t header = 0;   // file in model
        std::size_t provider = 0; // entry: a project file's, or the outermost one a project file includes
        Position at;              // where the header first uses a name it gives
        std::string name;         // what that use names
        std::string include;      // the #include bringing provider in, as written; empty for the unit's file
    };
    std::vector<Gap> gaps;
    // A project header the replay enters once whose code standing alone may not be what the parse
    // saw: there an #if the unit meets with its macro defined would not (file -> first such line).
    struct Unjudged {
        std::size_t header = 0; // file in model
        std::map<std::size_t, unsigned> conditions;
    };
    std::vector<Unjudged> unjudgedAlone;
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

// Whether kind declares a class, struct, union or class template: what its members belong to.
bool isClassScopeKind(CXCursorKind kind)
{
    return isRecordKind(kind) || kind == CXCursor_ClassTemplate || kind == CXCursor_ClassTemplatePartialSpecialization;
}

// Whether name is an operator function's: `operator` and then no identifier character (`operator<`,
// `operator new`, but not `operators`).
bool isOperatorName(std::string_view name)
{
    return name.size() > 8 && name.starts_with("operator") && std::isalnum(static_cast<unsigned char>(name[8])) == 0 &&
           name[8] != '_';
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
    // Where something is: its entry, the slot of that entry, and the line and column; condition: in
    // an #if, #ifdef, #ifndef or #elif line (UnitModel::Use).
    struct Located {
        std::size_t entry = 0;
        std::size_t slot = 0;
        Position at;
        bool condition = false;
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
        bool complete, condition;
        bool operator==(const UseKey&) const = default;
    };
    struct UseKeyHash {
        std::size_t operator()(const UseKey& key) const
        {
            std::size_t hash = key.entity * 0x9E3779B97F4A7C15ULL;
            hash ^= key.entry + 0x9E3779B97F4A7C15ULL + (hash << 6) + (hash >> 2);
            hash ^= key.slot + 0x9E3779B97F4A7C15ULL + (hash << 6) + (hash >> 2);
            return hash ^ static_cast<std::size_t>(key.complete) ^ (static_cast<std::size_t>(key.condition) << 1);
        }
    };

    void fail(std::string why)
    {
        if (model_.problem.empty())
            model_.problem = std::move(why);
    }

    // A failure that leaves the include graph itself incomplete or wrong.
    void failGraph(std::string why)
    {
        model_.graphComplete = false;
        fail(std::move(why));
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
            failGraph("libclang did not report the unit's own file first");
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
            unsigned line = 0, column = 0, offset = 0;
            const CXSourceLocation location = lib_.clang_getCursorLocation(cursor);
            lib_.clang_getExpansionLocation(location, &handle, &line, &column, &offset);
            const std::size_t file = fileOf(handle);
            if (file == noIndex) {
                // The compiler's predefined text: macros only, unless the command line forces an
                // include, which the model does not place.
                if (kind == CXCursor_InclusionDirective)
                    failGraph("an #include forced from the command line");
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
                    failGraph("the record places a directive in " + model_.files[file].path + ":" + std::to_string(line) +
                              ", which no entry holds open");
                    return CXChildVisit_Break;
                }
            }
            const std::vector<std::size_t>& met = model_.entries[entry].instances;
            const bool onInclude = !met.empty() && model_.directives[model_.instances[met.back()].directive].line == line;
            const Located where{ entry, met.size() - (onInclude ? 1 : 0), { line, column }, kind == CXCursor_MacroExpansion && inCondition(handle, offset) };
            // Record entries lie in files, not in macros' text, so each gives its entry's start
            // (see entryHolding).
            entryStart_.try_emplace(entry, location.int_data - offset);
            if (kind == CXCursor_MacroExpansion) {
                auto [expansion, added] = expansionEntry_.try_emplace(expansionKey(file, offset), entry);
                if (!added && expansion->second != entry)
                    expansion->second = noIndex;
            }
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
                failGraph("an #include in " + model_.files[file].path + ":" + std::to_string(line) + " names no file");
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
                    failGraph("libclang entered " + model_.files[file].path + ":" + std::to_string(line) +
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
            failGraph(std::to_string(inclusions_.size() - next) + " file entries match no #include in the record, the first " +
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
            model_.entities.push_back({ std::move(name), {}, {} });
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

    // Whether byte offset of file handle lies in an #if, #ifdef, #ifndef or #elif line, or a line a
    // backslash continues from one: libclang records a macro such a line tests, when defined, as an
    // expansion.
    bool inCondition(CXFile handle, unsigned offset)
    {
        const std::string_view text = fileText(handle);
        std::size_t start = std::min<std::size_t>(offset, text.size());
        for (;;) {
            while (start > 0 && text[start - 1] != '\n')
                --start;
            std::size_t end = start == 0 ? 0 : start - 1; // the previous line's '\n'
            if (end > 0 && text[end - 1] == '\r')
                --end;
            if (end == 0 || text[end - 1] != '\\')
                break;
            start = end - 1;
        }
        std::size_t i = blanks(text, start);
        if (i >= text.size() || text[i] != '#')
            return false;
        const std::size_t word = blanks(text, i + 1);
        i = word;
        while (i < text.size() && std::isalpha(static_cast<unsigned char>(text[i])) != 0)
            ++i;
        const std::string_view directive = text.substr(word, i - word);
        return directive == "if" || directive == "ifdef" || directive == "ifndef" || directive == "elif" ||
               directive == "elifdef" || directive == "elifndef";
    }

    // The text of file handle as parsed; empty when libclang has none.
    std::string_view fileText(CXFile handle)
    {
        auto [it, added] = text_.try_emplace(handle);
        if (added) {
            std::size_t size = 0;
            const char* data = lib_.clang_getFileContents(tu_, handle, &size);
            it->second = data != nullptr ? std::string_view(data, size) : std::string_view();
        }
        return it->second;
    }

    // The first byte of text from i on that is no space or tab, or its size.
    static std::size_t blanks(std::string_view text, std::size_t i)
    {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t'))
            ++i;
        return i;
    }

    // A key for a byte offset in a file.
    static std::uint64_t expansionKey(std::size_t file, unsigned offset)
    {
        return (static_cast<std::uint64_t>(file) << 32) | offset;
    }

    // The entry of file, which the parse entered more than once, that holds cursor, or noIndex.
    // libclang encodes a file location as the start of its file entry plus the offset in the file
    // (`int_data`), and the end of a cursor's extent is such a location in the entry holding it
    // unless it is a macro argument (libclang moves any other end in a macro to the end of the
    // expansion); then the expansion's start, which the record lists at a file location of one
    // entry, tells. An entry's start comes from a record entry in it or, for a file's first entry,
    // from clang_getLocationForOffset, which scans every entry of the parse and so runs once per
    // file.
    // When every entry's start is known, an end that matches none lies in an expansion.
    std::size_t entryHolding(CXCursor cursor, std::size_t file, CXFile handle)
    {
        const std::vector<std::size_t>& entries = model_.files[file].entries;
        if (!entryStart_.contains(entries[0]))
            entryStart_[entries[0]] = lib_.clang_getLocationForOffset(tu_, handle, 0).int_data;
        const CXSourceLocation end = lib_.clang_getRangeEnd(lib_.clang_getCursorExtent(cursor));
        CXFile endFile = nullptr;
        unsigned offset = 0;
        lib_.clang_getExpansionLocation(end, &endFile, nullptr, nullptr, &offset);
        if (fileOf(endFile) != file)
            return noIndex;
        bool startsKnown = true;
        for (std::size_t entry : entries) {
            const auto start = entryStart_.find(entry);
            if (start == entryStart_.end())
                startsKnown = false;
            else if (end.int_data == start->second + offset)
                return entry;
        }
        const auto expansion = expansionEntry_.find(expansionKey(file, offset));
        return startsKnown && expansion != expansionEntry_.end() ? expansion->second : noIndex;
    }

    // Where cursor's expansion lies, or nothing for the compiler's own text. Code in a file entered
    // more than once that entryHolding cannot place is counted and skipped.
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
        const std::size_t entry = entries.size() == 1 ? entries[0] : entryHolding(cursor, file, handle);
        if (entry == noIndex) {
            if (unplaced_++ == 0)
                unplacedFile_ = file;
            return std::nullopt;
        }
        const std::vector<std::size_t>& met = model_.entries[entry].instances;
        const auto slot = std::partition_point(met.begin(), met.end(), [&](std::size_t instance) {
            return model_.directives[model_.instances[instance].directive].line < line;
        });
        return Located{ entry, static_cast<std::size_t>(slot - met.begin()), { line, column } };
    }

    // A declaration naming cursor's class, struct or union without defining it, `namespace a::b {
    // struct X; }` or `struct X;`, when it is no template or specialization and lies directly in
    // named namespaces that are not inline; else empty, for what such a line cannot declare.
    std::string forwardDeclaration(CXCursor cursor)
    {
        const CXCursorKind kind = lib_.clang_getCursorKind(cursor);
        if (!isRecordKind(kind) || !lib_.clang_Cursor_isNull(lib_.clang_getSpecializedCursorTemplate(cursor)))
            return {};
        const std::string name = takeCxString(lib_, lib_.clang_getCursorSpelling(cursor));
        const auto isIdentifier = [](std::string_view text) {
            return !text.empty() && !std::isdigit(static_cast<unsigned char>(text[0])) &&
                   std::all_of(text.begin(), text.end(), [](char ch) {
                       return ch == '_' || std::isalnum(static_cast<unsigned char>(ch));
                   });
        };
        if (!isIdentifier(name))
            return {};
        std::string scope;
        for (CXCursor parent = lib_.clang_getCursorSemanticParent(cursor);
             lib_.clang_getCursorKind(parent) != CXCursor_TranslationUnit;
             parent = lib_.clang_getCursorSemanticParent(parent)) {
            if (lib_.clang_getCursorKind(parent) == CXCursor_LinkageSpec)
                continue;
            const std::string space = takeCxString(lib_, lib_.clang_getCursorSpelling(parent));
            if (lib_.clang_getCursorKind(parent) != CXCursor_Namespace || lib_.clang_Cursor_isInlineNamespace(parent) ||
                !isIdentifier(space))
                return {};
            scope = space + (scope.empty() ? "" : "::") + scope;
        }
        const std::string declaration = std::string(kind == CXCursor_StructDecl  ? "struct "
                                                    : kind == CXCursor_ClassDecl ? "class "
                                                                                 : "union ") +
                                        name + ";";
        return scope.empty() ? declaration : "namespace " + scope + " { " + declaration + " }";
    }

    // The entity of cursor's canonical declaration, made on first sight.
    std::size_t entityOf(CXCursor cursor)
    {
        const CXCursor canonical = lib_.clang_getCanonicalCursor(cursor);
        auto [it, added] = entityIndex_.emplace(canonical, model_.entities.size());
        if (added) {
            model_.entities.push_back(
                { takeCxString(lib_, lib_.clang_getCursorSpelling(canonical)), {}, forwardDeclaration(canonical) });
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
        auto [it, added] =
            useIndex_.emplace(UseKey{ entity, where.entry, where.slot, complete, where.condition }, model_.uses.size());
        if (added)
            model_.uses.push_back({ entity, where.entry, where.slot, where.at, complete, where.condition });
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
        // A name a template leaves to overload resolution refers to a set of declarations, which
        // the walk meets as a cursor of its own (reference); the set itself declares nothing.
        if (kind == CXCursor_ParmDecl || kind == CXCursor_TemplateTypeParameter ||
            kind == CXCursor_NonTypeTemplateParameter || kind == CXCursor_TemplateTemplateParameter ||
            kind == CXCursor_LabelStmt || kind == CXCursor_OverloadedDeclRef)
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

    // The scope whose qualified lookup finds what is declared in space: space through `extern "C"`
    // blocks, which are no scope, and inline namespaces, whose members are their enclosing
    // namespace's own. Canonical, so a namespace opened in several places is one cursor.
    CXCursor lookupScope(CXCursor space) const
    {
        for (;;) {
            const CXCursorKind kind = lib_.clang_getCursorKind(space);
            if (kind != CXCursor_LinkageSpec && (kind != CXCursor_Namespace || lib_.clang_Cursor_isInlineNamespace(space) == 0))
                return lib_.clang_getCanonicalCursor(space);
            space = lib_.clang_getCursorSemanticParent(space);
        }
    }

    // The key of the using declarations of name in the namespace space (usingIndex_).
    std::string usingKey(CXCursor space, const std::string& name) const
    {
        return takeCxString(lib_, lib_.clang_getCursorUSR(space)) + "::" + name;
    }

    // A name a namespace qualifies but declared outside it, such as `std::isfinite`, which MSVC's
    // `<cmath>` brings into `std` from the C library's `::isfinite` with a using declaration, is
    // found through a using declaration in that namespace, which the use then needs too. space: the
    // namespace the qualifier names; target: the declaration the name refers to. A dependent call
    // in a template refers to no declaration: its overload set holds the using declarations, each a
    // use (reference).
    void qualifiedUse(CXCursor space, CXCursor target, const Located& where)
    {
        space = lookupScope(space);
        if (usingIndex_.empty() || lib_.clang_getCursorKind(space) != CXCursor_Namespace || lib_.clang_Cursor_isNull(target) != 0)
            return;
        // Windows' C library declares `::fma` in an `extern "C"` block and `::isfinite` in an
        // `extern "C++"` one inside it: their scope is the global namespace.
        const CXCursor home = lookupScope(lib_.clang_getCursorSemanticParent(target));
        const CXCursorKind homeKind = lib_.clang_getCursorKind(home);
        if (homeKind != CXCursor_Namespace && homeKind != CXCursor_TranslationUnit)
            return; // a member, which the qualifier reaches through its class
        if (lib_.clang_equalCursors(home, space) != 0)
            return; // declared in it
        const auto it = usingIndex_.find(usingKey(space, takeCxString(lib_, lib_.clang_getCursorSpelling(target))));
        if (it != usingIndex_.end())
            addUse(it->second, where, true);
    }

    // A typedef a using declaration brings into a namespace, named through it (`std::uint32_t`,
    // which MSVC's `<cstdint>` brings into `std` with `using ::uint32_t;`), shows no reference in
    // libclang (probe, libclang 23.1.1), so the identifier after the qualifier is read from the
    // source: when the namespace has such a using declaration of that name, the use needs it, as in
    // qualifiedUse. A qualifier a macro spells reads no `::` after it and is passed over. space:
    // the namespace the qualifier names; qualifier: the qualifier's cursor.
    void typedefUse(CXCursor space, CXCursor qualifier, const Located& where)
    {
        if (typedefUsings_.empty())
            return;
        CXFile handle = nullptr;
        unsigned offset = 0;
        lib_.clang_getExpansionLocation(lib_.clang_getRangeEnd(lib_.clang_getCursorExtent(qualifier)), &handle, nullptr,
                                        nullptr, &offset);
        const std::string_view text = fileText(handle);
        std::size_t i = blanks(text, offset);
        if (offset > text.size() || !text.substr(i).starts_with("::"))
            return;
        const std::size_t start = blanks(text, i + 2);
        i = start;
        while (i < text.size() && (text[i] == '_' || std::isalnum(static_cast<unsigned char>(text[i])) != 0))
            ++i;
        const auto it = usingIndex_.find(usingKey(lookupScope(space), std::string(text.substr(start, i - start))));
        if (it != usingIndex_.end() && typedefUsings_.contains(it->second))
            addUse(it->second, where, true);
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
        // A handler that catches by pointer or reference needs the class complete, as one that
        // catches by value does: no exception declaration may name a pointer or reference to an
        // incomplete type ([except.handle]).
        if (kind == CXCursor_VarDecl && lib_.clang_getCursorKind(parent) == CXCursor_CXXCatchStmt) {
            const CXType type = lib_.clang_getCanonicalType(lib_.clang_getCursorType(cursor));
            if (type.kind == CXType_Pointer || type.kind == CXType_LValueReference)
                completeUses(lib_.clang_getPointeeType(type), where);
        }
        if (definition && isFunctionKind(kind))
            completeUses(lib_.clang_getResultType(lib_.clang_getCursorType(cursor)), where);

        const CXCursor semantic = lib_.clang_getCursorSemanticParent(cursor);
        const CXCursorKind semanticKind = lib_.clang_getCursorKind(semantic);
        if (isFunctionKind(semanticKind))
            return; // a local: no other file names it
        if (kind == CXCursor_UsingDeclaration) {
            // In a namespace, it places the entity of its name there, one for each namespace and
            // name, which a name the namespace qualifies may need (qualifiedUse). Like a #define,
            // it is a definition nothing else stands in for, so no forward declaration replaces the
            // #include that brings it.
            const CXCursor space = lookupScope(semantic);
            if (lib_.clang_getCursorKind(space) != CXCursor_Namespace)
                return;
            const std::string name = takeCxString(lib_, lib_.clang_getCursorSpelling(cursor));
            auto [it, added] = usingIndex_.emplace(usingKey(space, name), model_.entities.size());
            if (added) {
                model_.entities.push_back({ name, {}, {} });
                cursors_.push_back(lib_.clang_getNullCursor());
            }
            addPlace(it->second, where, true);
            const CXCursor targets = lib_.clang_getCursorReferenced(cursor);
            for (unsigned i = 0; i < lib_.clang_getNumOverloadedDecls(targets); ++i) {
                const CXCursorKind target = lib_.clang_getCursorKind(lib_.clang_getOverloadedDecl(targets, i));
                if (target == CXCursor_TypedefDecl || target == CXCursor_TypeAliasDecl)
                    typedefUsings_.insert(it->second);
            }
            return;
        }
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
            // qualifier leads to is declared inside it, or brought in by a using declaration there
            // (qualifiedUse, typedefUse), so needing the name covers the namespace. An expression
            // holds its qualifier; in a declaration the qualifier comes just before the type name.
            typedefUse(lib_.clang_getCursorReferenced(cursor), cursor, where);
            const CXCursorKind parentKind = lib_.clang_getCursorKind(parent);
            if (parentKind == CXCursor_UsingDirective || parentKind == CXCursor_NamespaceAlias) {
                useOf(lib_.clang_getCursorReferenced(cursor), where, false);
            } else if (lib_.clang_isExpression(parentKind) != 0) {
                qualifiedUse(lib_.clang_getCursorReferenced(cursor), lib_.clang_getCursorReferenced(parent), where);
            } else {
                qualified_ = true;
                qualifierSpace_ = lib_.clang_getCursorReferenced(cursor);
                qualifierParent_ = parent;
            }
            return;
        }
        case CXCursor_OverloadedDeclRef: {
            // An operator on operands whose type a template does not know is chosen when it is
            // instantiated: the one built into a fundamental type, or one that argument-dependent
            // lookup then finds with the class or enum. The operators the template sees are only
            // some of the candidates, so it needs none. Any other name it needs each overload of,
            // not knowing which the code will take; for a fundamental argument these are all.
            if (isOperatorName(takeCxString(lib_, lib_.clang_getCursorSpelling(cursor))))
                return;
            const unsigned count = lib_.clang_getNumOverloadedDecls(cursor);
            for (unsigned i = 0; i < count; ++i)
                useOf(lib_.clang_getOverloadedDecl(cursor, i), where, false);
            return;
        }
        case CXCursor_TypeRef:
        case CXCursor_TemplateRef: {
            if (qualified_ && lib_.clang_equalCursors(parent, qualifierParent_) != 0)
                qualifiedUse(qualifierSpace_, lib_.clang_getCursorReferenced(cursor), where);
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
            if (lib_.clang_isStatement(kind) == 0) {
                if (const auto where = locate(cursor)) {
                    if (lib_.clang_isDeclaration(kind) != 0)
                        declaration(cursor, parent, kind, *where);
                    else
                        reference(cursor, parent, kind, *where);
                }
            }
            qualified_ = qualified_ && kind == CXCursor_NamespaceRef; // a qualifier holds for the next cursor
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
            fail(std::to_string(unplaced_) + " declarations or uses lie in an entry of " +
                 model_.files[unplacedFile_].path + " or another file entered more than once that the record cannot tell");
    }

    const LibClangApi& lib_;
    CXTranslationUnit tu_;
    std::string_view root_;
    UnitModel model_;
    std::vector<Inclusion> inclusions_;
    std::unordered_map<CXFile, std::size_t> byHandle_;
    std::unordered_map<CXFile, std::string_view> text_; // file -> its text as parsed (fileText)
    std::unordered_map<std::string, std::size_t> byKey_;
    std::unordered_map<CXCursor, std::size_t, CursorHash, CursorEqual> entityIndex_;
    std::vector<CXCursor> cursors_; // each entity's canonical cursor; null for a macro or using declarations
    std::unordered_map<std::string, std::size_t> usingIndex_; // usingKey -> the entity its using declarations place
    std::unordered_set<std::size_t> typedefUsings_;            // those entities whose using declarations name a typedef
    bool qualified_ = false;  // the cursor just visited is a namespace qualifier in a declaration:
    CXCursor qualifierSpace_{}; // the namespace it names
    CXCursor qualifierParent_{}; // its parent, which the type name it qualifies shares
    std::unordered_set<std::size_t> defined_;  // entities with a definition among their places
    std::unordered_map<std::string, std::size_t> macroByName_;
    std::unordered_map<std::size_t, std::size_t> macroDefinitions_;    // macro entity -> its latest #define
    std::unordered_map<std::size_t, CXCursor> definitionCursors_;      // #define place -> its cursor
    std::unordered_map<std::size_t, std::vector<std::string>> bodies_; // #define place -> bodyNames
    std::unordered_map<UseKey, std::size_t, UseKeyHash> useIndex_;
    std::unordered_map<std::size_t, unsigned> entryStart_;          // entry -> its start (entryHolding)
    std::unordered_map<std::uint64_t, std::size_t> expansionEntry_; // expansionKey -> entry of the expansion there, noIndex if several
    std::size_t unplaced_ = 0;
    std::size_t unplacedFile_ = 0;
};

// The model of tu; root: the repository root, for project-relative paths.
UnitModel buildUnitModel(const LibClangApi& lib, CXTranslationUnit tu, std::string_view root)
{
    return UnitModelBuilder(lib, tu, root).build();
}

// Replays a unit's includes after an edit, without recompiling: the order in which the preprocessor
// would meet each slot with one #include line deleted, or with a header standing alone as the
// unit's file. A file the parse entered once (include guard or #pragma once) enters at the first
// remaining #include naming it, with the content it had in the parse, and so does a file entered at
// every #include whose later entries only test macros its first entry defines; any other file
// enters at each remaining one. An #if is not evaluated again (README "forge headers").
class Replayer
{
public:
    explicit Replayer(const UnitModel& model)
        : model_(model), entered_(model.files.size(), 0), enteredAt_(model.entries.size(), noIndex)
    {
        firstSlot_.reserve(model.entries.size());
        for (const UnitModel::Entry& entry : model.entries) {
            firstSlot_.push_back(slots_);
            slots_ += entry.instances.size() + 1;
        }
        // A file entered at every #include enters once, like a guarded one, when no entry after its
        // first holds an #include or a declaration or tests a macro its first entry does not
        // define: a guard include guard detection misses, as one inside #ifdef ... #else is
        // (clang's yvals_core.h). Its later entries were empty because the first had been entered.
        std::vector<char> busy(model.entries.size(), 0); // entry -> holds more than such tests
        for (const UnitModel::Place& place : model.places)
            busy[place.entry] = 1;
        for (const UnitModel::Use& use : model.uses) {
            const std::size_t first = model.files[model.entries[use.entry].file].entries[0];
            const std::vector<std::size_t>& places = model.entities[use.entity].places;
            if (!use.condition || std::none_of(places.begin(), places.end(), [&](std::size_t p) {
                    return model.places[p].entry == first;
                }))
                busy[use.entry] = 1;
        }
        once_.resize(model.files.size(), 0);
        for (std::size_t f = 0; f < model.files.size(); ++f) {
            const std::vector<std::size_t>& entries = model.files[f].entries;
            once_[f] = !entries.empty() && std::all_of(entries.begin() + 1, entries.end(), [&](std::size_t e) {
                return busy[e] == 0 && model.entries[e].instances.empty();
            });
        }
    }

    // Fills order with the rank of each slot in the order the replay meets them, walking from entry
    // root with the #include line removed (noIndex: none) deleted, and noIndex for a slot it never
    // meets. moved() then lists the entries the walk entered under an instance of the #include line
    // watch: what deleting watch moves or drops, since a file enters only later without it.
    void walk(std::size_t root, std::size_t removed, std::vector<std::size_t>& order, std::size_t watch = noIndex)
    {
        order.assign(slots_, noIndex);
        std::fill(entered_.begin(), entered_.end(), 0);
        moved_.clear();
        entered_[model_.entries[root].file] = 1;
        std::size_t next = 0;
        std::size_t watchDepth = noIndex; // the stack depth of an entry entered at watch, while open
        stack_.assign(1, { root, 0 });
        while (!stack_.empty()) {
            const auto [entry, slot] = stack_.back();
            const UnitModel::Entry& at = model_.entries[entry];
            order[firstSlot_[entry] + slot] = next++;
            if (slot == at.instances.size()) {
                if (stack_.size() == watchDepth)
                    watchDepth = noIndex;
                stack_.pop_back();
                continue;
            }
            ++stack_.back().second;
            const UnitModel::Instance& instance = model_.instances[at.instances[slot]];
            if (instance.directive == removed)
                continue;
            const std::size_t to = model_.directives[instance.directive].to;
            const UnitModel::File& file = model_.files[to];
            std::size_t child = noIndex;
            if (once_[to] == 0) {
                child = instance.child;
            } else if (entered_[to] == 0) {
                entered_[to] = 1;
                child = file.entries[0];
            }
            if (child == noIndex)
                continue;
            enteredAt_[child] = at.instances[slot];
            stack_.push_back({ child, 0 });
            if (watchDepth == noIndex && instance.directive == watch)
                watchDepth = stack_.size();
            if (watchDepth != noIndex)
                moved_.push_back(child);
        }
    }

    const std::vector<std::size_t>& moved() const { return moved_; }

    // The instance at which the last walk entered entry, one it entered other than its root.
    std::size_t enteredAt(std::size_t entry) const { return enteredAt_[entry]; }

    // Whether the replay enters file once, at the first #include left naming it.
    bool once(std::size_t file) const { return once_[file] != 0; }

    // The rank order gives slot `slot` of entry `entry`; noIndex when the replay drops its code.
    std::size_t at(const std::vector<std::size_t>& order, std::size_t entry, std::size_t slot) const
    {
        return order[firstSlot_[entry] + slot];
    }

    // Whether order meets use: a declaration of its entity (its definition when the use needs a
    // complete type) comes before it, or comes anywhere for a use the parse met only through a
    // later declaration (late). Declarations in entries [without.first, without.second) do not
    // count.
    bool met(const UnitModel::Use& use, const std::vector<std::size_t>& order, bool late,
             std::pair<std::size_t, std::size_t> without = {}) const
    {
        return metBy(use, order, late, [&](const UnitModel::Place& place) {
            return place.entry < without.first || place.entry >= without.second;
        });
    }

    // Whether a declaration that passes test, given its place, meets use in order (see met).
    template <class Test>
    bool metBy(const UnitModel::Use& use, const std::vector<std::size_t>& order, bool late, Test test) const
    {
        const std::size_t useAt = at(order, use.entry, use.slot);
        for (std::size_t p : model_.entities[use.entity].places)
            if (test(model_.places[p]) && meetsAt(use, useAt, model_.places[p], order, late) != noIndex)
                return true;
        return false;
    }

    // The first declaration in order that meets use (see met), or noIndex.
    std::size_t provider(const UnitModel::Use& use, const std::vector<std::size_t>& order, bool late) const
    {
        const std::size_t useAt = at(order, use.entry, use.slot);
        std::size_t best = noIndex;
        std::size_t bestAt = noIndex;
        for (std::size_t p : model_.entities[use.entity].places) {
            const UnitModel::Place& place = model_.places[p];
            const std::size_t placeAt = meetsAt(use, useAt, place, order, late);
            if (placeAt != noIndex &&
                (best == noIndex || placeAt < bestAt || (placeAt == bestAt && place.at < model_.places[best].at))) {
                best = p;
                bestAt = placeAt;
            }
        }
        return best;
    }

private:
    // The rank of place's slot in order when place meets use there, use being at rank useAt; else
    // noIndex.
    std::size_t meetsAt(const UnitModel::Use& use, std::size_t useAt, const UnitModel::Place& place,
                        const std::vector<std::size_t>& order, bool late) const
    {
        if (use.complete && !place.definition)
            return noIndex;
        const std::size_t placeAt = at(order, place.entry, place.slot);
        return placeAt != noIndex && (late || placeAt < useAt || (placeAt == useAt && place.at < use.at)) ? placeAt
                                                                                                          : noIndex;
    }

    const UnitModel& model_;
    std::size_t slots_ = 0;
    std::vector<std::size_t> firstSlot_; // entry -> index of its slot 0 in an order
    std::vector<char> entered_;          // file -> entered so far in this walk
    std::vector<char> once_;             // file -> enters once (see once)
    std::vector<std::size_t> enteredAt_; // entry -> the instance the last walk entered it at
    std::vector<std::size_t> moved_;
    std::vector<std::pair<std::size_t, std::size_t>> stack_; // (entry, next slot)
};

// Judges each project header the replay enters once standing alone, then each project #include of a
// unit whose includes can be replayed, deleted alone: whether code in its own file then misses a
// declaration, in the unit or, for a header judged standing alone, there too; which other files'
// code misses one; and which #if would decide otherwise, which leaves it unjudged. A header left
// unjudged alone keeps an #include without which its replay alone misses a name. Fills report.gaps,
// report.unjudgedAlone, report.verdicts, report.lateUses and each heavy header's `referenced`.
void judgeIncludes(const UnitModel& model, UnitHeaderReport& report)
{
    Replayer replayer(model);
    std::vector<std::size_t> baseline, base, order;
    replayer.walk(0, noIndex, baseline);
    // The parse made the entries in preorder, so the subtree of e is the entries [e, e + size[e]).
    std::vector<std::size_t> size(model.entries.size(), 1);
    for (std::size_t e = model.entries.size(); e-- > 1;)
        size[model.entries[e].parent] += size[e];
    std::vector<char> late(model.uses.size(), 0);
    std::vector<std::vector<std::size_t>> usesIn(model.entries.size());
    std::vector<std::vector<std::size_t>> usesOf(model.entities.size());
    std::vector<std::size_t> projectUses, conditionUses;
    for (std::size_t u = 0; u < model.uses.size(); ++u) {
        const UnitModel::Use& use = model.uses[u];
        late[u] = !replayer.met(use, baseline, false);
        report.lateUses += late[u];
        usesIn[use.entry].push_back(u);
        usesOf[use.entity].push_back(u);
        if (!model.files[model.entries[use.entry].file].rel.empty())
            projectUses.push_back(u);
        if (use.condition)
            conditionUses.push_back(u);
    }
    std::vector<std::vector<std::size_t>> placedIn(model.entries.size());
    for (const UnitModel::Place& place : model.places)
        placedIn[place.entry].push_back(place.entity);

    // Project code needs a heavy header when some use of it is met only by declarations in what the
    // header's entry brought in.
    for (auto& [name, heavy] : report.heavyHeaders) {
        const std::pair<std::size_t, std::size_t> subtree{ heavy.entry, heavy.entry + size[heavy.entry] };
        heavy.referenced = std::any_of(projectUses.begin(), projectUses.end(), [&](std::size_t u) {
            return replayer.met(model.uses[u], baseline, late[u]) &&
                   !replayer.met(model.uses[u], baseline, late[u], subtree);
        });
    }

    // Each project header the replay enters once, standing alone. An #if there whose macro the unit
    // defines before it and the header alone does not would decide otherwise, so the header's code
    // alone may not be what the parse saw: the header is left unjudged. Otherwise a use in its own
    // code that the unit meets before it and the header alone does not is a gap, given by the first
    // declaration that meets it in the unit, or rather by the outermost file a project file
    // includes to reach that declaration. A use the unit meets only through a declaration after it
    // (a friend class, a member type a source file defines) is none: nothing before it was needed.
    // file -> 1 for a project header judged standing alone, 2 for one left unjudged alone
    std::vector<char> alone(model.files.size(), 0);
    for (std::size_t f = 1; f < model.files.size(); ++f) {
        const UnitModel::File& file = model.files[f];
        if (file.rel.empty() || !replayer.once(f))
            continue;
        replayer.walk(file.entries[0], noIndex, base);
        std::map<std::size_t, unsigned> conditions;
        for (std::size_t u : conditionUses) {
            const UnitModel::Use& use = model.uses[u];
            if (replayer.at(base, use.entry, use.slot) == noIndex || replayer.met(use, base, late[u]) ||
                !replayer.met(use, baseline, late[u]))
                continue;
            auto [it, added] = conditions.emplace(model.entries[use.entry].file, use.at.line);
            if (!added)
                it->second = std::min(it->second, use.at.line);
        }
        if (!conditions.empty()) {
            report.unjudgedAlone.push_back({ f, std::move(conditions) });
            alone[f] = 2;
            continue;
        }
        alone[f] = 1;
        std::map<std::size_t, UnitHeaderReport::Gap> gaps; // provider entry -> its gap
        for (std::size_t u : usesIn[file.entries[0]]) {
            const UnitModel::Use& use = model.uses[u];
            if (late[u] != 0 || replayer.met(use, base, false))
                continue;
            const std::size_t place = replayer.provider(use, baseline, late[u]);
            if (place == noIndex)
                continue;
            std::size_t entry = model.places[place].entry;
            while (entry != 0 && model.files[model.entries[entry].file].rel.empty() &&
                   model.files[model.entries[model.entries[entry].parent].file].rel.empty())
                entry = model.entries[entry].parent;
            auto [gap, added] = gaps.try_emplace(entry);
            if (added || use.at < gap->second.at)
                gap->second = { f, entry, use.at, model.entities[use.entity].name, {} };
        }
        for (auto& [entry, gap] : gaps)
            report.gaps.push_back(std::move(gap));
    }

    // The uses moving or dropping entries can reach: uses in them, and uses of what they declare.
    std::vector<std::size_t> affected;
    std::vector<std::size_t> useSeen(model.uses.size(), noIndex);
    std::vector<std::size_t> entitySeen(model.entities.size(), noIndex);
    std::size_t pass = 0;
    const auto reach = [&](const std::vector<std::size_t>& entries) {
        ++pass;
        affected.clear();
        const auto add = [&](std::size_t u) {
            if (useSeen[u] != pass) {
                useSeen[u] = pass;
                affected.push_back(u);
            }
        };
        for (std::size_t e : entries) {
            for (std::size_t u : usesIn[e])
                add(u);
            for (std::size_t entity : placedIn[e]) {
                if (entitySeen[entity] == pass)
                    continue;
                entitySeen[entity] = pass;
                for (std::size_t u : usesOf[entity])
                    add(u);
            }
        }
    };

    // Which kind of removable #include d is (README "forge headers"). Code in d's own file uses a
    // name d brings in when a declaration that meets a use after d lies in a file d brings in (the
    // file it names and every file that one includes, entered or skipped) and none lies in the file
    // itself, which needs no #include for a name it declares. Such a use is met through another
    // #include too: the one, in the use's file or else in root's, through which the declaration
    // meeting it first comes once d is deleted, in a replay from root (d's header when the header
    // is replayed standing alone, else the unit). Sets verdict.usedHere, and verdict.alsoThrough to
    // the first such #include, the use's file's before root's, then by line.
    std::vector<std::vector<std::size_t>> includes(model.files.size());
    for (const UnitModel::Directive& directive : model.directives)
        includes[directive.from].push_back(directive.to);
    std::vector<char> brought(model.files.size());
    std::vector<std::size_t> pending;
    const auto classify = [&](std::size_t d, std::size_t root, UnitHeaderReport::Verdict& verdict) {
        const UnitModel::Directive& directive = model.directives[d];
        std::fill(brought.begin(), brought.end(), 0);
        brought[directive.to] = 1;
        pending.assign(1, directive.to);
        while (!pending.empty()) {
            const std::size_t f = pending.back();
            pending.pop_back();
            for (std::size_t to : includes[f]) {
                if (brought[to] == 0) {
                    brought[to] = 1;
                    pending.push_back(to);
                }
            }
        }
        const auto rank = [&](std::size_t x) {
            return std::pair{ model.directives[x].from != directive.from, model.directives[x].line };
        };
        const auto inOwnFile = [&](const UnitModel::Place& place) {
            return model.entries[place.entry].file == directive.from;
        };
        const auto inBrought = [&](const UnitModel::Place& place) { return brought[model.entries[place.entry].file] != 0; };
        bool walked = false;
        for (std::size_t e : model.files[directive.from].entries) {
            const std::vector<std::size_t>& met = model.entries[e].instances;
            std::size_t after = 0; // the slot just after d
            while (after < met.size() && model.instances[met[after]].directive != d)
                ++after;
            ++after;
            for (std::size_t u : usesIn[e]) {
                const UnitModel::Use& use = model.uses[u];
                if (use.slot < after || replayer.metBy(use, baseline, late[u], inOwnFile) ||
                    !replayer.metBy(use, baseline, late[u], inBrought))
                    continue;
                verdict.usedHere = true;
                if (!walked) {
                    replayer.walk(root, d, order);
                    walked = true;
                }
                const std::size_t place = replayer.provider(use, order, late[u]);
                std::size_t entry = place == noIndex ? root : model.places[place].entry;
                std::size_t through = noIndex;
                while (entry != root && entry != use.entry) {
                    through = replayer.enteredAt(entry);
                    entry = model.instances[through].entry;
                }
                if (through != noIndex &&
                    (verdict.alsoThrough == noIndex || rank(model.instances[through].directive) < rank(verdict.alsoThrough)))
                    verdict.alsoThrough = model.instances[through].directive;
            }
        }
    };

    for (std::size_t d = 0; d < model.directives.size(); ++d) {
        const UnitModel::Directive& directive = model.directives[d];
        const UnitModel::File& from = model.files[directive.from];
        if (from.rel.empty())
            continue;
        UnitHeaderReport::Verdict verdict;
        verdict.directive = d;
        // The entities whose declarations its own file misses without it, while all it misses are
        // declarations (forward).
        std::set<std::size_t> declare;
        bool forward = true;
        // Deletes it in the walk from root: a use met before that is still there must still be met.
        // Without claims, a use it misses only keeps the #include.
        const auto judge = [&](std::size_t root, bool claims) {
            replayer.walk(root, noIndex, base, d);
            reach(replayer.moved());
            if (affected.empty())
                return;
            replayer.walk(root, d, order);
            for (std::size_t u : affected) {
                const UnitModel::Use& use = model.uses[u];
                if (replayer.at(base, use.entry, use.slot) == noIndex || !replayer.met(use, base, late[u]) ||
                    replayer.at(order, use.entry, use.slot) == noIndex || replayer.met(use, order, late[u]))
                    continue;
                if (!claims) {
                    verdict.neededHere = true;
                    forward = false;
                    return;
                }
                const std::size_t file = model.entries[use.entry].file;
                if (use.condition) {
                    auto [it, added] = verdict.conditions.emplace(file, use.at.line);
                    if (!added)
                        it->second = std::min(it->second, use.at.line);
                    continue;
                }
                if (file == directive.from) {
                    verdict.neededHere = true;
                    forward = forward && !use.complete;
                    if (!forward)
                        return;
                    declare.insert(use.entity);
                    continue;
                }
                auto [it, added] = verdict.neededBy.emplace(file, use.at.line);
                if (!added)
                    it->second = std::min(it->second, use.at.line);
            }
        };
        judge(0, true);
        // A header judged standing alone must also still compile there, with declarations in place
        // of the #include too. One left unjudged alone keeps an #include its replay alone misses a
        // name without: that replay may not be what the header compiles alone, so it withholds a
        // verdict but gives none.
        if (forward && alone[directive.from] != 0)
            judge(from.entries[0], alone[directive.from] == 1);
        if (verdict.neededHere && forward && verdict.neededBy.empty() && verdict.conditions.empty()) {
            for (std::size_t entity : declare) {
                verdict.forwardLeftOut = verdict.forwardLeftOut || model.entities[entity].forward.empty();
                verdict.forward.push_back(model.entities[entity].forward);
            }
            std::sort(verdict.forward.begin(), verdict.forward.end());
            verdict.forward.erase(std::unique(verdict.forward.begin(), verdict.forward.end()), verdict.forward.end());
        }
        if (verdict.neededHere) {
            verdict.neededBy.clear();
            verdict.conditions.clear();
        } else if (verdict.neededBy.empty() && verdict.conditions.empty()) {
            classify(d, alone[directive.from] != 0 ? from.entries[0] : 0, verdict);
        }
        report.verdicts.push_back(std::move(verdict));
    }
}

// Each file's weight in a unit: its parse time per unit from costs, or, with no costs, its bytes at
// each entry. A file the unit never entered weighs nothing.
std::vector<double> fileWeights(const UnitModel& model, const HeaderCosts* costs)
{
    std::vector<double> weight(model.files.size(), 0.0);
    for (std::size_t f = 0; f < model.files.size(); ++f) {
        const UnitModel::File& file = model.files[f];
        if (file.entries.empty())
            continue;
        if (costs == nullptr) {
            weight[f] = static_cast<double>(file.bytes) * static_cast<double>(file.entries.size());
        } else if (const auto cost = costs->find(file.key); cost != costs->end()) {
            weight[f] = cost->second;
        }
    }
    return weight;
}

// What deleting each #include line saves in a unit: the weight of the files only it brings in, the
// files it dominates from the unit's file in the graph where every #include line, skipped ones too,
// is a node between its file and the file it names. weight: per file. Indexed by directive.
std::vector<double> directiveSavings(const UnitModel& model, const std::vector<double>& weight)
{
    const std::size_t files = model.files.size();
    std::vector<std::vector<std::size_t>> succs(files + model.directives.size());
    for (std::size_t d = 0; d < model.directives.size(); ++d) {
        succs[model.directives[d].from].push_back(files + d);
        succs[files + d].push_back(model.directives[d].to);
    }
    const std::vector<std::size_t> idom = immediateDominators(succs, 0);
    std::vector<std::vector<std::size_t>> children(succs.size());
    for (std::size_t v = 1; v < succs.size(); ++v)
        if (idom[v] != dominatorUnreachable)
            children[idom[v]].push_back(v);
    // The dominator tree in breadth-first order; summed back to front, children before parents.
    std::vector<std::size_t> order{ 0 };
    for (std::size_t i = 0; i < order.size(); ++i)
        order.insert(order.end(), children[order[i]].begin(), children[order[i]].end());
    std::vector<double> subtree(succs.size(), 0.0);
    for (std::size_t i = order.size(); i-- > 1;) {
        const std::size_t v = order[i];
        if (v < files)
            subtree[v] += weight[v];
        subtree[idom[v]] += subtree[v];
    }
    return { subtree.begin() + static_cast<std::ptrdiff_t>(files), subtree.end() };
}

// reads: gains the files the parse read, and each file the model names by a relative path, which
// the model's sizes and the #include lines are read through relative to forge's working directory.
void analyzeHeaderUnit(const LibClangApi& lib, CXIndex index, const DatabaseUnit& unit, std::string_view root,
                       const std::unordered_set<std::string>& heavyWatchlist, UnitHeaderReport& report, UnitReads& reads)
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

    addParsedFiles(lib, tu, reads.parsed);
    report.model = buildUnitModel(lib, tu, root);
    const UnitModel& model = report.model;
    for (const UnitModel::File& file : model.files)
        if (!isAbsolutePath(file.path))
            reads.extra.push_back(file.path);

    // The exact file graph: an edge for every #include, entered or skipped.
    std::vector<std::vector<std::size_t>> edges(model.files.size());
    for (const UnitModel::Directive& directive : model.directives) {
        edges[directive.from].push_back(directive.to);
        report.directIncludeCount += directive.from == 0;
    }
    // The files a file's #includes lead to, itself included, and their bytes.
    const auto closure = [&](std::size_t start) {
        std::vector<char> seen(model.files.size(), 0);
        std::vector<std::size_t> pending{ start };
        seen[start] = 1;
        std::pair<std::size_t, std::uint64_t> total{ 0, 0 };
        while (!pending.empty()) {
            const std::size_t f = pending.back();
            pending.pop_back();
            ++total.first;
            total.second += model.files[f].bytes;
            for (std::size_t to : edges[f]) {
                if (seen[to] == 0) {
                    seen[to] = 1;
                    pending.push_back(to);
                }
            }
        }
        return total;
    };
    for (std::size_t f = 1; f < model.files.size(); ++f) {
        const UnitModel::File& file = model.files[f];
        if (file.entries.empty())
            continue;
        ++report.transitiveFileCount;
        report.transitiveBytes += file.bytes;
        std::string matchedName;
        if (!matchesHeavyHeader(file.key, heavyWatchlist, matchedName))
            continue;
        const auto [files, bytes] = closure(f);
        auto& heavy = report.heavyHeaders[matchedName];
        if (heavy.name.empty()) {
            heavy.name = matchedName;
            heavy.resolvedPath = file.path;
            heavy.isSystem = file.rel.empty();
            heavy.entry = file.entries[0];
        }
        heavy.transitiveFiles = std::max(heavy.transitiveFiles, files);
        heavy.transitiveBytes = std::max(heavy.transitiveBytes, bytes);
    }
    // The (project header, line) pairs whose #include, entered or skipped, leads to a watched heavy
    // header: from each #include naming it, up its entries to the nearest project header other than
    // the unit's file.
    for (const UnitModel::Instance& instance : model.instances) {
        std::string matchedName;
        if (!matchesHeavyHeader(model.files[model.directives[instance.directive].to].key, heavyWatchlist, matchedName))
            continue;
        const auto heavy = report.heavyHeaders.find(matchedName);
        if (heavy == report.heavyHeaders.end())
            continue;
        unsigned line = model.directives[instance.directive].line;
        for (std::size_t entry = instance.entry; entry != 0;) {
            const UnitModel::Entry& at = model.entries[entry];
            if (!model.files[at.file].rel.empty()) {
                const std::pair<std::string, unsigned> via{ model.files[at.file].rel, line };
                auto& list = heavy->second.viaProjectHeaders;
                if (std::find(list.begin(), list.end(), via) == list.end())
                    list.push_back(via);
                break;
            }
            line = model.directives[model.instances[at.instance].directive].line;
            entry = at.parent;
        }
    }

    // Each #include as written, and whether a keep pragma marks it, from its file's text.
    std::map<std::size_t, std::pair<std::string, std::vector<std::string_view>>> texts;
    const auto linesOf = [&](const UnitModel::Directive& directive) -> const std::vector<std::string_view>& {
        auto [text, added] = texts.try_emplace(directive.from);
        if (added) {
            text->second.first = readFile(model.files[directive.from].path).value_or(std::string());
            text->second.second = splitLines(text->second.first);
        }
        return text->second.second;
    };
    report.written.assign(model.directives.size(), std::string());
    report.kept.assign(model.directives.size(), 0);
    for (std::size_t d = 0; d < model.directives.size(); ++d) {
        const UnitModel::Directive& directive = model.directives[d];
        if (model.files[directive.from].rel.empty())
            continue;
        report.written[d] = extractIncludeSpelling(linesOf(directive), directive.line, model.files[directive.to].path);
        report.kept[d] = lineHasKeepPragma(linesOf(directive), directive.line) ? 1 : 0;
    }

    if (!model.problem.empty())
        return;
    judgeIncludes(model, report);
    for (UnitHeaderReport::Gap& gap : report.gaps) {
        if (gap.provider == 0)
            continue;
        const UnitModel::Directive& directive =
            model.directives[model.instances[model.entries[gap.provider].instance].directive];
        gap.include = extractIncludeSpelling(linesOf(directive), directive.line, model.files[directive.to].path);
    }
}

// A unit's report as aggregateHeaderReports, cutHeader and choosePch read it, for the result
// cache: of the model, its files, directives, the file of each entry, problem and graphComplete;
// not the uses, which serve only judgeIncludes, nor the unit's file, which is the unit's own.
void writeUnitHeaders(JsonWriter& json, const UnitHeaderReport& report)
{
    const UnitModel& model = report.model;
    const auto lines = [&](const std::map<std::size_t, unsigned>& byFile) {
        json.beginArray();
        for (const auto& [file, line] : byFile)
            json.beginObject().key("file").integer(file).key("line").integer(line).endObject();
        json.endArray();
    };
    json.beginObject().key("files").beginArray();
    for (const UnitModel::File& file : model.files) {
        json.beginObject()
            .key("key")
            .string(file.key)
            .key("path")
            .string(file.path)
            .key("rel")
            .string(file.rel)
            .key("bytes")
            .integer(file.bytes)
            .key("entries")
            .beginArray();
        for (std::size_t entry : file.entries)
            json.integer(entry);
        json.endArray().endObject();
    }
    json.endArray().key("directives").beginArray();
    for (const UnitModel::Directive& directive : model.directives)
        json.beginObject().key("from").integer(directive.from).key("to").integer(directive.to).key("line").integer(directive.line).endObject();
    json.endArray().key("entries").beginArray();
    for (const UnitModel::Entry& entry : model.entries)
        json.integer(entry.file);
    json.endArray()
        .key("problem")
        .string(model.problem)
        .key("graphComplete")
        .boolean(model.graphComplete)
        .key("directIncludeCount")
        .integer(report.directIncludeCount)
        .key("transitiveFileCount")
        .integer(report.transitiveFileCount)
        .key("transitiveBytes")
        .integer(report.transitiveBytes)
        .key("heavyHeaders")
        .beginArray();
    for (const auto& [name, heavy] : report.heavyHeaders) {
        json.beginObject()
            .key("name")
            .string(name)
            .key("resolvedPath")
            .string(heavy.resolvedPath)
            .key("transitiveFiles")
            .integer(heavy.transitiveFiles)
            .key("transitiveBytes")
            .integer(heavy.transitiveBytes)
            .key("viaProjectHeaders")
            .beginArray();
        for (const auto& [rel, line] : heavy.viaProjectHeaders)
            json.beginObject().key("rel").string(rel).key("line").integer(line).endObject();
        json.endArray().key("isSystem").boolean(heavy.isSystem).key("referenced").boolean(heavy.referenced).endObject();
    }
    json.endArray().key("written").beginArray();
    for (const std::string& written : report.written)
        json.string(written);
    json.endArray().key("kept").beginArray();
    for (char kept : report.kept)
        json.boolean(kept != 0);
    json.endArray().key("verdicts").beginArray();
    for (const UnitHeaderReport::Verdict& verdict : report.verdicts) {
        json.beginObject()
            .key("directive")
            .integer(verdict.directive)
            .key("neededHere")
            .boolean(verdict.neededHere)
            .key("neededBy");
        lines(verdict.neededBy);
        json.key("conditions");
        lines(verdict.conditions);
        json.key("forward").beginArray();
        for (const std::string& line : verdict.forward)
            json.string(line);
        json.endArray().key("forwardLeftOut").boolean(verdict.forwardLeftOut).key("usedHere").boolean(verdict.usedHere).key("alsoThrough");
        if (verdict.alsoThrough == noIndex)
            json.null();
        else
            json.integer(verdict.alsoThrough);
        json.endObject();
    }
    json.endArray().key("lateUses").integer(report.lateUses).key("gaps").beginArray();
    for (const UnitHeaderReport::Gap& gap : report.gaps)
        json.beginObject()
            .key("header")
            .integer(gap.header)
            .key("provider")
            .integer(gap.provider)
            .key("line")
            .integer(gap.at.line)
            .key("column")
            .integer(gap.at.column)
            .key("name")
            .string(gap.name)
            .key("include")
            .string(gap.include)
            .endObject();
    json.endArray().key("unjudgedAlone").beginArray();
    for (const UnitHeaderReport::Unjudged& unjudged : report.unjudgedAlone) {
        json.beginObject().key("header").integer(unjudged.header).key("conditions");
        lines(unjudged.conditions);
        json.endObject();
    }
    json.endArray().endObject();
}

// What writeUnitHeaders wrote, with unitFile as the unit's file; nothing when stored lacks or
// mistypes a field or holds an index out of the range of what it indexes.
std::optional<UnitHeaderReport> readUnitHeaders(const JsonValue& stored, const std::string& unitFile)
{
    StoredReader read;
    UnitHeaderReport report;
    report.unitFile = unitFile;
    UnitModel& model = report.model;
    std::span<const JsonValue> files = read.array(stored, "files");
    std::span<const JsonValue> entries = read.array(stored, "entries");
    std::span<const JsonValue> directives = read.array(stored, "directives");
    // An index into list, which has size entries; out of range sets read.ok to false.
    const auto index = [&](const JsonValue& object, std::string_view key, std::size_t size) {
        const auto value = read.integer<std::size_t>(object, key);
        read.ok = read.ok && value < size;
        return value;
    };
    const auto lines = [&](const JsonValue& object, std::string_view key) {
        std::map<std::size_t, unsigned> byFile;
        for (const JsonValue& at : read.array(object, key))
            byFile.emplace(index(at, "file", files.size()), read.integer<unsigned>(at, "line"));
        return byFile;
    };
    for (const JsonValue& f : files) {
        UnitModel::File file;
        file.key = read.string(f, "key");
        file.path = read.string(f, "path");
        file.rel = read.string(f, "rel");
        file.bytes = read.integer<std::uint64_t>(f, "bytes");
        for (const JsonValue& entry : read.array(f, "entries")) {
            read.ok = read.ok && entry.isNumber() && entry.intVal && *entry.intVal >= 0 &&
                      static_cast<std::uint64_t>(*entry.intVal) < entries.size();
            file.entries.push_back(entry.intVal ? static_cast<std::size_t>(*entry.intVal) : 0);
        }
        model.files.push_back(std::move(file));
    }
    for (const JsonValue& d : directives)
        model.directives.push_back({ index(d, "from", files.size()), index(d, "to", files.size()), read.integer<unsigned>(d, "line") });
    for (const JsonValue& entry : entries) {
        read.ok = read.ok && entry.isNumber() && entry.intVal && *entry.intVal >= 0 &&
                  static_cast<std::uint64_t>(*entry.intVal) < files.size();
        UnitModel::Entry e;
        e.file = entry.intVal ? static_cast<std::size_t>(*entry.intVal) : 0;
        model.entries.push_back(e);
    }
    model.problem = read.string(stored, "problem");
    model.graphComplete = read.boolean(stored, "graphComplete");
    report.directIncludeCount = read.integer<std::size_t>(stored, "directIncludeCount");
    report.transitiveFileCount = read.integer<std::size_t>(stored, "transitiveFileCount");
    report.transitiveBytes = read.integer<std::uint64_t>(stored, "transitiveBytes");
    for (const JsonValue& h : read.array(stored, "heavyHeaders")) {
        UnitHeaderReport::HeavyPresence heavy;
        heavy.name = read.string(h, "name");
        heavy.resolvedPath = read.string(h, "resolvedPath");
        heavy.transitiveFiles = read.integer<std::size_t>(h, "transitiveFiles");
        heavy.transitiveBytes = read.integer<std::uint64_t>(h, "transitiveBytes");
        for (const JsonValue& via : read.array(h, "viaProjectHeaders"))
            heavy.viaProjectHeaders.emplace_back(read.string(via, "rel"), read.integer<unsigned>(via, "line"));
        heavy.isSystem = read.boolean(h, "isSystem");
        heavy.referenced = read.boolean(h, "referenced");
        std::string name = heavy.name;
        report.heavyHeaders.emplace(std::move(name), std::move(heavy));
    }
    report.written = read.strings(stored, "written");
    for (const JsonValue& kept : read.array(stored, "kept")) {
        read.ok = read.ok && kept.isBool();
        report.kept.push_back(kept.boolVal ? 1 : 0);
    }
    read.ok = read.ok && report.written.size() == model.directives.size() && report.kept.size() == model.directives.size();
    for (const JsonValue& v : read.array(stored, "verdicts")) {
        UnitHeaderReport::Verdict verdict;
        verdict.directive = index(v, "directive", directives.size());
        verdict.neededHere = read.boolean(v, "neededHere");
        verdict.neededBy = lines(v, "neededBy");
        verdict.conditions = lines(v, "conditions");
        verdict.forward = read.strings(v, "forward");
        verdict.forwardLeftOut = read.boolean(v, "forwardLeftOut");
        verdict.usedHere = read.boolean(v, "usedHere");
        const JsonValue* also = v.get("alsoThrough");
        if (also == nullptr || !also->isNull())
            verdict.alsoThrough = index(v, "alsoThrough", directives.size());
        report.verdicts.push_back(std::move(verdict));
    }
    report.lateUses = read.integer<std::size_t>(stored, "lateUses");
    for (const JsonValue& g : read.array(stored, "gaps")) {
        UnitHeaderReport::Gap gap;
        gap.header = index(g, "header", files.size());
        gap.provider = index(g, "provider", entries.size());
        gap.at.line = read.integer<unsigned>(g, "line");
        gap.at.column = read.integer<unsigned>(g, "column");
        gap.name = read.string(g, "name");
        gap.include = read.string(g, "include");
        report.gaps.push_back(std::move(gap));
    }
    for (const JsonValue& u : read.array(stored, "unjudgedAlone"))
        report.unjudgedAlone.push_back({ index(u, "header", files.size()), lines(u, "conditions") });
    if (!read.ok)
        return std::nullopt;
    return report;
}

// The options of forge headers that take the next argument as their value, and those that only
// select units or shape the report: every other option, --heavy, is in the key of its results.
constexpr std::string_view headersValuedOptions[] = { "--base", "--top", "-j", "--jobs", "--heavy", "--costs", "--cut", "--compile-commands" };
constexpr std::string_view headersUnkeyedOptions[] = { "--all", "--changed", "--base", "--text", "--top",
                                                       "-j", "--jobs", "--costs", "--cut", "--pch", "--compile-commands" };

// A project #include over every unit that met it.
struct IncludeSummary {
    std::string file; // project-relative
    unsigned line = 0;
    std::string include; // as written, with its delimiters
    bool keep = false;   // a keep pragma on its line
    std::size_t units = 0;    // units that met it
    std::size_t unjudged = 0; // of those, units whose #includes cannot be replayed
    std::size_t needed = 0;   // of those, units where code in its own file needs it
    std::map<std::string, unsigned> neededBy; // other project file -> first line whose code needs it
    // A file outside the project -> first line whose code needs it. The replay's known false needs
    // arise there (README "forge headers": what it cannot see), so one only such files need is left
    // unjudged.
    std::map<std::string, unsigned> systemNeededBy;
    std::map<std::string, unsigned> conditions; // file -> first #if line whose decision deleting it changes
    double savings = 0; // what only it brings in, summed over the units whose graph is complete (directiveSavings)
    std::size_t savingUnits = 0; // the judged units where that is more than nothing
    std::set<std::string> forward; // declarations that can replace it, over units (Verdict::forward)
    std::size_t forwardUnits = 0;  // units where only declarations its own file needs depend on it
    bool forwardLeftOut = false;   // in one of them, a declaration forwardDeclaration cannot write
    // In a unit where it can go, code in its own file uses a name it brings in (Verdict::usedHere),
    // and the first unit's other #include that brings the name too: file, line and as written.
    bool usedHere = false;
    std::string alsoThroughFile;
    unsigned alsoThroughLine = 0;
    std::string alsoThroughInclude;

    bool removable() const
    {
        return !keep && unjudged == 0 && needed == 0 && conditions.empty() && neededBy.empty() && systemNeededBy.empty();
    }
    bool neededOnlyByOthers() const
    {
        return !keep && unjudged == 0 && needed == 0 && conditions.empty() && !neededBy.empty();
    }
    // Only files outside the project need it, a need the replay cannot back: left unjudged.
    bool neededOnlyBySystem() const
    {
        return !keep && unjudged == 0 && needed == 0 && conditions.empty() && neededBy.empty() && !systemNeededBy.empty();
    }
    // Deleting it would change what an #if decides, which the replay does not evaluate again.
    bool changesConditions() const { return !keep && unjudged == 0 && needed == 0 && !conditions.empty(); }
    // Every unit it is in needs only declarations from it, in its own file.
    bool forwardable() const { return !keep && unjudged == 0 && units > 0 && forwardUnits == units; }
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
    std::size_t removableDirectIncludes = 0;
};

// The headers to precompile (`--pch`).
struct PchChoice {
    std::size_t units = 0;            // the units that would load it
    std::vector<std::string> headers; // what the PCH includes, which brings in the rest
    std::vector<std::string> excluded; // paths of the files kept out so every header is one a project file writes
    std::size_t files = 0;            // every chosen file
    std::uint64_t bytes = 0;          // their source
    double parseMs = 0;               // the parse time they save, over units
    double loadMs = 0;                // the time loading them adds, over units
};

// The fewest #include lines to delete so no selected unit reaches a header (`--cut`).
struct HeaderCut {
    struct Line {
        std::string file; // project-relative
        unsigned line = 0;
        std::string include;            // as written
        std::vector<std::string> drops; // the other files deleting it drops, the other lines deleted too
        double savings = 0;             // the weight of all it drops, the header too, summed over units
    };
    std::string header;
    std::size_t units = 0; // units that reach it
    std::vector<Line> lines;
};

// A project header that does not compile alone, by a file that gives it a missing name, over units.
struct GapSummary {
    std::string header;
    Position at;          // where the header first uses a name the provider gives
    std::string name;     // what that use names
    std::string provider; // project-relative, or a system header's path
    std::string include;  // the #include bringing it in, as written; empty when a unit's file gives it
    std::size_t units = 0;
};

// A project header the replay cannot judge standing alone, over units.
struct UnjudgedAloneSummary {
    std::string header;
    std::map<std::string, unsigned> conditions; // file -> first #if line that would decide otherwise
    std::size_t units = 0;
};

struct HeadersAnalysis {
    std::size_t unitsAnalyzed = 0;
    std::size_t directIncludesChecked = 0;
    std::size_t lateUses = 0;
    bool costsInMs = false; // savings are --costs parse times, else bytes
    std::vector<IncludeSummary> includes; // every project #include met, by file and line
    std::vector<GapSummary> notSelfContained;
    std::vector<UnjudgedAloneSummary> unjudgedAlone;
    std::vector<HeavyHeaderSummary> heavyHeaders;
    std::vector<UnitWeightSummary> heaviestUnits;
    std::vector<std::pair<std::string, std::string>> notReplayed; // (unit, why its #includes cannot be replayed)
    std::optional<HeaderCut> cut;                                 // --cut
    std::optional<PchChoice> pch;                                 // --pch
};

// costs: each header's parse time per unit (--costs); null to weigh headers by bytes.
HeadersAnalysis aggregateHeaderReports(const std::vector<UnitHeaderReport>& unitReports, const HeaderCosts* costs)
{
    HeadersAnalysis out;
    out.unitsAnalyzed = unitReports.size();
    out.costsInMs = costs != nullptr;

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
    std::map<std::pair<std::string, unsigned>, IncludeSummary> includes;
    std::map<std::pair<std::string, std::string>, GapSummary> gaps; // (header, provider) -> summary
    std::map<std::string, UnjudgedAloneSummary> unjudgedAlone;          // header -> summary

    for (const UnitHeaderReport& rep : unitReports) {
        const UnitModel& model = rep.model;
        out.directIncludesChecked += rep.directIncludeCount;
        out.lateUses += rep.lateUses;
        if (!model.problem.empty())
            out.notReplayed.push_back({ rep.unitFile, model.problem });
        const std::vector<double> savings =
            model.graphComplete ? directiveSavings(model, fileWeights(model, costs)) : std::vector<double>();
        for (std::size_t d = 0; d < model.directives.size(); ++d) {
            const UnitModel::Directive& directive = model.directives[d];
            if (model.files[directive.from].rel.empty())
                continue;
            IncludeSummary& summary = includes[{ model.files[directive.from].rel, directive.line }];
            summary.include = rep.written[d];
            summary.keep = rep.kept[d] != 0;
            ++summary.units;
            summary.unjudged += model.problem.empty() ? 0 : 1;
            if (!savings.empty()) {
                summary.savings += savings[d];
                summary.savingUnits += savings[d] > 0 ? 1 : 0;
            }
        }
        std::size_t removableHere = 0;
        for (const UnitHeaderReport::Verdict& verdict : rep.verdicts) {
            const UnitModel::Directive& directive = model.directives[verdict.directive];
            IncludeSummary& summary = includes[{ model.files[directive.from].rel, directive.line }];
            summary.needed += verdict.neededHere ? 1 : 0;
            if (!verdict.forward.empty() || verdict.forwardLeftOut) {
                ++summary.forwardUnits;
                summary.forwardLeftOut = summary.forwardLeftOut || verdict.forwardLeftOut;
                summary.forward.insert(verdict.forward.begin(), verdict.forward.end());
            }
            for (const auto& [file, line] : verdict.neededBy) {
                const UnitModel::File& by = model.files[file];
                auto [it, added] = (by.rel.empty() ? summary.systemNeededBy : summary.neededBy).emplace(by.rel.empty() ? by.path : by.rel, line);
                if (!added)
                    it->second = std::min(it->second, line);
            }
            for (const auto& [file, line] : verdict.conditions) {
                const UnitModel::File& in = model.files[file];
                auto [it, added] = summary.conditions.emplace(in.rel.empty() ? in.path : in.rel, line);
                if (!added)
                    it->second = std::min(it->second, line);
            }
            summary.usedHere = summary.usedHere || verdict.usedHere;
            if (verdict.alsoThrough != noIndex && summary.alsoThroughFile.empty()) {
                const UnitModel::Directive& other = model.directives[verdict.alsoThrough];
                summary.alsoThroughFile = model.files[other.from].rel;
                summary.alsoThroughLine = other.line;
                summary.alsoThroughInclude = rep.written[verdict.alsoThrough];
            }
            if (directive.from == 0 && rep.kept[verdict.directive] == 0 && !verdict.neededHere && verdict.neededBy.empty() &&
                verdict.conditions.empty())
                ++removableHere;
        }
        for (const UnitHeaderReport::Gap& gap : rep.gaps) {
            const UnitModel::File& provider = model.files[model.entries[gap.provider].file];
            GapSummary& summary = gaps[{ model.files[gap.header].rel, provider.rel.empty() ? provider.path : provider.rel }];
            if (summary.units++ == 0 || gap.at < summary.at) {
                summary.at = gap.at;
                summary.name = gap.name;
            }
            if (summary.include.empty())
                summary.include = gap.include;
        }
        for (const UnitHeaderReport::Unjudged& unjudged : rep.unjudgedAlone) {
            UnjudgedAloneSummary& summary = unjudgedAlone[model.files[unjudged.header].rel];
            ++summary.units;
            for (const auto& [file, line] : unjudged.conditions) {
                const UnitModel::File& in = model.files[file];
                auto [it, added] = summary.conditions.emplace(in.rel.empty() ? in.path : in.rel, line);
                if (!added)
                    it->second = std::min(it->second, line);
            }
        }
        out.heaviestUnits.push_back(UnitWeightSummary{ rep.unitFile, rep.directIncludeCount, rep.transitiveFileCount,
                                                       rep.transitiveBytes, removableHere });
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
    for (auto& [key, summary] : includes) {
        summary.file = key.first;
        summary.line = key.second;
        out.includes.push_back(std::move(summary));
    }
    for (auto& [key, summary] : gaps) {
        summary.header = key.first;
        summary.provider = key.second;
        out.notSelfContained.push_back(std::move(summary));
    }
    for (auto& [header, summary] : unjudgedAlone) {
        summary.header = header;
        out.unjudgedAlone.push_back(std::move(summary));
    }

    for (auto& [name, acc] : heavyMap) {
        (void)name;
        HeavyHeaderSummary s;
        s.header = acc.header;
        s.resolvedPath = acc.resolvedPath;
        s.isSystem = acc.isSystem;
        s.includedByUnits = acc.includedByUnits;
        s.referencedByUnits = acc.referencedByUnits;
        s.wastedUnits = acc.includedByUnits - acc.referencedByUnits;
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

// What loading a precompiled header costs a unit, per MB of the source it holds: the largest load
// per MB measured (README "forge headers": clang-cl 23.1.1 on an i5-1035G4, forge.h's 5.84 MB of
// source loaded in 60.4 ms). Loading is far from proportional to the source, so this overcharges a
// larger set: a header in the PCH pays at least what it costs. A value to measure again on another
// machine.
constexpr double pchLoadMsPerSourceMb = 10.3;

// One #include directive between files numbered as in choosePch: from includes to; written is how
// the directive spells the file, as a pointer that outlives the call.
struct Include {
    std::size_t from, to;
    const std::string* written;
};

// A source of the chosen files: a strongly connected component (a cycle, or a lone file) that no
// arc from another component enters. Every other chosen file is reached from one, so it comes in
// through it.
struct PchSource {
    std::vector<std::size_t> members;  // ascending
    const std::string* written = nullptr; // how a project file's #include spells the lowest member that has one, else null
};

// The sources of the chosen files. Nodes 0 and 1 are the flow's source and sink and are never among
// them; an unchosen file has no arc here. chosen: per node; includes: every directive. A file's
// spelling is the first nonempty `written` of a directive from an unchosen file.
std::vector<PchSource> pchSources(const std::vector<bool>& chosen, const std::vector<Include>& includes)
{
    std::vector<std::vector<std::size_t>> inside(chosen.size()); // chosen file -> the chosen files it includes
    std::vector<const std::string*> spelling(chosen.size(), nullptr);
    for (const Include& include : includes) {
        if (!chosen[include.to])
            continue;
        if (chosen[include.from])
            inside[include.from].push_back(include.to);
        else if (spelling[include.to] == nullptr && !include.written->empty())
            spelling[include.to] = include.written;
    }
    const auto components = stronglyConnectedComponents(inside);
    std::vector<std::size_t> component(chosen.size());
    for (std::size_t c = 0; c < components.size(); ++c)
        for (std::size_t v : components[c])
            component[v] = c;
    std::vector<char> entered(components.size(), 0);
    for (std::size_t v = 0; v < inside.size(); ++v)
        for (std::size_t to : inside[v])
            if (component[to] != component[v])
                entered[component[to]] = 1;
    std::vector<PchSource> sources;
    for (std::size_t c = 0; c < components.size(); ++c) {
        if (entered[c] != 0 || components[c].front() < 2 || !chosen[components[c].front()])
            continue;
        PchSource source{ components[c], nullptr };
        for (std::size_t v : source.members)
            if (spelling[v] != nullptr) {
                source.written = spelling[v];
                break;
            }
        sources.push_back(std::move(source));
    }
    return sources;
}

// What the PCH includes, sorted: each source's spelling. pchSelect leaves no source without one.
std::vector<std::string> pchListing(const std::vector<bool>& chosen, const std::vector<Include>& includes)
{
    std::vector<std::string> listed;
    for (const PchSource& source : pchSources(chosen, includes))
        listed.push_back(*source.written);
    std::sort(listed.begin(), listed.end());
    return listed;
}

// The files the PCH holds and those kept out of it.
struct PchSelection {
    std::vector<bool> chosen;
    std::vector<bool> excluded;
};

// Picard's maximum-weight closure (see choosePch), then a repair for what a PCH needs of its first
// lines: each one must be an #include some project file writes, since a file nothing writes is
// reached in the units only through headers the set leaves out, and need not compile alone (clang's
// intrinsic sub-headers such as tbmintrin.h #error unless <x86intrin.h> brought them in). Every
// source with no member a project file writes is forced out (an unlimited arc to the target) and
// the closure solved again from scratch, until none is left; the exclusions only grow, so it ends.
// Each solve is exact given the exclusions, but "a file including it is chosen or a project file
// writes it" is an OR a closure cannot express, so the result is the best closure that keeps those
// files out, not a global optimum. weight: per node, integer nanoseconds (nodes 0 and 1 unused);
// unit: per node, nonzero for a unit's own file, which is never chosen; includes: every directive.
PchSelection pchSelect(const std::vector<i128>& weight, const std::vector<char>& unit, const std::vector<Include>& includes)
{
    PchSelection out;
    out.excluded.assign(weight.size(), false);
    for (;;) {
        Dinic flow(weight.size());
        for (std::size_t v = 2; v < weight.size(); ++v) {
            if (unit[v] != 0 || out.excluded[v])
                flow.addEdge(v, 1, 0, true);
            else if (weight[v] > 0)
                flow.addEdge(0, v, weight[v], false);
            else if (weight[v] < 0)
                flow.addEdge(v, 1, -weight[v], false);
        }
        for (const Include& include : includes)
            flow.addEdge(include.from, include.to, 0, true);
        flow.maxFlow(0, 1);
        out.chosen = flow.residualReachable(0);
        bool grew = false;
        for (const PchSource& source : pchSources(out.chosen, includes))
            if (source.written == nullptr)
                for (std::size_t v : source.members) {
                    out.excluded[v] = true;
                    grew = true;
                }
        if (!grew)
            return out;
    }
}

// The headers to precompile: Picard's maximum-weight closure, the set closed under #include whose
// parse time saved (each header's time per unit from costs, in every unit entering it) less the
// time every unit takes to load its source (pchLoadMsPerSourceMb) is largest. Each file is a node;
// a positive weight w hangs it from the source by an arc of capacity w, a negative one ties it to
// the target by one of -w; each #include is an unlimited arc from the including file to the
// included, and a unit's own file is tied to the target by an unlimited arc, so it is never chosen.
// The source side of a minimum cut (Dinic) is the set. Capacities are the weights in integer
// nanoseconds. pchSelect then keeps out the files no project #include writes.
std::expected<PchChoice, std::string> choosePch(const std::vector<UnitHeaderReport>& reports, const HeaderCosts& costs)
{
    PchChoice out;
    out.units = reports.size();
    std::unordered_map<std::string, std::size_t> node; // file key -> node; 0 the source, 1 the target
    std::vector<const UnitModel::File*> files{ nullptr, nullptr };
    std::vector<double> saved{ 0, 0 };
    std::vector<char> unit{ 0, 0 };
    std::vector<Include> includes;
    for (const UnitHeaderReport& report : reports) {
        const UnitModel& model = report.model;
        if (!model.graphComplete)
            return std::unexpected("--pch needs every unit's include graph; " + report.unitFile + ": " + model.problem);
        std::vector<std::size_t> id(model.files.size());
        for (std::size_t f = 0; f < model.files.size(); ++f) {
            auto [it, added] = node.emplace(model.files[f].key, files.size());
            if (added) {
                files.push_back(&model.files[f]);
                saved.push_back(0);
                unit.push_back(0);
            }
            id[f] = it->second;
            if (!model.files[f].entries.empty())
                if (const auto cost = costs.find(model.files[f].key); cost != costs.end())
                    saved[id[f]] += cost->second;
        }
        unit[id[0]] = 1;
        for (std::size_t d = 0; d < model.directives.size(); ++d)
            includes.push_back({ id[model.directives[d].from], id[model.directives[d].to], &report.written[d] });
    }
    const auto nanoseconds = [](double ms) { return static_cast<i128>(std::llround(ms * 1e6)); };
    const double loadMsPerByte = static_cast<double>(out.units) * pchLoadMsPerSourceMb / 1e6;
    std::vector<i128> weight(files.size(), 0);
    for (std::size_t v = 2; v < files.size(); ++v)
        weight[v] = nanoseconds(saved[v] - loadMsPerByte * static_cast<double>(files[v]->bytes));
    const PchSelection selection = pchSelect(weight, unit, includes);
    const std::vector<bool>& chosen = selection.chosen;
    for (std::size_t v = 2; v < files.size(); ++v) {
        if (selection.excluded[v])
            out.excluded.push_back(files[v]->path);
        if (!chosen[v])
            continue;
        ++out.files;
        out.bytes += files[v]->bytes;
        out.parseMs += saved[v];
        out.loadMs += loadMsPerByte * static_cast<double>(files[v]->bytes);
    }
    std::sort(out.excluded.begin(), out.excluded.end());
    out.headers = pchListing(chosen, includes);
    return out;
}

// Cuts the header name gives from every unit of reports: a minimum cut, by Dinic's maximum flow, of
// the union of the units' include graphs, where each #include line is two nodes joined by an arc of
// capacity 1 when it is a project #include without a keep pragma, and of unlimited capacity
// otherwise, as every other arc is. The source joins each unit's file; each file the name matches
// joins the target. Of the minimum cuts it takes the one nearest the header, which drops least
// else: the flow runs from the target over reversed arcs, and a line is cut when the residual graph
// reaches its far node and not its near one. costs: as fileWeights.
std::expected<HeaderCut, std::string> cutHeader(const std::vector<UnitHeaderReport>& reports, std::string_view name,
                                                const HeaderCosts* costs)
{
    HeaderCut out;
    out.header = std::string(name);
    const std::unordered_set<std::string> target{ headerPattern(name) };
    std::unordered_map<std::string, std::size_t> fileNode;            // file key -> node
    std::map<std::pair<std::string, unsigned>, std::size_t> lineNode; // (file key, line) -> near node; far is +1
    std::vector<std::tuple<std::size_t, std::size_t, bool>> arcs;    // (from, to, unlimited)
    std::size_t nodes = 2;                                            // 0 the source, 1 the target
    const auto fileId = [&](const UnitModel::File& file) {
        auto [it, added] = fileNode.emplace(file.key, nodes);
        if (added) {
            ++nodes;
            std::string matched;
            if (matchesHeavyHeader(file.key, target, matched))
                arcs.emplace_back(it->second, 1, true);
        }
        return it->second;
    };
    for (const UnitHeaderReport& report : reports) {
        const UnitModel& model = report.model;
        if (!model.graphComplete)
            return std::unexpected("--cut needs every unit's include graph; " + report.unitFile + ": " + model.problem);
        arcs.emplace_back(0, fileId(model.files[0]), true);
        for (std::size_t d = 0; d < model.directives.size(); ++d) {
            const UnitModel::Directive& directive = model.directives[d];
            const UnitModel::File& from = model.files[directive.from];
            const std::size_t at = fileId(from);
            auto [it, added] = lineNode.emplace(std::pair{ from.key, directive.line }, nodes);
            if (added) {
                nodes += 2;
                arcs.emplace_back(at, it->second, true);
                arcs.emplace_back(it->second, it->second + 1, from.rel.empty() || report.kept[d] != 0);
            }
            arcs.emplace_back(it->second + 1, fileId(model.files[directive.to]), true);
        }
    }
    Dinic flow(nodes);
    for (const auto& [from, to, unlimited] : arcs)
        flow.addEdge(to, from, 1, unlimited);
    if (flow.hasUnlimitedPath(1, 0))
        return std::unexpected("--cut " + out.header +
                               ": a unit reaches it through #includes that cannot be deleted, outside the project "
                               "or marked keep");
    flow.maxFlow(1, 0);
    const std::vector<bool> headSide = flow.residualReachable(1);
    std::vector<std::pair<std::string, unsigned>> cut; // (file key, line), sorted
    for (const auto& [line, node] : lineNode)
        if (headSide[node + 1] && !headSide[node])
            cut.push_back(line);
    out.lines.resize(cut.size());

    // What each cut line drops in each unit, the others deleted: what the unit reaches with all of
    // them deleted but it, and not with all.
    std::vector<std::set<std::string>> drops(cut.size());
    for (const UnitHeaderReport& report : reports) {
        const UnitModel& model = report.model;
        std::vector<std::vector<std::size_t>> edges(model.files.size()); // file -> its directives
        std::vector<std::size_t> cutOf(model.directives.size(), noIndex);  // directive -> its line in cut
        for (std::size_t d = 0; d < model.directives.size(); ++d) {
            const UnitModel::Directive& directive = model.directives[d];
            edges[directive.from].push_back(d);
            const auto line = std::lower_bound(cut.begin(), cut.end(),
                                               std::pair{ model.files[directive.from].key, directive.line });
            if (line != cut.end() && *line == std::pair{ model.files[directive.from].key, directive.line }) {
                cutOf[d] = static_cast<std::size_t>(line - cut.begin());
                HeaderCut::Line& row = out.lines[cutOf[d]];
                row.file = model.files[directive.from].rel;
                row.line = directive.line;
                row.include = report.written[d];
            }
        }
        // The files the unit reaches with the cut lines deleted (all when deleting, none otherwise)
        // but spare.
        const auto reach = [&](bool deleting, std::size_t spare) {
            std::vector<char> seen(model.files.size(), 0);
            std::vector<std::size_t> pending{ 0 };
            seen[0] = 1;
            while (!pending.empty()) {
                const std::size_t f = pending.back();
                pending.pop_back();
                for (std::size_t d : edges[f]) {
                    const std::size_t to = model.directives[d].to;
                    if (seen[to] != 0 || (deleting && cutOf[d] != noIndex && cutOf[d] != spare))
                        continue;
                    seen[to] = 1;
                    pending.push_back(to);
                }
            }
            return seen;
        };
        const std::vector<char> whole = reach(false, noIndex);
        std::string matched;
        bool reaches = false;
        for (std::size_t f = 0; f < model.files.size(); ++f)
            reaches = reaches || (whole[f] != 0 && matchesHeavyHeader(model.files[f].key, target, matched));
        if (!reaches)
            continue;
        ++out.units;
        const std::vector<double> weight = fileWeights(model, costs);
        const std::vector<char> none = reach(true, noIndex);
        for (std::size_t c = 0; c < cut.size(); ++c) {
            const std::vector<char> with = reach(true, c);
            for (std::size_t f = 0; f < model.files.size(); ++f) {
                if (with[f] == 0 || none[f] != 0)
                    continue;
                out.lines[c].savings += weight[f];
                if (!matchesHeavyHeader(model.files[f].key, target, matched))
                    drops[c].insert(model.files[f].rel.empty() ? model.files[f].path : model.files[f].rel);
            }
        }
    }
    for (std::size_t c = 0; c < cut.size(); ++c)
        out.lines[c].drops.assign(drops[c].begin(), drops[c].end());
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

// The project #includes that bring in something no other line does, the most saving first.
std::vector<const IncludeSummary*> costliestIncludes(const HeadersAnalysis& analysis)
{
    std::vector<const IncludeSummary*> rows;
    for (const IncludeSummary& summary : analysis.includes)
        if (summary.savings > 0)
            rows.push_back(&summary);
    std::stable_sort(rows.begin(), rows.end(),
                     [](const IncludeSummary* a, const IncludeSummary* b) { return a->savings > b->savings; });
    return rows;
}

void writeHeadersJson(Sink out, const HeadersAnalysis& analysis, std::span<const FailedUnit> failed)
{
    std::size_t removable = 0;
    std::size_t alsoThrough = 0;
    std::size_t forwardLeftOut = 0;
    for (const IncludeSummary& summary : analysis.includes) {
        removable += summary.removable() ? 1 : 0;
        alsoThrough += summary.removable() && summary.usedHere ? 1 : 0;
        forwardLeftOut += summary.forwardable() && summary.forwardLeftOut ? 1 : 0;
    }
    JsonWriter json;
    json.beginObject()
        .key("tool")
        .string("headers")
        .key("unitsAnalyzed")
        .integer(analysis.unitsAnalyzed)
        .key("directIncludesChecked")
        .integer(analysis.directIncludesChecked)
        .key("removableCount")
        .integer(removable)
        .key("removableUnusedCount")
        .integer(removable - alsoThrough)
        .key("removableAlsoThroughCount")
        .integer(alsoThrough)
        .key("forwardDeclarationsLeftOut")
        .integer(forwardLeftOut)
        .key("heavyHeaderCount")
        .integer(analysis.heavyHeaders.size())
        .key("lateUses")
        .integer(analysis.lateUses)
        .key("costUnit")
        .string(analysis.costsInMs ? "ms" : "bytes")
        .key("removable")
        .beginArray();
    for (const IncludeSummary& summary : analysis.includes) {
        if (!summary.removable())
            continue;
        json.beginObject()
            .key("file")
            .string(summary.file)
            .key("line")
            .integer(summary.line)
            .key("include")
            .string(summary.include)
            .key("units")
            .integer(summary.units)
            .key("kind")
            .string(summary.usedHere ? "alsoThrough" : "unused");
        if (summary.usedHere && !summary.alsoThroughFile.empty())
            json.key("alsoThrough")
                .beginObject()
                .key("file")
                .string(summary.alsoThroughFile)
                .key("line")
                .integer(summary.alsoThroughLine)
                .key("include")
                .string(summary.alsoThroughInclude)
                .endObject();
        json.endObject();
    }
    json.endArray().key("neededOnlyBy").beginArray();
    for (const IncludeSummary& summary : analysis.includes) {
        if (!summary.neededOnlyByOthers())
            continue;
        json.beginObject()
            .key("file")
            .string(summary.file)
            .key("line")
            .integer(summary.line)
            .key("include")
            .string(summary.include)
            .key("by")
            .beginArray();
        for (const auto& [file, line] : summary.neededBy)
            json.beginObject().key("file").string(file).key("line").integer(line).endObject();
        json.endArray().endObject();
    }
    json.endArray().key("changesConditions").beginArray();
    for (const IncludeSummary& summary : analysis.includes) {
        if (!summary.changesConditions())
            continue;
        json.beginObject()
            .key("file")
            .string(summary.file)
            .key("line")
            .integer(summary.line)
            .key("include")
            .string(summary.include)
            .key("conditions")
            .beginArray();
        for (const auto& [file, line] : summary.conditions)
            json.beginObject().key("file").string(file).key("line").integer(line).endObject();
        json.endArray().endObject();
    }
    json.endArray().key("unjudged").beginArray();
    for (const IncludeSummary& summary : analysis.includes) {
        if (!summary.neededOnlyBySystem())
            continue;
        json.beginObject()
            .key("file")
            .string(summary.file)
            .key("line")
            .integer(summary.line)
            .key("include")
            .string(summary.include)
            .key("reason")
            .string("neededOnlyBySystemHeaders")
            .key("by")
            .beginArray();
        for (const auto& [file, line] : summary.systemNeededBy)
            json.beginObject().key("file").string(file).key("line").integer(line).endObject();
        json.endArray().endObject();
    }
    json.endArray().key("forwardDeclarations").beginArray();
    for (const IncludeSummary& summary : analysis.includes) {
        if (!summary.forwardable() || summary.forwardLeftOut)
            continue;
        json.beginObject()
            .key("file")
            .string(summary.file)
            .key("line")
            .integer(summary.line)
            .key("include")
            .string(summary.include)
            .key("declarations")
            .beginArray();
        for (const std::string& declaration : summary.forward)
            json.string(declaration);
        json.endArray().endObject();
    }
    json.endArray().key("notSelfContained").beginArray();
    for (const GapSummary& gap : analysis.notSelfContained) {
        json.beginObject()
            .key("header")
            .string(gap.header)
            .key("line")
            .integer(gap.at.line)
            .key("name")
            .string(gap.name)
            .key("provider")
            .string(gap.provider)
            .key("include")
            .string(gap.include)
            .key("units")
            .integer(gap.units)
            .endObject();
    }
    json.endArray().key("unjudgedAlone").beginArray();
    for (const UnjudgedAloneSummary& unjudged : analysis.unjudgedAlone) {
        json.beginObject()
            .key("header")
            .string(unjudged.header)
            .key("units")
            .integer(unjudged.units)
            .key("conditions")
            .beginArray();
        for (const auto& [file, line] : unjudged.conditions)
            json.beginObject().key("file").string(file).key("line").integer(line).endObject();
        json.endArray().endObject();
    }
    json.endArray().key("directiveCosts").beginArray();
    for (const IncludeSummary* row : costliestIncludes(analysis)) {
        json.beginObject()
            .key("file")
            .string(row->file)
            .key("line")
            .integer(row->line)
            .key("include")
            .string(row->include)
            .key("savings")
            .number(row->savings)
            .key("units")
            .integer(row->savingUnits)
            .key("removable")
            .boolean(row->removable())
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
            .key("removableDirectIncludes")
            .integer(u.removableDirectIncludes)
            .endObject();
    }
    json.endArray().key("notReplayed").beginArray();
    for (const auto& [unit, problem] : analysis.notReplayed)
        json.beginObject().key("unit").string(unit).key("problem").string(problem).endObject();
    json.endArray();
    if (analysis.cut) {
        json.key("cut")
            .beginObject()
            .key("header")
            .string(analysis.cut->header)
            .key("units")
            .integer(analysis.cut->units)
            .key("size")
            .integer(analysis.cut->lines.size())
            .key("directives")
            .beginArray();
        for (const HeaderCut::Line& line : analysis.cut->lines) {
            json.beginObject()
                .key("file")
                .string(line.file)
                .key("line")
                .integer(line.line)
                .key("include")
                .string(line.include)
                .key("drops")
                .beginArray();
            for (const std::string& file : line.drops)
                json.string(file);
            json.endArray().key("savings").number(line.savings).endObject();
        }
        json.endArray().endObject();
    }
    if (analysis.pch) {
        const PchChoice& pch = *analysis.pch;
        json.key("pch")
            .beginObject()
            .key("loadMsPerSourceMb")
            .number(pchLoadMsPerSourceMb)
            .key("units")
            .integer(pch.units)
            .key("headers")
            .beginArray();
        for (const std::string& header : pch.headers)
            json.string(header);
        json.endArray().key("excluded").beginArray();
        for (const std::string& path : pch.excluded)
            json.string(path);
        json.endArray()
            .key("files")
            .integer(pch.files)
            .key("bytes")
            .integer(pch.bytes)
            .key("parseMsSaved")
            .number(pch.parseMs)
            .key("loadMs")
            .number(pch.loadMs)
            .endObject();
    }
    writeFailedUnitsJson(json, failed);
    json.endObject();
    say(out, json.text() + "\n");
}

void writeHeadersText(Sink out, const HeadersAnalysis& analysis, std::size_t top, std::size_t failedUnits)
{
    std::vector<const IncludeSummary*> removable;
    std::vector<const IncludeSummary*> neededOnlyBy;
    std::vector<const IncludeSummary*> changesConditions;
    std::vector<const IncludeSummary*> neededOnlyBySystem;
    for (const IncludeSummary& summary : analysis.includes) {
        if (summary.removable())
            removable.push_back(&summary);
        else if (summary.neededOnlyByOthers())
            neededOnlyBy.push_back(&summary);
        else if (summary.changesConditions())
            changesConditions.push_back(&summary);
        else if (summary.neededOnlyBySystem())
            neededOnlyBySystem.push_back(&summary);
    }
    const std::size_t unused = static_cast<std::size_t>(
        std::count_if(removable.begin(), removable.end(), [](const IncludeSummary* row) { return !row->usedHere; }));
    std::ostringstream text;
    text << "forge headers: " << analysis.unitsAnalyzed << " unit" << (analysis.unitsAnalyzed == 1 ? "" : "s") << ", "
         << analysis.directIncludesChecked << " direct #includes, " << removable.size() << " removable (" << unused
         << " unused), " << analysis.heavyHeaders.size() << " heavy headers tracked";
    if (failedUnits > 0)
        text << ", " << failedUnits << " failed to parse";
    text << "\n";

    const auto list = [&](std::string_view title, const std::vector<const IncludeSummary*>& rows, auto&& detail) {
        if (rows.empty())
            return;
        text << "\n"
             << title << " (" << rows.size() << "):\n";
        const std::size_t limit = std::min(top, rows.size());
        for (std::size_t i = 0; i < limit; ++i) {
            text << "  " << rows[i]->file << ":" << rows[i]->line << "  " << rows[i]->include;
            detail(*rows[i]);
            text << "\n";
        }
        if (rows.size() > limit)
            text << "  ... " << (rows.size() - limit) << " more (pass --top N)\n";
    };
    list("Removable #includes", removable, [&](const IncludeSummary& row) {
        text << "  (" << row.units << " unit" << (row.units == 1 ? "" : "s") << ")";
        if (!row.usedHere)
            text << ", unused";
        else if (!row.alsoThroughFile.empty())
            text << ", also through " << row.alsoThroughFile << ":" << row.alsoThroughLine;
        else
            text << ", also declared by the file including it";
    });
    if (removable.empty())
        text << "\nNo removable #includes.\n";
    list("Needed only by other files", neededOnlyBy, [&](const IncludeSummary& row) {
        text << "  needed by";
        for (const auto& [file, line] : row.neededBy)
            text << " " << file << ":" << line;
    });
    list("Left unjudged: deleting it changes what an #if decides", changesConditions, [&](const IncludeSummary& row) {
        text << "  #if at";
        for (const auto& [file, line] : row.conditions)
            text << " " << file << ":" << line;
    });
    list("Left unjudged: only system headers need it, which the replay cannot back", neededOnlyBySystem,
         [&](const IncludeSummary& row) {
             text << "  needed by";
             for (const auto& [file, line] : row.systemNeededBy)
                 text << " " << file << ":" << line;
         });
    std::vector<const IncludeSummary*> forwardable;
    std::size_t forwardLeftOut = 0;
    for (const IncludeSummary& summary : analysis.includes) {
        if (summary.forwardable() && summary.forwardLeftOut)
            ++forwardLeftOut;
        else if (summary.forwardable())
            forwardable.push_back(&summary);
    }
    list("Forward declarations can replace", forwardable, [&](const IncludeSummary& row) {
        for (const std::string& declaration : row.forward)
            text << "  " << declaration;
    });
    if (forwardLeftOut > 0)
        text << "\n"
             << forwardLeftOut << " more #include" << (forwardLeftOut == 1 ? "" : "s")
             << " needed only for declarations, naming what this does not write (a template, a typedef, a function, a nested class).\n";
    const std::vector<const IncludeSummary*> costliest = costliestIncludes(analysis);
    list(analysis.costsInMs ? "What only each #include brings in, parse ms over units"
                            : "What only each #include brings in, bytes over units",
         costliest, [&](const IncludeSummary& row) {
             std::ostringstream amount;
             if (analysis.costsInMs)
                 amount << std::fixed << std::setprecision(1) << row.savings << " ms";
             else
                 amount << formatBytesShort(static_cast<std::uint64_t>(row.savings));
             text << "  " << amount.str();
             text << " (" << row.savingUnits << " unit" << (row.savingUnits == 1 ? "" : "s") << ")"
                  << (row.removable() ? ", removable" : "");
         });
    if (!analysis.notSelfContained.empty()) {
        text << "\nHeaders that do not compile alone (" << analysis.notSelfContained.size() << "):\n";
        const std::size_t limit = std::min(top, analysis.notSelfContained.size());
        for (std::size_t i = 0; i < limit; ++i) {
            const GapSummary& gap = analysis.notSelfContained[i];
            text << "  " << gap.header << ":" << gap.at.line << "  " << gap.name << " from " << gap.provider;
            if (!gap.include.empty())
                text << " (#include " << gap.include << ")";
            text << "\n";
        }
        if (analysis.notSelfContained.size() > limit)
            text << "  ... " << (analysis.notSelfContained.size() - limit) << " more (pass --top N)\n";
    }
    if (!analysis.unjudgedAlone.empty()) {
        text << "\nHeaders left unjudged alone: an #if would decide otherwise (" << analysis.unjudgedAlone.size()
             << "):\n";
        const std::size_t limit = std::min(top, analysis.unjudgedAlone.size());
        for (std::size_t i = 0; i < limit; ++i) {
            const UnjudgedAloneSummary& unjudged = analysis.unjudgedAlone[i];
            text << "  " << unjudged.header << "  #if at";
            for (const auto& [file, line] : unjudged.conditions)
                text << " " << file << ":" << line;
            text << "\n";
        }
        if (analysis.unjudgedAlone.size() > limit)
            text << "  ... " << (analysis.unjudgedAlone.size() - limit) << " more (pass --top N)\n";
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
        text << "  Unit                                    Direct   Files      Size  Removable\n";
        const std::size_t limit = std::min(top, analysis.heaviestUnits.size());
        for (std::size_t i = 0; i < limit; ++i) {
            const UnitWeightSummary& u = analysis.heaviestUnits[i];
            text << "  " << std::left << std::setw(40) << u.unit << std::right << std::setw(6) << u.directIncludes
                 << std::setw(8) << u.transitiveFiles << std::setw(10) << formatBytesShort(u.transitiveBytes)
                 << std::setw(11) << u.removableDirectIncludes << "\n";
        }
    }

    if (!analysis.notReplayed.empty()) {
        text << "\nUnits whose #includes cannot be replayed, left unjudged (" << analysis.notReplayed.size() << "):\n";
        for (const auto& [unit, problem] : analysis.notReplayed)
            text << "  " << unit << ": " << problem << "\n";
    }

    if (analysis.cut) {
        const HeaderCut& cut = *analysis.cut;
        text << "\nCutting " << cut.header << " from " << cut.units << " unit" << (cut.units == 1 ? "" : "s") << " takes "
             << cut.lines.size() << " #include deletion" << (cut.lines.size() == 1 ? "" : "s") << ":\n";
        for (const HeaderCut::Line& line : cut.lines) {
            std::ostringstream amount;
            if (analysis.costsInMs)
                amount << std::fixed << std::setprecision(1) << line.savings << " ms";
            else
                amount << formatBytesShort(static_cast<std::uint64_t>(line.savings));
            text << "  " << line.file << ":" << line.line << "  " << line.include << "  saves " << amount.str();
            if (!line.drops.empty()) {
                text << ", drops";
                for (const std::string& file : line.drops)
                    text << " " << file;
            }
            text << "\n";
        }
    }

    if (analysis.pch) {
        const PchChoice& pch = *analysis.pch;
        std::ostringstream numbers;
        numbers << std::fixed << std::setprecision(1) << pch.parseMs << " ms of parsing for " << pch.loadMs
                << " ms of loading, at " << pchLoadMsPerSourceMb << " ms per MB of source in each unit";
        text << "\nPrecompile, for " << pch.units << " unit" << (pch.units == 1 ? "" : "s") << ":";
        for (const std::string& header : pch.headers)
            text << " " << header;
        if (pch.headers.empty())
            text << " nothing; no header saves more than loading it costs";
        text << "\n  " << pch.files << " files, " << formatBytesShort(pch.bytes) << ", save " << numbers.str() << "\n";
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
    std::optional<HeaderCosts> costs;
    if (!opts.costs.empty()) {
        auto read = readHeaderCosts(opts.costs, setup->position.root);
        if (!read)
            return headersFailure(err, read.error());
        costs = std::move(*read);
    }
    if (setup->units.empty()) {
        HeadersAnalysis empty;
        opts.text ? writeHeadersText(out, empty, opts.top, 0) : writeHeadersJson(out, empty, {});
        return 0;
    }

    const auto watchlist = buildHeavyWatchlist(opts.extraHeavy);
    const std::size_t total = setup->units.size();
    // The working directory is keyed because the model reads a file libclang names by a relative
    // path through it (analyzeHeaderUnit).
    std::error_code cwdError;
    const std::string cwd = "cwd=" + pathToUtf8(std::filesystem::current_path(cwdError));
    if (cwdError)
        return headersFailure(err, "cannot read the working directory: " + cwdError.message());
    auto cache = openResultCache(*setup, "headers", args, headersValuedOptions, headersUnkeyedOptions, opts.targets.paths,
                                 std::span<const std::string>(&cwd, 1));
    if (!cache)
        return headersFailure(err, cache.error());
    auto run = runCachedLibClangUnits<UnitHeaderReport>(
        *setup, **cache, "forge headers", err,
        [&](const LibClangApi& lib, CXIndex index, std::size_t i, UnitReads& reads) -> std::expected<UnitHeaderReport, std::string> {
            UnitHeaderReport report;
            analyzeHeaderUnit(lib, index, *setup->units[i], setup->position.root, watchlist, report, reads);
            if (!report.error.empty())
                return std::unexpected(std::move(report.error));
            // The uses serve only while the unit is analysed; the aggregate keeps the include
            // structure, a small part of the memory.
            report.model.entities = {};
            report.model.places = {};
            report.model.uses = {};
            return report;
        },
        writeUnitHeaders, [&](const JsonValue& stored, std::size_t i) { return readUnitHeaders(stored, setup->units[i]->file); },
        [&](std::size_t doneCount, std::size_t i, bool cached, const std::expected<UnitHeaderReport, std::string>& report) {
            say(err, "forge headers: [" + std::to_string(doneCount) + "/" + std::to_string(total) + "] " + setup->units[i]->file +
                         (!report                          ? " (failed)"
                          : !report->model.problem.empty() ? " (not replayed)"
                                                           : "") +
                         (cached ? " (from the cache)" : "") + "\n");
        });

    std::vector<FailedUnit> failed;
    std::vector<UnitHeaderReport> parsedReports;
    for (std::size_t i = 0; i < total; ++i) {
        if (run.results[i])
            parsedReports.push_back(std::move(*run.results[i]));
        else
            failed.push_back({ setup->units[i]->file, std::move(run.results[i].error()) });
    }

    HeadersAnalysis analysis = aggregateHeaderReports(parsedReports, costs ? &*costs : nullptr);
    if (!opts.cut.empty()) {
        auto cut = cutHeader(parsedReports, opts.cut, costs ? &*costs : nullptr);
        if (!cut)
            return headersFailure(err, cut.error());
        analysis.cut = std::move(*cut);
    }
    if (opts.pch) {
        auto pch = choosePch(parsedReports, *costs);
        if (!pch)
            return headersFailure(err, pch.error());
        analysis.pch = std::move(*pch);
    }
    opts.text ? writeHeadersText(out, analysis, opts.top, failed.size()) : writeHeadersJson(out, analysis, failed);
    reportFailedUnits("forge headers", failed, total, err);
    say(err, "forge headers: " + std::to_string(parsedReports.size()) + " unit" + (parsedReports.size() == 1 ? "" : "s") + " (" +
                 std::to_string(run.cached) + " from the cache)\n");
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
    for (std::size_t i = 0; i < setup->units.size(); ++i) {
        UnitReads reads;
        analyzeHeaderUnit(*setup->lib, index, *setup->units[i], setup->position.root, watchlist, reports[i], reads);
    }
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

// The row of the JSON array `key` with this file and line, or null.
const JsonValue* jsonRow(const JsonValue& doc, std::string_view key, std::string_view file, std::int64_t line)
{
    const JsonValue* rows = doc.get(key);
    for (std::size_t i = 0; rows != nullptr && i < rows->arrVal.size(); ++i) {
        const JsonValue& row = rows->arrVal[i];
        if (row.get("file") != nullptr && row.get("file")->strOr("") == file && row.get("line") != nullptr &&
            row.get("line")->intOr(0) == line)
            return &row;
    }
    return nullptr;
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

    // 2. Heavy-header watchlist rules.
    {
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
                CHECK_HEADERS(headersCommand(args, out.sink(), err.sink()) == 0);
                const auto doc = parseJson(out.text);
                CHECK_HEADERS(doc.has_value());
                if (doc) {
                    // used.h declares what a.cpp defines, macro.h and common.h what it uses, and
                    // kept.h carries a keep pragma: only unused.h goes.
                    CHECK_HEADERS(doc->get("removableCount")->intOr(-1) == 1 && jsonRow(*doc, "removable", "a.cpp", 4));
                    // Only b.cpp, through common.h, uses heavy_dep.h.
                    const JsonValue* common = jsonRow(*doc, "neededOnlyBy", "common.h", 2);
                    CHECK_HEADERS(common != nullptr && common->get("by")->arrVal.size() == 1 &&
                                  common->get("by")->arrVal[0].get("file")->strOr("") == "b.cpp");
                    const JsonValue* heavy = doc->get("heavyHeaders");
                    CHECK_HEADERS(heavy != nullptr && heavy->arrVal.size() == 1);
                    if (heavy != nullptr && heavy->arrVal.size() == 1) {
                        const JsonValue& row = heavy->arrVal[0];
                        CHECK_HEADERS(row.get("header")->strOr("") == "heavy_dep.h" &&
                                      row.get("includedByUnits")->intOr(0) == 2 &&
                                      row.get("referencedByUnits")->intOr(0) == 1 && row.get("wastedUnits")->intOr(0) == 1);
                        CHECK_HEADERS(row.get("viaProjectHeaders")->arrVal.size() == 1 &&
                                      row.get("viaProjectHeaders")->arrVal[0].get("header")->strOr("") == "common.h");
                    }
                }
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

    // 7. Uses. A pointer parameter needs only a declaration of ns::Widget; a member access, or a
    //    handler that catches a reference to it, its definition. Expanding W_TWICE expands W_BASE,
    //    which its body names. A macro naming the file of an #include belongs before the #include,
    //    in the file holding it. So a forward declaration can replace pointer.cpp:1 only, not
    //    catch.cpp:1 (clang-cl: cannot catch a reference to an incomplete type); tpl.cpp:1 too
    //    needs only a declaration, of a template, which is left out, and shared.cpp:1 is needed
    //    whole by member_w.h after it.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture({ { "pointer.cpp", "#include \"w.h\"\nint f(ns::Widget* w);\n" },
                                  { "member.cpp", "#include \"w.h\"\nint g(ns::Widget* w) { return w->x + W_TWICE; }\n" },
                                  { "catch.cpp", "#include \"w.h\"\nvoid c() { try { } catch (const ns::Widget&) { } }\n" },
                                  { "computed.cpp", "#define W_HEADER \"w.h\"\n#include W_HEADER\nns::Widget made;\n" },
                                  { "tpl.cpp", "#include \"t.h\"\nint h(Box<int>* b);\n" },
                                  { "shared.cpp", "#include \"w.h\"\n#include \"member_w.h\"\nint s(ns::Widget* w);\n" } },
                                { { "w.h", "#pragma once\nnamespace ns { struct Widget { int x; }; }\n"
                                           "#define W_BASE 7\n#define W_TWICE (W_BASE * 2)\n" },
                                  { "t.h", "#pragma once\ntemplate <class T> struct Box { T v; };\n" },
                                  { "member_w.h", "#pragma once\ninline int memberW(ns::Widget* w) { return w->x; }\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            const JsonValue* forward = doc->get("forwardDeclarations");
            CHECK_HEADERS(forward != nullptr && forward->arrVal.size() == 1);
            CHECK_HEADERS(jsonRow(*doc, "forwardDeclarations", "catch.cpp", 1) == nullptr);
            const JsonValue* pointer = jsonRow(*doc, "forwardDeclarations", "pointer.cpp", 1);
            CHECK_HEADERS(pointer != nullptr && pointer->get("declarations")->arrVal.size() == 1 &&
                          pointer->get("declarations")->arrVal[0].strOr("") == "namespace ns { struct Widget; }");
            CHECK_HEADERS(doc->get("forwardDeclarationsLeftOut")->intOr(-1) == 1);
        }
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

    // 7b. A name a namespace qualifies, declared outside it, is found through a using declaration
    //     there, which the use needs. w.h brings ::gf, ::GS, ::gt, ::gu, a typedef, and ::gc,
    //     declared in an `extern "C"` block, into ns, and ::gi into ns's inline namespace v1, so
    //     deleting it breaks ns::gf (call.cpp), ns::GS (type.cpp), ns::gt in a template (tpl.cpp),
    //     ns::gu (td.cpp), ns::gc (clink.cpp) and ns::gi (inl.cpp). own.cpp's ns::gf(1.0) takes
    //     ns's own gf(double) in k.h, its gf(2) the global one and ns::C::gf(3) a member, so w.h
    //     can go there. Each checked with clang-cl, deleting the line.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        const std::string both = "#include \"g.h\"\n#include \"w.h\"\n";
        LibClangFixture fixture(
            { { "call.cpp", both + "int a = ns::gf(1);\n" },
              { "type.cpp", both + "int f(ns::GS* p);\n" },
              { "tpl.cpp", both + "template <class T> bool t(T x) { return ns::gt(x); }\n" },
              { "td.cpp", both + "ns::gu u = 1;\n" },
              { "inl.cpp", both + "int b = ns::gi(1);\n" },
              { "clink.cpp", both + "int d = ns::gc(1);\n" },
              { "own.cpp", "#include \"g.h\"\n#include \"k.h\"\n#include \"w.h\"\nint c = ns::gf(1.0) + gf(2) + ns::C::gf(3);\n" } },
            { { "g.h", "#pragma once\nint gf(int);\nint gi(int);\nstruct GS { int v; };\ntemplate <class T> bool gt(T) { return true; }\n"
                       "typedef unsigned gu;\nextern \"C\" {\nint gc(int);\n}\n" },
              { "w.h", "#pragma once\nnamespace ns {\nusing ::gf;\nusing ::GS;\nusing ::gt;\nusing ::gu;\nusing ::gc;\ninline namespace v1 {\nusing ::gi;\n}\n}\n" },
              { "k.h", "#pragma once\nnamespace ns {\nint gf(double);\nstruct C { static int gf(int); };\n}\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            CHECK_HEADERS(jsonRow(*doc, "removable", "call.cpp", 2) == nullptr);
            CHECK_HEADERS(jsonRow(*doc, "removable", "type.cpp", 2) == nullptr);
            CHECK_HEADERS(jsonRow(*doc, "removable", "tpl.cpp", 2) == nullptr);
            CHECK_HEADERS(jsonRow(*doc, "removable", "td.cpp", 2) == nullptr);
            CHECK_HEADERS(jsonRow(*doc, "removable", "inl.cpp", 2) == nullptr);
            CHECK_HEADERS(jsonRow(*doc, "removable", "clink.cpp", 2) == nullptr);
            CHECK_HEADERS(jsonRow(*doc, "removable", "own.cpp", 3) != nullptr);
        }
    }

    // 7c. A using declaration has no forward declaration. f.h declares struct F and brings it into
    //     ns, and fwd.cpp names ns::F only behind a pointer: without f.h it misses the struct's
    //     declaration, which `struct F;` could replace, and the using declaration, which nothing
    //     can, so f.h is needed and no forward-declaration candidate, not even one left out.
    //     Checked with clang-cl: fwd.cpp compiles neither without the line nor with `struct F;`
    //     in its place.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture({ { "fwd.cpp", "#include \"f.h\"\nint f(ns::F* p);\n" } },
                                { { "f.h", "#pragma once\nstruct F;\nnamespace ns {\nusing ::F;\n}\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            CHECK_HEADERS(jsonRow(*doc, "removable", "fwd.cpp", 1) == nullptr);
            CHECK_HEADERS(jsonRow(*doc, "forwardDeclarations", "fwd.cpp", 1) == nullptr);
            CHECK_HEADERS(doc->get("forwardDeclarationsLeftOut")->intOr(-1) == 0);
        }
    }

    // 7a. Code ending in a macro argument, in a file entered twice; libclang moves any other end in
    //     a macro to the end of the expansion, a file location. back.h enters twice.h again, so the
    //     typedef DECLARE_PAIR makes is placed by the expansion the record lists in the first entry.
    //     fn.h, unguarded and entered twice, expands DECLARE_VAR at one place in both entries, so
    //     its declarations cannot be placed and the unit is not replayed.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture(
            { { "twice.cpp", "#include \"twice.h\"\nPair p;\n" },
              { "unplaced.cpp", "#include \"fn.h\"\n#include \"fn.h\"\nint x = twiceVar;\n" } },
            { { "twice.h", "#ifndef TWICE_H\n#define TWICE_H\n#define DECLARE_PAIR(name) typedef struct { int a, b; } name\n"
                           "DECLARE_PAIR(Pair);\n#include \"back.h\"\n#endif\n" },
              { "back.h", "#include \"twice.h\"\n" },
              { "fn.h", "#define DECLARE_VAR(name) extern int name\nDECLARE_VAR(twiceVar);\n" } });
        const std::vector<UnitHeaderReport> reports = analyzeFixtureUnits();
        const UnitHeaderReport* twice = fixtureUnit(reports, "twice.cpp");
        CHECK_HEADERS(twice != nullptr && twice->model.problem.empty());
        if (twice != nullptr) {
            const UnitModel& model = twice->model;
            const std::size_t file = modelFile(model, "twice.h");
            const auto pair = modelUses(model, "twice.cpp", "Pair");
            CHECK_HEADERS(file != noIndex && model.files[file].entries.size() == 2 && !pair.empty());
            for (std::size_t u = 0; file != noIndex && u < pair.size(); ++u) {
                const std::vector<std::size_t>& places = model.entities[pair[u].entity].places;
                CHECK_HEADERS(std::any_of(places.begin(), places.end(), [&](std::size_t p) {
                    return model.places[p].definition && model.places[p].entry == model.files[file].entries[0];
                }));
            }
        }
        const UnitHeaderReport* unplaced = fixtureUnit(reports, "unplaced.cpp");
        CHECK_HEADERS(unplaced != nullptr && unplaced->model.problem.find("fn.h") != std::string::npos);
    }

    // 8. Replayed deletions. b.h uses A without including a.h, so chain.cpp:1 is needed only by b.h.
    //    b2.h includes a.h, so fine.cpp:1 can go, and so can its repeat at fine.cpp:3; b2.h:2,
    //    skipped in the unit, is what b2.h needs standing alone. wrap.h:2, skipped in wrapped.cpp,
    //    is what the b.h after it needs when wrap.h stands alone.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture(
            { { "chain.cpp", "#include \"a.h\"\n#include \"b.h\"\nint use() { return bValue(); }\n" },
              { "fine.cpp", "#include \"a.h\"\n#include \"b2.h\"\n#include \"a.h\"\nint use2() { return b2Value(); }\n" },
              { "wrapped.cpp", "#include \"b2.h\"\n#include \"wrap.h\"\nint use3() { return b2Value() + bValue(); }\n" } },
            { { "a.h", "#pragma once\nstruct A { int v; };\n" },
              { "b.h", "#pragma once\ninline int bValue() { A a{ 1 }; return a.v; }\n" },
              { "b2.h", "#pragma once\n#include \"a.h\"\ninline int b2Value() { A a{ 2 }; return a.v; }\n" },
              { "wrap.h", "#pragma once\n#include \"a.h\"\n#include \"b.h\"\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            CHECK_HEADERS(doc->get("removableCount")->intOr(-1) == 2 && jsonRow(*doc, "removable", "fine.cpp", 1) &&
                          jsonRow(*doc, "removable", "fine.cpp", 3));
            const JsonValue* chain = jsonRow(*doc, "neededOnlyBy", "chain.cpp", 1);
            CHECK_HEADERS(chain != nullptr && chain->get("by")->arrVal.size() == 1 &&
                          chain->get("by")->arrVal[0].get("file")->strOr("") == "b.h" &&
                          chain->get("by")->arrVal[0].get("line")->intOr(0) == 2);
            const JsonValue* wrap = jsonRow(*doc, "neededOnlyBy", "wrap.h", 2);
            CHECK_HEADERS(wrap != nullptr && wrap->get("by")->arrVal.size() == 1 &&
                          wrap->get("by")->arrVal[0].get("file")->strOr("") == "b.h");
            // b.h alone misses A, which a.h gives it, in both units it is in; b2.h and wrap.h
            // compile alone.
            const JsonValue* gaps = doc->get("notSelfContained");
            CHECK_HEADERS(gaps != nullptr && gaps->arrVal.size() == 1);
            if (gaps != nullptr && gaps->arrVal.size() == 1) {
                const JsonValue& gap = gaps->arrVal[0];
                CHECK_HEADERS(gap.get("header")->strOr("") == "b.h" && gap.get("line")->intOr(0) == 2 &&
                              gap.get("name")->strOr("") == "A" && gap.get("provider")->strOr("") == "a.h" &&
                              gap.get("include")->strOr("") == "\"a.h\"" && gap.get("units")->intOr(0) == 2);
            }
            CHECK_HEADERS(doc->get("notReplayed")->arrVal.empty() && doc->get("lateUses")->intOr(-1) == 0);
        }
    }

    // 8a. Overload sets a template leaves open. less() compares with an operator, chosen when it is
    //     instantiated, so the operator< t.h sees needs ops.h nowhere and ops.cpp:1 can go. call()
    //     calls f(), whose overloads t.h sees are all a fundamental argument has, so ops.cpp:2 is
    //     needed by t.h:3. Neither set is a use met only after it.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture(
            { { "ops.cpp", "#include \"ops.h\"\n#include \"f.h\"\n#include \"t.h\"\nbool use() { return less(1, 2); }\n" } },
            { { "ops.h", "#pragma once\nstruct V { int v; };\ninline bool operator<(V a, V b) { return a.v < b.v; }\n" },
              { "f.h", "#pragma once\nint f(int);\n" },
              { "t.h", "#pragma once\ntemplate <class T> bool less(T a, T b) { return a < b; }\n"
                       "template <class T> int call(T t) { return f(t); }\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            CHECK_HEADERS(jsonRow(*doc, "removable", "ops.cpp", 1) != nullptr);
            const JsonValue* f = jsonRow(*doc, "neededOnlyBy", "ops.cpp", 2);
            CHECK_HEADERS(f != nullptr && f->get("by")->arrVal.size() == 1 &&
                          f->get("by")->arrVal[0].get("file")->strOr("") == "t.h" &&
                          f->get("by")->arrVal[0].get("line")->intOr(0) == 3);
            CHECK_HEADERS(doc->get("lateUses")->intOr(-1) == 0);
        }
    }

    // 8b. What an #if decides. w.h is guarded only inside #ifdef ... #else, which include guard
    //     detection misses, so the parse enters it at both #includes, the second time only to test
    //     W_DONE, which its first entry defines: the replay enters it once, at the first #include
    //     left, so soft.cpp:1 can go and b.h compiles alone. c.h tests D_READY, which only d.h
    //     defines, on a line its #if continues to: deleting two.cpp:1 would change what that #if
    //     decides, which leaves two.cpp:1 unjudged, and c.h is left unjudged alone. The unit does
    //     not need c.h:2, as d.h brought x.h in first, but c.h alone uses X outside the #if, so it
    //     stays; c.h:4 brings P, which c.h needs only declared, but a header left unjudged alone
    //     keeps it whole; c.h:3 can go, as nothing uses m.h. cfg.cpp tests FEATURE after two
    //     #includes of cfg.h; deleting either leaves FEATURE defined there, so both can go. mac.cpp
    //     uses M_VALUE in code, which needs m.h.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture(
            { { "soft.cpp", "#include \"a.h\"\n#include \"b.h\"\nint x = bValue();\n" },
              { "two.cpp", "#include \"d.h\"\n#include \"c.h\"\nint y = cValue();\n" },
              { "cfg.cpp", "#include \"cfg.h\"\n#include \"cfg.h\"\n#ifdef FEATURE\nint on;\n#endif\n" },
              { "mac.cpp", "#include \"m.h\"\nint v = M_VALUE;\n" } },
            { { "w.h", "#ifdef W_NEVER\n#else\n#ifndef W_DONE\n#define W_DONE\n#include \"inner.h\"\n#endif\n#endif\n" },
              { "inner.h", "#pragma once\n#define INNER_READY 1\nstruct Inner { int v; };\n" },
              { "a.h", "#pragma once\n#include \"w.h\"\n" },
              { "b.h", "#pragma once\n#include \"w.h\"\n#if INNER_READY\ninline int bValue() { Inner i{ 1 }; return i.v; }\n#endif\n" },
              { "x.h", "#pragma once\nstruct X { int v; };\n" },
              { "d.h", "#pragma once\n#include \"x.h\"\n#define D_READY 1\n" },
              { "c.h", "#pragma once\n#include \"x.h\"\n#include \"m.h\"\n#include \"p.h\"\n"
                       "inline int cValue() { X x{ 1 }; return x.v; }\nint cPtr(P* p);\n"
                       "#if 1 && \\\n    D_READY\ninline int cReady() { return 1; }\n#endif\n" },
              { "p.h", "#pragma once\nstruct P { int v; };\n" },
              { "cfg.h", "#pragma once\n#define FEATURE\n" },
              { "m.h", "#pragma once\n#define M_VALUE 3\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            CHECK_HEADERS(jsonRow(*doc, "removable", "soft.cpp", 1) != nullptr);
            const JsonValue* two = jsonRow(*doc, "changesConditions", "two.cpp", 1);
            const JsonValue* conditions = two != nullptr ? two->get("conditions") : nullptr;
            CHECK_HEADERS(conditions != nullptr && conditions->arrVal.size() == 1 &&
                          conditions->arrVal[0].get("file")->strOr("") == "c.h" &&
                          conditions->arrVal[0].get("line")->intOr(0) == 8);
            CHECK_HEADERS(jsonRow(*doc, "neededOnlyBy", "two.cpp", 1) == nullptr &&
                          jsonRow(*doc, "removable", "two.cpp", 1) == nullptr);
            const JsonValue* alone = doc->get("unjudgedAlone");
            CHECK_HEADERS(alone != nullptr && alone->arrVal.size() == 1 &&
                          alone->arrVal[0].get("header")->strOr("") == "c.h" &&
                          alone->arrVal[0].get("conditions")->arrVal.size() == 1 &&
                          alone->arrVal[0].get("conditions")->arrVal[0].get("line")->intOr(0) == 8);
            CHECK_HEADERS(jsonRow(*doc, "removable", "c.h", 2) == nullptr && jsonRow(*doc, "neededOnlyBy", "c.h", 2) == nullptr &&
                          jsonRow(*doc, "removable", "c.h", 3) != nullptr);
            CHECK_HEADERS(jsonRow(*doc, "forwardDeclarations", "c.h", 4) == nullptr &&
                          jsonRow(*doc, "removable", "c.h", 4) == nullptr);
            CHECK_HEADERS(doc->get("notSelfContained")->arrVal.empty());
            CHECK_HEADERS(jsonRow(*doc, "removable", "cfg.cpp", 1) != nullptr &&
                          jsonRow(*doc, "removable", "cfg.cpp", 2) != nullptr);
            CHECK_HEADERS(jsonRow(*doc, "changesConditions", "mac.cpp", 1) == nullptr &&
                          jsonRow(*doc, "removable", "mac.cpp", 1) == nullptr);
        }
    }

    // 8c. A name a system header gives, declared in a header that one includes: the provider is the
    //     outermost system header a project file includes, `<string>`, with its #include as written,
    //     though std::string is declared deeper (`<xstring>` in Microsoft's library, a bits/ header
    //     in GCC's). s.h names std::string again after its #include of t.h, but uses between two
    //     #includes count once, so its gap names the first, line 2. pub.h befriends Parser, which
    //     only pub.cpp defines, after it: a use met only later, which pub.h alone does not miss.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture({ { "str.cpp", "#include <string>\n#include \"s.h\"\n" },
                                  { "pub.cpp", "#include \"pub.h\"\nstruct Parser { int read(Pub& p) { return p.v; } };\n" } },
                                { { "s.h", "#pragma once\ninline std::string name() { return \"s\"; }\n#include \"t.h\"\n"
                                           "inline std::string other() { return \"t\"; }\n" },
                                  { "t.h", "#pragma once\nint t();\n" },
                                  { "pub.h", "#pragma once\nstruct Pub {\n    friend struct Parser;\n    int v;\n};\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        const JsonValue* gaps = doc ? doc->get("notSelfContained") : nullptr;
        CHECK_HEADERS(gaps != nullptr && gaps->arrVal.size() == 1);
        if (gaps != nullptr && gaps->arrVal.size() == 1) {
            const JsonValue& gap = gaps->arrVal[0];
            CHECK_HEADERS(gap.get("header")->strOr("") == "s.h" && gap.get("line")->intOr(0) == 2 &&
                          gap.get("include")->strOr("") == "<string>" &&
                          std::string_view(gap.get("provider")->strOr("")).ends_with("/string"));
        }
    }

    // 8d. Kinds of removable #include. kind.cpp's code uses B, then A, which p.h brings in through
    //     b.h and a.h, and hb.h and ha.h bring in too: kind.cpp:1 can go, its code using what it
    //     brings, also through kind.cpp:2, the first of those by line, though B's use comes first.
    //     ha.h's own #include of a.h, which p.h entered first, is skipped, yet A is brought in
    //     through it: kind.cpp:2 is also through kind.cpp:1, and so is kind.cpp:3. Nothing uses
    //     u.h, so kind.cpp:4 is unused, and so is kind.cpp:6, which only code before it could use.
    //     own.cpp declares A itself before naming it, so its a.h is unused too, as are the
    //     #includes of p.h, ha.h and hb.h, which have no code.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture(
            { { "kind.cpp", "#include \"p.h\"\n#include \"ha.h\"\n#include \"hb.h\"\n#include \"u.h\"\n"
                            "int k() { B b{ 1 }; A a{ 2 }; return a.v + b.w; }\n#include \"a.h\"\n" },
              { "own.cpp", "#include \"a.h\"\nstruct A;\nint o(A* p);\n" } },
            { { "a.h", "#pragma once\nstruct A { int v; };\n" },
              { "b.h", "#pragma once\nstruct B { int w; };\n" },
              { "p.h", "#pragma once\n#include \"a.h\"\n#include \"b.h\"\n" },
              { "ha.h", "#pragma once\n#include \"a.h\"\n" },
              { "hb.h", "#pragma once\n#include \"b.h\"\n" },
              { "u.h", "#pragma once\nint unusedHelper(int);\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            for (const auto& [line, other, include] : { std::tuple{ 1, 2, "\"ha.h\"" }, std::tuple{ 2, 1, "\"p.h\"" } }) {
                const JsonValue* also = jsonRow(*doc, "removable", "kind.cpp", line);
                const JsonValue* through = also != nullptr ? also->get("alsoThrough") : nullptr;
                CHECK_HEADERS(also != nullptr && also->get("kind")->strOr("") == "alsoThrough" && through != nullptr &&
                              through->get("file")->strOr("") == "kind.cpp" && through->get("line")->intOr(0) == other &&
                              through->get("include")->strOr("") == include);
            }
            for (const auto& [file, line] : { std::pair{ "kind.cpp", 4 }, std::pair{ "kind.cpp", 6 }, std::pair{ "own.cpp", 1 } }) {
                const JsonValue* row = jsonRow(*doc, "removable", file, line);
                CHECK_HEADERS(row != nullptr && row->get("kind")->strOr("") == "unused" && row->get("alsoThrough") == nullptr);
            }
            CHECK_HEADERS(doc->get("removableCount")->intOr(-1) == 10 && doc->get("removableUnusedCount")->intOr(-1) == 7 &&
                          doc->get("removableAlsoThroughCount")->intOr(-1) == 3);
        }
    }

    // 8g. Which #include alsoThrough names. hh.h, judged alone, names its own hh.h:3 for hh.h:2, though
    //     its unit hu.cpp brought a.h in first, at hu.cpp:1. m.h has no guard and is entered twice,
    //     so it is not judged alone and its replay starts at the unit: A comes through m.h:2 in its
    //     first entry and through mu.cpp:1 in its second, and of the two its own #include is named,
    //     though the unit's comes first by line.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture({ { "hu.cpp", "#include \"a.h\"\n#include \"hh.h\"\n" },
                                  { "mu.cpp", "#include \"m.h\"\n#include \"m.h\"\n" } },
                                { { "a.h", "#pragma once\nstruct A { int v; };\n" },
                                  { "q.h", "#pragma once\n#include \"a.h\"\n" },
                                  { "hh.h", "#pragma once\n#include \"a.h\"\n#include \"q.h\"\nA hhA();\n" },
                                  { "m.h", "#include \"a.h\"\n#include \"q.h\"\nextern A* mp;\n" } });
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            for (const auto& [file, line, other] : { std::tuple{ "hh.h", 2, 3 }, std::tuple{ "m.h", 1, 2 } }) {
                const JsonValue* row = jsonRow(*doc, "removable", file, line);
                const JsonValue* through = row != nullptr ? row->get("alsoThrough") : nullptr;
                CHECK_HEADERS(through != nullptr && through->get("file")->strOr("") == file &&
                              through->get("line")->intOr(0) == other);
            }
        }
    }

    // 8e. A need only files outside the project have is left unjudged: the replay's false needs arise
    //     there (a template's overload set, a redeclaration). arr.h and mtx.h lie outside the
    //     fixture; mtx.h calls s::sw in a template, so each overload declared before it counts,
    //     arr.h's too, as tidy.cpp's <array> does for Microsoft's <mutex>. need.cpp:1 is so left
    //     unjudged, needed by mtx.h:3. The project header pa.h needs mixed.cpp:1 too, at its line 2,
    //     so that one stays needed only by other files, naming pa.h alone.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path system = fs::temp_directory_path(ec) /
                                ("forge-headers-system-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(system, ec);
        writeHeadersTestFile(system / "arr.h", "#pragma once\nnamespace s {\ntemplate <class T> struct Arr { T v; };\n"
                                               "template <class T> void sw(Arr<T>& a, Arr<T>& b) { }\n}\n");
        writeHeadersTestFile(system / "mtx.h", "#pragma once\nnamespace s { template <class T> void sw(T& a, T& b) { } }\n"
                                               "namespace s { template <class T> struct Lock { T m; void swap(Lock& o) { sw(m, o.m); } }; }\n");
        const std::string dir = slashes(pathToUtf8(system));
        const std::string both = "#include \"" + dir + "/arr.h\"\n#include \"" + dir + "/mtx.h\"\n";
        {
            LibClangFixture fixture({ { "need.cpp", both + "int n;\n" }, { "mixed.cpp", both + "#include \"pa.h\"\n" } },
                                    { { "pa.h", "#pragma once\ninline int pa() { s::Arr<int> a{ 1 }; return a.v; }\n" } });
            HeadersSinkBuffer out, err;
            CHECK_HEADERS(headersCommand(std::array<std::string_view, 1>{ "--all" }, out.sink(), err.sink()) == 0);
            const auto doc = parseJson(out.text);
            CHECK_HEADERS(doc.has_value());
            if (doc) {
                const JsonValue* need = jsonRow(*doc, "unjudged", "need.cpp", 1);
                const JsonValue* by = need != nullptr ? need->get("by") : nullptr;
                CHECK_HEADERS(need != nullptr && need->get("reason")->strOr("") == "neededOnlyBySystemHeaders" &&
                              by != nullptr && by->arrVal.size() == 1 &&
                              std::string_view(by->arrVal[0].get("file")->strOr("")).ends_with("/mtx.h") &&
                              by->arrVal[0].get("line")->intOr(0) == 3);
                CHECK_HEADERS(jsonRow(*doc, "neededOnlyBy", "need.cpp", 1) == nullptr &&
                              jsonRow(*doc, "removable", "need.cpp", 1) == nullptr);
                const JsonValue* mixed = jsonRow(*doc, "neededOnlyBy", "mixed.cpp", 1);
                CHECK_HEADERS(mixed != nullptr && mixed->get("by")->arrVal.size() == 1 &&
                              mixed->get("by")->arrVal[0].get("file")->strOr("") == "pa.h" &&
                              mixed->get("by")->arrVal[0].get("line")->intOr(0) == 2);
                CHECK_HEADERS(jsonRow(*doc, "unjudged", "mixed.cpp", 1) == nullptr);
            }
        }
        fs::remove_all(system, ec);
    }

    // 9. Directive costs. On a chain each #include saves its whole tail; in a diamond, d3.h, which
    //    two lines reach, is saved by neither, and each top line saves only its own header.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture({ { "chain.cpp", "#include \"c1.h\"\n" },
                                  { "diamond.cpp", "#include \"d1.h\"\n#include \"d2.h\"\n" } },
                                { { "c1.h", "#include \"c2.h\"\n" },
                                  { "c2.h", "#include \"c3.h\"\n" },
                                  { "c3.h", "int c3;\n" },
                                  { "d1.h", "#include \"d3.h\"\n" },
                                  { "d2.h", "#include \"d3.h\"\n" },
                                  { "d3.h", "#pragma once\nint d3;\n" } });
        std::string headers;
        const std::array<std::pair<std::string_view, int>, 6> selfMs{
            { { "c1.h", 1 }, { "c2.h", 2 }, { "c3.h", 4 }, { "d1.h", 8 }, { "d2.h", 16 }, { "d3.h", 32 } }
        };
        for (const auto& [file, ms] : selfMs)
            headers += std::string(headers.empty() ? "" : ",") + "{\"path\":\"" + std::string(file) +
                       "\",\"selfMs\":" + std::to_string(ms) + ",\"units\":1}";
        std::ofstream("costs.json") << "{\"summary\":{\"headersUnique\":6},\"headers\":[" << headers << "]}\n";
        std::ofstream("cut.json") << "{\"summary\":{\"headersUnique\":7},\"headers\":[" << headers << "]}\n";
        std::ofstream("other.json") << "{\"headers\":[" << headers << "]}\n";

        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 3>{ "--all", "--costs", "costs.json" }, out.sink(),
                                     err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS(doc.has_value());
        if (doc) {
            CHECK_HEADERS(doc->get("costUnit")->strOr("") == "ms");
            const std::array<std::tuple<std::string_view, unsigned, double>, 5> expected{
                { { "chain.cpp", 1, 7 }, { "c1.h", 1, 6 }, { "c2.h", 1, 4 }, { "diamond.cpp", 1, 8 }, { "diamond.cpp", 2, 16 } }
            };
            for (const auto& [file, line, savings] : expected) {
                const JsonValue* row = jsonRow(*doc, "directiveCosts", file, line);
                CHECK_HEADERS(row != nullptr && row->get("savings")->doubleOr(-1) == savings);
            }
            CHECK_HEADERS(doc->get("directiveCosts")->arrVal.size() == expected.size());
        }
        HeadersSinkBuffer cutOut, cutErr;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 3>{ "--all", "--costs", "cut.json" }, cutOut.sink(),
                                     cutErr.sink()) == 2);
        CHECK_HEADERS(cutErr.text.find("lists 6 of its 7 headers") != std::string::npos);
        HeadersSinkBuffer otherOut, otherErr;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 3>{ "--all", "--costs", "other.json" }, otherOut.sink(),
                                     otherErr.sink()) == 2);
        CHECK_HEADERS(otherErr.text.find("is not forge buildtime --out JSON") != std::string::npos);

        checkResultCache(headersCommand, { "--all", "--costs", "costs.json" }, { "--heavy", "nothing.h" }, fixture.dir / "build" / "headers",
                         fixture.dir / "c3.h",
                         { "chain.cpp" }, 2, [&](bool ok, const char* what) { check(ok, what, __LINE__); });
    }

    // 10. A cut of known size. Both units reach t.h only through x.h:2 and y.h:2, so those two go.
    //     With y.h:2 kept, y.h itself must go from both units, at u1.cpp:2 and u2.cpp:1, and x.h:2
    //     still goes, nearer t.h than u1.cpp:1. With u2.cpp's own #include of t.h kept, no cut exists.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture({ { "u1.cpp", "#include \"x.h\"\n#include \"y.h\"\n" }, { "u2.cpp", "#include \"y.h\"\n" } },
                                { { "x.h", "#pragma once\n#include \"t.h\"\n" },
                                  { "y.h", "#pragma once\n#include \"t.h\"\n" },
                                  { "t.h", "#pragma once\nint t;\n" } });
        const auto cutLines = [](const JsonValue& doc) {
            std::vector<std::string> lines;
            const JsonValue* cut = doc.get("cut");
            for (std::size_t i = 0; cut != nullptr && i < cut->get("directives")->arrVal.size(); ++i) {
                const JsonValue& line = cut->get("directives")->arrVal[i];
                lines.push_back(std::string(line.get("file")->strOr("")) + ":" + std::to_string(line.get("line")->intOr(0)));
            }
            std::sort(lines.begin(), lines.end());
            return lines;
        };
        const std::array<std::string_view, 3> args{ "--all", "--cut", "<t.h>" };
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(args, out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        CHECK_HEADERS((doc.has_value() && cutLines(*doc) == std::vector<std::string>{ "x.h:2", "y.h:2" }));

        std::ofstream("y.h", std::ios::binary | std::ios::trunc) << "#pragma once\n#include \"t.h\" // forge-headers: keep\n";
        HeadersSinkBuffer keptOut, keptErr;
        CHECK_HEADERS(headersCommand(args, keptOut.sink(), keptErr.sink()) == 0);
        const auto kept = parseJson(keptOut.text);
        CHECK_HEADERS((kept.has_value() && cutLines(*kept) == std::vector<std::string>{ "u1.cpp:2", "u2.cpp:1", "x.h:2" }));
        const JsonValue* u2 = kept ? jsonRow(*kept->get("cut"), "directives", "u2.cpp", 1) : nullptr;
        CHECK_HEADERS(u2 != nullptr && u2->get("drops")->arrVal.size() == 1 &&
                      u2->get("drops")->arrVal[0].strOr("") == "y.h");
        checkResultCache(headersCommand, { args.begin(), args.end() }, {}, fixture.dir / "build" / "headers", fixture.dir / "x.h", { "u1.cpp" }, 2,
                         [&](bool ok, const char* what) { check(ok, what, __LINE__); });

        std::ofstream("u2.cpp", std::ios::binary | std::ios::trunc) << "#include \"t.h\" // forge-headers: keep\n";
        HeadersSinkBuffer stuckOut, stuckErr;
        CHECK_HEADERS(headersCommand(args, stuckOut.sink(), stuckErr.sink()) == 2);
        CHECK_HEADERS(stuckErr.text.find("cannot be deleted") != std::string::npos);
    }

    // 10a. A line outside the project cannot be cut. The unit reaches o2.h only through o.h, both
    //      outside the fixture, so the one line to delete is the unit's own #include of o.h.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        std::error_code ec;
        const std::filesystem::path outside =
            std::filesystem::temp_directory_path(ec) /
            ("forge-headers-outside-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(outside, ec);
        std::ofstream(outside / "o.h", std::ios::binary) << "#pragma once\n#include \"o2.h\"\n";
        std::ofstream(outside / "o2.h", std::ios::binary) << "#pragma once\nint o2;\n";
        {
            LibClangFixture fixture({ { "u3.cpp", "#include \"" + slashes(pathToUtf8(outside / "o.h")) + "\"\n" } });
            HeadersSinkBuffer out, err;
            CHECK_HEADERS(headersCommand(std::array<std::string_view, 3>{ "--all", "--cut", "o2.h" }, out.sink(),
                                         err.sink()) == 0);
            const auto doc = parseJson(out.text);
            const JsonValue* lines = doc && doc->get("cut") ? doc->get("cut")->get("directives") : nullptr;
            CHECK_HEADERS(lines != nullptr && lines->arrVal.size() == 1 &&
                          lines->arrVal[0].get("file")->strOr("") == "u3.cpp" && lines->arrVal[0].get("line")->intOr(0) == 1);
        }
        std::filesystem::remove_all(outside, ec);
    }

    // 11. The precompiled header is a maximum-weight closure. h4.h saves half of what loading the big
    //     h5.h it includes costs, so neither goes in; h6.h saves twice what its big h7.h costs, so
    //     both do; h1.h saves much and h2.h nothing. Weights come from pchLoadMsPerSourceMb.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        const std::string big = "// " + std::string(100000, 'x') + "\n";
        const std::string units = "#include \"h1.h\"\n#include \"h2.h\"\n#include \"h4.h\"\n#include \"h6.h\"\n";
        LibClangFixture fixture({ { "u1.cpp", units }, { "u2.cpp", units } },
                                { { "h1.h", "#pragma once\nint h1;\n" },
                                  { "h2.h", "#pragma once\nint h2;\n" },
                                  { "h4.h", "#pragma once\n#include \"h5.h\"\n" },
                                  { "h5.h", "#pragma once\n" + big },
                                  { "h6.h", "#pragma once\n#include \"h7.h\"\n" },
                                  { "h7.h", "#pragma once\n" + big } });
        // Loading a big header costs every one of the 2 units; the costs file gives each header's
        // time summed over the 2 units.
        const double bigLoad = 2 * pchLoadMsPerSourceMb * static_cast<double>(big.size() + 13) / 1e6;
        std::ofstream("costs.json") << "{\"summary\":{\"headersUnique\":3},\"headers\":["
                                    << "{\"path\":\"h1.h\",\"selfMs\":100,\"units\":2},"
                                    << "{\"path\":\"h4.h\",\"selfMs\":" << std::to_string(bigLoad / 2) << ",\"units\":2},"
                                    << "{\"path\":\"h6.h\",\"selfMs\":" << std::to_string(bigLoad * 2) << ",\"units\":2}]}\n";
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 4>{ "--all", "--costs", "costs.json", "--pch" },
                                     out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        const JsonValue* pch = doc ? doc->get("pch") : nullptr;
        CHECK_HEADERS(pch != nullptr);
        if (pch != nullptr) {
            const JsonValue* headers = pch->get("headers");
            CHECK_HEADERS(headers->arrVal.size() == 2 && headers->arrVal[0].strOr("") == "\"h1.h\"" &&
                          headers->arrVal[1].strOr("") == "\"h6.h\"" && pch->get("files")->intOr(0) == 3);
            // h1.h's 100 ms and h6.h's time, each over both units; h7.h has none. The costs pass
            // through decimal text, hence the relative tolerance.
            const double saved = 100 + std::stod(std::to_string(bigLoad * 2));
            CHECK_HEADERS(std::abs(pch->get("parseMsSaved")->doubleOr(0) - saved) <= 1e-9 * saved);
        }
        HeadersSinkBuffer bareOut, bareErr;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 2>{ "--all", "--pch" }, bareOut.sink(), bareErr.sink()) == 2);
    }

    // 10a. The PCH lists one file of each include cycle that nothing outside it includes, and no
    //      file it reaches. Nodes 0 and 1 are the flow's source and sink. c.h (node 2) is included
    //      by b.h, which is in the cycle a.h (3) <-> b.h (4) with a lower number than both, so it
    //      comes in through the cycle and only a.h is listed, as the unchosen node 7 writes it.
    //      r.h (5) includes d.h (6) and node 7 writes r.h `<r.h>`: only r.h is listed.
    {
        const std::string none, writtenA = "<a.h>", writtenR = "<r.h>";
        const std::vector<Include> includes{ { 3, 4, &none }, { 4, 3, &none }, { 4, 2, &none }, { 5, 6, &none }, { 7, 3, &writtenA }, { 7, 5, &writtenR } };
        CHECK_HEADERS((pchListing({ false, false, true, true, true, false, false, false }, includes) == std::vector<std::string>{ "<a.h>" }));
        CHECK_HEADERS((pchListing({ false, false, false, false, false, true, true, false }, includes) == std::vector<std::string>{ "<r.h>" }));
    }

    // 10b. A source no project file writes is kept out and the closure solved again. Nodes: u.h
    //      (2, weight +10, written by nobody) includes s.h (3, +1); k.h (4, +5) stands apart; node 5
    //      is a unit's file, which writes s.h and k.h. Node 0 (the source) is always on the source side. Alone, the closure is {u.h, s.h, k.h}, whose
    //      sources u.h and k.h leave u.h unwritten: u.h goes out and s.h and k.h remain, as written.
    {
        const std::string none, writtenS = "\"s.h\"", writtenK = "\"k.h\"";
        const std::vector<Include> includes{ { 2, 3, &none }, { 5, 3, &writtenS }, { 5, 4, &writtenK } };
        const PchSelection selection = pchSelect({ 0, 0, 10, 1, 5, 0 }, { 0, 0, 0, 0, 0, 1 }, includes);
        CHECK_HEADERS((selection.excluded == std::vector<bool>{ false, false, true, false, false, false }));
        CHECK_HEADERS((selection.chosen == std::vector<bool>{ true, false, false, true, true, false }));
        CHECK_HEADERS((pchListing(selection.chosen, includes) == std::vector<std::string>{ "\"k.h\"", "\"s.h\"" }));
    }

    // 11a. A unit's own file never goes into the PCH, though another unit includes it and it saves
    //      much there.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        LibClangFixture fixture({ { "a.cpp", "#include \"b.cpp\"\n" }, { "b.cpp", "int b;\n" } });
        std::ofstream("costs.json") << "{\"summary\":{\"headersUnique\":1},\"headers\":[{\"path\":\"b.cpp\",\"selfMs\":100,\"units\":1}]}\n";
        HeadersSinkBuffer out, err;
        CHECK_HEADERS(headersCommand(std::array<std::string_view, 4>{ "--all", "--costs", "costs.json", "--pch" },
                                     out.sink(), err.sink()) == 0);
        const auto doc = parseJson(out.text);
        const JsonValue* pch = doc ? doc->get("pch") : nullptr;
        CHECK_HEADERS(pch != nullptr && pch->get("files")->intOr(-1) == 0 && pch->get("headers")->arrVal.empty());
    }

    // 12. The working directory is in the result cache's key: a header a relative -I finds is named
    //     by a relative path, which headers reads through it. Run from a/, where a/inc/x.h has
    //     inc/x.h's contents, the unit is parsed again and its report names a/inc/x.h. So is the
    //     file read through it: a/inc/x.h edited, the unit is parsed again though inc/x.h, the
    //     file libclang parsed, is unchanged.
    if (!libClangPath(toolchainCacheRoot()).empty()) {
        namespace fs = std::filesystem;
        LibClangFixture fixture({ { "u.cpp", "#include \"x.h\"\nint u = x;\n" } });
        std::error_code ec;
        const std::string header = "#pragma once\n#include <cstddef>\nint x;\n";
        for (const fs::path& inc : { fixture.dir / "inc", fixture.dir / "a" / "inc" }) {
            fs::create_directories(inc, ec);
            std::ofstream(inc / "x.h", std::ios::binary) << header;
        }
        std::ofstream(fixture.dir / "compile_commands.json", std::ios::binary | std::ios::trunc)
            << "[{\"directory\": " << jsonEscapeHeaders(slashes(pathToUtf8(fixture.dir)))
            << ", \"file\": \"u.cpp\", \"arguments\": [\"clang++\", \"-std=c++23\", \"-Iinc\", \"-c\", \"u.cpp\"]}]\n";
        const std::vector<std::string> init{ "init", "-q" };
        CHECK_HEADERS(runProcess("git", init, "", pathToUtf8(fixture.dir)).has_value());
        const std::array<std::string_view, 1> args{ "--all" };
        HeadersSinkBuffer rootOut, rootErr, subOut, subErr, freshOut, freshErr;
        CHECK_HEADERS(headersCommand(args, rootOut.sink(), rootErr.sink()) == 0);
        fs::current_path(fixture.dir / "a", ec);
        CHECK_HEADERS(headersCommand(args, subOut.sink(), subErr.sink()) == 0);
        fs::remove_all(fixture.dir / "build" / "headers", ec);
        CHECK_HEADERS(headersCommand(args, freshOut.sink(), freshErr.sink()) == 0);
        std::ofstream(fixture.dir / "a" / "inc" / "x.h", std::ios::binary | std::ios::app) << "int y;\n";
        HeadersSinkBuffer editedOut, editedErr;
        CHECK_HEADERS(headersCommand(args, editedOut.sink(), editedErr.sink()) == 0);
        fs::current_path(fixture.dir, ec);
        CHECK_HEADERS(editedErr.text.find("1 unit (0 from the cache)") != std::string::npos);
        CHECK_HEADERS(subErr.text.find("1 unit (0 from the cache)") != std::string::npos && subOut.text == freshOut.text);
        CHECK_HEADERS(rootOut.text.find("a/inc/x.h") == std::string::npos && freshOut.text.find("a/inc/x.h") != std::string::npos);
    }

#undef CHECK_HEADERS
    std::fprintf(stderr, "headers: %d checks, %d failures\n", checks, failures);
    return failures;
}
#endif
