// forge traits: report what the compiler generates for each class's special members (moves that
// copy, moves that are not noexcept, default-initialization that leaves fields indeterminate) by
// reading the compiler's own type-trait builtins and overload selection through pinned libclang.
#include "forge.h"
#include "libclang.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace {

// --- CLI options & help ---

struct TraitsOptions {
    CompileTargets targets;
    std::vector<std::string> classes;
    bool allRecords = false;
    bool includeAll = false;
    bool text = false;
    bool help = false;
    std::size_t jobs = 0;
};

std::string traitsHelp()
{
    return "usage: forge traits [--changed | --base <rev> | --all | <path>...]\n"
           "                    [--class NAME]... [--all-records] [--include-all]\n"
           "                    [-j|--jobs <N>] [--text]\n"
           "\n"
           "Report what the compiler generates for each C++ class's special members, read\n"
           "from its own type-trait builtins and overload selection with libclang " +
           std::string(clangFormatVersion) + ".\n" + std::string(codeLoadsHelp) +
           "\n"
           "  --changed        Select units changed from HEAD plus untracked units\n"
           "                   (default).\n"
           "  --base <rev>     Select units changed between the merge base and HEAD.\n"
           "  --all            Select all units in compile_commands.json.\n"
           "  <path>...        Select specific source files, relative to the working\n"
           "                   directory.\n"
           "  --class NAME     List the trait matrix of the record with this qualified\n"
           "                   name (repeatable).\n"
           "  --all-records    List the trait matrix of every analyzed record.\n"
           "  --include-all    Include records in all non-system headers (default: only\n"
           "                   files under the repository root).\n"
           "  -j, --jobs <N>   Parse worker count (default: available hardware threads).\n"
           "  --compile-commands <p>\n"
           "                   Explicit compile_commands.json path or build directory.\n"
           "  --text           Show a human-readable report instead of compact JSON.\n"
           "  -h, --help       Show this help.\n"
           "\n"
           "Findings: move-copies (T(T&&) copies a base, field or the whole object),\n"
           "move-assign-copies (the same for T& = T&&), move-not-noexcept (std::vector<T>\n"
           "reallocation copies), indeterminate (a default-initialization site leaves\n"
           "fields indeterminate), move-call-copies (a construction or assignment from\n"
           "std::move(x) selects a copy), inconsistent (units disagree on a record's\n"
           "traits).\n"
           "Class templates, function-local, unnamed and unnameable classes and C units\n"
           "are skipped and counted.\n"
           "Needs compile_commands.json at the repository root (or working directory\n"
           "outside Git) and libclang " +
           std::string(clangFormatVersion) +
           " in the toolchain cache (bash\n"
           "toolkit/fetchLlvm.sh).\n"
           "Edits no source file. Each unit is parsed twice (once as written, once with\n"
           "a probe trailer appended).\n"
           "Example: forge traits --all --text\n"
           "Exit 0 when analysis completes, 2 for invalid input or a parse/probe failure.\n"
           "\n" +
           resultCacheHelp("traits", "--include-all") + "The key covers the files both parses read.\n";
}

std::expected<TraitsOptions, std::string> parseTraitsArgs(std::span<const std::string_view> args)
{
    TraitsOptions opts;
    for (std::string_view arg : args) {
        if (arg == "--help" || arg == "-h") {
            opts.help = true;
            return opts;
        }
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "--changed") {
            opts.targets.changed = true;
        } else if (arg == "--all") {
            opts.targets.all = true;
        } else if (arg == "--all-records") {
            opts.allRecords = true;
        } else if (arg == "--include-all") {
            opts.includeAll = true;
        } else if (arg == "--text") {
            opts.text = true;
        } else if (arg == "--base") {
            if (opts.targets.base || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--base requires exactly one local revision");
            opts.targets.base = args[++i];
        } else if (arg == "--class") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--class requires a qualified record name");
            opts.classes.emplace_back(args[++i]);
        } else if (auto jobs = parseJobsOption(args, i)) {
            if (!*jobs)
                return std::unexpected(jobs->error());
            opts.jobs = **jobs;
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
    return opts;
}

// --- The probe: trait builtins and overload selection per type ---

// The trait builtins evaluated for every probed type, '@' standing for the type. The order is the
// index of TypeProbe::traits and of traitNames.
constexpr std::array<std::string_view, 23> traitBuiltins = {
    "__is_constructible(@)",
    "__is_trivially_constructible(@)",
    "__is_nothrow_constructible(@)",
    "__is_constructible(@, const @&)",
    "__is_trivially_constructible(@, const @&)",
    "__is_nothrow_constructible(@, const @&)",
    "__is_constructible(@, @&&)",
    "__is_trivially_constructible(@, @&&)",
    "__is_nothrow_constructible(@, @&&)",
    "__is_assignable(@&, const @&)",
    "__is_trivially_assignable(@&, const @&)",
    "__is_nothrow_assignable(@&, const @&)",
    "__is_assignable(@&, @&&)",
    "__is_trivially_assignable(@&, @&&)",
    "__is_nothrow_assignable(@&, @&&)",
    "__is_destructible(@)",
    "__is_trivially_destructible(@)",
    "__is_nothrow_destructible(@)",
    "__is_trivial(@)",
    "__is_trivially_copyable(@)",
    "__is_standard_layout(@)",
    "__is_aggregate(@)",
    "__is_polymorphic(@)",
};

constexpr std::array<std::string_view, traitBuiltins.size()> traitNames = {
    "defaultConstructible",
    "triviallyDefaultConstructible",
    "nothrowDefaultConstructible",
    "copyConstructible",
    "triviallyCopyConstructible",
    "nothrowCopyConstructible",
    "moveConstructible",
    "triviallyMoveConstructible",
    "nothrowMoveConstructible",
    "copyAssignable",
    "triviallyCopyAssignable",
    "nothrowCopyAssignable",
    "moveAssignable",
    "triviallyMoveAssignable",
    "nothrowMoveAssignable",
    "destructible",
    "triviallyDestructible",
    "nothrowDestructible",
    "trivial",
    "triviallyCopyable",
    "standardLayout",
    "aggregate",
    "polymorphic",
};

enum Trait : std::size_t {
    copyConstructible = 3,
    moveConstructible = 6,
    nothrowMoveConstructible = 8,
    moveAssignable = 12,
    triviallyCopyable = 19,
};

// Which member overload resolution picks for T(T&&) or T& = T&&: none when the probe line is
// ill-formed (the matching trait is then 0), other for a constructor or operator that is neither
// the copy nor the move one (a converting template, say).
enum class Selection {
    none,
    move,
    copy,
    other
};

std::string_view selectionName(Selection selection)
{
    switch (selection) {
    case Selection::move:  return "move";
    case Selection::copy:  return "copy";
    case Selection::other: return "other";
    default:               return "none";
    }
}

// What pass 2 learned about one type. nameable: false when the type cannot be named from the end of
// the unit (its probe alias failed or resolved to another type); the rest is then meaningless.
struct TypeProbe {
    bool nameable = false;
    std::array<bool, traitBuiltins.size()> traits{};
    Selection construct = Selection::none;
    Selection assign = Selection::none;

    bool operator==(const TypeProbe&) const = default;
};

// A type pass 1 wants probed. spelling: what the trailer writes (the canonical spelling without
// "(anonymous namespace)::"), empty when the type has no spelling a later line could use. usr: of
// its declaration, to check that the spelling names the same type.
struct TypeRequest {
    std::string spelling;
    std::string usr;
};

// The probe trailer's four lines per type: an alias, the trait constants, the T(T&&) selection, the
// T& = T&& selection. The selections are unevaluated (sizeof) so that only overload resolution
// runs: the evaluated form the design proposed (a local `T x(static_cast<T&&>(b));`) instantiates
// the selected member's definition, and a copy constructor that is declared but cannot be
// instantiated (a member std::vector<std::unique_ptr<int>> with a user-declared destructor) then
// fails inside the standard headers although __is_constructible(T, T&&) is 1 (seen on MSVC STL
// 14.39, 2026-12-03). `::new` skips a class's own operator new, which may be deleted, and needs no
// destructor.
constexpr std::size_t probeLinesPerType = 4;

std::string probeTrailer(const std::vector<std::pair<std::string, TypeRequest>>& types)
{
    std::string text;
    for (std::size_t i = 0; i < types.size(); ++i) {
        const std::string alias = "forgeTraitsT" + std::to_string(i);
        text += "using " + alias + " = " + types[i].second.spelling + ";\n";
        text += "enum : int {";
        for (std::size_t t = 0; t < traitBuiltins.size(); ++t) {
            std::string builtin(traitBuiltins[t]);
            for (std::size_t at = builtin.find('@'); at != std::string::npos; at = builtin.find('@', at + alias.size()))
                builtin.replace(at, 1, alias);
            text += (t == 0 ? " " : ", ") + std::string("forgeTraitsV") + std::to_string(i) + "x" + std::to_string(t) +
                    " = " + builtin;
        }
        text += " };\n";
        const std::string object = "*static_cast<" + alias + "*>(nullptr)";
        const std::string rvalue = "static_cast<" + alias + "&&>(" + object + ")";
        text += "enum : int { forgeTraitsC" + std::to_string(i) + " = sizeof(::new " + alias + "(" + rvalue + ")) };\n";
        text += "enum : int { forgeTraitsA" + std::to_string(i) + " = sizeof(" + object + " = " + rvalue + ") };\n";
    }
    return text;
}

// --- Pass 1 model ---

struct SpecialMember {
    enum Kind {
        defaultConstructor,
        copyConstructor,
        moveConstructor,
        copyAssignment,
        moveAssignment,
        destructor
    };
    Kind kind;
    std::string name;
    bool defaulted = false; // defaulted on its first declaration, or on a definition this unit sees
    bool deleted = false;
    CursorLocation where;
};

std::string_view specialKindName(SpecialMember::Kind kind)
{
    switch (kind) {
    case SpecialMember::defaultConstructor: return "default-constructor";
    case SpecialMember::copyConstructor:    return "copy-constructor";
    case SpecialMember::moveConstructor:    return "move-constructor";
    case SpecialMember::copyAssignment:     return "copy-assignment";
    case SpecialMember::moveAssignment:     return "move-assignment";
    default:                                return "destructor";
    }
}

// A base or field. key: the probed type (a field's array element), empty for a non-class type or a
// reference. usr: of the class's declaration, for recursion into an analyzed record.
struct Member {
    bool isBase = false;
    std::string name;
    std::string type;
    std::string key;
    std::string usr;
    CursorLocation where;
};

// A field (or base field) that default-initialization leaves indeterminate. field: the record's own
// field it lies in ("" for one in a base); path: "inner.x", "Base::x".
struct IndeterminateField {
    std::string field;
    std::string path;
    CursorLocation where;
};

struct RecordInfo {
    std::string usr;
    std::string name;
    std::string kind;
    std::string key;
    CursorLocation where;
    std::vector<Member> members;
    std::vector<SpecialMember> specials;
    std::string defaultConstructor; // implicit, defaulted, user-provided, deleted, none
    std::vector<IndeterminateField> indeterminate;
};

// What a user-provided default constructor's definition sets: fields in its member-initializer list
// and fields assigned by a top-level statement of its body. delegating: it delegates to another
// constructor, so neither list says anything.
struct ConstructorBody {
    bool delegating = false;
    std::set<std::string> initialized;
    std::set<std::string> assigned;
};

struct Site {
    std::string usr;
    std::string key;
    CursorLocation where;
    bool assignment = false;
};

struct UnitTraits {
    std::string error;
    bool isC = false;
    double pass1Seconds = 0;
    double pass2Seconds = 0;
    std::vector<RecordInfo> records;
    std::map<std::string, TypeProbe> probes;
    std::map<std::string, ConstructorBody> constructorBodies;
    std::vector<Site> defaultInits;
    std::vector<Site> moveCalls;
    std::map<std::string, std::set<std::string>> skipped;
};

bool sameUsrOwner(const LibClangApi& lib, CXCursor member, const std::string& ownerUsr)
{
    CXCursor owner = lib.clang_getCanonicalCursor(lib.clang_getCursorSemanticParent(member));
    return !lib.clang_Cursor_isNull(owner) && takeCxString(lib, lib.clang_getCursorUSR(owner)) == ownerUsr;
}

// Descends through implicit conversions and parentheses to the expression they wrap.
CXCursor strippedExpression(const LibClangApi& lib, CXCursor cursor)
{
    for (int depth = 0; depth < 16; ++depth) {
        CXCursorKind kind = lib.clang_getCursorKind(cursor);
        if (kind != CXCursor_UnexposedExpr && kind != CXCursor_ParenExpr)
            break;
        CXCursor child = lib.clang_getNullCursor();
        visitCursorChildren(lib, cursor, [&](CXCursor c) {
            child = c;
            return CXChildVisit_Break;
        });
        if (lib.clang_Cursor_isNull(child))
            break;
        cursor = child;
    }
    return cursor;
}

// Whether cursor is a call of the one-argument std::move (inline namespaces such as libc++'s __1
// are looked through, and so are linkage specifications around std: MSVC's STL from VS 17.10 on
// opens it as `extern "C++" { namespace std {` under C++20).
bool isStdMoveCall(const LibClangApi& lib, CXCursor cursor)
{
    if (lib.clang_getCursorKind(cursor) != CXCursor_CallExpr || lib.clang_Cursor_getNumArguments(cursor) != 1)
        return false;
    CXCursor callee = lib.clang_getCursorReferenced(cursor);
    if (lib.clang_Cursor_isNull(callee) || lib.clang_getCursorKind(callee) != CXCursor_FunctionDecl ||
        takeCxString(lib, lib.clang_getCursorSpelling(callee)) != "move")
        return false;
    CXCursor parent = lib.clang_getCursorSemanticParent(callee);
    while (lib.clang_getCursorKind(parent) == CXCursor_Namespace && lib.clang_Cursor_isInlineNamespace(parent) != 0)
        parent = lib.clang_getCursorSemanticParent(parent);
    if (lib.clang_getCursorKind(parent) != CXCursor_Namespace ||
        takeCxString(lib, lib.clang_getCursorSpelling(parent)) != "std")
        return false;
    CXCursor outer = lib.clang_getCursorSemanticParent(parent);
    while (lib.clang_getCursorKind(outer) == CXCursor_LinkageSpec)
        outer = lib.clang_getCursorSemanticParent(outer);
    return lib.clang_getCursorKind(outer) == CXCursor_TranslationUnit;
}

CXType strippedArrays(const LibClangApi& lib, CXType type)
{
    type = lib.clang_getCanonicalType(type);
    while (type.kind == CXType_ConstantArray || type.kind == CXType_IncompleteArray ||
           type.kind == CXType_VariableArray || type.kind == CXType_DependentSizedArray)
        type = lib.clang_getCanonicalType(lib.clang_getArrayElementType(type));
    return type;
}

// spelling without its "(anonymous namespace)::" qualifiers: with them a type alias does not
// compile; without them, at the end of the unit, it names the type (spike).
std::string withoutAnonymousNamespaces(std::string spelling)
{
    constexpr std::string_view anonymous = "(anonymous namespace)::";
    for (std::size_t at = spelling.find(anonymous); at != std::string::npos; at = spelling.find(anonymous, at))
        spelling.erase(at, anonymous.size());
    return spelling;
}

// The definition of a record type, or a null cursor.
CXCursor recordDefinition(const LibClangApi& lib, CXType type)
{
    CXCursor decl = lib.clang_getTypeDeclaration(lib.clang_getCanonicalType(type));
    if (lib.clang_Cursor_isNull(decl))
        return decl;
    return lib.clang_getCursorDefinition(decl);
}

class UnitWalker
{
public:
    UnitWalker(const LibClangApi& lib, CXTranslationUnit tu, std::string_view root, bool includeAll, UnitTraits& out,
               std::map<std::string, TypeRequest>& requests)
        : lib_(lib), tu_(tu), root_(root), includeAll_(includeAll), out_(out), requests_(requests)
    {
    }

    void run() { walk(lib_.clang_getTranslationUnitCursor(tu_), false, false); }

private:
    const LibClangApi& lib_;
    CXTranslationUnit tu_;
    std::string root_;
    bool includeAll_;
    UnitTraits& out_;
    std::map<std::string, TypeRequest>& requests_;
    std::set<std::string> seenRecords_;

    CursorLocation where(CXCursor cursor) const { return expansionLocation(lib_, lib_.clang_getCursorLocation(cursor), root_); }

    bool inScope(CXCursor cursor) const
    {
        return scopedFilePath(lib_, lib_.clang_getCursorLocation(cursor), root_, includeAll_).has_value();
    }

    // Asks for type to be probed and returns its key (canonical spelling), empty for a type that is
    // not a class.
    std::string request(CXType type)
    {
        CXType canonical = lib_.clang_getCanonicalType(type);
        if (canonical.kind != CXType_Record)
            return {};
        std::string key = takeCxString(lib_, lib_.clang_getTypeSpelling(canonical));
        if (requests_.contains(key))
            return key;
        TypeRequest req;
        CXCursor decl = lib_.clang_getCanonicalCursor(lib_.clang_getTypeDeclaration(canonical));
        req.usr = takeCxString(lib_, lib_.clang_getCursorUSR(decl));
        std::string spelling = withoutAnonymousNamespaces(key);
        if (spelling.find("(anonymous") == std::string::npos && spelling.find("(unnamed") == std::string::npos &&
            spelling.find("(lambda") == std::string::npos && !req.usr.empty())
            req.spelling = std::move(spelling);
        requests_.emplace(key, std::move(req));
        return key;
    }

    // Whether field has a default member initializer. Clang's declaration printer prints it unless
    // the policy suppresses initializers, so the two printings differ exactly when there is one.
    // libclang visits the initializer as a child only for a field that is not a bit-field, an array
    // bound is a child too, and a token scan sees a macro's invocation rather than the field (spike
    // over 14 field forms, including bit-fields with initializers, arrays and macro-made fields).
    bool hasMemberInitializer(CXCursor field) const
    {
        CXPrintingPolicy policy = lib_.clang_getCursorPrintingPolicy(field);
        std::string withInitializer = takeCxString(lib_, lib_.clang_getCursorPrettyPrinted(field, policy));
        lib_.clang_PrintingPolicy_setProperty(policy, CXPrintingPolicy_SuppressInitializers, 1);
        std::string without = takeCxString(lib_, lib_.clang_getCursorPrettyPrinted(field, policy));
        lib_.clang_PrintingPolicy_dispose(policy);
        return withInitializer != without;
    }

    // implicit, defaulted, user-provided, deleted or none (no default constructor).
    std::string defaultConstructorKind(CXCursor record) const
    {
        bool anyConstructor = false;
        std::string kind;
        visitCursorChildren(lib_, record, [&](CXCursor child) {
            CXCursorKind ck = lib_.clang_getCursorKind(child);
            if (ck == CXCursor_FunctionTemplate && lib_.clang_getTemplateCursorKind(child) == CXCursor_Constructor) {
                anyConstructor = true;
            } else if (ck == CXCursor_Constructor) {
                anyConstructor = true;
                if (lib_.clang_CXXConstructor_isDefaultConstructor(child) != 0) {
                    if (lib_.clang_CXXMethod_isDeleted(child) != 0)
                        kind = "deleted";
                    else if (isDefaulted(child))
                        kind = "defaulted";
                    else
                        kind = "user-provided";
                }
            }
            return CXChildVisit_Continue;
        });
        if (!kind.empty())
            return kind;
        return anyConstructor ? "none" : "implicit";
    }

    bool isDefaulted(CXCursor method) const
    {
        if (lib_.clang_CXXMethod_isDefaulted(method) != 0)
            return true;
        CXCursor definition = lib_.clang_getCursorDefinition(method);
        return !lib_.clang_Cursor_isNull(definition) && lib_.clang_CXXMethod_isDefaulted(definition) != 0;
    }

    // Appends what default-initializing record leaves indeterminate, given that its default
    // constructor is implicit or defaulted. field: the outermost field name ("" inside a base).
    void collectIndeterminate(CXCursor record, const std::string& prefix, const std::string* field,
                              std::vector<IndeterminateField>& out, int depth) const
    {
        if (depth > 32)
            return;
        visitCursorChildren(lib_, record, [&](CXCursor child) {
            CXCursorKind ck = lib_.clang_getCursorKind(child);
            if (ck == CXCursor_CXXBaseSpecifier) {
                CXCursor base = recordDefinition(lib_, lib_.clang_getCursorType(child));
                if (!lib_.clang_Cursor_isNull(base)) {
                    std::string kind = defaultConstructorKind(base);
                    if (kind == "implicit" || kind == "defaulted") {
                        std::string baseName = takeCxString(lib_, lib_.clang_getCursorSpelling(base));
                        static const std::string none;
                        collectIndeterminate(base, prefix + baseName + "::", field != nullptr ? field : &none, out, depth + 1);
                    }
                }
            } else if (isRecordKind(ck) && lib_.clang_Cursor_isAnonymousRecordDecl(child) != 0) {
                addIndeterminateRecord(child, prefix, "(anonymous)", field, out, depth);
            } else if (ck == CXCursor_FieldDecl) {
                std::string name = takeCxString(lib_, lib_.clang_getCursorSpelling(child));
                if (name.empty() || hasMemberInitializer(child))
                    return CXChildVisit_Continue;
                const std::string& top = field != nullptr ? *field : name;
                CXType type = strippedArrays(lib_, lib_.clang_getCursorType(child));
                if (type.kind == CXType_LValueReference || type.kind == CXType_RValueReference)
                    return CXChildVisit_Continue;
                if (type.kind == CXType_Record) {
                    CXCursor definition = recordDefinition(lib_, type);
                    if (!lib_.clang_Cursor_isNull(definition) && lib_.clang_Cursor_isAnonymousRecordDecl(definition) == 0)
                        addIndeterminateRecord(definition, prefix, name, &top, out, depth);
                    return CXChildVisit_Continue;
                }
                out.push_back({ top, prefix + name, where(child) });
            }
            return CXChildVisit_Continue;
        });
    }

    // A field of class type named name: a union is indeterminate as a whole when no member has an
    // initializer; a struct or class is entered when its default constructor is implicit or
    // defaulted.
    void addIndeterminateRecord(CXCursor definition, const std::string& prefix, const std::string& name,
                                const std::string* field, std::vector<IndeterminateField>& out, int depth) const
    {
        std::string kind = defaultConstructorKind(definition);
        if (kind != "implicit" && kind != "defaulted")
            return;
        const bool anonymous = lib_.clang_Cursor_isAnonymousRecordDecl(definition) != 0;
        if (lib_.clang_getCursorKind(definition) == CXCursor_UnionDecl) {
            bool initialized = false;
            visitCursorChildren(lib_, definition, [&](CXCursor member) {
                if (lib_.clang_getCursorKind(member) == CXCursor_FieldDecl && hasMemberInitializer(member))
                    initialized = true;
                return CXChildVisit_Continue;
            });
            if (!initialized)
                out.push_back({ field != nullptr ? *field : name, prefix + name, where(definition) });
            return;
        }
        collectIndeterminate(definition, anonymous ? prefix : prefix + name + ".", field, out, depth + 1);
    }

    void inspectRecord(CXCursor cursor)
    {
        CXCursorKind ck = lib_.clang_getCursorKind(cursor);
        std::string name = qualifiedRecordName(lib_, cursor);
        std::string usr = takeCxString(lib_, lib_.clang_getCursorUSR(lib_.clang_getCanonicalCursor(cursor)));
        CursorLocation loc = where(cursor);
        // libclang 23 spells an unnamed record "(unnamed struct at f.cpp:3:1)"; one named by a
        // typedef for linkage (`typedef struct { ... } T;`) has the typedef's name as its type.
        if (name.find('(') != std::string::npos) {
            name = withoutAnonymousNamespaces(
                takeCxString(lib_, lib_.clang_getTypeSpelling(lib_.clang_getCanonicalType(lib_.clang_getCursorType(cursor)))));
            if (name.find('(') != std::string::npos)
                name.clear();
        }
        if (name.empty() || usr.empty()) {
            out_.skipped["unnamed"].insert(loc.file + ":" + std::to_string(loc.line) + ":" + std::to_string(loc.column));
            return;
        }
        if (!seenRecords_.insert(usr).second)
            return;
        RecordInfo rec;
        rec.usr = std::move(usr);
        rec.name = std::move(name);
        rec.kind = ck == CXCursor_ClassDecl ? "class" : ck == CXCursor_UnionDecl ? "union"
                                                                                 : "struct";
        rec.where = std::move(loc);
        rec.key = request(lib_.clang_getCursorType(cursor));
        visitCursorChildren(lib_, cursor, [&](CXCursor child) {
            CXCursorKind kind = lib_.clang_getCursorKind(child);
            if (kind == CXCursor_CXXBaseSpecifier || kind == CXCursor_FieldDecl) {
                Member member;
                member.isBase = kind == CXCursor_CXXBaseSpecifier;
                CXType type = lib_.clang_getCursorType(child);
                member.type = takeCxString(lib_, lib_.clang_getTypeSpelling(lib_.clang_getCanonicalType(type)));
                member.name = member.isBase ? member.type : takeCxString(lib_, lib_.clang_getCursorSpelling(child));
                CXType element = strippedArrays(lib_, type);
                if (element.kind == CXType_Record) {
                    member.key = request(element);
                    CXCursor decl = lib_.clang_getCanonicalCursor(lib_.clang_getTypeDeclaration(element));
                    member.usr = takeCxString(lib_, lib_.clang_getCursorUSR(decl));
                }
                member.where = where(child);
                if (!member.name.empty())
                    rec.members.push_back(std::move(member));
            } else if (kind == CXCursor_Constructor || kind == CXCursor_CXXMethod || kind == CXCursor_Destructor) {
                std::optional<SpecialMember::Kind> special;
                if (kind == CXCursor_Destructor)
                    special = SpecialMember::destructor;
                else if (kind == CXCursor_Constructor && lib_.clang_CXXConstructor_isDefaultConstructor(child) != 0)
                    special = SpecialMember::defaultConstructor;
                else if (kind == CXCursor_Constructor && lib_.clang_CXXConstructor_isCopyConstructor(child) != 0)
                    special = SpecialMember::copyConstructor;
                else if (kind == CXCursor_Constructor && lib_.clang_CXXConstructor_isMoveConstructor(child) != 0)
                    special = SpecialMember::moveConstructor;
                else if (kind == CXCursor_CXXMethod && lib_.clang_CXXMethod_isCopyAssignmentOperator(child) != 0)
                    special = SpecialMember::copyAssignment;
                else if (kind == CXCursor_CXXMethod && lib_.clang_CXXMethod_isMoveAssignmentOperator(child) != 0)
                    special = SpecialMember::moveAssignment;
                if (special) {
                    rec.specials.push_back({ *special, takeCxString(lib_, lib_.clang_getCursorSpelling(child)), isDefaulted(child),
                                             lib_.clang_CXXMethod_isDeleted(child) != 0, where(child) });
                }
            }
            return CXChildVisit_Continue;
        });
        rec.defaultConstructor = defaultConstructorKind(cursor);
        collectIndeterminate(cursor, "", nullptr, rec.indeterminate, 0);
        out_.records.push_back(std::move(rec));
    }

    void inspectDefaultConstructor(CXCursor ctor)
    {
        if (lib_.clang_CXXConstructor_isDefaultConstructor(ctor) == 0 || lib_.clang_isCursorDefinition(ctor) == 0 ||
            lib_.clang_CXXMethod_isDefaulted(ctor) != 0)
            return;
        CXCursor owner = lib_.clang_getCanonicalCursor(lib_.clang_getCursorSemanticParent(ctor));
        std::string ownerUsr = takeCxString(lib_, lib_.clang_getCursorUSR(owner));
        if (ownerUsr.empty())
            return;
        ConstructorBody body;
        visitCursorChildren(lib_, ctor, [&](CXCursor child) {
            CXCursorKind kind = lib_.clang_getCursorKind(child);
            if (kind == CXCursor_MemberRef) {
                body.initialized.insert(takeCxString(lib_, lib_.clang_getCursorSpelling(child)));
            } else if (kind == CXCursor_CallExpr) {
                CXCursor target = lib_.clang_getCursorReferenced(child);
                if (lib_.clang_getCursorKind(target) == CXCursor_Constructor && sameUsrOwner(lib_, target, ownerUsr))
                    body.delegating = true;
            } else if (kind == CXCursor_CompoundStmt) {
                visitCursorChildren(lib_, child, [&](CXCursor statement) {
                    if (auto field = assignedMember(statement, ownerUsr))
                        body.assigned.insert(*field);
                    return CXChildVisit_Continue;
                });
            }
            return CXChildVisit_Continue;
        });
        out_.constructorBodies[ownerUsr] = std::move(body);
    }

    // The field of this object that statement assigns (`x = ...;`, `this->x = ...;`, or a class
    // member's operator=), or nothing.
    std::optional<std::string> assignedMember(CXCursor statement, const std::string& ownerUsr) const
    {
        statement = strippedExpression(lib_, statement);
        CXCursor target = lib_.clang_getNullCursor();
        CXCursorKind kind = lib_.clang_getCursorKind(statement);
        if (kind == CXCursor_BinaryOperator && lib_.clang_getCursorBinaryOperatorKind(statement) == CXBinaryOperator_Assign) {
            visitCursorChildren(lib_, statement, [&](CXCursor lhs) {
                target = lhs;
                return CXChildVisit_Break;
            });
        } else if (kind == CXCursor_CallExpr) {
            CXCursor callee = lib_.clang_getCursorReferenced(statement);
            if (lib_.clang_getCursorKind(callee) == CXCursor_CXXMethod &&
                takeCxString(lib_, lib_.clang_getCursorSpelling(callee)) == "operator=" &&
                lib_.clang_Cursor_getNumArguments(statement) == 2)
                target = lib_.clang_Cursor_getArgument(statement, 0);
        }
        if (lib_.clang_Cursor_isNull(target))
            return std::nullopt;
        target = strippedExpression(lib_, target);
        if (lib_.clang_getCursorKind(target) != CXCursor_MemberRefExpr)
            return std::nullopt;
        bool onThis = true;
        visitCursorChildren(lib_, target, [&](CXCursor base) {
            onThis = lib_.clang_getCursorKind(strippedExpression(lib_, base)) == CXCursor_CXXThisExpr;
            return CXChildVisit_Break;
        });
        CXCursor field = lib_.clang_getCursorReferenced(target);
        if (!onThis || lib_.clang_getCursorKind(field) != CXCursor_FieldDecl || !sameUsrOwner(lib_, field, ownerUsr))
            return std::nullopt;
        return takeCxString(lib_, lib_.clang_getCursorSpelling(field));
    }

    // The default-initialization construct expression of a variable or new-expression: a call of a
    // default constructor with no arguments whose last token is not ')' or '}' (those are `T x{}`,
    // `new T()`, value-initialization).
    bool isDefaultInitialization(CXCursor construct) const
    {
        if (lib_.clang_Cursor_isNull(construct) || lib_.clang_getCursorKind(construct) != CXCursor_CallExpr ||
            lib_.clang_Cursor_getNumArguments(construct) != 0)
            return false;
        CXCursor ctor = lib_.clang_getCursorReferenced(construct);
        if (lib_.clang_getCursorKind(ctor) != CXCursor_Constructor)
            return false;
        std::vector<std::string> tokens = cursorTokens(lib_, tu_, construct);
        return !tokens.empty() && tokens.back() != ")" && tokens.back() != "}";
    }

    void addDefaultInit(CXType type, CXCursor at)
    {
        CXType element = strippedArrays(lib_, type);
        if (element.kind != CXType_Record)
            return;
        CXCursor decl = lib_.clang_getCanonicalCursor(lib_.clang_getTypeDeclaration(element));
        out_.defaultInits.push_back({ takeCxString(lib_, lib_.clang_getCursorUSR(decl)), {}, where(at), false });
    }

    void inspectVariable(CXCursor var)
    {
        CX_StorageClass storage = lib_.clang_Cursor_getStorageClass(var);
        if ((storage != CX_SC_None && storage != CX_SC_Auto && storage != CX_SC_Register) ||
            lib_.clang_getCursorTLSKind(var) != CXTLS_None)
            return;
        if (isDefaultInitialization(lib_.clang_Cursor_getVarDeclInitializer(var)))
            addDefaultInit(lib_.clang_getCursorType(var), var);
    }

    void inspectNew(CXCursor expr)
    {
        CXCursor construct = lib_.clang_getNullCursor();
        visitCursorChildren(lib_, expr, [&](CXCursor child) {
            if (lib_.clang_getCursorKind(child) == CXCursor_CallExpr) {
                construct = child;
                return CXChildVisit_Break;
            }
            return CXChildVisit_Continue;
        });
        if (isDefaultInitialization(construct))
            addDefaultInit(lib_.clang_getPointeeType(lib_.clang_getCanonicalType(lib_.clang_getCursorType(expr))), expr);
    }

    void inspectCall(CXCursor call)
    {
        CXCursor callee = lib_.clang_getCursorReferenced(call);
        CXCursorKind kind = lib_.clang_getCursorKind(callee);
        int count = lib_.clang_Cursor_getNumArguments(call);
        CXCursor argument;
        bool assignment = false;
        if (kind == CXCursor_Constructor && lib_.clang_CXXConstructor_isCopyConstructor(callee) != 0 && count >= 1) {
            argument = lib_.clang_Cursor_getArgument(call, 0);
        } else if (kind == CXCursor_CXXMethod && lib_.clang_CXXMethod_isCopyAssignmentOperator(callee) != 0 && count >= 1) {
            argument = lib_.clang_Cursor_getArgument(call, static_cast<unsigned>(count - 1));
            assignment = true;
        } else {
            return;
        }
        if (!isStdMoveCall(lib_, strippedExpression(lib_, argument)))
            return;
        CXCursor owner = lib_.clang_getCursorSemanticParent(callee);
        std::string key = request(lib_.clang_getCursorType(owner));
        if (key.empty())
            return;
        out_.moveCalls.push_back({ requests_.at(key).usr, key, where(call), assignment });
    }

    void walk(CXCursor parent, bool inFunction, bool inTemplate)
    {
        visitCursorChildren(lib_, parent, [&](CXCursor cursor) {
            CXCursorKind kind = lib_.clang_getCursorKind(cursor);
            if (!inFunction && !inScope(cursor))
                return CXChildVisit_Continue;
            if (isRecordKind(kind)) {
                if (lib_.clang_isCursorDefinition(cursor) != 0 && lib_.clang_Cursor_isAnonymousRecordDecl(cursor) == 0 &&
                    !inTemplate) {
                    if (inFunction) {
                        std::string usr = takeCxString(lib_, lib_.clang_getCursorUSR(cursor));
                        out_.skipped["local"].insert(usr);
                    } else {
                        inspectRecord(cursor);
                    }
                }
            } else if (kind == CXCursor_ClassTemplate || kind == CXCursor_ClassTemplatePartialSpecialization) {
                if (!inTemplate && !inFunction && lib_.clang_isCursorDefinition(cursor) != 0)
                    out_.skipped["template"].insert(takeCxString(lib_, lib_.clang_getCursorUSR(cursor)));
                walk(cursor, inFunction, true);
                return CXChildVisit_Continue;
            } else if (isFunctionKind(kind)) {
                if (kind == CXCursor_Constructor && !inTemplate)
                    inspectDefaultConstructor(cursor);
                walk(cursor, true, inTemplate || kind == CXCursor_FunctionTemplate);
                return CXChildVisit_Continue;
            } else if (inFunction && kind == CXCursor_VarDecl) {
                inspectVariable(cursor);
            } else if (kind == CXCursor_CXXNewExpr) {
                inspectNew(cursor);
            } else if (kind == CXCursor_CallExpr) {
                inspectCall(cursor);
            }
            walk(cursor, inFunction, inTemplate);
            return CXChildVisit_Continue;
        });
    }
};

// The language of the unit: that of its first declaration.
bool unitIsC(const LibClangApi& lib, CXTranslationUnit tu)
{
    bool isC = false;
    visitCursorChildren(lib, lib.clang_getTranslationUnitCursor(tu), [&](CXCursor child) {
        CXLanguageKind language = lib.clang_getCursorLanguage(child);
        if (language == CXLanguage_Invalid)
            return CXChildVisit_Continue;
        isC = language == CXLanguage_C;
        return CXChildVisit_Break;
    });
    return isC;
}

// Reads the selected member of a T(T&&) or T& = T&& probe constant: the first call below it.
Selection probedSelection(const LibClangApi& lib, CXCursor constant, bool assignment)
{
    Selection selection = Selection::none;
    auto find = [&](auto& self, CXCursor node) -> void {
        visitCursorChildren(lib, node, [&](CXCursor child) {
            if (selection != Selection::none)
                return CXChildVisit_Break;
            if (lib.clang_getCursorKind(child) == CXCursor_CallExpr) {
                CXCursor target = lib.clang_getCursorReferenced(child);
                CXCursorKind kind = lib.clang_getCursorKind(target);
                if (!assignment && kind == CXCursor_Constructor) {
                    selection = lib.clang_CXXConstructor_isMoveConstructor(target) != 0   ? Selection::move
                                : lib.clang_CXXConstructor_isCopyConstructor(target) != 0 ? Selection::copy
                                                                                          : Selection::other;
                    return CXChildVisit_Break;
                }
                if (assignment && kind == CXCursor_CXXMethod) {
                    selection = lib.clang_CXXMethod_isMoveAssignmentOperator(target) != 0   ? Selection::move
                                : lib.clang_CXXMethod_isCopyAssignmentOperator(target) != 0 ? Selection::copy
                                                                                            : Selection::other;
                    return CXChildVisit_Break;
                }
            }
            self(self, child);
            return CXChildVisit_Continue;
        });
    };
    find(find, constant);
    return selection;
}

bool samePath(std::string a, std::string b)
{
    a = slashes(std::move(a));
    b = slashes(std::move(b));
#ifdef _WIN32
    return lowered(a) == lowered(b);
#else
    return a == b;
#endif
}

// Both passes over one unit (design "Per translation unit: two parses"). reads: gains the files
// both parses read, the unit's own file with the contents pass 2 read of it.
UnitTraits analyzeUnit(const LibClangApi& lib, CXIndex index, const DatabaseUnit& unit, std::string_view root, bool includeAll,
                       UnitReads& reads)
{
    UnitTraits out;
    auto arguments = libClangApiArguments(lib, unit.command);
    if (!arguments) {
        out.error = arguments.error();
        return out;
    }
    const std::string source = unitSourcePath(unit.command);
    std::map<std::string, TypeRequest> requests;

    auto started = std::chrono::steady_clock::now();
    {
        ParsedLibClangTu parsed(&lib);
        void* raw = nullptr;
        auto ok = parseLibClangTu(*lib.module, index, source, *arguments, raw);
        parsed.tu = static_cast<CXTranslationUnit>(raw);
        if (!ok) {
            out.error = ok.error();
            return out;
        }
        addParsedFiles(lib, parsed.tu, reads.parsed);
        // C has no special members. The probe trailer is C++, and clang 23.1.1 parsing it as C did
        // not finish in 60 s (clang -fsyntax-only -ferror-limit=0 on the fixture c.c plus a
        // trailer).
        if (unitIsC(lib, parsed.tu)) {
            out.isC = true;
            return out;
        }
        UnitWalker(lib, parsed.tu, root, includeAll, out, requests).run();
    }
    auto passed = std::chrono::steady_clock::now();
    out.pass1Seconds = std::chrono::duration<double>(passed - started).count();

    std::vector<std::pair<std::string, TypeRequest>> probed;
    for (auto& [key, request] : requests) {
        if (request.spelling.empty())
            out.probes[key] = TypeProbe{};
        else
            probed.emplace_back(key, request);
    }
    if (!probed.empty()) {
        auto contents = readFile(source);
        if (!contents) {
            out.error = source + ": " + contents.error();
            return out;
        }
        std::string text = std::move(*contents);
        const std::size_t sourceSize = text.size();
        if (!text.empty() && text.back() != '\n')
            text += '\n';
        const auto firstLine = static_cast<unsigned>(std::count(text.begin(), text.end(), '\n')) + 1;
        text += probeTrailer(probed);

        // Every probe line may fail with its matching trait 0; without a limit clang stops
        // reporting after 20 errors.
        arguments->push_back(isClStyle(unit.command) ? "/clang:-ferror-limit=0" : "-ferror-limit=0");
        ParsedLibClangTu parsed(&lib);
        void* raw = nullptr;
        auto errors = parseLibClangTuErrors(*lib.module, index, source, *arguments, raw, 0, &text);
        parsed.tu = static_cast<CXTranslationUnit>(raw);
        if (!errors) {
            out.error = errors.error();
            return out;
        }
        addParsedFiles(lib, parsed.tu, reads.parsed, std::string_view(text).substr(0, sourceSize));
        std::vector<std::array<bool, probeLinesPerType>> failed(probed.size());
        std::string unexpected;
        for (const LibClangError& error : *errors) {
            if (samePath(error.file, source) && error.line >= firstLine && error.line < firstLine + probed.size() * probeLinesPerType) {
                std::size_t offset = error.line - firstLine;
                failed[offset / probeLinesPerType][offset % probeLinesPerType] = true;
                continue;
            }
            unexpected += (unexpected.empty() ? "" : "\n") + formatLibClangError(error);
        }
        if (!unexpected.empty()) {
            out.error = "probe of " + unit.file + " failed outside its probe lines:\n" + unexpected;
            return out;
        }

        std::vector<TypeProbe> results(probed.size());
        std::vector<bool> aliasMatches(probed.size(), false);
        visitCursorChildren(lib, lib.clang_getTranslationUnitCursor(parsed.tu), [&](CXCursor child) {
            if (lib.clang_Location_isFromMainFile(lib.clang_getCursorLocation(child)) == 0)
                return CXChildVisit_Continue;
            unsigned line = 0;
            lib.clang_getSpellingLocation(lib.clang_getCursorLocation(child), nullptr, &line, nullptr, nullptr);
            if (line < firstLine)
                return CXChildVisit_Continue;
            const std::size_t i = (line - firstLine) / probeLinesPerType;
            if (i >= probed.size())
                return CXChildVisit_Continue;
            CXCursorKind kind = lib.clang_getCursorKind(child);
            if (kind == CXCursor_TypeAliasDecl) {
                CXType aliased = lib.clang_getCanonicalType(lib.clang_getTypedefDeclUnderlyingType(child));
                CXCursor decl = lib.clang_getCanonicalCursor(lib.clang_getTypeDeclaration(aliased));
                aliasMatches[i] = takeCxString(lib, lib.clang_getCursorUSR(decl)) == probed[i].second.usr;
            } else if (kind == CXCursor_EnumDecl) {
                visitCursorChildren(lib, child, [&](CXCursor constant) {
                    std::string name = takeCxString(lib, lib.clang_getCursorSpelling(constant));
                    if (name.starts_with("forgeTraitsV")) {
                        std::size_t t = std::stoul(name.substr(name.find('x') + 1));
                        if (t < traitBuiltins.size())
                            results[i].traits[t] = lib.clang_getEnumConstantDeclValue(constant) != 0;
                    } else if (name.starts_with("forgeTraitsC") && !failed[i][2]) {
                        results[i].construct = probedSelection(lib, constant, false);
                    } else if (name.starts_with("forgeTraitsA") && !failed[i][3]) {
                        results[i].assign = probedSelection(lib, constant, true);
                    }
                    return CXChildVisit_Continue;
                });
            }
            return CXChildVisit_Continue;
        });

        for (std::size_t i = 0; i < probed.size(); ++i) {
            TypeProbe& probe = results[i];
            probe.nameable = !failed[i][0] && aliasMatches[i];
            if (!probe.nameable) {
                out.probes[probed[i].first] = TypeProbe{};
                continue;
            }
            // A failed probe line is accepted only when the compiler itself says the operation is
            // ill-formed (design "Pass 2").
            if (failed[i][1] || (failed[i][2] && probe.traits[moveConstructible]) ||
                (failed[i][3] && probe.traits[moveAssignable])) {
                out.error = "probe of " + unit.file + " failed for " + probed[i].first +
                            " although its traits say the operation is well-formed";
                return out;
            }
            out.probes[probed[i].first] = probe;
        }
    }
    out.pass2Seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - passed).count();
    return out;
}

// --- The result cache ---

// A unit's result for the result cache: all of it but its error, which is never stored, and its
// pass times, which a unit taken from the cache does not have.
void writeUnitTraits(JsonWriter& json, const UnitTraits& unit)
{
    const auto strings = [&](const std::set<std::string>& values) {
        json.beginArray();
        for (const std::string& value : values)
            json.string(value);
        json.endArray();
    };
    const auto sites = [&](std::string_view name, const std::vector<Site>& list) {
        json.key(name).beginArray();
        for (const Site& site : list) {
            json.beginObject().key("usr").string(site.usr).key("key").string(site.key).key("where");
            writeCursorLocation(json, site.where);
            json.key("assignment").boolean(site.assignment).endObject();
        }
        json.endArray();
    };
    json.beginObject().key("isC").boolean(unit.isC).key("records").beginArray();
    for (const RecordInfo& record : unit.records) {
        json.beginObject()
            .key("usr")
            .string(record.usr)
            .key("name")
            .string(record.name)
            .key("kind")
            .string(record.kind)
            .key("key")
            .string(record.key)
            .key("where");
        writeCursorLocation(json, record.where);
        json.key("members").beginArray();
        for (const Member& member : record.members) {
            json.beginObject()
                .key("isBase")
                .boolean(member.isBase)
                .key("name")
                .string(member.name)
                .key("type")
                .string(member.type)
                .key("key")
                .string(member.key)
                .key("usr")
                .string(member.usr)
                .key("where");
            writeCursorLocation(json, member.where);
            json.endObject();
        }
        json.endArray().key("specials").beginArray();
        for (const SpecialMember& special : record.specials) {
            json.beginObject()
                .key("kind")
                .string(specialKindName(special.kind))
                .key("name")
                .string(special.name)
                .key("defaulted")
                .boolean(special.defaulted)
                .key("deleted")
                .boolean(special.deleted)
                .key("where");
            writeCursorLocation(json, special.where);
            json.endObject();
        }
        json.endArray().key("defaultConstructor").string(record.defaultConstructor).key("indeterminate").beginArray();
        for (const IndeterminateField& field : record.indeterminate) {
            json.beginObject().key("field").string(field.field).key("path").string(field.path).key("where");
            writeCursorLocation(json, field.where);
            json.endObject();
        }
        json.endArray().endObject();
    }
    json.endArray().key("probes").beginArray();
    for (const auto& [key, probe] : unit.probes) {
        json.beginObject().key("key").string(key).key("nameable").boolean(probe.nameable).key("traits").beginArray();
        for (bool trait : probe.traits)
            json.boolean(trait);
        json.endArray()
            .key("construct")
            .string(selectionName(probe.construct))
            .key("assign")
            .string(selectionName(probe.assign))
            .endObject();
    }
    json.endArray().key("constructorBodies").beginArray();
    for (const auto& [usr, body] : unit.constructorBodies) {
        json.beginObject().key("usr").string(usr).key("delegating").boolean(body.delegating).key("initialized");
        strings(body.initialized);
        json.key("assigned");
        strings(body.assigned);
        json.endObject();
    }
    json.endArray();
    sites("defaultInits", unit.defaultInits);
    sites("moveCalls", unit.moveCalls);
    json.key("skipped").beginArray();
    for (const auto& [reason, ids] : unit.skipped) {
        json.beginObject().key("reason").string(reason).key("ids");
        strings(ids);
        json.endObject();
    }
    json.endArray().endObject();
}

// What writeUnitTraits wrote, or nothing when stored lacks or mistypes a field or names a special
// member kind, selection or trait count this forge does not have.
std::optional<UnitTraits> readUnitTraits(const JsonValue& stored)
{
    StoredReader read;
    const auto stringSet = [&](const JsonValue& object, std::string_view key) {
        std::vector<std::string> values = read.strings(object, key);
        return std::set<std::string>(values.begin(), values.end());
    };
    const auto selection = [&](const JsonValue& object, std::string_view key) {
        const std::string name = read.string(object, key);
        for (Selection s : { Selection::none, Selection::move, Selection::copy, Selection::other })
            if (selectionName(s) == name)
                return s;
        read.ok = false;
        return Selection::none;
    };
    const auto sites = [&](std::string_view key) {
        std::vector<Site> list;
        for (const JsonValue& s : read.array(stored, key))
            list.push_back({ read.string(s, "usr"), read.string(s, "key"), readCursorLocation(read, s, "where"), read.boolean(s, "assignment") });
        return list;
    };
    UnitTraits unit;
    unit.isC = read.boolean(stored, "isC");
    for (const JsonValue& r : read.array(stored, "records")) {
        RecordInfo record;
        record.usr = read.string(r, "usr");
        record.name = read.string(r, "name");
        record.kind = read.string(r, "kind");
        record.key = read.string(r, "key");
        record.where = readCursorLocation(read, r, "where");
        for (const JsonValue& m : read.array(r, "members"))
            record.members.push_back({ read.boolean(m, "isBase"), read.string(m, "name"), read.string(m, "type"), read.string(m, "key"),
                                       read.string(m, "usr"), readCursorLocation(read, m, "where") });
        for (const JsonValue& s : read.array(r, "specials")) {
            SpecialMember special{ SpecialMember::destructor, {}, false, false, {} };
            const std::string kind = read.string(s, "kind");
            bool known = false;
            for (SpecialMember::Kind k : { SpecialMember::defaultConstructor, SpecialMember::copyConstructor, SpecialMember::moveConstructor,
                                           SpecialMember::copyAssignment, SpecialMember::moveAssignment, SpecialMember::destructor })
                if (specialKindName(k) == kind) {
                    special.kind = k;
                    known = true;
                }
            read.ok = read.ok && known;
            special.name = read.string(s, "name");
            special.defaulted = read.boolean(s, "defaulted");
            special.deleted = read.boolean(s, "deleted");
            special.where = readCursorLocation(read, s, "where");
            record.specials.push_back(std::move(special));
        }
        record.defaultConstructor = read.string(r, "defaultConstructor");
        for (const JsonValue& f : read.array(r, "indeterminate"))
            record.indeterminate.push_back({ read.string(f, "field"), read.string(f, "path"), readCursorLocation(read, f, "where") });
        unit.records.push_back(std::move(record));
    }
    for (const JsonValue& p : read.array(stored, "probes")) {
        TypeProbe probe;
        probe.nameable = read.boolean(p, "nameable");
        std::span<const JsonValue> traits = read.array(p, "traits");
        read.ok = read.ok && traits.size() == probe.traits.size();
        for (std::size_t t = 0; t < traits.size() && t < probe.traits.size(); ++t) {
            read.ok = read.ok && traits[t].isBool();
            probe.traits[t] = traits[t].boolVal;
        }
        probe.construct = selection(p, "construct");
        probe.assign = selection(p, "assign");
        unit.probes.emplace(read.string(p, "key"), probe);
    }
    for (const JsonValue& b : read.array(stored, "constructorBodies"))
        unit.constructorBodies.emplace(read.string(b, "usr"), ConstructorBody{ read.boolean(b, "delegating"), stringSet(b, "initialized"),
                                                                               stringSet(b, "assigned") });
    unit.defaultInits = sites("defaultInits");
    unit.moveCalls = sites("moveCalls");
    for (const JsonValue& s : read.array(stored, "skipped"))
        unit.skipped.emplace(read.string(s, "reason"), stringSet(s, "ids"));
    if (!read.ok)
        return std::nullopt;
    return unit;
}

// The options of forge traits that take the next argument as their value, and those that only
// select units or shape the report: every other option is in the key of its results.
constexpr std::string_view traitsValuedOptions[] = { "--base", "--class", "-j", "--jobs", "--compile-commands" };
constexpr std::string_view traitsUnkeyedOptions[] = { "--changed", "--all", "--base", "--class", "--all-records",
                                                      "-j", "--jobs", "--text", "--compile-commands" };

// --- Findings ---

struct Cause {
    std::string kind;
    std::string name;
    std::string detail;
    CursorLocation where;
};

struct Finding {
    std::string kind;
    std::string record;
    std::string detail;
    CursorLocation where;
    std::vector<Cause> causes;
};

// Evaluates records against the probes of the unit they were first seen in.
class RecordEvaluator
{
public:
    explicit RecordEvaluator(const UnitTraits& unit) : unit_(unit)
    {
        for (const RecordInfo& record : unit.records)
            byUsr_[record.usr] = &record;
    }

    const TypeProbe* probe(const std::string& key) const
    {
        auto it = unit_.probes.find(key);
        return it == unit_.probes.end() || !it->second.nameable ? nullptr : &it->second;
    }

    // Why moving (assignment: move-assigning) record copies something that is not trivially
    // copyable; empty when it does not.
    std::vector<Cause> moveCopies(const RecordInfo& record, bool assignment, int depth = 0) const
    {
        const TypeProbe* p = probe(record.key);
        if (p == nullptr || p->traits[triviallyCopyable] || depth > 32)
            return {};
        const Selection selection = assignment ? p->assign : p->construct;
        const SpecialMember::Kind own = assignment ? SpecialMember::moveAssignment : SpecialMember::moveConstructor;
        std::vector<Cause> causes;
        if (selection == Selection::copy) {
            // [class.copy.ctor]/8 and [class.copy.assign]/4: a user-declared copy constructor, copy
            // assignment, destructor or the other move member suppresses the implicit move.
            const SpecialMember::Kind other = assignment ? SpecialMember::moveConstructor : SpecialMember::moveAssignment;
            for (const SpecialMember& member : record.specials) {
                if (member.kind == SpecialMember::copyConstructor || member.kind == SpecialMember::copyAssignment ||
                    member.kind == SpecialMember::destructor || member.kind == other) {
                    causes.push_back({ std::string(specialKindName(member.kind)), member.name,
                                       "user-declared; suppresses the implicit move " +
                                           std::string(assignment ? "assignment" : "constructor"),
                                       member.where });
                } else if (member.kind == own && member.defaulted && member.deleted) {
                    causes.push_back({ std::string(specialKindName(member.kind)), member.name,
                                       "defaulted but defined as deleted, so overload resolution ignores it", member.where });
                }
            }
            if (causes.empty())
                causes.push_back({ "unexplained", record.name, "no user-declared member suppresses the move", record.where });
            return causes;
        }
        if (selection != Selection::move)
            return {};
        for (const SpecialMember& member : record.specials) {
            if (member.kind == own && !member.defaulted)
                return {}; // user-provided: what its body does is not analyzed
        }
        for (const Member& member : record.members) {
            const TypeProbe* m = member.key.empty() ? nullptr : probe(member.key);
            if (m == nullptr || m->traits[triviallyCopyable])
                continue;
            const Selection memberSelection = assignment ? m->assign : m->construct;
            if (memberSelection == Selection::copy) {
                causes.push_back({ member.isBase ? "base" : "field", member.name,
                                   member.type + ": T&& selects the copy " + (assignment ? "assignment" : "constructor"),
                                   member.where });
            } else if (memberSelection == Selection::move) {
                auto inner = byUsr_.find(member.usr);
                if (inner != byUsr_.end() && inner->second != &record &&
                    !moveCopies(*inner->second, assignment, depth + 1).empty())
                    causes.push_back({ member.isBase ? "base" : "field", member.name,
                                       member.type + ": its own move copies (see its finding)", member.where });
            }
        }
        return causes;
    }

    // Why record's move constructor is selected by T(T&&) yet is not noexcept while T is copyable.
    std::vector<Cause> moveNotNoexcept(const RecordInfo& record) const
    {
        const TypeProbe* p = probe(record.key);
        if (p == nullptr || !p->traits[copyConstructible] || p->construct != Selection::move ||
            p->traits[nothrowMoveConstructible])
            return {};
        std::vector<Cause> causes;
        for (const SpecialMember& member : record.specials) {
            if (member.kind == SpecialMember::moveConstructor && !member.defaulted)
                return { { "move-constructor", member.name, "user-provided move constructor is not noexcept", member.where } };
        }
        for (const Member& member : record.members) {
            const TypeProbe* m = member.key.empty() ? nullptr : probe(member.key);
            if (m != nullptr && !m->traits[nothrowMoveConstructible])
                causes.push_back({ member.isBase ? "base" : "field", member.name, member.type + ": move construction is not noexcept",
                                   member.where });
        }
        if (causes.empty())
            causes.push_back({ "unexplained", record.name, "no base or field explains it", record.where });
        return causes;
    }

private:
    const UnitTraits& unit_;
    std::map<std::string, const RecordInfo*> byUsr_;
};

// One record across the units: where it was first seen, and each distinct probe with its units.
struct MergedRecord {
    const RecordInfo* info = nullptr;
    std::size_t unit = 0;
    std::vector<std::pair<TypeProbe, std::vector<std::string>>> variants;
    std::vector<CursorLocation> defaultInitSites;
    const ConstructorBody* body = nullptr;
};

std::string locationText(const CursorLocation& where)
{
    return where.file + ":" + std::to_string(where.line) + ":" + std::to_string(where.column);
}

bool locationLess(const CursorLocation& a, const CursorLocation& b)
{
    return std::tie(a.file, a.line, a.column) < std::tie(b.file, b.line, b.column);
}

struct TraitsReport {
    std::size_t units = 0;
    std::size_t records = 0;
    std::map<std::string, std::size_t> skipped;
    std::vector<Finding> findings;
    std::vector<const MergedRecord*> classes;
};

void writeLocation(JsonWriter& json, const CursorLocation& where)
{
    json.key("file").string(where.file).key("line").integer(where.line).key("column").integer(where.column);
}

constexpr std::array<std::string_view, 6> findingKinds = { "move-copies", "move-assign-copies", "move-not-noexcept",
                                                           "indeterminate", "move-call-copies", "inconsistent" };

// The ctor-derived field lists of a record whose default constructor is user-provided and whose
// definition some unit saw, in field order.
std::pair<std::vector<std::string>, std::vector<std::string>> constructorLists(const MergedRecord& record)
{
    std::vector<std::string> only, not_;
    if (record.body == nullptr || record.body->delegating || record.info->defaultConstructor != "user-provided")
        return {};
    std::set<std::string> seen;
    for (const IndeterminateField& field : record.info->indeterminate) {
        if (field.field.empty() || !seen.insert(field.field).second)
            continue;
        if (record.body->initialized.contains(field.field))
            only.push_back(field.field);
        else if (!record.body->assigned.contains(field.field))
            not_.push_back(field.field);
    }
    return { only, not_ };
}

void writeTraitsJson(Sink out, const TraitsReport& report)
{
    JsonWriter json;
    json.beginObject().key("units").integer(report.units).key("records").integer(report.records).key("skipped").beginObject();
    for (const auto& [reason, count] : report.skipped)
        json.key(reason).integer(count);
    json.endObject().key("findings").beginArray();
    for (const Finding& finding : report.findings) {
        json.beginObject().key("kind").string(finding.kind).key("record").string(finding.record);
        writeLocation(json, finding.where);
        json.key("detail").string(finding.detail).key("causes").beginArray();
        for (const Cause& cause : finding.causes) {
            json.beginObject().key("kind").string(cause.kind).key("name").string(cause.name);
            writeLocation(json, cause.where);
            json.key("detail").string(cause.detail).endObject();
        }
        json.endArray().endObject();
    }
    json.endArray().key("classes").beginArray();
    for (const MergedRecord* record : report.classes) {
        const RecordInfo& info = *record->info;
        const TypeProbe& probe = record->variants.front().first;
        json.beginObject().key("name").string(info.name).key("kind").string(info.kind);
        writeLocation(json, info.where);
        json.key("traits").beginObject();
        for (std::size_t t = 0; t < traitNames.size(); ++t)
            json.key(traitNames[t]).boolean(probe.traits[t]);
        json.endObject()
            .key("moveConstructs")
            .string(selectionName(probe.construct))
            .key("moveAssigns")
            .string(selectionName(probe.assign))
            .key("defaultConstructor")
            .string(info.defaultConstructor)
            .key("indeterminateFields")
            .beginArray();
        if (info.defaultConstructor == "implicit" || info.defaultConstructor == "defaulted") {
            for (const IndeterminateField& field : info.indeterminate)
                json.string(field.path);
        }
        json.endArray();
        if (info.defaultConstructor == "user-provided" && record->body != nullptr && !record->body->delegating) {
            auto [only, not_] = constructorLists(*record);
            json.key("initializedOnlyByConstructor").beginArray();
            for (const std::string& field : only)
                json.string(field);
            json.endArray().key("notInitializedByConstructor").beginArray();
            for (const std::string& field : not_)
                json.string(field);
            json.endArray();
        }
        json.endObject();
    }
    json.endArray().key("summary").beginObject();
    for (std::string_view kind : findingKinds) {
        json.key(kind).integer(static_cast<std::size_t>(std::count_if(
            report.findings.begin(), report.findings.end(), [&](const Finding& f) { return f.kind == kind; })));
    }
    json.endObject().endObject();
    say(out, json.text() + "\n");
}

void writeTraitsText(Sink out, const TraitsReport& report)
{
    std::string text;
    for (const Finding& finding : report.findings) {
        text += locationText(finding.where) + ": " + finding.kind + ": " + finding.record + ": " + finding.detail + "\n";
        for (const Cause& cause : finding.causes)
            text += "  " + locationText(cause.where) + ": " + cause.kind + " " + cause.name + ": " + cause.detail + "\n";
    }
    for (const MergedRecord* record : report.classes) {
        const RecordInfo& info = *record->info;
        const TypeProbe& probe = record->variants.front().first;
        text += locationText(info.where) + ": " + info.kind + " " + info.name + "\n  traits:";
        for (std::size_t t = 0; t < traitNames.size(); ++t) {
            if (probe.traits[t])
                text += " " + std::string(traitNames[t]);
        }
        text += "\n  moveConstructs " + std::string(selectionName(probe.construct)) + ", moveAssigns " +
                std::string(selectionName(probe.assign)) + ", default constructor " + info.defaultConstructor + "\n";
        if (info.defaultConstructor == "implicit" || info.defaultConstructor == "defaulted") {
            std::string fields;
            for (const IndeterminateField& field : info.indeterminate)
                fields += " " + field.path;
            if (!fields.empty())
                text += "  indeterminate after default-initialization:" + fields + "\n";
        }
        auto [only, not_] = constructorLists(*record);
        auto list = [](const std::vector<std::string>& names) {
            std::string joined;
            for (const std::string& name : names)
                joined += " " + name;
            return joined;
        };
        if (!only.empty())
            text += "  initialized only by the default constructor:" + list(only) + "\n";
        if (!not_.empty())
            text += "  not initialized by the default constructor:" + list(not_) + "\n";
    }
    std::string summary = "forge traits: " + std::to_string(report.units) + " unit" + (report.units == 1 ? "" : "s") + ", " +
                          std::to_string(report.records) + " record" + (report.records == 1 ? "" : "s") + ", " +
                          std::to_string(report.findings.size()) + " finding" + (report.findings.size() == 1 ? "" : "s");
    for (const auto& [reason, count] : report.skipped)
        summary += ", " + std::to_string(count) + " skipped " + reason;
    text += summary + "\n";
    say(out, text);
}

int traitsFailure(Sink err, std::string_view message)
{
    std::string output = "forge traits: ";
    for (std::size_t i = 0; i < message.size(); ++i) {
        output += message[i];
        if (message[i] == '\n' && i + 1 < message.size())
            output += "forge traits: ";
    }
    say(err, output + "\n");
    return 2;
}

std::string traitDifferences(const TypeProbe& a, const TypeProbe& b)
{
    std::string text;
    auto add = [&](std::string_view name, std::string_view x, std::string_view y) {
        text += (text.empty() ? "" : ", ") + std::string(name) + " " + std::string(x) + " vs " + std::string(y);
    };
    if (a.nameable != b.nameable)
        add("nameable", a.nameable ? "1" : "0", b.nameable ? "1" : "0");
    for (std::size_t t = 0; t < traitNames.size(); ++t) {
        if (a.traits[t] != b.traits[t])
            add(traitNames[t], a.traits[t] ? "1" : "0", b.traits[t] ? "1" : "0");
    }
    if (a.construct != b.construct)
        add("moveConstructs", selectionName(a.construct), selectionName(b.construct));
    if (a.assign != b.assign)
        add("moveAssigns", selectionName(a.assign), selectionName(b.assign));
    return text;
}

} // namespace

int traitsCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto parsed = parseTraitsArgs(args);
    if (!parsed)
        return traitsFailure(err, parsed.error());
    const TraitsOptions& opts = *parsed;
    if (opts.help) {
        sayHelp(out, traitsHelp());
        return 0;
    }

    auto setup = prepareLibClangCommand(opts.targets, opts.jobs, "forge traits", err,
                                        LibClangProgressTiming::afterLoad);
    if (!setup)
        return traitsFailure(err, setup.error());

    const std::size_t total = setup->units.size();
    const auto started = std::chrono::steady_clock::now();
    CachedUnitResults<UnitTraits> run;
    if (total > 0) {
        auto cache = openResultCache(*setup, "traits", args, traitsValuedOptions, traitsUnkeyedOptions, opts.targets.paths);
        if (!cache)
            return traitsFailure(err, cache.error());
        run = runCachedLibClangUnits<UnitTraits>(
            *setup, **cache, "forge traits", err,
            [&](const LibClangApi& lib, CXIndex index, std::size_t i, UnitReads& reads) -> std::expected<UnitTraits, std::string> {
                UnitTraits unit = analyzeUnit(lib, index, *setup->units[i], setup->position.root, opts.includeAll, reads);
                if (!unit.error.empty())
                    return std::unexpected(std::move(unit.error));
                return unit;
            },
            writeUnitTraits, [](const JsonValue& stored, std::size_t) { return readUnitTraits(stored); },
            [&](std::size_t doneCount, std::size_t i, bool cached, const std::expected<UnitTraits, std::string>& unit) {
                char timing[96] = "";
                if (unit && !cached)
                    std::snprintf(timing, sizeof timing, " (pass 1 %.2f s, pass 2 %.2f s)", unit->pass1Seconds, unit->pass2Seconds);
                say(err, "forge traits: [" + std::to_string(doneCount) + "/" + std::to_string(total) + "] " + setup->units[i]->file +
                             (!unit ? " (failed)" : unit->isC ? " (C, skipped)"
                                                              : timing) +
                             (cached ? " (from the cache)" : "") +
                             "\n");
            });
    }

    TraitsReport report;
    std::size_t cached = 0;
    for (std::string_view reason : { "cUnits", "template", "local", "unnamed", "unnameable", "unnameableMemberTypes", "unnameableSites" })
        report.skipped[std::string(reason)] = 0;
    double pass1 = 0, pass2 = 0;
    std::map<std::string, std::set<std::string>> skippedIds;
    std::map<std::string, MergedRecord> merged;
    std::map<std::string, std::vector<CursorLocation>> defaultInits;
    std::map<std::string, const ConstructorBody*> bodies;
    struct MoveCall {
        const Site* site;
        std::size_t unit;
    };
    std::map<std::tuple<std::string, unsigned, unsigned, bool>, MoveCall> moveCalls;
    for (std::size_t u = 0; u < total; ++u) {
        if (!run.results[u])
            return traitsFailure(err, setup->units[u]->file + ": " + run.results[u].error());
        const UnitTraits& unit = *run.results[u];
        if (unit.isC) {
            ++report.skipped["cUnits"];
            continue;
        }
        ++report.units;
        cached += run.fromCache[u];
        pass1 += unit.pass1Seconds;
        pass2 += unit.pass2Seconds;
        for (const auto& [reason, ids] : unit.skipped)
            skippedIds[reason].insert(ids.begin(), ids.end());
        for (const RecordInfo& record : unit.records) {
            const TypeProbe& probe = unit.probes.at(record.key);
            MergedRecord& entry = merged[record.usr];
            if (entry.info == nullptr) {
                entry.info = &record;
                entry.unit = u;
            }
            auto variant = std::find_if(entry.variants.begin(), entry.variants.end(), [&](const auto& v) { return v.first == probe; });
            if (variant == entry.variants.end())
                entry.variants.push_back({ probe, { setup->units[u]->file } });
            else
                variant->second.push_back(setup->units[u]->file);
        }
        for (const auto& [usr, body] : unit.constructorBodies)
            bodies.emplace(usr, &body);
        for (const Site& site : unit.defaultInits)
            defaultInits[site.usr].push_back(site.where);
        for (const Site& site : unit.moveCalls)
            moveCalls.emplace(std::make_tuple(site.where.file, site.where.line, site.where.column, site.assignment), MoveCall{ &site, u });
    }
    for (const auto& [reason, ids] : skippedIds)
        report.skipped[reason] += ids.size();

    std::vector<RecordEvaluator> evaluators;
    evaluators.reserve(total);
    for (const auto& unit : run.results)
        evaluators.emplace_back(*unit);

    std::set<std::string> unmatched(opts.classes.begin(), opts.classes.end());
    std::set<std::string> unnameableMembers;
    for (auto& [usr, record] : merged) {
        const RecordInfo& info = *record.info;
        if (auto body = bodies.find(usr); body != bodies.end())
            record.body = body->second;
        if (!record.variants.front().first.nameable && record.variants.size() == 1) {
            ++report.skipped["unnameable"];
            continue;
        }
        ++report.records;
        unmatched.erase(info.name);
        if (opts.allRecords || std::find(opts.classes.begin(), opts.classes.end(), info.name) != opts.classes.end())
            report.classes.push_back(&record);
        for (const Member& member : info.members) {
            if (!member.key.empty() && evaluators[record.unit].probe(member.key) == nullptr)
                unnameableMembers.insert(member.key);
        }
        if (record.variants.size() > 1) {
            Finding finding{ "inconsistent", info.name, "units disagree: " + traitDifferences(record.variants[0].first, record.variants[1].first), info.where, {} };
            for (std::size_t v = 0; v < record.variants.size(); ++v) {
                const TypeProbe& other = record.variants[v == 0 ? 1 : 0].first;
                for (const std::string& file : record.variants[v].second)
                    finding.causes.push_back({ "unit", file, "this unit vs another: " + traitDifferences(record.variants[v].first, other), { file, 0, 0 } });
            }
            report.findings.push_back(std::move(finding));
            continue;
        }
        const RecordEvaluator& evaluator = evaluators[record.unit];
        for (bool assignment : { false, true }) {
            std::vector<Cause> causes = evaluator.moveCopies(info, assignment);
            if (causes.empty())
                continue;
            const TypeProbe& probe = record.variants.front().first;
            const bool whole = (assignment ? probe.assign : probe.construct) == Selection::copy;
            std::string detail = assignment ? (whole ? "T& = T&& selects the copy assignment"
                                                     : "the implicit or defaulted move assignment copies a base or field")
                                            : (whole ? "T(T&&) selects the copy constructor"
                                                     : "the implicit or defaulted move constructor copies a base or field");
            report.findings.push_back({ assignment ? "move-assign-copies" : "move-copies", info.name, detail, info.where, causes });
        }
        if (std::vector<Cause> causes = evaluator.moveNotNoexcept(info); !causes.empty()) {
            report.findings.push_back({ "move-not-noexcept", info.name,
                                        "T(T&&) selects a move constructor that is not noexcept while T is copyable, "
                                        "so std::vector<T> reallocation copies",
                                        info.where, causes });
        }
        auto sites = defaultInits.find(usr);
        if ((info.defaultConstructor == "implicit" || info.defaultConstructor == "defaulted") && !info.indeterminate.empty() &&
            sites != defaultInits.end()) {
            Finding finding{ "indeterminate", info.name, "default-initialization leaves " + std::to_string(info.indeterminate.size()) + " field" + (info.indeterminate.size() == 1 ? "" : "s") + " indeterminate", info.where, {} };
            for (const IndeterminateField& field : info.indeterminate)
                finding.causes.push_back({ "field", field.path, "no initializer", field.where });
            std::vector<CursorLocation>& locations = sites->second;
            std::sort(locations.begin(), locations.end(), locationLess);
            locations.erase(std::unique(locations.begin(), locations.end(),
                                        [](const CursorLocation& a, const CursorLocation& b) {
                                            return !locationLess(a, b) && !locationLess(b, a);
                                        }),
                            locations.end());
            for (const CursorLocation& site : locations)
                finding.causes.push_back({ "site", info.name, "default-initialized here", site });
            report.findings.push_back(std::move(finding));
        }
    }
    for (const std::string& name : unmatched)
        return traitsFailure(err, "--class " + name + ": no analyzed record has that qualified name");
    report.skipped["unnameableMemberTypes"] = unnameableMembers.size();

    for (const auto& [where, call] : moveCalls) {
        const Site& site = *call.site;
        const TypeProbe* probe = evaluators[call.unit].probe(site.key);
        if (probe == nullptr) {
            ++report.skipped["unnameableSites"];
            continue;
        }
        if (probe->traits[triviallyCopyable])
            continue;
        Finding finding{ "move-call-copies", site.key, std::string("the ") + (site.assignment ? "assignment" : "construction") + " from std::move(...) selects the copy " + (site.assignment ? "assignment" : "constructor"), site.where, {} };
        if (auto record = merged.find(site.usr); record != merged.end() && record->second.variants.size() == 1) {
            finding.record = record->second.info->name;
            finding.causes = evaluators[record->second.unit].moveCopies(*record->second.info, site.assignment);
        }
        report.findings.push_back(std::move(finding));
    }
    std::sort(report.findings.begin(), report.findings.end(), [](const Finding& a, const Finding& b) {
        return std::tie(a.where.file, a.where.line, a.where.column, a.kind, a.record) <
               std::tie(b.where.file, b.where.line, b.where.column, b.kind, b.record);
    });
    std::sort(report.classes.begin(), report.classes.end(), [](const MergedRecord* a, const MergedRecord* b) {
        return std::tie(a->info->where.file, a->info->where.line, a->info->name) <
               std::tie(b->info->where.file, b->info->where.line, b->info->name);
    });

    opts.text ? writeTraitsText(out, report) : writeTraitsJson(out, report);
    char timing[160];
    std::snprintf(timing, sizeof timing, "; pass 1 %.2f s, pass 2 %.2f s summed over units, %.2f s wall\n", pass1, pass2,
                  std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    say(err, "forge traits: " + std::to_string(report.units) + " unit" + (report.units == 1 ? "" : "s") + " (" + std::to_string(cached) +
                 " from the cache), " + std::to_string(report.records) + " record" + (report.records == 1 ? "" : "s") + ", " +
                 std::to_string(report.findings.size()) + " finding" + (report.findings.size() == 1 ? "" : "s") + timing);
    return 0;
}
