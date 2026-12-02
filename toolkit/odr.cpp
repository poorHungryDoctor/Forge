// forge odr: detect cross-translation-unit ODR and ABI layout drift with pinned libclang.
#include "forge.h"

#include <clang-c/Index.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

struct OdrOptions {
    CompileTargets targets;
    bool help = false;
    bool includeAll = false;
    bool text = false;
    std::size_t jobs = 0;
};

std::string odrHelp()
{
    return "usage: forge odr [--all | --changed | --base <rev> | <path>...]\n"
           "                 [--include-all] [--jobs <N>] [--text]\n"
           "\n"
           "Detect cross-translation-unit ODR violations and ABI layout drift with libclang " +
           std::string(clangFormatVersion) +
           ".\n"
           "\n"
           "  --all           Analyze all units in compile_commands.json (default).\n"
           "  --changed       Analyze units changed from HEAD plus untracked units.\n"
           "  --base <rev>    Analyze units changed between the merge base and HEAD.\n"
           "  <path>...       Analyze specific source files relative to the working directory.\n"
           "  --include-all   Include definitions from all non-system headers.\n"
           "  --jobs <N>      Parse worker count (default: available hardware threads).\n"
           "  --text          Show a human-readable mismatch report instead of compact JSON.\n"
           "  -h, --help      Show this help.\n"
           "\n"
           "Needs compile_commands.json at the repository root (or working directory outside Git)\n"
           "and libclang " +
           std::string(clangFormatVersion) +
           " in the toolchain cache (bash toolkit/fetchLlvm.sh).\n"
           "Exit 0 when no mismatch is found, 1 for ODR/ABI drift, and 2 for an incomplete check.\n";
}

std::expected<OdrOptions, std::string> parseOdrArgs(std::span<const std::string_view> args)
{
    OdrOptions opts;
    for (std::string_view arg : args) {
        if (arg == "-h" || arg == "--help") {
            opts.help = true;
            return opts;
        }
    }

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "--all") {
            opts.targets.all = true;
        } else if (arg == "--changed") {
            opts.targets.changed = true;
        } else if (arg == "--base") {
            if (opts.targets.base || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--base requires exactly one local revision");
            opts.targets.base = args[++i];
        } else if (arg == "--include-all") {
            opts.includeAll = true;
        } else if (arg == "--text") {
            opts.text = true;
        } else if (arg == "--jobs") {
            if (i + 1 >= args.size() || args[i + 1].empty())
                return std::unexpected("--jobs requires a positive integer");
            auto value = parseUnsignedInt64(args[++i]);
            if (!value || *value == 0 || *value > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
                return std::unexpected("--jobs requires a positive integer");
            opts.jobs = static_cast<std::size_t>(*value);
        } else if (arg.starts_with("--jobs=")) {
            auto value = parseUnsignedInt64(arg.substr(7));
            if (!value || *value == 0 || *value > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
                return std::unexpected("--jobs requires a positive integer");
            opts.jobs = static_cast<std::size_t>(*value);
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

struct OdrField {
    std::string name;
    std::string type;
    std::uint64_t offsetBits = 0;
    std::uint64_t sizeBytes = 0;
    std::uint64_t alignBytes = 1;
    bool isBitField = false;
    int bitWidth = 0;
};

struct OdrBase {
    std::string type;
    bool isVirtual = false;

    bool operator==(const OdrBase&) const = default;
};

struct OdrRecordSnapshot {
    std::string usr;
    std::string name;
    std::string kind = "struct";
    std::string file;
    unsigned line = 0;
    unsigned column = 0;
    std::uint64_t sizeBytes = 0;
    std::uint64_t alignBytes = 1;
    std::vector<OdrBase> bases;
    std::vector<OdrField> fields;
    std::string signature;
};

struct OdrObservation {
    std::string unitFile;
    std::vector<std::string> flags;
    OdrRecordSnapshot snapshot;
};

struct OdrFlagDiff {
    std::size_t variant = 0;
    std::vector<std::string> addedFlags;
    std::vector<std::string> removedFlags;
};

struct OdrVariant {
    std::uint64_t sizeBytes = 0;
    std::uint64_t alignBytes = 1;
    std::vector<std::string> units;
    std::vector<OdrBase> bases;
    std::vector<OdrField> fields;
    std::vector<OdrObservation> observations;
    OdrRecordSnapshot representative;
};

struct OdrMismatch {
    std::string usr;
    std::string name;
    std::string kind;
    std::string file;
    unsigned line = 0;
    unsigned column = 0;
    std::vector<std::string> reasons;
    std::vector<std::string> details;
    std::vector<OdrFlagDiff> flagDiffs;
    std::vector<OdrVariant> variants;
};

struct OdrAnalysis {
    std::size_t unitsAnalyzed = 0;
    std::size_t recordsChecked = 0;
    std::size_t sharedRecords = 0;
    std::vector<OdrMismatch> mismatches;
};

void appendSignature(std::string& out, std::string_view value)
{
    out += std::to_string(value.size());
    out += ':';
    out += value;
    out += ';';
}

void appendSignature(std::string& out, std::uint64_t value)
{
    out += std::to_string(value);
    out += ';';
}

std::string makeOdrSignature(const OdrRecordSnapshot& record)
{
    std::string result;
    appendSignature(result, record.kind);
    appendSignature(result, record.sizeBytes);
    appendSignature(result, record.alignBytes);
    appendSignature(result, record.bases.size());
    for (const OdrBase& base : record.bases) {
        appendSignature(result, base.type);
        appendSignature(result, base.isVirtual ? 1ull : 0ull);
    }
    appendSignature(result, record.fields.size());
    for (const OdrField& field : record.fields) {
        appendSignature(result, field.name);
        appendSignature(result, field.type);
        appendSignature(result, field.offsetBits);
        appendSignature(result, field.sizeBytes);
        appendSignature(result, field.alignBytes);
        appendSignature(result, field.isBitField ? 1ull : 0ull);
        appendSignature(result, static_cast<std::uint64_t>(field.bitWidth));
    }
    return result;
}

std::vector<std::string> sortedStrings(std::set<std::string> values)
{
    return { values.begin(), values.end() };
}

std::set<std::string> commonFlags(const std::vector<OdrObservation>& observations)
{
    std::set<std::string> common;
    if (observations.empty())
        return common;
    common = { observations.front().flags.begin(), observations.front().flags.end() };
    for (std::size_t i = 1; i < observations.size(); ++i) {
        const std::set<std::string> flags(observations[i].flags.begin(), observations[i].flags.end());
        std::erase_if(common, [&](const std::string& flag) { return !flags.contains(flag); });
    }
    return common;
}

void appendUnique(std::vector<std::string>& values, std::string value)
{
    if (std::find(values.begin(), values.end(), value) == values.end())
        values.push_back(std::move(value));
}

void compareFields(const OdrRecordSnapshot& primary, const OdrRecordSnapshot& other,
                   std::vector<std::string>& reasons, std::vector<std::string>& details)
{
    if (primary.kind != other.kind) {
        appendUnique(reasons, "field-type");
        appendUnique(details, "record kind differs: " + primary.kind + " vs " + other.kind);
    }
    if (primary.bases != other.bases) {
        appendUnique(reasons, "base-mismatch");
        appendUnique(details, "base classes differ");
    }
    if (primary.fields.size() != other.fields.size()) {
        appendUnique(reasons, "field-count");
        appendUnique(details, "field count differs: " + std::to_string(primary.fields.size()) + " vs " +
                                  std::to_string(other.fields.size()));
    }
    const std::size_t count = std::min(primary.fields.size(), other.fields.size());
    for (std::size_t i = 0; i < count; ++i) {
        const OdrField& first = primary.fields[i];
        const OdrField& second = other.fields[i];
        const std::string field = first.name.empty() ? std::to_string(i) : first.name;
        if (first.name != second.name) {
            appendUnique(reasons, "field-name");
            appendUnique(details, "field name differs at index " + std::to_string(i) + ": '" + first.name + "' vs '" +
                                      second.name + "'");
        }
        if (first.type != second.type) {
            appendUnique(reasons, "field-type");
            appendUnique(details, "field '" + field + "' type differs: " + first.type + " vs " + second.type);
        }
        if (first.offsetBits != second.offsetBits) {
            appendUnique(reasons, "field-offset");
            appendUnique(details, "field '" + field + "' offset differs: " + std::to_string(first.offsetBits) +
                                      " bits (" + std::to_string(first.offsetBits / 8) + "B) vs " +
                                      std::to_string(second.offsetBits) + " bits (" + std::to_string(second.offsetBits / 8) + "B)");
        }
        if (first.sizeBytes != second.sizeBytes || first.alignBytes != second.alignBytes) {
            appendUnique(reasons, "field-size");
            if (first.sizeBytes != second.sizeBytes) {
                appendUnique(details, "field '" + field + "' size differs: " + std::to_string(first.sizeBytes) + "B vs " +
                                          std::to_string(second.sizeBytes) + "B");
            }
            if (first.alignBytes != second.alignBytes) {
                appendUnique(details, "field '" + field + "' alignment differs: " +
                                          std::to_string(first.alignBytes) + "B vs " +
                                          std::to_string(second.alignBytes) + "B");
            }
        }
        if (first.isBitField != second.isBitField ||
            (first.isBitField && first.bitWidth != second.bitWidth)) {
            appendUnique(reasons, "bitfield-width");
            if (first.isBitField && second.isBitField)
                appendUnique(details, "field '" + field + "' bitfield width differs: " +
                                          std::to_string(first.bitWidth) + " vs " +
                                          std::to_string(second.bitWidth));
            else
                appendUnique(details, "field '" + field + "' differs: bitfield vs ordinary field");
        }
    }
}

OdrAnalysis analyzeOdrObservations(std::span<const OdrObservation> observations, std::size_t unitsAnalyzed)
{
    OdrAnalysis result;
    result.unitsAnalyzed = unitsAnalyzed;
    std::map<std::string, std::vector<const OdrObservation*>> byUsr;
    for (const OdrObservation& observation : observations)
        byUsr[observation.snapshot.usr].push_back(&observation);
    result.recordsChecked = byUsr.size();

    static const auto reasonOrder = [](std::string_view reason) {
        constexpr std::array<std::string_view, 9> order{
            "sizeof", "alignof", "base-mismatch", "field-count", "field-name", "field-type", "field-offset",
            "field-size", "bitfield-width"
        };
        auto found = std::find(order.begin(), order.end(), reason);
        return found == order.end() ? order.size() : static_cast<std::size_t>(found - order.begin());
    };

    for (const auto& [usr, records] : byUsr) {
        std::set<std::string> units;
        for (const OdrObservation* observation : records)
            units.insert(observation->unitFile);
        if (units.size() < 2)
            continue;
        ++result.sharedRecords;

        std::map<std::string, std::vector<const OdrObservation*>> grouped;
        for (const OdrObservation* observation : records) {
            const std::string signature =
                observation->snapshot.signature.empty() ? makeOdrSignature(observation->snapshot) : observation->snapshot.signature;
            grouped[signature].push_back(observation);
        }
        if (grouped.size() < 2)
            continue;

        std::vector<OdrVariant> variants;
        variants.reserve(grouped.size());
        for (const auto& [signature, variantRecords] : grouped) {
            (void)signature;
            OdrVariant variant;
            std::vector<const OdrObservation*> sorted = variantRecords;
            std::sort(sorted.begin(), sorted.end(), [](const OdrObservation* a, const OdrObservation* b) {
                return a->unitFile < b->unitFile;
            });
            variant.representative = sorted.front()->snapshot;
            variant.sizeBytes = variant.representative.sizeBytes;
            variant.alignBytes = variant.representative.alignBytes;
            variant.bases = variant.representative.bases;
            variant.fields = variant.representative.fields;
            for (const OdrObservation* observation : sorted) {
                variant.observations.push_back(*observation);
                if (variant.units.empty() || variant.units.back() != observation->unitFile)
                    variant.units.push_back(observation->unitFile);
            }
            variants.push_back(std::move(variant));
        }
        std::sort(variants.begin(), variants.end(), [](const OdrVariant& a, const OdrVariant& b) {
            if (a.units.size() != b.units.size())
                return a.units.size() > b.units.size();
            return a.units.front() < b.units.front();
        });

        OdrMismatch mismatch;
        mismatch.usr = usr;
        mismatch.name = variants.front().representative.name;
        mismatch.kind = variants.front().representative.kind;
        mismatch.file = variants.front().representative.file;
        mismatch.line = variants.front().representative.line;
        mismatch.column = variants.front().representative.column;
        const OdrRecordSnapshot& primary = variants.front().representative;
        const std::set<std::string> primaryFlags = commonFlags(variants.front().observations);
        for (std::size_t i = 1; i < variants.size(); ++i) {
            const OdrRecordSnapshot& other = variants[i].representative;
            if (primary.sizeBytes != other.sizeBytes) {
                appendUnique(mismatch.reasons, "sizeof");
                appendUnique(mismatch.details, "sizeof differs: " + std::to_string(primary.sizeBytes) + "B vs " +
                                                   std::to_string(other.sizeBytes) + "B");
            }
            if (primary.alignBytes != other.alignBytes) {
                appendUnique(mismatch.reasons, "alignof");
                appendUnique(mismatch.details, "alignof differs: " + std::to_string(primary.alignBytes) + "B vs " +
                                                   std::to_string(other.alignBytes) + "B");
            }
            compareFields(primary, other, mismatch.reasons, mismatch.details);

            const std::set<std::string> flags = commonFlags(variants[i].observations);
            std::set<std::string> added;
            std::set<std::string> removed;
            std::set_difference(flags.begin(), flags.end(), primaryFlags.begin(), primaryFlags.end(),
                                std::inserter(added, added.end()));
            std::set_difference(primaryFlags.begin(), primaryFlags.end(), flags.begin(), flags.end(),
                                std::inserter(removed, removed.end()));
            if (!added.empty() || !removed.empty()) {
                mismatch.flagDiffs.push_back(
                    OdrFlagDiff{ i, sortedStrings(std::move(added)), sortedStrings(std::move(removed)) });
            }
        }
        std::sort(mismatch.reasons.begin(), mismatch.reasons.end(), [&](std::string_view a, std::string_view b) {
            return reasonOrder(a) < reasonOrder(b);
        });
        mismatch.variants = std::move(variants);
        result.mismatches.push_back(std::move(mismatch));
    }
    return result;
}

#define FORGE_ODR_LIBCLANG_FUNCTIONS(X)     \
    X(clang_getClangVersion)                \
    X(clang_getCString)                     \
    X(clang_disposeString)                  \
    X(clang_createIndex)                    \
    X(clang_disposeIndex)                   \
    X(clang_parseTranslationUnit2)          \
    X(clang_disposeTranslationUnit)         \
    X(clang_getNumDiagnostics)              \
    X(clang_getDiagnostic)                  \
    X(clang_disposeDiagnostic)              \
    X(clang_getDiagnosticSeverity)          \
    X(clang_getDiagnosticLocation)          \
    X(clang_getDiagnosticSpelling)          \
    X(clang_getSpellingLocation)            \
    X(clang_getExpansionLocation)           \
    X(clang_getFileName)                    \
    X(clang_File_tryGetRealPathName)        \
    X(clang_Location_isInSystemHeader)      \
    X(clang_getTranslationUnitCursor)       \
    X(clang_visitChildren)                  \
    X(clang_getCursorKind)                  \
    X(clang_getCursorSpelling)              \
    X(clang_getCursorUSR)                   \
    X(clang_getCursorLocation)              \
    X(clang_getCursorSemanticParent)        \
    X(clang_getCursorType)                  \
    X(clang_getCanonicalCursor)             \
    X(clang_isCursorDefinition)             \
    X(clang_Cursor_isNull)                  \
    X(clang_Cursor_isAnonymous)             \
    X(clang_Cursor_isAnonymousRecordDecl)   \
    X(clang_Cursor_isBitField)              \
    X(clang_getFieldDeclBitWidth)           \
    X(clang_Cursor_getOffsetOfField)        \
    X(clang_isVirtualBase)                  \
    X(clang_getTypeSpelling)                \
    X(clang_getCanonicalType)               \
    X(clang_Type_getSizeOf)                 \
    X(clang_Type_getAlignOf)

struct OdrLibClang {
    LibClangModuleHandle module;
    std::string resourceDirectory;
#define FORGE_ODR_LC_MEMBER(name) decltype(&name) name = nullptr;
    FORGE_ODR_LIBCLANG_FUNCTIONS(FORGE_ODR_LC_MEMBER)
#undef FORGE_ODR_LC_MEMBER
};

std::string takeOdrString(const OdrLibClang& lib, CXString string)
{
    const char* text = lib.clang_getCString(string);
    std::string result = text == nullptr ? std::string() : std::string(text);
    lib.clang_disposeString(string);
    return result;
}

std::string odrFileName(const OdrLibClang& lib, CXFile file)
{
    if (file == nullptr)
        return {};
    std::string real = takeOdrString(lib, lib.clang_File_tryGetRealPathName(file));
    return real.empty() ? takeOdrString(lib, lib.clang_getFileName(file)) : real;
}

std::expected<std::unique_ptr<OdrLibClang>, std::string> loadOdrLibClang(std::string_view path,
                                                                          std::string_view version)
{
    auto lib = std::make_unique<OdrLibClang>();
    std::vector<LibClangSymbolSlot> slots;
#define FORGE_ODR_LC_SLOT(fn) slots.push_back({ #fn, reinterpret_cast<void**>(&lib->fn) });
    FORGE_ODR_LIBCLANG_FUNCTIONS(FORGE_ODR_LC_SLOT)
#undef FORGE_ODR_LC_SLOT
    auto opened = openLibClangModule(path, version, slots);
    if (!opened)
        return std::unexpected(opened.error());
    lib->resourceDirectory = std::string(libClangResourceDirectory(**opened));
    lib->module = std::move(*opened);
    return lib;
}

std::vector<std::string> relevantFlags(const CompileCommand& command)
{
    std::set<std::string> flags;
    const auto add = [&](std::string_view flag) {
        if (flag.starts_with("/clang:-D"))
            flags.insert("-D" + std::string(flag.substr(9)));
        else if (flag.starts_with("/clang:-fpack-struct"))
            flags.insert(std::string(flag.substr(7)));
        else if (flag.starts_with("-D") || flag.starts_with("/D") || flag.starts_with("-fpack-struct") ||
                 flag.starts_with("/Zp") || flag == "-mpacked-stack")
            flags.insert(std::string(flag));
    };
    for (std::size_t i = 1; i < command.arguments.size(); ++i) {
        const std::string& flag = command.arguments[i];
        if ((flag == "-D" || flag == "/D") && i + 1 < command.arguments.size()) {
            flags.insert("-D" + command.arguments[++i]);
        } else if ((flag == "/Zp" || flag == "/clang:-fpack-struct") && i + 1 < command.arguments.size() &&
                   std::all_of(command.arguments[i + 1].begin(), command.arguments[i + 1].end(),
                               [](unsigned char c) { return std::isdigit(c) != 0; })) {
            flags.insert(flag + command.arguments[++i]);
        } else {
            add(flag);
        }
    }
    return { flags.begin(), flags.end() };
}

template <class Visitor>
void visitOdrChildren(const OdrLibClang& lib, CXCursor parent, Visitor&& visitor)
{
    auto trampoline = [](CXCursor cursor, CXCursor, CXClientData data) -> CXChildVisitResult {
        return (*static_cast<std::remove_reference_t<Visitor>*>(data))(cursor);
    };
    lib.clang_visitChildren(parent, trampoline, &visitor);
}

std::string qualifiedOdrName(const OdrLibClang& lib, CXCursor cursor)
{
    std::string leaf = takeOdrString(lib, lib.clang_getCursorSpelling(cursor));
    if (leaf.empty())
        return {};
    std::vector<std::string> parts{ std::move(leaf) };
    for (CXCursor parent = lib.clang_getCursorSemanticParent(cursor);
         !lib.clang_Cursor_isNull(parent);
         parent = lib.clang_getCursorSemanticParent(parent)) {
        const CXCursorKind kind = lib.clang_getCursorKind(parent);
        if (kind == CXCursor_TranslationUnit || kind == CXCursor_LinkageSpec)
            break;
        std::string name = takeOdrString(lib, lib.clang_getCursorSpelling(parent));
        if (!name.empty())
            parts.push_back(std::move(name));
    }
    std::reverse(parts.begin(), parts.end());
    std::string result;
    for (const std::string& part : parts) {
        if (!result.empty())
            result += "::";
        result += part;
    }
    return result;
}

bool hasOdrExcludedAncestor(const OdrLibClang& lib, CXCursor cursor)
{
    for (CXCursor parent = lib.clang_getCursorSemanticParent(cursor);
         !lib.clang_Cursor_isNull(parent);
         parent = lib.clang_getCursorSemanticParent(parent)) {
        const CXCursorKind kind = lib.clang_getCursorKind(parent);
        if (kind == CXCursor_FunctionDecl || kind == CXCursor_CXXMethod || kind == CXCursor_Constructor ||
            kind == CXCursor_Destructor || kind == CXCursor_FunctionTemplate ||
            kind == CXCursor_ConversionFunction)
            return true;
        if (kind == CXCursor_Namespace &&
            (lib.clang_Cursor_isAnonymous(parent) != 0 ||
             takeOdrString(lib, lib.clang_getCursorSpelling(parent)).empty()))
            return true;
    }
    return false;
}

class OdrTuWalker {
public:
    OdrTuWalker(const OdrLibClang& lib, CXTranslationUnit tu, std::string root, bool includeAll)
        : lib_(lib), tu_(tu), root_(std::move(root)), includeAll_(includeAll)
    {
    }

    std::map<std::string, OdrRecordSnapshot> run()
    {
        walk(lib_.clang_getTranslationUnitCursor(tu_));
        return std::move(records_);
    }

private:
    const OdrLibClang& lib_;
    CXTranslationUnit tu_;
    std::string root_;
    bool includeAll_;
    std::map<std::string, OdrRecordSnapshot> records_;

    bool inScope(CXSourceLocation location, std::string& displayPath)
    {
        if (lib_.clang_Location_isInSystemHeader(location) != 0)
            return false;
        CXFile file = nullptr;
        unsigned line = 0;
        unsigned column = 0;
        lib_.clang_getExpansionLocation(location, &file, &line, &column, nullptr);
        std::string path = odrFileName(lib_, file);
        if (path.empty())
            return false;
        if (auto relative = compilePathUnderRoot(path, root_)) {
            displayPath = *relative;
            return true;
        }
        if (includeAll_) {
            displayPath = slashes(path);
            return true;
        }
        return false;
    }

    void inspectRecord(CXCursor cursor)
    {
        if (lib_.clang_isCursorDefinition(cursor) == 0 ||
            lib_.clang_Cursor_isAnonymousRecordDecl(cursor) != 0 || hasOdrExcludedAncestor(lib_, cursor))
            return;

        CXSourceLocation location = lib_.clang_getCursorLocation(cursor);
        std::string displayPath;
        if (!inScope(location, displayPath))
            return;
        CXType recordType = lib_.clang_getCursorType(cursor);
        const long long size = lib_.clang_Type_getSizeOf(recordType);
        const long long align = lib_.clang_Type_getAlignOf(recordType);
        if (size <= 0 || align <= 0)
            return;

        OdrRecordSnapshot record;
        record.name = qualifiedOdrName(lib_, cursor);
        if (record.name.empty())
            return;
        record.usr = takeOdrString(lib_, lib_.clang_getCursorUSR(lib_.clang_getCanonicalCursor(cursor)));
        if (record.usr.empty())
            return;
        const CXCursorKind cursorKind = lib_.clang_getCursorKind(cursor);
        record.kind = cursorKind == CXCursor_ClassDecl ? "class" : cursorKind == CXCursor_UnionDecl ? "union" : "struct";
        record.file = std::move(displayPath);
        CXFile file = nullptr;
        lib_.clang_getExpansionLocation(location, &file, &record.line, &record.column, nullptr);
        record.sizeBytes = static_cast<std::uint64_t>(size);
        record.alignBytes = static_cast<std::uint64_t>(align);

        bool invalidLayout = false;
        visitOdrChildren(lib_, cursor, [&](CXCursor child) {
            const CXCursorKind kind = lib_.clang_getCursorKind(child);
            if (kind == CXCursor_CXXBaseSpecifier) {
                CXType canonical = lib_.clang_getCanonicalType(lib_.clang_getCursorType(child));
                OdrBase base;
                base.type = takeOdrString(lib_, lib_.clang_getTypeSpelling(canonical));
                base.isVirtual = lib_.clang_isVirtualBase(child) != 0;
                record.bases.push_back(std::move(base));
            } else if (kind == CXCursor_FieldDecl) {
                const long long offset = lib_.clang_Cursor_getOffsetOfField(child);
                CXType fieldType = lib_.clang_getCursorType(child);
                const long long fieldSize = lib_.clang_Type_getSizeOf(fieldType);
                const long long fieldAlign = lib_.clang_Type_getAlignOf(fieldType);
                if (offset < 0 || fieldSize < 0 || fieldAlign <= 0) {
                    invalidLayout = true;
                    return CXChildVisit_Continue;
                }
                OdrField field;
                field.name = takeOdrString(lib_, lib_.clang_getCursorSpelling(child));
                field.type =
                    takeOdrString(lib_, lib_.clang_getTypeSpelling(lib_.clang_getCanonicalType(fieldType)));
                field.offsetBits = static_cast<std::uint64_t>(offset);
                field.sizeBytes = static_cast<std::uint64_t>(fieldSize);
                field.alignBytes = static_cast<std::uint64_t>(fieldAlign);
                field.isBitField = lib_.clang_Cursor_isBitField(child) != 0;
                if (field.isBitField) {
                    const int width = lib_.clang_getFieldDeclBitWidth(child);
                    if (width < 0) {
                        invalidLayout = true;
                        return CXChildVisit_Continue;
                    }
                    field.bitWidth = width;
                }
                record.fields.push_back(std::move(field));
            }
            return CXChildVisit_Continue;
        });
        if (invalidLayout)
            return;
        record.signature = makeOdrSignature(record);
        std::string key = record.usr;
        records_.emplace(std::move(key), std::move(record));
    }

    void walk(CXCursor parent)
    {
        visitOdrChildren(lib_, parent, [&](CXCursor child) {
            const CXCursorKind kind = lib_.clang_getCursorKind(child);
            if (kind == CXCursor_Namespace) {
                const std::string spelling = takeOdrString(lib_, lib_.clang_getCursorSpelling(child));
                if (spelling.empty() || lib_.clang_Cursor_isAnonymous(child) != 0)
                    return CXChildVisit_Continue;
                walk(child);
            } else if (kind == CXCursor_LinkageSpec) {
                walk(child);
            } else if (kind == CXCursor_StructDecl || kind == CXCursor_ClassDecl || kind == CXCursor_UnionDecl) {
                inspectRecord(child);
                walk(child);
            }
            return CXChildVisit_Continue;
        });
    }
};

struct OdrUnitResult {
    std::vector<OdrObservation> observations;
    std::vector<std::string> flags;
    std::string error;
};

std::expected<std::map<std::string, OdrRecordSnapshot>, std::string>
analyzeOdrUnit(const OdrLibClang& lib, CXIndex index, const DatabaseUnit& unit, std::string_view root,
               bool includeAll)
{
    std::vector<std::string> arguments = libClangArguments(unit.command);
    arguments.erase(std::remove(arguments.begin(), arguments.end(), std::string("-DFORGE_KEYS")), arguments.end());
    arguments.push_back("-resource-dir=" + lib.resourceDirectory);
    std::string source =
        isAbsolutePath(unit.command.file) ? unit.command.file : joinPath(unit.command.directory, unit.command.file);
    CXTranslationUnit tu = nullptr;
    struct TuGuard {
        const OdrLibClang* lib;
        CXTranslationUnit* tu;
        ~TuGuard()
        {
            if (*tu != nullptr)
                lib->clang_disposeTranslationUnit(*tu);
        }
    } guard{ &lib, &tu };
    void* rawTu = nullptr;
    auto ok = parseLibClangTu(*lib.module, index, source, arguments, rawTu);
    tu = static_cast<CXTranslationUnit>(rawTu);
    if (!ok)
        return std::unexpected(ok.error());
    return OdrTuWalker(lib, tu, std::string(root), includeAll).run();
}

std::vector<OdrUnitResult> parseOdrUnits(const OdrLibClang& lib, std::span<const DatabaseUnit* const> units,
                                        std::string_view root, bool includeAll, std::size_t jobs)
{
    std::vector<OdrUnitResult> results(units.size());
    std::atomic<std::size_t> next{ 0 };
    const std::size_t workers = std::max<std::size_t>(
        1, std::min(jobs == 0 ? std::thread::hardware_concurrency() : jobs, units.size()));
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&] {
            CXIndex index = lib.clang_createIndex(0, 0);
            for (;;) {
                const std::size_t current = next.fetch_add(1, std::memory_order_relaxed);
                if (current >= units.size())
                    break;
                const DatabaseUnit& unit = *units[current];
                OdrUnitResult& output = results[current];
                output.flags = relevantFlags(unit.command);
                auto parsed = analyzeOdrUnit(lib, index, unit, root, includeAll);
                if (!parsed) {
                    output.error = parsed.error();
                    continue;
                }
                output.observations.reserve(parsed->size());
                for (const auto& [usr, snapshot] : *parsed) {
                    (void)usr;
                    output.observations.push_back(OdrObservation{ unit.file, output.flags, snapshot });
                }
            }
            lib.clang_disposeIndex(index);
        });
    }
    for (std::thread& thread : threads)
        thread.join();
    return results;
}

void writeFieldsJson(JsonWriter& json, const std::vector<OdrField>& fields)
{
    json.beginArray();
    for (const OdrField& field : fields) {
        json.beginObject()
            .key("name")
            .string(field.name)
            .key("type")
            .string(field.type)
            .key("offsetBits")
            .integer(field.offsetBits)
            .key("sizeBytes")
            .integer(field.sizeBytes)
            .key("alignBytes")
            .integer(field.alignBytes);
        if (field.isBitField) {
            json.key("isBitField").boolean(true).key("bitWidth").integer(field.bitWidth);
        }
        json.endObject();
    }
    json.endArray();
}

void writeOdrJson(Sink out, const OdrAnalysis& analysis)
{
    JsonWriter json;
    json.beginObject()
        .key("summary")
        .beginObject()
        .key("unitsAnalyzed")
        .integer(analysis.unitsAnalyzed)
        .key("recordsChecked")
        .integer(analysis.recordsChecked)
        .key("sharedRecords")
        .integer(analysis.sharedRecords)
        .key("mismatches")
        .integer(analysis.mismatches.size())
        .endObject()
        .key("mismatches")
        .beginArray();
    for (const OdrMismatch& mismatch : analysis.mismatches) {
        json.beginObject()
            .key("usr")
            .string(mismatch.usr)
            .key("name")
            .string(mismatch.name)
            .key("kind")
            .string(mismatch.kind)
            .key("file")
            .string(mismatch.file)
            .key("line")
            .integer(mismatch.line)
            .key("column")
            .integer(mismatch.column)
            .key("reasons")
            .beginArray();
        for (const std::string& reason : mismatch.reasons)
            json.string(reason);
        json.endArray().key("details").beginArray();
        for (const std::string& detail : mismatch.details)
            json.string(detail);
        json.endArray().key("flagDiffs").beginArray();
        for (const OdrFlagDiff& diff : mismatch.flagDiffs) {
            json.beginObject().key("variant").integer(diff.variant).key("addedFlags").beginArray();
            for (const std::string& flag : diff.addedFlags)
                json.string(flag);
            json.endArray().key("removedFlags").beginArray();
            for (const std::string& flag : diff.removedFlags)
                json.string(flag);
            json.endArray().endObject();
        }
        json.endArray().key("variants").beginArray();
        for (const OdrVariant& variant : mismatch.variants) {
            json.beginObject()
                .key("sizeBytes")
                .integer(variant.sizeBytes)
                .key("alignBytes")
                .integer(variant.alignBytes)
                .key("units")
                .beginArray();
            for (const std::string& unit : variant.units)
                json.string(unit);
            json.endArray().key("fields");
            writeFieldsJson(json, variant.fields);
            json.endObject();
        }
        json.endArray().endObject();
    }
    json.endArray().endObject();
    say(out, json.text() + "\n");
}

void writeOdrText(Sink out, const OdrAnalysis& analysis)
{
    std::string text =
        "forge odr: " + std::to_string(analysis.unitsAnalyzed) + " units, " +
        std::to_string(analysis.recordsChecked) + " records checked, " +
        std::to_string(analysis.sharedRecords) + " shared\n";
    if (analysis.mismatches.empty()) {
        text += "no ODR or ABI layout mismatches found\n";
    } else {
        for (const OdrMismatch& mismatch : analysis.mismatches) {
            text += "\n" + mismatch.name + " (" + mismatch.kind + ") at " + mismatch.file + ":" +
                    std::to_string(mismatch.line) + ":" + std::to_string(mismatch.column) + "\n";
            for (const std::string& detail : mismatch.details)
                text += "  - " + detail + "\n";
            for (std::size_t i = 0; i < mismatch.variants.size(); ++i) {
                const OdrVariant& variant = mismatch.variants[i];
                text += "  variant " + std::to_string(i) + ": " + std::to_string(variant.sizeBytes) + "B, align " +
                        std::to_string(variant.alignBytes) + "B in ";
                for (std::size_t j = 0; j < variant.units.size(); ++j) {
                    if (j > 0)
                        text += ", ";
                    text += variant.units[j];
                }
                text += '\n';
            }
            for (const OdrFlagDiff& diff : mismatch.flagDiffs) {
                text += "  variant " + std::to_string(diff.variant) + " flags:";
                for (const std::string& flag : diff.addedFlags)
                    text += " +" + flag;
                for (const std::string& flag : diff.removedFlags)
                    text += " -" + flag;
                text += '\n';
            }
        }
    }
    say(out, text);
}

int odrFailure(Sink err, std::string_view message)
{
    std::string output = "forge odr: ";
    for (std::size_t i = 0; i < message.size(); ++i) {
        output += message[i];
        if (message[i] == '\n' && i + 1 < message.size())
            output += "forge odr: ";
    }
    output += '\n';
    say(err, output);
    return 2;
}

} // namespace

int odrCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto parsed = parseOdrArgs(args);
    if (!parsed)
        return odrFailure(err, parsed.error());
    const OdrOptions& opts = *parsed;
    if (opts.help) {
        sayHelp(out, odrHelp());
        return 0;
    }

    auto position = compileTargetPosition(opts.targets);
    if (!position)
        return odrFailure(err, position.error());
    auto database = readDatabaseUnits(position->root);
    if (!database)
        return odrFailure(err, database.error());
    auto selected = selectCompileUnits(*database, *position, opts.targets, "forge odr", err);
    if (!selected)
        return odrFailure(err, selected.error());

    const std::size_t jobs = std::max<std::size_t>(
        1, std::min(opts.jobs == 0 ? std::thread::hardware_concurrency() : opts.jobs,
                    selected->empty() ? std::size_t{ 1 } : selected->size()));
    say(err, "forge odr: analyzing " + std::to_string(selected->size()) + " translation unit" +
                 (selected->size() == 1 ? "" : "s") + " with " + std::to_string(jobs) + " job" +
                 (jobs == 1 ? "" : "s") + "\n");
    if (selected->empty()) {
        OdrAnalysis empty;
        opts.text ? writeOdrText(out, empty) : writeOdrJson(out, empty);
        return 0;
    }

    const std::string libraryPath = libClangPath(toolchainCacheRoot());
    if (libraryPath.empty())
        return odrFailure(err, "toolchain cache environment variable is unset; bash toolkit/fetchLlvm.sh puts LLVM " +
                                   std::string(clangFormatVersion) + " in the toolchain cache");
    auto library = loadOdrLibClang(libraryPath, clangFormatVersion);
    if (!library)
        return odrFailure(err, library.error());

    std::vector<const DatabaseUnit*> unitPointers(*selected);
    for (std::size_t i = 0; i < unitPointers.size(); ++i)
        say(err, "forge odr: [" + std::to_string(i + 1) + "/" + std::to_string(unitPointers.size()) + "] " +
                     unitPointers[i]->file + "\n");
    std::vector<OdrUnitResult> results =
        parseOdrUnits(**library, unitPointers, position->root, opts.includeAll, jobs);
    std::vector<OdrObservation> observations;
    for (std::size_t i = 0; i < results.size(); ++i) {
        if (!results[i].error.empty())
            return odrFailure(err, results[i].error);
        for (OdrObservation& observation : results[i].observations)
            observations.push_back(std::move(observation));
    }

    OdrAnalysis analysis = analyzeOdrObservations(observations, unitPointers.size());
    opts.text ? writeOdrText(out, analysis) : writeOdrJson(out, analysis);
    say(err, "forge odr: checked " + std::to_string(analysis.sharedRecords) + " shared record" +
                 (analysis.sharedRecords == 1 ? "" : "s") + "; " + std::to_string(analysis.mismatches.size()) +
                 " mismatch" + (analysis.mismatches.size() == 1 ? "" : "es") + "\n");
    return analysis.mismatches.empty() ? 0 : 1;
}

#ifdef FORGE_TESTS

namespace {

int odrChecks = 0;
int odrFailures = 0;

void odrCheck(bool value, const char* expression, int line)
{
    ++odrChecks;
    if (!value) {
        ++odrFailures;
        std::fprintf(stderr, "odr: line %d: %s\n", line, expression);
    }
}

#define ODR_CHECK(expression) odrCheck(static_cast<bool>(expression), #expression, __LINE__)

void captureOdr(void* context, std::string_view text)
{
    static_cast<std::string*>(context)->append(text);
}

Sink odrSink(std::string& text)
{
    return Sink{ &text, captureOdr };
}

OdrField testOdrField(std::string name, std::string type, std::uint64_t offset, std::uint64_t size,
                      std::uint64_t align)
{
    return OdrField{ std::move(name), std::move(type), offset, size, align, false, 0 };
}

OdrRecordSnapshot testOdrRecord(std::string name, std::uint64_t size, std::uint64_t align,
                                std::vector<OdrField> fields)
{
    OdrRecordSnapshot record;
    record.usr = "c:@S@" + name;
    record.name = std::move(name);
    record.kind = "struct";
    record.file = "shared.h";
    record.line = 1;
    record.column = 8;
    record.sizeBytes = size;
    record.alignBytes = align;
    record.fields = std::move(fields);
    record.signature = makeOdrSignature(record);
    return record;
}

void testOdrCli()
{
    std::string out;
    std::string err;
    constexpr std::string_view help[] = { "--help" };
    out.clear();
    err.clear();
    ODR_CHECK(odrCommand(help, odrSink(out), odrSink(err)) == 0 && out.find("usage: forge odr") == 0);
    constexpr std::string_view shortHelp[] = { "-h" };
    ODR_CHECK(odrCommand(shortHelp, odrSink(out), odrSink(err)) == 0);

    auto parse = [](std::initializer_list<std::string_view> values) {
        std::vector<std::string_view> args(values);
        return parseOdrArgs(args);
    };
    ODR_CHECK(!parse({ "--all", "--changed" }));
    ODR_CHECK(!parse({ "--changed", "a.cpp" }));
    ODR_CHECK(!parse({ "--unknown" }));
    ODR_CHECK(!parse({ "--jobs", "0" }));
    auto defaults = parse({});
    ODR_CHECK(defaults && defaults->targets.all);
}

void testOdrComparison()
{
    {
        OdrRecordSnapshot record = testOdrRecord("Same", 8, 4, { testOdrField("x", "int", 0, 4, 4) });
        std::vector<OdrObservation> observations{
            { "a.cpp", {}, record }, { "b.cpp", {}, record }, { "c.cpp", {}, record },
        };
        const OdrAnalysis result = analyzeOdrObservations(observations, 3);
        ODR_CHECK(result.recordsChecked == 1 && result.sharedRecords == 1 && result.mismatches.empty());
    }
    {
        OdrRecordSnapshot first = testOdrRecord("Count", 8, 4, { testOdrField("x", "int", 0, 4, 4) });
        OdrRecordSnapshot second =
            testOdrRecord("Count", 16, 8, { testOdrField("x", "int", 0, 4, 4),
                                          testOdrField("y", "long long", 64, 8, 8) });
        std::vector<OdrObservation> observations{
            { "z.cpp", {}, second }, { "a.cpp", {}, second }, { "m.cpp", {}, first },
        };
        const OdrAnalysis result = analyzeOdrObservations(observations, 3);
        ODR_CHECK(result.mismatches.size() == 1);
        if (!result.mismatches.empty()) {
            const OdrMismatch& mismatch = result.mismatches.front();
            ODR_CHECK(std::find(mismatch.reasons.begin(), mismatch.reasons.end(), "sizeof") != mismatch.reasons.end());
            ODR_CHECK(std::find(mismatch.reasons.begin(), mismatch.reasons.end(), "field-count") != mismatch.reasons.end());
            ODR_CHECK(mismatch.variants.size() == 2 && mismatch.variants[0].sizeBytes == 16);
            ODR_CHECK(mismatch.variants[0].units == std::vector<std::string>({ "a.cpp", "z.cpp" }));
        }
    }
    {
        OdrRecordSnapshot packed =
            testOdrRecord("Packed", 9, 1, { testOdrField("tag", "char", 0, 1, 1),
                                           testOdrField("payload", "long long", 8, 8, 8) });
        OdrRecordSnapshot natural =
            testOdrRecord("Packed", 16, 8, { testOdrField("tag", "char", 0, 1, 1),
                                            testOdrField("payload", "long long", 64, 8, 8) });
        std::vector<OdrObservation> observations{
            { "b.cpp", { "-DFOO" }, packed },
            { "a.cpp", {}, natural },
        };
        const OdrAnalysis result = analyzeOdrObservations(observations, 2);
        ODR_CHECK(result.mismatches.size() == 1);
        if (!result.mismatches.empty()) {
            const OdrMismatch& mismatch = result.mismatches.front();
            ODR_CHECK(std::find(mismatch.reasons.begin(), mismatch.reasons.end(), "alignof") != mismatch.reasons.end());
            ODR_CHECK(std::find(mismatch.reasons.begin(), mismatch.reasons.end(), "field-offset") !=
                      mismatch.reasons.end());
            ODR_CHECK(mismatch.flagDiffs.size() == 1);
            if (!mismatch.flagDiffs.empty())
                ODR_CHECK(mismatch.flagDiffs[0].addedFlags == std::vector<std::string>{ "-DFOO" } ||
                          mismatch.flagDiffs[0].removedFlags == std::vector<std::string>{ "-DFOO" });
        }
    }
    {
        OdrRecordSnapshot first = testOdrRecord("Bits", 4, 4, { testOdrField("x", "int", 0, 4, 4) });
        OdrRecordSnapshot second = first;
        first.fields[0].isBitField = true;
        first.fields[0].bitWidth = 1;
        second.fields[0].isBitField = true;
        second.fields[0].bitWidth = 2;
        first.signature = makeOdrSignature(first);
        second.signature = makeOdrSignature(second);
        std::vector<OdrObservation> observations{ { "a.cpp", {}, first }, { "b.cpp", {}, second } };
        const OdrAnalysis result = analyzeOdrObservations(observations, 2);
        ODR_CHECK(result.mismatches.size() == 1 &&
                  std::find(result.mismatches[0].reasons.begin(), result.mismatches[0].reasons.end(),
                            "bitfield-width") != result.mismatches[0].reasons.end());
    }
    {
        OdrRecordSnapshot record = testOdrRecord("One", 4, 4, { testOdrField("x", "int", 0, 4, 4) });
        const OdrAnalysis result =
            analyzeOdrObservations(std::vector<OdrObservation>{ { "a.cpp", {}, record } }, 1);
        ODR_CHECK(result.recordsChecked == 1 && result.sharedRecords == 0 && result.mismatches.empty());
    }
}

struct OdrTempGuard {
    std::filesystem::path path;
    ~OdrTempGuard()
    {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

struct OdrCwdGuard {
    std::filesystem::path oldPath;
    ~OdrCwdGuard()
    {
        if (!oldPath.empty()) {
            std::error_code ec;
            std::filesystem::current_path(oldPath, ec);
        }
    }
};

std::expected<std::filesystem::path, std::string> createOdrTestDirectory()
{
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    if (ec)
        return std::unexpected("cannot find temp directory: " + ec.message());
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        std::filesystem::path path =
            base / ("forge-odr-test-" + std::to_string(stamp) + "-" + std::to_string(attempt));
        if (std::filesystem::create_directory(path, ec))
            return path;
        if (ec)
            return std::unexpected("cannot create temp directory: " + ec.message());
    }
    return std::unexpected("cannot reserve temp directory");
}

bool writeOdrTestFile(const std::filesystem::path& path, std::string_view text)
{
    std::ofstream file(path, std::ios::binary);
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(file);
}

bool writeOdrCompileDatabase(const std::filesystem::path& directory, const std::vector<std::string>& aArguments,
                             const std::vector<std::string>& bArguments)
{
    JsonWriter json;
    json.beginArray();
    for (const auto& entry : std::vector<std::pair<std::string, const std::vector<std::string>*>>{
             { "a.cpp", &aArguments }, { "b.cpp", &bArguments } }) {
        json.beginObject()
            .key("directory")
            .string(slashes(pathToUtf8(directory)))
            .key("file")
            .string(entry.first)
            .key("arguments")
            .beginArray();
        for (const std::string& argument : *entry.second)
            json.string(argument);
        json.endArray().endObject();
    }
    json.endArray();
    return writeOdrTestFile(directory / "compile_commands.json", json.text());
}

int runOdrScenario(const std::filesystem::path& directory, std::string& output)
{
    std::error_code ec;
    OdrCwdGuard cwd{ std::filesystem::current_path(ec) };
    if (ec || (!cwd.oldPath.empty() && !std::filesystem::exists(cwd.oldPath, ec)))
        return 2;
    std::filesystem::current_path(directory, ec);
    if (ec)
        return 2;
    std::string progress;
    constexpr std::string_view all[] = { "--all", "--jobs", "1" };
    return odrCommand(all, odrSink(output), odrSink(progress));
}

void testOdrEndToEnd()
{
    auto directoryResult = createOdrTestDirectory();
    ODR_CHECK(directoryResult.has_value());
    if (!directoryResult)
        return;
    OdrTempGuard guard{ *directoryResult };
    const std::filesystem::path& directory = guard.path;
    ODR_CHECK(writeOdrTestFile(directory / "a.cpp", "#include \"shared.h\"\nint a = 1;\n"));
    ODR_CHECK(writeOdrTestFile(directory / "b.cpp", "#include \"shared.h\"\nint b = 1;\n"));

    ODR_CHECK(writeOdrTestFile(
        directory / "shared.h",
        "#pragma once\nstruct Shared { int x; double y; };\nstruct Companion { char tag; unsigned long long id; };\n"));
    std::vector<std::string> common{ "clang++", "a.cpp", "-std=c++20" };
    std::vector<std::string> commonB{ "clang++", "b.cpp", "-std=c++20" };
    ODR_CHECK(writeOdrCompileDatabase(directory, common, commonB));
    std::string output;
    ODR_CHECK(runOdrScenario(directory, output) == 0);
    ODR_CHECK(output.find("\"sharedRecords\":2") != std::string::npos);
    ODR_CHECK(output.find("\"mismatches\":0") != std::string::npos);

    ODR_CHECK(writeOdrTestFile(
        directory / "shared.h",
        "#pragma once\nstruct Config { int value;\n#ifdef ENABLE_EXTRA\n int extra;\n#endif\n};\n"));
    std::vector<std::string> defineB{ "clang++", "b.cpp", "-std=c++20", "-DENABLE_EXTRA=1" };
    ODR_CHECK(writeOdrCompileDatabase(directory, common, defineB));
    output.clear();
    ODR_CHECK(runOdrScenario(directory, output) == 1);
    ODR_CHECK(output.find("\"name\":\"Config\"") != std::string::npos);
    ODR_CHECK(output.find("\"field-count\"") != std::string::npos);
    ODR_CHECK(output.find("\"sizeof\"") != std::string::npos);
    ODR_CHECK(output.find("-DENABLE_EXTRA=1") != std::string::npos);

    ODR_CHECK(writeOdrTestFile(
        directory / "shared.h",
        "#pragma once\n#ifdef PACK_WIRE\n#pragma pack(push, 1)\n#endif\n"
        "struct Wire { unsigned char tag; unsigned long long payload; };\n"
        "#ifdef PACK_WIRE\n#pragma pack(pop)\n#endif\n"));
    commonB = { "clang++", "b.cpp", "-std=c++20", "-DPACK_WIRE=1" };
    ODR_CHECK(writeOdrCompileDatabase(directory, common, commonB));
    output.clear();
    ODR_CHECK(runOdrScenario(directory, output) == 1);
    ODR_CHECK(output.find("\"name\":\"Wire\"") != std::string::npos);
    ODR_CHECK(output.find("\"sizeof\"") != std::string::npos);
    ODR_CHECK(output.find("\"alignof\"") != std::string::npos);
    ODR_CHECK(output.find("\"field-offset\"") != std::string::npos);

    ODR_CHECK(writeOdrTestFile(directory / "a.cpp",
                               "namespace { struct Local { int x; }; }\n"
                               "static void f() { struct FunctionLocal { int x; }; }\n"));
    ODR_CHECK(writeOdrTestFile(directory / "b.cpp",
                               "namespace { struct Local { double x; double y; }; }\n"
                               "static void g() { struct FunctionLocal { double x; double y; }; }\n"));
    ODR_CHECK(writeOdrCompileDatabase(directory, common, { "clang++", "b.cpp", "-std=c++20" }));
    output.clear();
    ODR_CHECK(runOdrScenario(directory, output) == 0);
    ODR_CHECK(output.find("\"mismatches\":0") != std::string::npos);
}

#undef ODR_CHECK

} // namespace

int runOdrTests()
{
    odrChecks = 0;
    odrFailures = 0;
    testOdrCli();
    testOdrComparison();
    testOdrEndToEnd();
    std::fprintf(stderr, "odr: %d checks, %d failures\n", odrChecks, odrFailures);
    return odrFailures;
}

#endif
