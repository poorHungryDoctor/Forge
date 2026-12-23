// The run-time loaded libclang C API and shared helpers for commands that walk compile database
// units. forge.h stays free of libclang's header; only keys, layout, traits, headers, odr, and
// traps include it.
#pragma once

#include "forge.h"

#include <clang-c/Index.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#define FORGE_LIBCLANG_API_FUNCTIONS(X)          \
    X(clang_getClangVersion)                     \
    X(clang_getCString)                          \
    X(clang_disposeString)                       \
    X(clang_createIndex)                         \
    X(clang_disposeIndex)                        \
    X(clang_parseTranslationUnit2)               \
    X(clang_disposeTranslationUnit)              \
    X(clang_getNumDiagnostics)                   \
    X(clang_getDiagnostic)                       \
    X(clang_disposeDiagnostic)                   \
    X(clang_getDiagnosticSeverity)               \
    X(clang_getDiagnosticLocation)               \
    X(clang_getDiagnosticSpelling)               \
    X(clang_getChildDiagnostics)                 \
    X(clang_getNumDiagnosticsInSet)              \
    X(clang_getDiagnosticInSet)                  \
    X(clang_getSpellingLocation)                 \
    X(clang_getExpansionLocation)                \
    X(clang_getLocationForOffset)                \
    X(clang_equalLocations)                      \
    X(clang_getFileName)                         \
    X(clang_File_tryGetRealPathName)             \
    X(clang_Location_isFromMainFile)             \
    X(clang_Location_isInSystemHeader)           \
    X(clang_getTranslationUnitCursor)            \
    X(clang_visitChildren)                       \
    X(clang_getInclusions)                       \
    X(clang_getIncludedFile)                     \
    X(clang_getFileContents)                     \
    X(clang_getCursorKind)                       \
    X(clang_getCursorSpelling)                   \
    X(clang_getCursorUSR)                        \
    X(clang_getCursorLocation)                   \
    X(clang_getCursorExtent)                     \
    X(clang_getRangeEnd)                         \
    X(clang_getCursorReferenced)                 \
    X(clang_getCursorSemanticParent)             \
    X(clang_getCursorLexicalParent)              \
    X(clang_getCursorType)                       \
    X(clang_getCanonicalCursor)                  \
    X(clang_hashCursor)                          \
    X(clang_getSpecializedCursorTemplate)        \
    X(clang_isCursorDefinition)                  \
    X(clang_Cursor_isMacroFunctionLike)          \
    X(clang_getCursorLanguage)                   \
    X(clang_getCXXAccessSpecifier)               \
    X(clang_Cursor_isNull)                       \
    X(clang_equalCursors)                        \
    X(clang_Cursor_isBitField)                   \
    X(clang_getFieldDeclBitWidth)                \
    X(clang_Cursor_getOffsetOfField)             \
    X(clang_Cursor_isAnonymous)                  \
    X(clang_Cursor_isAnonymousRecordDecl)        \
    X(clang_CXXMethod_isVirtual)                 \
    X(clang_isVirtualBase)                       \
    X(clang_getTypeSpelling)                     \
    X(clang_getCanonicalType)                    \
    X(clang_getPointeeType)                      \
    X(clang_getTypeDeclaration)                  \
    X(clang_Type_getNamedType)                   \
    X(clang_getNumOverloadedDecls)               \
    X(clang_getOverloadedDecl)                   \
    X(clang_Type_getSizeOf)                      \
    X(clang_Type_getAlignOf)                     \
    X(clang_tokenize)                            \
    X(clang_getTokenKind)                        \
    X(clang_getTokenSpelling)                    \
    X(clang_disposeTokens)                       \
    X(clang_getNullCursor)                       \
    X(clang_getCursorDefinition)                 \
    X(clang_getTemplateCursorKind)               \
    X(clang_Cursor_isInlineNamespace)            \
    X(clang_Cursor_getNumArguments)              \
    X(clang_Cursor_getArgument)                  \
    X(clang_Cursor_getVarDeclInitializer)        \
    X(clang_isDeclaration)                       \
    X(clang_isExpression)                        \
    X(clang_isInvalidDeclaration)                \
    X(clang_isStatement)                         \
    X(clang_Cursor_getStorageClass)              \
    X(clang_getCursorTLSKind)                    \
    X(clang_getCursorBinaryOperatorKind)         \
    X(clang_getCursorUnaryOperatorKind)          \
    X(clang_getEnumConstantDeclValue)            \
    X(clang_getTypedefDeclUnderlyingType)        \
    X(clang_getArrayElementType)                 \
    X(clang_CXXConstructor_isDefaultConstructor) \
    X(clang_CXXConstructor_isCopyConstructor)    \
    X(clang_CXXConstructor_isMoveConstructor)    \
    X(clang_CXXMethod_isDefaulted)               \
    X(clang_CXXMethod_isDeleted)                 \
    X(clang_CXXMethod_isCopyAssignmentOperator)  \
    X(clang_CXXMethod_isMoveAssignmentOperator)  \
    X(clang_CXXMethod_isPureVirtual)             \
    X(clang_CXXRecord_isAbstract)                \
    X(clang_getExceptionSpecificationType)       \
    X(clang_getCursorExceptionSpecificationType) \
    X(clang_Cursor_Evaluate)                     \
    X(clang_EvalResult_getKind)                  \
    X(clang_EvalResult_getAsInt)                 \
    X(clang_EvalResult_getAsLongLong)            \
    X(clang_EvalResult_isUnsignedInt)            \
    X(clang_EvalResult_getAsDouble)              \
    X(clang_EvalResult_dispose)                  \
    X(clang_getUnqualifiedType)                  \
    X(clang_getNonReferenceType)                 \
    X(clang_getResultType)                       \
    X(clang_getNumArgTypes)                      \
    X(clang_getArgType)                          \
    X(clang_isConstQualifiedType)                \
    X(clang_getTypedefName)                      \
    X(clang_Type_getNumTemplateArguments)        \
    X(clang_Type_getTemplateArgumentAsType)      \
    X(clang_getCursorPrintingPolicy)             \
    X(clang_PrintingPolicy_setProperty)          \
    X(clang_PrintingPolicy_dispose)              \
    X(clang_getCursorPrettyPrinted)              \
    X(clang_isFunctionTypeVariadic)              \
    X(clang_CXXMethod_isStatic)                  \
    X(clang_CXXMethod_isConst)                   \
    X(clang_EnumDecl_isScoped)                   \
    X(clang_Type_getModifiedType)                \
    X(clang_getArraySize)                        \
    X(clang_getNumElements)                      \
    X(clang_getElementType)                      \
    X(clang_Type_getClassType)                   \
    X(clang_isVolatileQualifiedType)             \
    X(clang_getEnumDeclIntegerType)

// The libclang functions shared by forge's compiler analysis commands, resolved at run time.
struct LibClangApi {
    LibClangModuleHandle module;
    std::string resourceDirectory;
#define FORGE_LIBCLANG_API_MEMBER(name) decltype(&name) name = nullptr;
    FORGE_LIBCLANG_API_FUNCTIONS(FORGE_LIBCLANG_API_MEMBER)
#undef FORGE_LIBCLANG_API_MEMBER
};

// The text of str, which is disposed.
inline std::string takeCxString(const LibClangApi& lib, CXString str)
{
    const char* p = lib.clang_getCString(str);
    std::string copy = p != nullptr ? p : "";
    lib.clang_disposeString(str);
    return copy;
}

// The path of file; optionally prefer its real path, else the name it was reached by. Empty for no
// file.
inline std::string cxFileName(const LibClangApi& lib, CXFile file, bool preferRealPath = true)
{
    if (file == nullptr)
        return {};
    if (preferRealPath) {
        std::string real = takeCxString(lib, lib.clang_File_tryGetRealPathName(file));
        if (!real.empty())
            return real;
    }
    return takeCxString(lib, lib.clang_getFileName(file));
}

// Loads libclang at path, checks it reports version, and resolves every function of LibClangApi.
inline std::expected<std::unique_ptr<LibClangApi>, std::string> loadLibClangApi(std::string_view path, std::string_view version)
{
    auto lib = std::make_unique<LibClangApi>();
    std::vector<LibClangSymbolSlot> slots;
#define FORGE_LIBCLANG_API_SLOT(fn) slots.push_back({ #fn, reinterpret_cast<void**>(&lib->fn) });
    FORGE_LIBCLANG_API_FUNCTIONS(FORGE_LIBCLANG_API_SLOT)
#undef FORGE_LIBCLANG_API_SLOT
    auto opened = openLibClangModule(path, version, slots);
    if (!opened)
        return std::unexpected(opened.error());
    lib->resourceDirectory = std::string(libClangResourceDirectory(**opened));
    lib->module = std::move(*opened);
    return lib;
}

// Source path of command, resolved against command.directory when relative.
inline std::string unitSourcePath(const CompileCommand& command)
{
    return isAbsolutePath(command.file) ? command.file : joinPath(command.directory, command.file);
}

// libClangArguments of command without forge keys' -DFORGE_KEYS, with the library's resource
// directory; a command libClangArguments rejects is its error, after the unit's source path.
inline std::expected<std::vector<std::string>, std::string> libClangApiArguments(const LibClangApi& lib, const CompileCommand& command)
{
    auto args = libClangArguments(command);
    if (!args)
        return std::unexpected(unitSourcePath(command) + ": " + args.error());
    args->erase(std::remove(args->begin(), args->end(), std::string("-DFORGE_KEYS")), args->end());
    args->push_back("-resource-dir=" + lib.resourceDirectory);
    return args;
}

enum class LibClangProgressTiming : std::uint8_t {
    none,
    beforeLoad,
    afterLoad,
};

struct LibClangCommandSetup {
    RepositoryPosition position;
    std::vector<DatabaseUnit> database;
    std::vector<const DatabaseUnit*> units;
    std::size_t jobs = 0;
    std::unique_ptr<LibClangApi> lib;
    std::string libraryPath; // where lib was loaded from; empty when no unit was selected
};

// Resolves and selects compile database units, calculates the worker count, and loads libclang.
// Progress can be emitted on either side of loading to preserve each command's established output.
inline std::expected<LibClangCommandSetup, std::string> prepareLibClangCommand(
    const CompileTargets& targets, std::size_t requestedJobs, std::string_view command, Sink err,
    LibClangProgressTiming progressTiming)
{
    auto position = compileTargetPosition(targets);
    if (!position)
        return std::unexpected(position.error());
    auto database = readDatabaseUnits(position->root, targets.compileCommands);
    if (!database)
        return std::unexpected(database.error());
    auto units = selectCompileUnits(*database, *position, targets, command, err);
    if (!units)
        return std::unexpected(units.error());

    LibClangCommandSetup setup;
    setup.position = std::move(*position);
    setup.database = std::move(*database);
    setup.units = std::move(*units);
    setup.jobs = std::max<std::size_t>(
        1, std::min(requestedJobs == 0 ? std::thread::hardware_concurrency() : requestedJobs,
                    setup.units.empty() ? std::size_t{ 1 } : setup.units.size()));

    const auto announce = [&] {
        if (progressTiming == LibClangProgressTiming::none)
            return;
        say(err, std::string(command) + ": analyzing " + std::to_string(setup.units.size()) +
                     " translation unit" + (setup.units.size() == 1 ? "" : "s") + " with " +
                     std::to_string(setup.jobs) + " job" + (setup.jobs == 1 ? "" : "s") + "\n");
    };
    if (progressTiming == LibClangProgressTiming::beforeLoad)
        announce();

    if (!setup.units.empty()) {
        const std::string libraryPath = libClangPath(toolchainCacheRoot());
        if (libraryPath.empty())
            return std::unexpected(
                "toolchain cache environment variable is unset; bash toolkit/fetchLlvm.sh puts LLVM " +
                std::string(clangFormatVersion) + " in the toolchain cache");
        auto library = loadLibClangApi(libraryPath, clangFormatVersion);
        if (!library)
            return std::unexpected(library.error());
        setup.lib = std::move(*library);
        setup.libraryPath = libraryPath;
    }

    if (progressTiming == LibClangProgressTiming::afterLoad)
        announce();
    return setup;
}

// A place in a source file. file: relative to the repository root when under it, else absolute, '/'
// separators.
struct CursorLocation {
    std::string file;
    unsigned line = 0;
    unsigned column = 0;
};

// where as a JSON object of file, line and column, as a stored result holds it (ResultCache).
inline void writeCursorLocation(JsonWriter& json, const CursorLocation& where)
{
    json.beginObject().key("file").string(where.file).key("line").integer(where.line).key("column").integer(where.column).endObject();
}

// The location writeCursorLocation wrote as field key of object; read records a missing field.
inline CursorLocation readCursorLocation(StoredReader& read, const JsonValue& object, std::string_view key)
{
    const JsonValue* where = object.get(key);
    if (where == nullptr || !where->isObject()) {
        read.ok = false;
        return {};
    }
    CursorLocation location;
    location.file = read.string(*where, "file");
    location.line = read.integer<unsigned>(*where, "line");
    location.column = read.integer<unsigned>(*where, "column");
    return location;
}

// The expansion location of loc (the macro call, not the #define).
inline CursorLocation expansionLocation(const LibClangApi& lib, CXSourceLocation loc, std::string_view root)
{
    CXFile file = nullptr;
    unsigned line = 0, col = 0;
    lib.clang_getExpansionLocation(loc, &file, &line, &col, nullptr);
    std::string path = cxFileName(lib, file);
    if (!path.empty()) {
        if (auto rel = compilePathUnderRoot(path, root))
            path = *rel;
        else
            path = slashes(path);
    }
    return { std::move(path), line, col };
}

// The display path of loc's expansion file when it is analyzed: a file under root, or with
// includeAll any file outside the system headers. Nothing for a system header or another file.
inline std::optional<std::string> scopedFilePath(const LibClangApi& lib, CXSourceLocation loc, std::string_view root, bool includeAll)
{
    if (lib.clang_Location_isInSystemHeader(loc) != 0)
        return std::nullopt;
    CXFile file = nullptr;
    unsigned line = 0, col = 0;
    lib.clang_getExpansionLocation(loc, &file, &line, &col, nullptr);
    std::string raw = cxFileName(lib, file);
    if (raw.empty())
        return std::nullopt;
    if (auto rel = compilePathUnderRoot(raw, root))
        return *rel;
    if (includeAll)
        return slashes(raw);
    return std::nullopt;
}

// The spellings of the tokens of cursor's extent.
inline std::vector<std::string> cursorTokens(const LibClangApi& lib, CXTranslationUnit tu, CXCursor cursor)
{
    std::vector<std::string> out;
    CXToken* tokens = nullptr;
    unsigned count = 0;
    lib.clang_tokenize(tu, lib.clang_getCursorExtent(cursor), &tokens, &count);
    out.reserve(count);
    for (unsigned i = 0; i < count; ++i)
        out.push_back(takeCxString(lib, lib.clang_getTokenSpelling(tu, tokens[i])));
    if (tokens != nullptr)
        lib.clang_disposeTokens(tu, tokens, count);
    return out;
}

// Calls visitor(child), or visitor(child, its parent) when it takes two cursors, for each child of
// parent; visitor returns a CXChildVisitResult.
template <class Visitor>
void visitCursorChildren(const LibClangApi& lib, CXCursor parent, Visitor&& visitor)
{
    auto trampoline = [](CXCursor cursor, CXCursor of, CXClientData data) -> CXChildVisitResult {
        auto& call = *static_cast<std::remove_reference_t<Visitor>*>(data);
        if constexpr (std::is_invocable_v<decltype(call), CXCursor, CXCursor>)
            return call(cursor, of);
        else
            return call(cursor);
    };
    lib.clang_visitChildren(parent, trampoline, &visitor);
}

// Whether kind declares a function, function template or lambda: what its locals belong to.
inline bool isFunctionKind(CXCursorKind kind)
{
    return kind == CXCursor_FunctionDecl || kind == CXCursor_CXXMethod || kind == CXCursor_Constructor ||
           kind == CXCursor_Destructor || kind == CXCursor_ConversionFunction || kind == CXCursor_FunctionTemplate ||
           kind == CXCursor_LambdaExpr;
}

// Whether kind declares a class, struct or union.
inline bool isRecordKind(CXCursorKind kind)
{
    return kind == CXCursor_StructDecl || kind == CXCursor_ClassDecl || kind == CXCursor_UnionDecl;
}

// cursor's name qualified by its named semantic parents ("ns::Outer::Inner"), or its type's
// spelling for a record without a name; empty for an unnamed or anonymous record.
inline std::string qualifiedRecordName(const LibClangApi& lib, CXCursor cursor)
{
    std::string leaf = takeCxString(lib, lib.clang_getCursorSpelling(cursor));
    if (leaf.empty()) {
        std::string ts = takeCxString(lib, lib.clang_getTypeSpelling(lib.clang_getCursorType(cursor)));
        if (ts.find("(unnamed") != std::string::npos || ts.find("(anonymous") != std::string::npos)
            return {};
        if (ts.starts_with("struct "))
            ts.erase(0, 7);
        else if (ts.starts_with("class "))
            ts.erase(0, 6);
        return ts;
    }

    std::vector<std::string> parts;
    parts.push_back(std::move(leaf));
    for (CXCursor parent = lib.clang_getCursorSemanticParent(cursor);
         !lib.clang_Cursor_isNull(parent);
         parent = lib.clang_getCursorSemanticParent(parent)) {
        CXCursorKind pk = lib.clang_getCursorKind(parent);
        if (pk == CXCursor_TranslationUnit || pk == CXCursor_LinkageSpec)
            break;
        std::string pname = takeCxString(lib, lib.clang_getCursorSpelling(parent));
        if (!pname.empty())
            parts.push_back(std::move(pname));
    }
    std::reverse(parts.begin(), parts.end());
    std::string full;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0)
            full += "::";
        full += parts[i];
    }
    return full;
}

// RAII owner for a parsed CXTranslationUnit.
struct ParsedLibClangTu {
    const LibClangApi* lib = nullptr;
    CXTranslationUnit tu = nullptr;
    explicit ParsedLibClangTu(const LibClangApi* api) : lib(api) {}
    ParsedLibClangTu(const ParsedLibClangTu&) = delete;
    ParsedLibClangTu& operator=(const ParsedLibClangTu&) = delete;
    ~ParsedLibClangTu()
    {
        if (lib != nullptr && tu != nullptr)
            lib->clang_disposeTranslationUnit(tu);
    }
};

// The files the parses of one unit read, for its result cache key (forge.h, ResultCache): each path
// with the hash (contentHash) of the contents a parse used, or nothing when libclang gave none.
// consistent turns false when two parses read one file with different contents: the file changed
// between them, and a result made from both is not stored.
struct ParsedFiles {
    std::map<std::string, std::optional<std::uint64_t>> hashes;
    bool consistent = true;

    // Adds path, read with contents that hash to hash.
    void add(const std::string& path, std::optional<std::uint64_t> hash)
    {
        auto [at, added] = hashes.emplace(path, hash);
        if (!added && at->second != hash)
            consistent = false;
    }

    // The files as a key takes them, sorted by path.
    std::vector<KeyedFile> keyed() const
    {
        std::vector<KeyedFile> files;
        files.reserve(hashes.size());
        for (const auto& [path, hash] : hashes)
            files.push_back({ path, hash });
        return files;
    }
};

// Adds to files every file tu's parse read (clang_getInclusions: the unit's own file and each file
// it entered), by its real path, else the name it was reached by, with the hash of the buffer
// libclang parsed. Hashing that buffer rather than reading the file again keeps an edit made while
// the unit was parsed from matching a result made from the contents before it. mainContents: for a
// parse given the unit's own file unsaved with more appended, the file's contents as read, which
// its hash is then taken of. lib: LibClangApi, or forge keys' LibClang.
template <class Lib>
void addParsedFiles(const Lib& lib, CXTranslationUnit tu, ParsedFiles& files, std::optional<std::string_view> mainContents = std::nullopt)
{
    struct Visit {
        const Lib* lib;
        CXTranslationUnit tu;
        ParsedFiles* files;
        std::optional<std::string_view> mainContents;
    } visit{ &lib, tu, &files, mainContents };
    lib.clang_getInclusions(
        tu,
        [](CXFile file, CXSourceLocation*, unsigned depth, CXClientData data) {
            Visit& visit = *static_cast<Visit*>(data);
            const Lib& api = *visit.lib;
            const auto take = [&](CXString text) {
                const char* chars = api.clang_getCString(text);
                std::string copy = chars != nullptr ? chars : "";
                api.clang_disposeString(text);
                return copy;
            };
            std::string path = take(api.clang_File_tryGetRealPathName(file));
            if (path.empty())
                path = take(api.clang_getFileName(file));
            std::size_t size = 0;
            const char* bytes = api.clang_getFileContents(visit.tu, file, &size);
            std::optional<std::string_view> contents = bytes != nullptr ? std::optional<std::string_view>(std::string_view(bytes, size)) : std::nullopt;
            if (depth == 0 && visit.mainContents)
                contents = visit.mainContents;
            visit.files->add(path, contents ? std::optional<std::uint64_t>(contentHash(*contents)) : std::nullopt);
        },
        &visit);
}

// Runs perUnit(lib, index, unitIndex) across setup.jobs workers and serializes onDone(doneCount,
// unitIndex) under a mutex for progress reporting.
template <class PerUnit, class OnDone>
void runLibClangUnits(const LibClangCommandSetup& setup, PerUnit&& perUnit, OnDone&& onDone)
{
    const std::size_t total = setup.units.size();
    if (total == 0)
        return;
    std::atomic<std::size_t> next{ 0 };
    std::atomic<std::size_t> done{ 0 };
    std::mutex progress;
    std::vector<std::thread> threads;
    threads.reserve(setup.jobs);
    for (std::size_t w = 0; w < setup.jobs; ++w) {
        threads.emplace_back([&] {
            CXIndex index = setup.lib->clang_createIndex(0, 0);
            for (std::size_t i = next.fetch_add(1); i < total; i = next.fetch_add(1)) {
                perUnit(*setup.lib, index, i);
                const std::size_t completed = done.fetch_add(1) + 1;
                std::lock_guard lock(progress);
                onDone(completed, i);
            }
            setup.lib->clang_disposeIndex(index);
        });
    }
    for (std::thread& t : threads)
        t.join();
}

// The result cache of command's run over setup (forge.h, ResultCache). Its context keys forge's
// identity, command, the root, libclang's path and version, the options of args a result depends on
// (keyedArguments with valued, unkeyed and paths, as the command parsed them) and extra. A named
// error when forge's own executable cannot be read or args cannot be keyed.
inline std::expected<std::unique_ptr<ResultCache>, std::string> openResultCache(
    const LibClangCommandSetup& setup, std::string_view command, std::span<const std::string_view> args,
    std::span<const std::string_view> valued, std::span<const std::string_view> unkeyed,
    std::span<const std::string> paths, std::span<const std::string> extra = {})
{
    auto identity = forgeIdentity();
    if (!identity)
        return std::unexpected(identity.error());
    auto options = keyedArguments(args, valued, unkeyed, paths);
    if (!options)
        return std::unexpected(options.error());
    options->insert(options->end(), extra.begin(), extra.end());
    std::string libclang = setup.libraryPath;
    if (setup.lib != nullptr)
        libclang += "\n" + takeCxString(*setup.lib, setup.lib->clang_getClangVersion());
    return std::make_unique<ResultCache>(setup.position.root, command,
                                         resultCacheContext(*identity, command, setup.position.root, libclang, *options));
}

// What one unit's analysis read: the files its parses read (addParsedFiles) and those it read
// itself, as it named them.
struct UnitReads {
    ParsedFiles parsed;
    std::vector<std::string> extra;
};

// Each unit's result or error, in unit order, and whether it came from the cache.
template <class Result>
struct CachedUnitResults {
    std::vector<std::expected<Result, std::string>> results;
    std::vector<char> fromCache;
    std::size_t cached = 0;
};

// runLibClangUnits with cache: a unit whose stored key still holds takes its result from cache
// instead of being parsed, and each result a parse made is stored. analyze(lib, index, i, reads)
// returns unit i's result or its error, adding to reads what it read. write(json, result) writes a
// result as the cross-unit step consumes it; restore(stored, i) reads one back, or gives nothing
// for one that lacks a field. A unit with an error is not stored, nor one whose parses read a file
// with different contents. A slot that cannot be written is named on err, after command; the run
// goes on. onDone(doneCount, i, cached, result) runs serialized.
template <class Result, class Analyze, class Write, class Restore, class OnDone>
CachedUnitResults<Result> runCachedLibClangUnits(const LibClangCommandSetup& setup, ResultCache& cache, std::string_view command,
                                                 Sink err, Analyze&& analyze, Write&& write, Restore&& restore, OnDone&& onDone)
{
    CachedUnitResults<Result> out;
    out.results.resize(setup.units.size());
    out.fromCache.assign(setup.units.size(), 0);
    std::vector<std::string> unwritten(setup.units.size());
    runLibClangUnits(
        setup,
        [&](const LibClangApi& lib, CXIndex index, std::size_t i) {
            const CompileCommand& unit = setup.units[i]->command;
            if (std::optional<JsonValue> stored = cache.load(unit)) {
                if (std::optional<Result> result = restore(*stored, i)) {
                    out.results[i] = std::move(*result);
                    out.fromCache[i] = 1;
                    return;
                }
            }
            UnitReads reads;
            out.results[i] = analyze(lib, index, i, reads);
            if (!out.results[i] || !reads.parsed.consistent)
                return;
            const Result& result = *out.results[i];
            auto stored = cache.store(unit, reads.parsed.keyed(), reads.extra, [&](JsonWriter& json) { write(json, result); });
            if (!stored)
                unwritten[i] = stored.error();
        },
        [&](std::size_t doneCount, std::size_t i) {
            if (!unwritten[i].empty())
                say(err, std::string(command) + ": " + unwritten[i] + "\n");
            onDone(doneCount, i, out.fromCache[i] != 0, out.results[i]);
        });
    out.cached = static_cast<std::size_t>(std::count(out.fromCache.begin(), out.fromCache.end(), 1));
    return out;
}

// A unit libclang could not parse: its file as selected, and the parse error text.
struct FailedUnit {
    std::string file;
    std::string error;
};

// Names every failed unit with its error on err, each line prefixed "<command>: ", and says plainly
// when no unit of `total` parsed. Commands exit 2 whenever failed is non-empty: a run that skipped
// a unit is never reported as clean.
inline void reportFailedUnits(std::string_view command, std::span<const FailedUnit> failed, std::size_t total, Sink err)
{
    std::string text;
    for (const FailedUnit& unit : failed) {
        text += std::string(command) + ": " + unit.file + ": ";
        for (std::size_t i = 0; i < unit.error.size(); ++i) {
            text += unit.error[i];
            if (unit.error[i] == '\n' && i + 1 < unit.error.size())
                text += std::string(command) + ": ";
        }
        text += '\n';
    }
    if (!failed.empty() && failed.size() == total)
        text += std::string(command) + ": every unit failed to parse; nothing was analyzed\n";
    else if (!failed.empty())
        text += std::string(command) + ": " + std::to_string(failed.size()) + " of " + std::to_string(total) +
                " units failed to parse; results cover the rest\n";
    if (!text.empty())
        say(err, text);
}

// Adds the "failed" array of {file, error} to the JSON object being written.
inline void writeFailedUnitsJson(JsonWriter& json, std::span<const FailedUnit> failed)
{
    json.key("failed").beginArray();
    for (const FailedUnit& unit : failed)
        json.beginObject().key("file").string(unit.file).key("error").string(unit.error).endObject();
    json.endArray();
}

#ifdef FORGE_TESTS
#include <filesystem>
#include <fstream>

// Test fixture: a temporary directory holding the given {file, text} sources and a compile database
// naming each as a C++23 unit, plus headers (files no unit names), made the working directory for
// the fixture's lifetime.
struct LibClangFixture {
    std::filesystem::path dir;
    std::filesystem::path previous;

    explicit LibClangFixture(const std::vector<std::pair<std::string, std::string>>& sources,
                             const std::vector<std::pair<std::string, std::string>>& headers = {})
    {
        std::error_code ec;
        dir = std::filesystem::temp_directory_path(ec) /
              ("forge-libclang-fixture-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(dir, ec);
        for (const auto& [file, text] : headers)
            std::ofstream(dir / file, std::ios::binary | std::ios::trunc) << text;
        JsonWriter db;
        db.beginArray();
        for (const auto& [file, text] : sources) {
            std::ofstream(dir / file, std::ios::binary | std::ios::trunc) << text;
            db.beginObject()
                .key("directory")
                .string(slashes(pathToUtf8(dir)))
                .key("file")
                .string(file)
                .key("arguments")
                .beginArray()
                .string("clang++")
                .string("-std=c++23")
                .string("-c")
                .string(file)
                .endArray()
                .endObject();
        }
        db.endArray();
        std::ofstream(dir / "compile_commands.json", std::ios::binary | std::ios::trunc) << db.text() << "\n";
        previous = std::filesystem::current_path(ec);
        std::filesystem::current_path(dir, ec);
    }
    LibClangFixture(const LibClangFixture&) = delete;
    LibClangFixture& operator=(const LibClangFixture&) = delete;
    ~LibClangFixture()
    {
        std::error_code ec;
        std::filesystem::current_path(previous, ec);
        std::filesystem::remove_all(dir, ec);
    }
};

// True when the report's "failed" array names `file` with a non-empty error.
inline bool libClangReportNamesFailure(const JsonValue& doc, std::string_view file)
{
    const JsonValue* failed = doc.get("failed");
    if (failed == nullptr || !failed->isArray())
        return false;
    for (const JsonValue& entry : failed->arrVal) {
        const JsonValue* name = entry.get("file");
        const JsonValue* error = entry.get("error");
        if (name != nullptr && name->strVal == file && error != nullptr && !error->strVal.empty())
            return true;
    }
    return false;
}
#endif
