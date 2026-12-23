// forge traps: focused libclang audit for noexcept->terminate, polymorphic object slicing, dangling
// std::string_view/std::span views, lossy API-boundary implicit narrowing, run-to-run
// nondeterminism, std::vector<bool>, heap allocation inside loops, and heap objects that could live
// on the stack.
#include "forge.h"

#include "libclang.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef FORGE_TESTS
#include <filesystem>
#include <fstream>
#endif

namespace {

enum class TrapKind : std::uint8_t {
    noexceptThrow,
    objectSlicing,
    danglingView,
    boundaryNarrowing,
    nondeterminism,
    vectorBool,
    heapInLoop,
    needlessHeap,
};

constexpr std::array<std::string_view, 8> trapKindNames = {
    "noexcept-throw",
    "object-slicing",
    "dangling-view",
    "boundary-narrowing",
    "nondeterminism",
    "vector-bool",
    "heap-in-loop",
    "needless-heap",
};

std::optional<TrapKind> parseTrapKind(std::string_view name)
{
    for (std::size_t i = 0; i < trapKindNames.size(); ++i) {
        if (trapKindNames[i] == name)
            return static_cast<TrapKind>(i);
    }
    return std::nullopt;
}

struct TrapsOptions {
    CompileTargets targets;
    std::array<bool, trapKindNames.size()> enabled = { true, true, true, true, true, true, true, true };
    bool hasExplicitChecks = false;
    bool includeAll = false;
    bool text = false;
    bool help = false;
    std::size_t jobs = 0;
};

std::string trapsHelp()
{
    return "usage: forge traps [--changed | --base <rev> | --all | <path>...]\n"
           "                   [--check <kind>]... [--include-all] [-j|--jobs <N>] [--text]\n"
           "\n"
           "Audit C++ translation units with libclang " +
           std::string(clangFormatVersion) +
           " for high-bug-rate footguns:\n"
           "  noexcept-throw      noexcept functions calling potentially-throwing callees\n"
           "                      or throwing\n"
           "  object-slicing      pass/assign/return-by-value slicing of polymorphic\n"
           "                      derived objects\n"
           "  dangling-view       std::string_view / std::span bound to temporaries or\n"
           "                      locals across returns, struct/class members, or immediate\n"
           "                      temporary init\n"
           "  boundary-narrowing  lossy implicit conversions (e.g. size_t->int,\n"
           "                      double->float, pointer->bool) at call, return, or\n"
           "                      struct-init boundaries\n"
           "  nondeterminism      results that vary run to run or between standard\n"
           "                      libraries: sorting pointers by address, iterating\n"
           "                      unordered or pointer-keyed containers, floating-point\n"
           "                      atomic updates (std::atomic, OpenMP), std::reduce on\n"
           "                      floating-point values\n"
           "  vector-bool         std::vector<bool> objects, parameters, fields and\n"
           "                      return types\n"
           "  heap-in-loop        new, malloc-family and make_unique/make_shared calls, and\n"
           "                      std::vector/std::string locals constructed, inside\n"
           "                      loop bodies\n"
           "  needless-heap       a local owning a small heap object (new,\n"
           "                      make_unique/make_shared, a fixed-size std::vector) that\n"
           "                      never leaves the function\n" +
           std::string(codeLoadsHelp) +
           "\n"
           "  --changed           Analyze units changed from HEAD plus untracked units\n"
           "                      (default).\n"
           "  --base <rev>        Analyze units changed between the merge base and HEAD.\n"
           "  --all               Analyze all units in compile_commands.json.\n"
           "  <path>...           Analyze specific source files relative to the working\n"
           "                      directory.\n"
           "  --check <kind>      Enable only the named check kind (repeatable).\n"
           "  --include-all       Include findings in all non-system headers (default:\n"
           "                      repo root only).\n"
           "  -j, --jobs <N>      Parse worker count (default: available hardware threads).\n"
           "  --compile-commands <p>\n"
           "                      Explicit compile_commands.json path or build directory.\n"
           "  --text              Show a human-readable report instead of compact JSON.\n"
           "  -h, --help          Show this help.\n"
           "\n"
           "Needs compile_commands.json at the repository root (or working directory\n"
           "outside Git) and libclang " +
           std::string(clangFormatVersion) +
           " in the toolchain cache (bash\n"
           "toolkit/fetchLlvm.sh).\n"
           "A unit that fails to parse is named on stderr and in JSON `failed`; the rest\n"
           "still run.\n"
           "Edits no source file. Exit 0 when clean, 1 when findings exist, 2 for\n"
           "invalid input or any failed unit.\n"
           "\n" +
           resultCacheHelp("traps", "--check, --include-all");
}

std::expected<TrapsOptions, std::string> parseTrapsArgs(std::span<const std::string_view> args)
{
    TrapsOptions opts;
    for (std::string_view arg : args) {
        if (arg == "-h" || arg == "--help") {
            opts.help = true;
            return opts;
        }
    }
    auto enableCheck = [&](std::string_view name) -> std::expected<void, std::string> {
        auto kind = parseTrapKind(name);
        if (!kind) {
            std::string expected;
            for (std::string_view known : trapKindNames)
                expected += (expected.empty() ? "" : ", ") + std::string(known);
            return std::unexpected("unknown check '" + std::string(name) + "' (expected one of " + expected + ")");
        }
        if (!opts.hasExplicitChecks) {
            opts.enabled.fill(false);
            opts.hasExplicitChecks = true;
        }
        opts.enabled[static_cast<std::size_t>(*kind)] = true;
        return {};
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (arg == "--changed") {
            opts.targets.changed = true;
        } else if (arg == "--all") {
            opts.targets.all = true;
        } else if (arg == "--include-all") {
            opts.includeAll = true;
        } else if (arg == "--text") {
            opts.text = true;
        } else if (arg == "--base") {
            if (opts.targets.base || i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--base requires exactly one local revision");
            opts.targets.base = args[++i];
        } else if (arg == "--check") {
            if (i + 1 >= args.size() || args[i + 1].empty() || args[i + 1].starts_with('-'))
                return std::unexpected("--check requires a check name");
            if (auto ok = enableCheck(args[++i]); !ok)
                return std::unexpected(ok.error());
        } else if (arg.starts_with("--check=")) {
            if (auto ok = enableCheck(arg.substr(8)); !ok)
                return std::unexpected(ok.error());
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

struct TrapFinding {
    std::string kind;
    CursorLocation where;
    std::string context;
    std::string detail;
};

struct UnitTraps {
    bool isC = false;
    std::string error;
    std::vector<TrapFinding> findings;
};

bool isFunctionLike(CXCursorKind kind)
{
    return kind == CXCursor_FunctionDecl || kind == CXCursor_CXXMethod || kind == CXCursor_Constructor ||
           kind == CXCursor_Destructor || kind == CXCursor_ConversionFunction;
}

bool isTemplateDecl(CXCursorKind kind)
{
    return kind == CXCursor_ClassTemplate || kind == CXCursor_ClassTemplatePartialSpecialization ||
           kind == CXCursor_FunctionTemplate;
}

bool isExplicitCastKind(CXCursorKind kind)
{
    return kind == CXCursor_CXXStaticCastExpr || kind == CXCursor_CXXDynamicCastExpr ||
           kind == CXCursor_CXXReinterpretCastExpr || kind == CXCursor_CXXConstCastExpr ||
           kind == CXCursor_CStyleCastExpr || kind == CXCursor_CXXFunctionalCastExpr;
}

std::vector<CXCursor> directChildren(const LibClangApi& lib, CXCursor cursor)
{
    std::vector<CXCursor> out;
    visitCursorChildren(lib, cursor, [&](CXCursor child) {
        out.push_back(child);
        return CXChildVisit_Continue;
    });
    return out;
}

// Strips compiler-generated UnexposedExpr and ParenExpr wrappers around an expression without
// stripping explicit casts or calls.
CXCursor unwrapImplicit(const LibClangApi& lib, CXCursor expr)
{
    while (!lib.clang_Cursor_isNull(expr)) {
        CXCursorKind k = lib.clang_getCursorKind(expr);
        if (k != CXCursor_UnexposedExpr && k != CXCursor_ParenExpr)
            break;
        CXCursor firstChild = lib.clang_getNullCursor();
        visitCursorChildren(lib, expr, [&](CXCursor child) {
            firstChild = child;
            return CXChildVisit_Break;
        });
        if (lib.clang_Cursor_isNull(firstChild))
            break;
        expr = firstChild;
    }
    return expr;
}

CXType canonicalValueType(const LibClangApi& lib, CXType t)
{
    // libclang 23.1.1 dereferences a null type in clang_getNonReferenceType when given an invalid
    // type (seen as a crash on a template argument of a non-template range type).
    if (t.kind == CXType_Invalid)
        return t;
    t = lib.clang_getNonReferenceType(t);
    t = lib.clang_getCanonicalType(t);
    return lib.clang_getUnqualifiedType(t);
}

std::string logicalQualifiedName(const LibClangApi& lib, CXCursor cursor)
{
    std::vector<std::string> parts;
    for (CXCursor cur = cursor; !lib.clang_Cursor_isNull(cur); cur = lib.clang_getCursorSemanticParent(cur)) {
        CXCursorKind k = lib.clang_getCursorKind(cur);
        if (k == CXCursor_TranslationUnit || k == CXCursor_LinkageSpec)
            break;
        if (lib.clang_Cursor_isInlineNamespace(cur) != 0)
            continue;
        std::string s = takeCxString(lib, lib.clang_getCursorSpelling(cur));
        if (!s.empty())
            parts.push_back(std::move(s));
    }
    std::reverse(parts.begin(), parts.end());
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0)
            out += "::";
        out += parts[i];
    }
    return out;
}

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

class UnitTrapAnalyzer
{
public:
    UnitTrapAnalyzer(const LibClangApi& lib, CXTranslationUnit tu, std::string_view root, const TrapsOptions& opts)
        : lib_(lib), tu_(tu), root_(root), opts_(opts)
    {
    }
    UnitTrapAnalyzer(const UnitTrapAnalyzer&) = delete;
    UnitTrapAnalyzer& operator=(const UnitTrapAnalyzer&) = delete;

    std::vector<TrapFinding> run()
    {
        walkTopLevel(lib_.clang_getTranslationUnitCursor(tu_));
        return std::move(findings_);
    }

private:
    const LibClangApi& lib_;
    CXTranslationUnit tu_;
    std::string root_;
    const TrapsOptions& opts_;
    std::vector<TrapFinding> findings_;
    std::unordered_map<std::string, bool> polymorphicCache_;
    std::unordered_map<std::string, bool> viewTypeCache_;

    bool enabled(TrapKind kind) const { return opts_.enabled[static_cast<std::size_t>(kind)]; }

    std::optional<std::string> inScopeFile(CXCursor cursor) const
    {
        return scopedFilePath(lib_, lib_.clang_getCursorLocation(cursor), root_, opts_.includeAll);
    }

    CursorLocation locOf(CXCursor cursor) const
    {
        return expansionLocation(lib_, lib_.clang_getCursorLocation(cursor), root_);
    }

    void addFinding(TrapKind kind, CXCursor at, std::string context, std::string detail)
    {
        CXSourceLocation loc = lib_.clang_getCursorLocation(at);
        if (!scopedFilePath(lib_, loc, root_, opts_.includeAll))
            return;
        CursorLocation where = expansionLocation(lib_, loc, root_);
        if (where.file.empty())
            return;
        findings_.push_back({ std::string(trapKindNames[static_cast<std::size_t>(kind)]), std::move(where),
                              std::move(context), std::move(detail) });
    }

    bool isExternC(CXCursor decl)
    {
        if (lib_.clang_getCursorKind(decl) != CXCursor_FunctionDecl)
            return false;
        std::string usr = takeCxString(lib_, lib_.clang_getCursorUSR(lib_.clang_getCanonicalCursor(decl)));
        if (auto at = usr.find("@F@"); at != std::string::npos)
            return usr.find('#', at) == std::string::npos;
        return false;
    }

    int resolvedExceptionSpec(CXCursor fn) const
    {
        int exc = lib_.clang_getCursorExceptionSpecificationType(fn);
        if (exc == CXCursor_ExceptionSpecificationKind_ComputedNoexcept) {
            CXType canon = lib_.clang_getCanonicalType(lib_.clang_getCursorType(fn));
            exc = lib_.clang_getExceptionSpecificationType(canon);
        }
        return exc;
    }

    bool isNonThrowingSpec(int exc) const
    {
        return exc == CXCursor_ExceptionSpecificationKind_BasicNoexcept ||
               exc == CXCursor_ExceptionSpecificationKind_DynamicNone;
    }

    bool isThrowingSpec(int exc) const
    {
        return exc == CXCursor_ExceptionSpecificationKind_None || exc == CXCursor_ExceptionSpecificationKind_Dynamic ||
               exc == CXCursor_ExceptionSpecificationKind_MSAny;
    }

    bool isPolymorphicRecord(CXCursor recordDecl)
    {
        recordDecl = lib_.clang_getCanonicalCursor(recordDecl);
        if (lib_.clang_Cursor_isNull(recordDecl))
            return false;
        std::string usr = takeCxString(lib_, lib_.clang_getCursorUSR(recordDecl));
        if (!usr.empty()) {
            if (auto it = polymorphicCache_.find(usr); it != polymorphicCache_.end())
                return it->second;
        }
        if (!usr.empty())
            polymorphicCache_[usr] = false;

        bool poly = lib_.clang_CXXRecord_isAbstract(recordDecl) != 0;
        if (!poly) {
            CXCursor def = lib_.clang_getCursorDefinition(recordDecl);
            CXCursor target = lib_.clang_Cursor_isNull(def) ? recordDecl : def;
            visitCursorChildren(lib_, target, [&](CXCursor child) {
                CXCursorKind ck = lib_.clang_getCursorKind(child);
                if ((ck == CXCursor_CXXMethod || ck == CXCursor_Destructor) &&
                    lib_.clang_CXXMethod_isVirtual(child) != 0) {
                    poly = true;
                    return CXChildVisit_Break;
                }
                if (ck == CXCursor_CXXBaseSpecifier) {
                    if (lib_.clang_isVirtualBase(child) != 0) {
                        poly = true;
                        return CXChildVisit_Break;
                    }
                    CXType bt = lib_.clang_getCanonicalType(lib_.clang_getCursorType(child));
                    if (bt.kind == CXType_Record && isPolymorphicRecord(lib_.clang_getTypeDeclaration(bt))) {
                        poly = true;
                        return CXChildVisit_Break;
                    }
                }
                return CXChildVisit_Continue;
            });
        }
        if (!usr.empty())
            polymorphicCache_[usr] = poly;
        return poly;
    }

    bool isViewType(CXType t)
    {
        CXType ct = canonicalValueType(lib_, t);
        if (ct.kind != CXType_Record)
            return false;
        CXCursor decl = lib_.clang_getCanonicalCursor(lib_.clang_getTypeDeclaration(ct));
        if (lib_.clang_Cursor_isNull(decl))
            return false;
        std::string usr = takeCxString(lib_, lib_.clang_getCursorUSR(decl));
        if (!usr.empty()) {
            if (auto it = viewTypeCache_.find(usr); it != viewTypeCache_.end())
                return it->second;
        }
        std::string qname = logicalQualifiedName(lib_, decl);
        bool isView = qname == "std::basic_string_view" || qname == "std::span";
        if (!usr.empty())
            viewTypeCache_.emplace(std::move(usr), isView);
        return isView;
    }

    enum class ViewSource : std::uint8_t { safe,
                                           temporary,
                                           localVar,
                                           byValueParam };

    static std::string_view viewSourceLabel(ViewSource s)
    {
        switch (s) {
        case ViewSource::temporary:    return "temporary";
        case ViewSource::localVar:     return "local variable";
        case ViewSource::byValueParam: return "by-value parameter";
        default:                       return "safe";
        }
    }

    ViewSource classifyViewSource(CXCursor expr, CXCursor enclosingFn, int depth = 0)
    {
        if (depth > 16 || lib_.clang_Cursor_isNull(expr))
            return ViewSource::safe;
        expr = unwrapImplicit(lib_, expr);
        if (lib_.clang_Cursor_isNull(expr))
            return ViewSource::safe;

        CXCursorKind k = lib_.clang_getCursorKind(expr);
        if (k == CXCursor_StringLiteral)
            return ViewSource::safe;

        if (k == CXCursor_InitListExpr)
            return ViewSource::temporary;

        if (k == CXCursor_CXXFunctionalCastExpr) {
            auto children = directChildren(lib_, expr);
            for (CXCursor ch : children) {
                CXCursorKind ck = lib_.clang_getCursorKind(ch);
                if (ck != CXCursor_TypeRef && ck != CXCursor_NamespaceRef && ck != CXCursor_TemplateRef)
                    return classifyViewSource(ch, enclosingFn, depth + 1);
            }
            return ViewSource::safe;
        }

        if (k == CXCursor_CallExpr) {
            CXCursor callee = lib_.clang_getCursorReferenced(expr);
            CXCursorKind ck = lib_.clang_getCursorKind(callee);
            std::string calleeName = takeCxString(lib_, lib_.clang_getCursorSpelling(callee));
            CXType exprType = lib_.clang_getCursorType(expr);

            if (ck == CXCursor_ConversionFunction && isViewType(exprType)) {
                auto children = directChildren(lib_, expr);
                if (!children.empty() && lib_.clang_getCursorKind(children[0]) == CXCursor_MemberRefExpr) {
                    auto mch = directChildren(lib_, children[0]);
                    if (!mch.empty())
                        return classifyViewSource(mch[0], enclosingFn, depth + 1);
                }
                return ViewSource::safe;
            }

            if (ck == CXCursor_Constructor && isViewType(exprType)) {
                int argc = lib_.clang_Cursor_getNumArguments(expr);
                if (argc <= 0)
                    return ViewSource::safe;
                return classifyViewSource(lib_.clang_Cursor_getArgument(expr, 0), enclosingFn, depth + 1);
            }

            if (ck == CXCursor_CXXMethod && isViewType(exprType)) {
                CXCursor owner = lib_.clang_getCursorSemanticParent(callee);
                if (isViewType(lib_.clang_getCursorType(owner)) &&
                    (calleeName == "substr" || calleeName == "subspan" || calleeName == "first" ||
                     calleeName == "last")) {
                    auto children = directChildren(lib_, expr);
                    if (!children.empty() && lib_.clang_getCursorKind(children[0]) == CXCursor_MemberRefExpr) {
                        auto mch = directChildren(lib_, children[0]);
                        if (!mch.empty())
                            return classifyViewSource(mch[0], enclosingFn, depth + 1);
                    }
                }
                return ViewSource::safe;
            }

            if (isViewType(exprType))
                return ViewSource::safe;
            if (!lib_.clang_Cursor_isNull(callee)) {
                CXType retType = lib_.clang_getCanonicalType(lib_.clang_getResultType(lib_.clang_getCursorType(callee)));
                if (retType.kind == CXType_LValueReference)
                    return ViewSource::safe;
            }
            if (canonicalValueType(lib_, exprType).kind == CXType_Record)
                return ViewSource::temporary;
            return ViewSource::safe;
        }

        if (k == CXCursor_DeclRefExpr) {
            CXCursor ref = lib_.clang_getCanonicalCursor(lib_.clang_getCursorReferenced(expr));
            CXCursorKind rk = lib_.clang_getCursorKind(ref);
            CXType rt = lib_.clang_getCursorType(ref);
            if (rt.kind == CXType_LValueReference || rt.kind == CXType_Pointer || isViewType(rt))
                return ViewSource::safe;

            if (rk == CXCursor_ParmDecl)
                return ViewSource::byValueParam;

            if (rk == CXCursor_VarDecl) {
                CX_StorageClass sc = lib_.clang_Cursor_getStorageClass(ref);
                if (sc == CX_SC_Static || sc == CX_SC_Extern || lib_.clang_getCursorTLSKind(ref) != CXTLS_None)
                    return ViewSource::safe;
                if (!lib_.clang_Cursor_isNull(enclosingFn)) {
                    CXCursor parent = lib_.clang_getCursorSemanticParent(ref);
                    if (lib_.clang_equalCursors(lib_.clang_getCanonicalCursor(parent),
                                                lib_.clang_getCanonicalCursor(enclosingFn)) != 0)
                        return ViewSource::localVar;
                }
            }
        }
        return ViewSource::safe;
    }

    // --- Boundary Narrowing Helpers ---

    struct IntInfo {
        bool valid = false;
        bool isBool = false;
        bool isSigned = false;
        unsigned bits = 0;
    };

    IntInfo classifyScalarInt(CXType canon) const
    {
        IntInfo info;
        switch (canon.kind) {
        case CXType_Bool:
            info.valid = true;
            info.isBool = true;
            info.bits = 1;
            return info;
        case CXType_Char_S:
        case CXType_SChar:
        case CXType_Short:
        case CXType_Int:
        case CXType_Long:
        case CXType_LongLong:
        case CXType_Int128:
            info.isSigned = true;
            break;
        case CXType_Char_U:
        case CXType_UChar:
        case CXType_Char16:
        case CXType_Char32:
        case CXType_WChar:
        case CXType_UShort:
        case CXType_UInt:
        case CXType_ULong:
        case CXType_ULongLong:
        case CXType_UInt128:
            info.isSigned = false;
            break;
        default:
            return info;
        }
        long long bytes = lib_.clang_Type_getSizeOf(canon);
        if (bytes <= 0 || bytes > 16)
            return info;
        info.valid = true;
        info.bits = static_cast<unsigned>(bytes * 8);
        return info;
    }

    static bool isFloatKind(CXTypeKind k)
    {
        return k == CXType_Float || k == CXType_Double || k == CXType_LongDouble;
    }

    static int floatRank(CXTypeKind k)
    {
        switch (k) {
        case CXType_Float:      return 1;
        case CXType_Double:     return 2;
        case CXType_LongDouble: return 3;
        default:                return 0;
        }
    }

    bool evalIntFitsTarget(CXCursor expr, const IntInfo& dst) const
    {
        CXEvalResult ev = lib_.clang_Cursor_Evaluate(expr);
        if (ev == nullptr)
            return false;
        bool evaluated = false;
        bool fits = false;
        if (lib_.clang_EvalResult_getKind(ev) == CXEval_Int) {
            evaluated = true;
            bool srcUnsigned = lib_.clang_EvalResult_isUnsignedInt(ev) != 0;
            long long sval = lib_.clang_EvalResult_getAsLongLong(ev);
            std::uint64_t uval = static_cast<std::uint64_t>(sval);

            if (dst.isBool) {
                fits = srcUnsigned ? (uval <= 1ULL) : (sval == 0 || sval == 1);
            } else if (dst.bits >= 64) {
                if (dst.isSigned)
                    fits = !srcUnsigned || uval <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
                else
                    fits = srcUnsigned || sval >= 0;
            } else {
                if (dst.isSigned) {
                    const std::uint64_t highBit = 1ULL << (dst.bits - 1);
                    const std::int64_t minV = -static_cast<std::int64_t>(highBit);
                    const std::int64_t maxV = static_cast<std::int64_t>(highBit - 1ULL);
                    fits = srcUnsigned ? (uval <= static_cast<std::uint64_t>(maxV)) : (sval >= minV && sval <= maxV);
                } else {
                    std::uint64_t maxV = (1ULL << dst.bits) - 1ULL;
                    fits = srcUnsigned ? (uval <= maxV) : (sval >= 0 && static_cast<std::uint64_t>(sval) <= maxV);
                }
            }
        }
        lib_.clang_EvalResult_dispose(ev);
        return evaluated && fits;
    }

    bool evalFloatFitsTarget(CXCursor expr, CXTypeKind dstKind, bool dstIsInt, const IntInfo& dstInt) const
    {
        CXEvalResult ev = lib_.clang_Cursor_Evaluate(expr);
        if (ev == nullptr)
            return false;
        bool fits = false;
        if (lib_.clang_EvalResult_getKind(ev) == CXEval_Float) {
            double v = lib_.clang_EvalResult_getAsDouble(ev);
            if (!dstIsInt) {
                if (dstKind == CXType_Float)
                    fits = std::isfinite(static_cast<float>(v));
                else if (dstKind == CXType_Double)
                    fits = std::isfinite(v);
            } else if (std::isfinite(v) && std::trunc(v) == v) {
                if (dstInt.isBool) {
                    fits = (v == 0.0 || v == 1.0);
                } else if (dstInt.isSigned && dstInt.bits < 64) {
                    double minV = -std::ldexp(1.0, static_cast<int>(dstInt.bits - 1));
                    double maxV = std::ldexp(1.0, static_cast<int>(dstInt.bits - 1)) - 1.0;
                    fits = v >= minV && v <= maxV;
                } else if (!dstInt.isSigned && dstInt.bits < 64) {
                    double maxV = std::ldexp(1.0, static_cast<int>(dstInt.bits)) - 1.0;
                    fits = v >= 0.0 && v <= maxV;
                }
            }
        }
        lib_.clang_EvalResult_dispose(ev);
        return fits;
    }

    void checkBoundaryNarrowing(CXCursor rawSrcExpr, CXType dstType, CXCursor reportAt, const std::string& context)
    {
        if (!enabled(TrapKind::boundaryNarrowing))
            return;
        CXType dstCanon = canonicalValueType(lib_, dstType);
        if (dstCanon.kind == CXType_Invalid || dstCanon.kind == CXType_Dependent)
            return;

        CXCursor core = unwrapImplicit(lib_, rawSrcExpr);
        if (lib_.clang_Cursor_isNull(core))
            return;
        CXCursorKind ck = lib_.clang_getCursorKind(core);
        if (isExplicitCastKind(ck) || ck == CXCursor_CXXNullPtrLiteralExpr || ck == CXCursor_CXXBoolLiteralExpr)
            return;

        CXType srcType = lib_.clang_getCursorType(core);
        CXType srcCanon = canonicalValueType(lib_, srcType);
        if (srcCanon.kind == CXType_Invalid || srcCanon.kind == CXType_Dependent || srcCanon.kind == CXType_Enum ||
            dstCanon.kind == CXType_Enum)
            return;

        if (srcCanon.kind == dstCanon.kind)
            return;

        std::string srcSpell = takeCxString(lib_, lib_.clang_getTypeSpelling(srcType));
        std::string dstSpell = takeCxString(lib_, lib_.clang_getTypeSpelling(lib_.clang_getNonReferenceType(dstType)));
        if (srcSpell.empty())
            srcSpell = takeCxString(lib_, lib_.clang_getTypeSpelling(srcCanon));
        if (dstSpell.empty())
            dstSpell = takeCxString(lib_, lib_.clang_getTypeSpelling(dstCanon));

        if (dstCanon.kind == CXType_Bool &&
            (srcCanon.kind == CXType_Pointer || srcCanon.kind == CXType_MemberPointer ||
             srcCanon.kind == CXType_ConstantArray || srcCanon.kind == CXType_IncompleteArray)) {
            addFinding(TrapKind::boundaryNarrowing, reportAt, context,
                       "implicit pointer-to-bool conversion ('" + srcSpell + "' -> '" + dstSpell + "')");
            return;
        }

        const IntInfo dstInt = classifyScalarInt(dstCanon);

        if (isFloatKind(srcCanon.kind)) {
            if (isFloatKind(dstCanon.kind) && floatRank(srcCanon.kind) > floatRank(dstCanon.kind)) {
                if (evalFloatFitsTarget(core, dstCanon.kind, false, {}))
                    return;
                addFinding(TrapKind::boundaryNarrowing, reportAt, context,
                           "implicit floating narrowing ('" + srcSpell + "' -> '" + dstSpell + "')");
            } else if (dstInt.valid) {
                if (evalFloatFitsTarget(core, dstCanon.kind, true, dstInt))
                    return;
                addFinding(TrapKind::boundaryNarrowing, reportAt, context,
                           "implicit floating-to-integer narrowing ('" + srcSpell + "' -> '" + dstSpell + "')");
            }
            return;
        }

        const IntInfo srcInt = classifyScalarInt(srcCanon);
        if (!srcInt.valid || !dstInt.valid || srcInt.isBool)
            return;
        if (dstInt.isBool) {
            if (evalIntFitsTarget(core, dstInt))
                return;
            CXEvalResult ev = lib_.clang_Cursor_Evaluate(core);
            bool isConst = ev != nullptr && lib_.clang_EvalResult_getKind(ev) == CXEval_Int;
            if (ev)
                lib_.clang_EvalResult_dispose(ev);
            if (!isConst)
                return;
            addFinding(TrapKind::boundaryNarrowing, reportAt, context,
                       "constant value outside bool range ('" + srcSpell + "' -> '" + dstSpell + "')");
            return;
        }

        const bool lossyWidth = srcInt.bits > dstInt.bits;
        const bool unsignedToSignedSame = !srcInt.isSigned && dstInt.isSigned && srcInt.bits == dstInt.bits;
        const bool signedToUnsigned = srcInt.isSigned && !dstInt.isSigned;
        if (!lossyWidth && !unsignedToSignedSame) {
            if (!signedToUnsigned)
                return;
            // Widening or same-width signed->unsigned (e.g. int->size_t): only flag compile-time
            // negative constants, avoiding noise on `vec[i]` with signed loop indices.
            CXEvalResult ev = lib_.clang_Cursor_Evaluate(core);
            bool isNegConst = ev != nullptr && lib_.clang_EvalResult_getKind(ev) == CXEval_Int &&
                              lib_.clang_EvalResult_isUnsignedInt(ev) == 0 &&
                              lib_.clang_EvalResult_getAsLongLong(ev) < 0;
            if (ev)
                lib_.clang_EvalResult_dispose(ev);
            if (!isNegConst)
                return;
            addFinding(TrapKind::boundaryNarrowing, reportAt, context,
                       "negative constant converted to unsigned ('" + srcSpell + "' -> '" + dstSpell + "')");
            return;
        }

        if (evalIntFitsTarget(core, dstInt))
            return;

        addFinding(TrapKind::boundaryNarrowing, reportAt, context,
                   "implicit narrowing conversion ('" + srcSpell + "' -> '" + dstSpell + "')");
    }

    // --- Object Slicing Check ---

    void checkObjectSlicing(CXCursor call, CXCursor callee, const std::string& context)
    {
        if (!enabled(TrapKind::objectSlicing))
            return;
        CXCursorKind ck = lib_.clang_getCursorKind(callee);
        const bool isCopyOrMoveCtor =
            ck == CXCursor_Constructor &&
            (lib_.clang_CXXConstructor_isCopyConstructor(callee) != 0 ||
             lib_.clang_CXXConstructor_isMoveConstructor(callee) != 0);
        const bool isCopyOrMoveAssign =
            ck == CXCursor_CXXMethod &&
            (lib_.clang_CXXMethod_isCopyAssignmentOperator(callee) != 0 ||
             lib_.clang_CXXMethod_isMoveAssignmentOperator(callee) != 0);
        if (!isCopyOrMoveCtor && !isCopyOrMoveAssign)
            return;

        int numArgs = lib_.clang_Cursor_getNumArguments(call);
        if (numArgs <= 0)
            return;

        CXCursor baseDecl = lib_.clang_getCanonicalCursor(lib_.clang_getCursorSemanticParent(callee));
        if (!isPolymorphicRecord(baseDecl))
            return;
        std::string baseUsr = takeCxString(lib_, lib_.clang_getCursorUSR(baseDecl));
        if (baseUsr.empty())
            return;

        CXCursor arg = lib_.clang_Cursor_getArgument(call, isCopyOrMoveCtor ? 0u : static_cast<unsigned>(numArgs - 1));
        CXCursor cur = arg;
        CXType derivedType = {};
        bool foundDerivedConversion = false;
        while (!lib_.clang_Cursor_isNull(cur)) {
            CXCursorKind k = lib_.clang_getCursorKind(cur);
            if (isExplicitCastKind(k))
                return;
            if (k != CXCursor_UnexposedExpr && k != CXCursor_ParenExpr)
                break;
            CXType ct = canonicalValueType(lib_, lib_.clang_getCursorType(cur));
            if (ct.kind == CXType_Record) {
                CXCursor d = lib_.clang_getCanonicalCursor(lib_.clang_getTypeDeclaration(ct));
                std::string dUsr = takeCxString(lib_, lib_.clang_getCursorUSR(d));
                if (!dUsr.empty() && dUsr != baseUsr) {
                    derivedType = lib_.clang_getCursorType(cur);
                    foundDerivedConversion = true;
                    break;
                }
            }
            CXCursor next = lib_.clang_getNullCursor();
            visitCursorChildren(lib_, cur, [&](CXCursor ch) {
                next = ch;
                return CXChildVisit_Break;
            });
            cur = next;
        }
        if (!foundDerivedConversion) {
            CXCursor leaf = unwrapImplicit(lib_, arg);
            if (!lib_.clang_Cursor_isNull(leaf) && !isExplicitCastKind(lib_.clang_getCursorKind(leaf))) {
                CXType lt = canonicalValueType(lib_, lib_.clang_getCursorType(leaf));
                if (lt.kind == CXType_Record) {
                    CXCursor d = lib_.clang_getCanonicalCursor(lib_.clang_getTypeDeclaration(lt));
                    std::string dUsr = takeCxString(lib_, lib_.clang_getCursorUSR(d));
                    if (!dUsr.empty() && dUsr != baseUsr) {
                        derivedType = lib_.clang_getCursorType(leaf);
                        foundDerivedConversion = true;
                    }
                }
            }
        }
        if (foundDerivedConversion) {
            std::string derivedName = takeCxString(lib_, lib_.clang_getTypeSpelling(derivedType));
            std::string baseName = takeCxString(lib_, lib_.clang_getCursorSpelling(baseDecl));
            addFinding(TrapKind::objectSlicing, call, context,
                       "polymorphic object slicing from '" + derivedName + "' to '" + baseName + "'");
        }
    }

    // --- Nondeterminism, vector<bool> and Heap Helpers ---

    // The qualified name of t's record declaration without inline namespaces ("std::vector"), or
    // empty when t is not a record.
    std::string recordName(CXType t) const
    {
        CXType ct = canonicalValueType(lib_, t);
        if (ct.kind != CXType_Record)
            return {};
        return logicalQualifiedName(lib_, lib_.clang_getTypeDeclaration(ct));
    }

    // Template type argument i of t's record specialization (kind CXType_Invalid when absent).
    CXType templateArgument(CXType t, unsigned i) const
    {
        return lib_.clang_Type_getTemplateArgumentAsType(canonicalValueType(lib_, t), i);
    }

    std::string typeSpelling(CXType t) const
    {
        if (t.kind == CXType_Invalid)
            return {};
        return takeCxString(lib_, lib_.clang_getTypeSpelling(lib_.clang_getNonReferenceType(t)));
    }

    // The callee of call qualified without inline namespaces ("std::sort"), or empty.
    std::string calleeName(CXCursor call) const
    {
        CXCursor callee = lib_.clang_getCursorReferenced(call);
        return lib_.clang_Cursor_isNull(callee) ? std::string() : logicalQualifiedName(lib_, callee);
    }

    // The object expression of a member call `object.method(...)`, unwrapped; null otherwise.
    CXCursor memberCallObject(CXCursor call) const
    {
        auto children = directChildren(lib_, call);
        if (children.empty() || lib_.clang_getCursorKind(children[0]) != CXCursor_MemberRefExpr)
            return lib_.clang_getNullCursor();
        auto object = directChildren(lib_, children[0]);
        return object.empty() ? lib_.clang_getNullCursor() : unwrapImplicit(lib_, object[0]);
    }

    static bool isComparatorFamily(std::string_view name)
    {
        for (std::string_view prefix : { "std::", "std::ranges::" }) {
            if (name.starts_with(prefix)) {
                std::string_view rest = name.substr(prefix.size());
                if (rest == "less" || rest == "greater" || rest == "less_equal" || rest == "greater_equal")
                    return true;
            }
        }
        return false;
    }

    bool isVectorBool(CXType t) const
    {
        return recordName(t) == "std::vector" && templateArgument(t, 0).kind == CXType_Bool;
    }

    void checkVectorBool(CXType t, CXCursor at, const std::string& context, std::string_view what)
    {
        if (!enabled(TrapKind::vectorBool) || !isVectorBool(t))
            return;
        addFinding(TrapKind::vectorBool, at, context,
                   std::string(what) +
                       " is a std::vector<bool>: its elements are bits packed into shared words, so writes to "
                       "different elements from different threads race, and v[i] is a proxy, not a bool (no "
                       "bool*, `auto` copies a reference); use std::vector<char> or std::vector<std::uint8_t>");
    }

    // Why iterating a container of type t gives an order that varies run to run or between standard
    // libraries, or nullopt when its order is fixed by its keys' values.
    std::optional<std::string> iterationOrderProblem(CXType t) const
    {
        std::string name = recordName(t);
        const bool pointerKey = canonicalValueType(lib_, templateArgument(t, 0)).kind == CXType_Pointer;
        if (name == "std::unordered_map" || name == "std::unordered_multimap" || name == "std::unordered_set" ||
            name == "std::unordered_multiset") {
            return "'" + typeSpelling(t) +
                   "' iterates in an unspecified order that follows the hash, the bucket count and the insertion "
                   "history, and differs between standard libraries" +
                   (pointerKey ? "; its pointer keys hash by address, so the order changes run to run" : "");
        }
        const bool isMap = name == "std::map" || name == "std::multimap";
        const bool isSet = name == "std::set" || name == "std::multiset";
        if ((isMap || isSet) && pointerKey && isComparatorFamily(recordName(templateArgument(t, isMap ? 2 : 1)))) {
            return "'" + typeSpelling(t) +
                   "' iterates in the address order of its pointer keys, which changes run to run (ASLR, "
                   "allocator state)";
        }
        return std::nullopt;
    }

    // True when lambda's body compares two pointers with <, >, <=, >= or <=>.
    bool lambdaComparesPointers(CXCursor lambda) const
    {
        bool found = false;
        auto visit = [&](auto& self, CXCursor cursor) -> void {
            visitCursorChildren(lib_, cursor, [&](CXCursor child) {
                if (lib_.clang_getCursorKind(child) == CXCursor_BinaryOperator) {
                    CXBinaryOperatorKind op = lib_.clang_getCursorBinaryOperatorKind(child);
                    auto operands = directChildren(lib_, child);
                    if ((op == CXBinaryOperator_LT || op == CXBinaryOperator_GT || op == CXBinaryOperator_LE ||
                         op == CXBinaryOperator_GE || op == CXBinaryOperator_Cmp) &&
                        operands.size() == 2 &&
                        canonicalValueType(lib_, lib_.clang_getCursorType(operands[0])).kind == CXType_Pointer &&
                        canonicalValueType(lib_, lib_.clang_getCursorType(operands[1])).kind == CXType_Pointer) {
                        found = true;
                        return CXChildVisit_Break;
                    }
                }
                self(self, child);
                return found ? CXChildVisit_Break : CXChildVisit_Continue;
            });
        };
        visit(visit, lambda);
        return found;
    }

    static bool isContiguousContainer(std::string_view name)
    {
        return name == "std::vector" || name == "std::deque" || name == "std::array" || name == "std::span";
    }

    // The element type of the range that sort-family call argument arg starts: the pointee of a
    // pointer iterator, the element of a container passed whole, or the element of the container
    // whose begin()/end() member was called. CXType_Invalid when unknown.
    CXType sortedElementType(CXCursor arg) const
    {
        CXCursor core = unwrapImplicit(lib_, arg);
        CXType t = canonicalValueType(lib_, lib_.clang_getCursorType(core));
        if (t.kind == CXType_Pointer)
            return lib_.clang_getPointeeType(t);
        if (isContiguousContainer(recordName(t)))
            return templateArgument(t, 0);
        if (lib_.clang_getCursorKind(core) == CXCursor_CallExpr) {
            CXCursor object = memberCallObject(core);
            if (!lib_.clang_Cursor_isNull(object)) {
                CXType container = lib_.clang_getCursorType(object);
                if (isContiguousContainer(recordName(container)))
                    return templateArgument(container, 0);
            }
        }
        return CXType{};
    }

    // std::sort/stable_sort/partial_sort/nth_element and their std::ranges forms ordering pointers
    // by address: by the default or a std::less-family comparator, or by a lambda comparing
    // pointers.
    void checkSortByAddress(CXCursor call, const std::string& context)
    {
        std::string algorithm = calleeName(call);
        if (algorithm.ends_with("::operator()")) { // a std::ranges algorithm object: name the variable called
            auto children = directChildren(lib_, call);
            CXCursor object = children.empty() ? lib_.clang_getNullCursor() : unwrapImplicit(lib_, children[0]);
            if (lib_.clang_Cursor_isNull(object) || lib_.clang_getCursorKind(object) != CXCursor_DeclRefExpr)
                return;
            algorithm = logicalQualifiedName(lib_, lib_.clang_getCursorReferenced(object));
        }
        if (!algorithm.starts_with("std::"))
            return;
        const bool ranges = algorithm.starts_with("std::ranges::");
        std::string_view base = std::string_view(algorithm).substr(ranges ? 13 : 5);
        if (base != "sort" && base != "stable_sort" && base != "partial_sort" && base != "nth_element")
            return;
        // A std::ranges algorithm is a call to a function object's operator(), whose argument 0 is
        // that object.
        const int offset = ranges ? 1 : 0;
        const int argc = lib_.clang_Cursor_getNumArguments(call);
        if (argc <= offset)
            return;
        CXCursor first = lib_.clang_Cursor_getArgument(call, static_cast<unsigned>(offset));
        CXType element = sortedElementType(first);
        const bool wholeRange = ranges && isContiguousContainer(recordName(lib_.clang_getCursorType(first)));
        const bool threeIterators = base == "partial_sort" || base == "nth_element";
        const int leading = offset + (wholeRange ? 1 : 2) + (threeIterators ? 1 : 0);
        for (int i = leading; i < argc; ++i) {
            // Classified by the argument's own type first: defaulted std::ranges comparators and
            // projections are default-argument expressions, and visiting their children crashed
            // libclang 23.1.1 (exit 139 on std::ranges::sort(v)).
            CXCursor extra = lib_.clang_Cursor_getArgument(call, static_cast<unsigned>(i));
            std::string extraType = recordName(lib_.clang_getCursorType(extra));
            if (isComparatorFamily(extraType) || extraType == "std::identity")
                continue;
            CXCursor lambda = unwrapImplicit(lib_, extra);
            if (lib_.clang_getCursorKind(lambda) == CXCursor_LambdaExpr && lambdaComparesPointers(lambda)) {
                addFinding(TrapKind::nondeterminism, call, context,
                           algorithm + " comparator compares pointers: the order follows heap addresses, which "
                                       "change run to run (ASLR, allocator state)");
            }
            return; // a user comparator or projection decides the order
        }
        if (canonicalValueType(lib_, element).kind != CXType_Pointer)
            return;
        addFinding(TrapKind::nondeterminism, call, context,
                   algorithm + " orders pointers '" + typeSpelling(element) +
                       "' by address, which changes run to run (ASLR, allocator state)");
    }

    void checkNondeterministicCall(CXCursor call, CXCursor callee, const std::string& context)
    {
        if (!enabled(TrapKind::nondeterminism))
            return;
        checkSortByAddress(call, context);
        const std::string name = takeCxString(lib_, lib_.clang_getCursorSpelling(callee));
        const CXTypeKind result = canonicalValueType(lib_, lib_.clang_getCursorType(call)).kind;
        if (lib_.clang_getCursorKind(callee) == CXCursor_CXXMethod) {
            if (name == "begin" || name == "cbegin" || name == "rbegin" || name == "crbegin") {
                CXCursor object = memberCallObject(call);
                if (!lib_.clang_Cursor_isNull(object)) {
                    if (auto problem = iterationOrderProblem(lib_.clang_getCursorType(object)))
                        addFinding(TrapKind::nondeterminism, call, context, name + "(): " + *problem);
                }
                return;
            }
            // std::atomic<floating> and std::atomic_ref<floating> updates live in implementation
            // classes whose names differ by library (MSVC `_Atomic_floating`, libstdc++
            // `__atomic_float`), all in std with "atomic" in the name.
            if ((name == "fetch_add" || name == "fetch_sub" || name == "operator+=" || name == "operator-=") &&
                isFloatKind(result)) {
                std::string owner = logicalQualifiedName(lib_, lib_.clang_getCursorSemanticParent(callee));
                std::transform(owner.begin(), owner.end(), owner.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (owner.starts_with("std::") && owner.find("atomic") != std::string::npos) {
                    addFinding(TrapKind::nondeterminism, call, context,
                               "floating-point atomic " + name +
                                   ": threads apply the updates in a scheduling-dependent order and floating-point "
                                   "addition is not associative, so the result varies run to run; accumulate per "
                                   "thread and combine in a fixed order");
                }
            }
            return;
        }
        const std::string qualified = logicalQualifiedName(lib_, callee);
        if ((qualified == "std::reduce" || qualified == "std::transform_reduce") && isFloatKind(result)) {
            addFinding(TrapKind::nondeterminism, call, context,
                       qualified +
                           " may group floating-point additions in any order, so the result can differ between "
                           "standard libraries, execution policies and thread counts; std::accumulate fixes the order");
        }
    }

    // `#pragma omp atomic` on a floating-point update (x += v, x -= v, ++x, ...).
    void checkOmpAtomic(CXCursor directive, const std::string& context)
    {
        if (!enabled(TrapKind::nondeterminism))
            return;
        auto children = directChildren(lib_, directive);
        if (children.empty())
            return;
        CXCursor update = unwrapImplicit(lib_, children[0]);
        CXCursorKind k = lib_.clang_getCursorKind(update);
        bool isUpdate = k == CXCursor_CompoundAssignOperator;
        if (k == CXCursor_UnaryOperator) {
            CXUnaryOperatorKind op = lib_.clang_getCursorUnaryOperatorKind(update);
            isUpdate = op == CXUnaryOperator_PostInc || op == CXUnaryOperator_PostDec ||
                       op == CXUnaryOperator_PreInc || op == CXUnaryOperator_PreDec;
        }
        if (!isUpdate || !isFloatKind(canonicalValueType(lib_, lib_.clang_getCursorType(update)).kind))
            return;
        addFinding(TrapKind::nondeterminism, directive, context,
                   "OpenMP atomic floating-point update: threads apply it in a scheduling-dependent order and "
                   "floating-point addition is not associative, so the result varies run to run");
    }

    static bool isAllocationFunction(std::string_view name)
    {
        for (std::string_view known : { "malloc", "calloc", "realloc", "aligned_alloc", "_aligned_malloc", "strdup",
                                        "_strdup", "std::make_unique", "std::make_shared", "std::allocate_shared",
                                        "std::make_unique_for_overwrite", "std::make_shared_for_overwrite" }) {
            if (name == known)
                return true;
        }
        return false;
    }

    enum class NewForm : std::uint8_t { single,
                                        array,
                                        placement };

    // Placement new (`new (place) T`, which allocates nothing) and array new (`new T[n]`) are told
    // apart from `new T` by the tokens after `new`; libclang does not expose either property.
    NewForm newExprForm(CXCursor newExpr) const
    {
        std::vector<std::string> tokens = cursorTokens(lib_, tu_, newExpr);
        auto it = std::find(tokens.begin(), tokens.end(), "new");
        if (it == tokens.end() || ++it == tokens.end())
            return NewForm::single;
        if (*it == "(")
            return NewForm::placement;
        int angles = 0;
        for (; it != tokens.end(); ++it) {
            if (*it == "<")
                ++angles;
            else if (*it == ">" && angles > 0)
                --angles;
            else if (angles == 0 && (*it == "(" || *it == "{"))
                return NewForm::single;
            else if (angles == 0 && *it == "[")
                return NewForm::array;
        }
        return NewForm::single;
    }

    static std::string loopDepthText(int loopDepth)
    {
        return "loop depth " + std::to_string(loopDepth);
    }

    void checkLoopContainer(CXCursor var, const std::string& context, int loopDepth)
    {
        if (loopDepth == 0 || !enabled(TrapKind::heapInLoop))
            return;
        CXType t = lib_.clang_getCursorType(var);
        std::string name = recordName(t);
        if ((name != "std::vector" && name != "std::basic_string") || t.kind == CXType_LValueReference ||
            t.kind == CXType_RValueReference || lib_.clang_Cursor_getStorageClass(var) == CX_SC_Static)
            return;
        // A container built from a function's result would only be move-assigned if hoisted, which
        // discards the old buffer, so only constructions that a hoisted object could replace by
        // reusing its capacity (default, count, copy, list) count.
        CXCursor init = unwrapImplicit(lib_, lib_.clang_Cursor_getVarDeclInitializer(var));
        if (!lib_.clang_Cursor_isNull(init)) {
            CXCursorKind ik = lib_.clang_getCursorKind(init);
            if (ik == CXCursor_CallExpr) {
                CXCursor ctor = lib_.clang_getCursorReferenced(init);
                if (lib_.clang_getCursorKind(ctor) != CXCursor_Constructor ||
                    lib_.clang_CXXConstructor_isMoveConstructor(ctor) != 0)
                    return;
            } else if (ik != CXCursor_InitListExpr) {
                return; // e.g. `cond ? copy : f()`: which construction runs is not known statically
            }
        }
        addFinding(TrapKind::heapInLoop, var, context,
                   "'" + typeSpelling(t) + "' local '" + takeCxString(lib_, lib_.clang_getCursorSpelling(var)) +
                       "' is constructed every iteration (" + loopDepthText(loopDepth) +
                       "), so its buffer is allocated and freed each time; declare it before the loop and clear() "
                       "it to reuse the capacity");
    }

    // --- Needless Heap ---

    // A heap object up to one 4 KiB page is suggested for the stack: a frame that grows by less
    // than a page needs no stack probe (`__chkstk` on Windows, stack-clash probes on Linux), and
    // the suggestion never moves a large buffer onto a 1 MiB default Windows thread stack.
    static constexpr long long stackObjectLimit = 4096;

    enum class HeapOwner : std::uint8_t { rawPointer,
                                          smartPointer,
                                          fixedVector };

    struct HeapCandidate {
        std::string usr;
        CXCursor var;
        HeapOwner owner;
        std::string detail;
        bool escaped = false;
    };

    // The type a non-placement, non-array new-expression allocates, or CXType_Invalid.
    CXType singleNewType(CXCursor expr) const
    {
        if (lib_.clang_getCursorKind(expr) != CXCursor_CXXNewExpr || newExprForm(expr) != NewForm::single)
            return CXType{};
        return lib_.clang_getPointeeType(canonicalValueType(lib_, lib_.clang_getCursorType(expr)));
    }

    bool fitsOnStack(CXType t, long long count = 1) const
    {
        long long size = lib_.clang_Type_getSizeOf(t);
        return size > 0 && count > 0 && count <= stackObjectLimit / size;
    }

    // var as a needless-heap candidate: a non-static local owning one small heap object (a raw
    // pointer from new, a std::unique_ptr/shared_ptr from make_unique/make_shared or new) or a
    // std::vector of a compile-time number of elements.
    std::optional<HeapCandidate> heapCandidate(CXCursor var) const
    {
        if (lib_.clang_Cursor_getStorageClass(var) == CX_SC_Static)
            return std::nullopt;
        CXCursor init = unwrapImplicit(lib_, lib_.clang_Cursor_getVarDeclInitializer(var));
        if (lib_.clang_Cursor_isNull(init))
            return std::nullopt;
        const std::string varName = takeCxString(lib_, lib_.clang_getCursorSpelling(var));
        CXType t = canonicalValueType(lib_, lib_.clang_getCursorType(var));
        if (lib_.clang_getCursorType(var).kind == CXType_LValueReference ||
            lib_.clang_getCursorType(var).kind == CXType_RValueReference)
            return std::nullopt;
        auto make = [&](HeapOwner owner, CXType object, std::string how) -> std::optional<HeapCandidate> {
            if (!fitsOnStack(object))
                return std::nullopt;
            return HeapCandidate{ takeCxString(lib_, lib_.clang_getCursorUSR(var)), var, owner,
                                  "'" + varName + "' owns a '" + typeSpelling(object) + "' (" +
                                      std::to_string(lib_.clang_Type_getSizeOf(object)) + " B) from " + how +
                                      " that never leaves this function: a local '" + typeSpelling(object) +
                                      "' on the stack avoids the allocation" };
        };
        if (t.kind == CXType_Pointer)
            return make(HeapOwner::rawPointer, singleNewType(init), "new");
        const std::string name = recordName(t);
        if (name == "std::unique_ptr" || name == "std::shared_ptr") {
            if (lib_.clang_getCursorKind(init) != CXCursor_CallExpr)
                return std::nullopt;
            CXCursor callee = lib_.clang_getCursorReferenced(init);
            const std::string calleeQualified = logicalQualifiedName(lib_, callee);
            if (calleeQualified == "std::make_unique" || calleeQualified == "std::make_shared") {
                CXType object = canonicalValueType(lib_, templateArgument(lib_.clang_getCursorType(init), 0));
                if (object.kind == CXType_ConstantArray || object.kind == CXType_IncompleteArray)
                    return std::nullopt;
                return make(HeapOwner::smartPointer, object, calleeQualified.substr(5));
            }
            if (lib_.clang_getCursorKind(callee) == CXCursor_Constructor && lib_.clang_Cursor_getNumArguments(init) >= 1) {
                CXCursor arg = unwrapImplicit(lib_, lib_.clang_Cursor_getArgument(init, 0));
                return make(HeapOwner::smartPointer, singleNewType(arg), "new");
            }
            return std::nullopt;
        }
        if (name != "std::vector" || isVectorBool(t) || lib_.clang_getCursorKind(init) != CXCursor_CallExpr ||
            lib_.clang_getCursorKind(lib_.clang_getCursorReferenced(init)) != CXCursor_Constructor ||
            lib_.clang_Cursor_getNumArguments(init) < 1)
            return std::nullopt;
        CXCursor countArg = lib_.clang_Cursor_getArgument(init, 0);
        long long count = 0;
        if (recordName(lib_.clang_getCursorType(countArg)) == "std::initializer_list") {
            CXCursor list = countArg;
            while (!lib_.clang_Cursor_isNull(list) && lib_.clang_getCursorKind(list) != CXCursor_InitListExpr) {
                auto children = directChildren(lib_, list);
                list = children.empty() ? lib_.clang_getNullCursor() : children[0];
            }
            if (lib_.clang_Cursor_isNull(list))
                return std::nullopt;
            count = static_cast<long long>(directChildren(lib_, list).size());
        } else if (classifyScalarInt(canonicalValueType(lib_, lib_.clang_getCursorType(countArg))).valid) {
            CXEvalResult ev = lib_.clang_Cursor_Evaluate(unwrapImplicit(lib_, countArg));
            if (ev == nullptr)
                return std::nullopt;
            if (lib_.clang_EvalResult_getKind(ev) == CXEval_Int)
                count = lib_.clang_EvalResult_getAsLongLong(ev);
            lib_.clang_EvalResult_dispose(ev);
        }
        CXType element = templateArgument(t, 0);
        if (!fitsOnStack(element, count))
            return std::nullopt;
        const std::string elementName = typeSpelling(element);
        return HeapCandidate{ takeCxString(lib_, lib_.clang_getCursorUSR(var)), var, HeapOwner::fixedVector,
                              "'" + varName + "' is a std::vector<" + elementName + "> of a fixed " +
                                  std::to_string(count) + " elements (" +
                                  std::to_string(count * lib_.clang_Type_getSizeOf(element)) +
                                  " B) that is never resized or passed on: std::array<" + elementName + ", " +
                                  std::to_string(count) + "> on the stack avoids the allocation" };
    }

    // True when the use of a candidate at the top of path (path.back() is the reference) works the
    // same on a stack object: member access or dereference through the owner, delete, and for a
    // fixed vector element access, size queries and range-for.
    bool isStackCompatibleUse(const HeapCandidate& candidate, const std::vector<CXCursor>& path) const
    {
        std::size_t at = path.size() - 1;
        while (at > 0) {
            CXCursorKind k = lib_.clang_getCursorKind(path[at - 1]);
            if (k != CXCursor_UnexposedExpr && k != CXCursor_ParenExpr)
                break;
            --at;
        }
        if (at == 0)
            return false;
        CXCursor parent = path[at - 1];
        CXCursor child = path[at];
        CXCursorKind pk = lib_.clang_getCursorKind(parent);
        auto isFirstChild = [&] {
            auto children = directChildren(lib_, parent);
            return !children.empty() && lib_.clang_equalCursors(children[0], child) != 0;
        };
        const std::string member = takeCxString(lib_, lib_.clang_getCursorSpelling(parent));
        switch (candidate.owner) {
        case HeapOwner::rawPointer:
            return pk == CXCursor_MemberRefExpr || pk == CXCursor_CXXDeleteExpr ||
                   (pk == CXCursor_UnaryOperator &&
                    lib_.clang_getCursorUnaryOperatorKind(parent) == CXUnaryOperator_Deref);
        case HeapOwner::smartPointer:
            return pk == CXCursor_CallExpr && (member == "operator->" || member == "operator*") && isFirstChild();
        case HeapOwner::fixedVector:
            if (pk == CXCursor_CallExpr)
                return member == "operator[]" && isFirstChild();
            if (pk == CXCursor_CXXForRangeStmt)
                return true;
            if (pk != CXCursor_MemberRefExpr)
                return false;
            for (std::string_view ok : { "size", "empty", "data", "front", "back", "at", "begin", "end", "cbegin",
                                         "cend", "rbegin", "rend", "crbegin", "crend" }) {
                if (member == ok)
                    return true;
            }
            return false;
        }
        return false;
    }

    // Reports needless-heap candidates among fn's locals: every reference must be a
    // stack-compatible use outside any lambda (a capture can outlive the function).
    void checkNeedlessHeap(CXCursor fn, const std::string& context)
    {
        if (!enabled(TrapKind::needlessHeap))
            return;
        std::vector<HeapCandidate> candidates;
        std::vector<CXCursor> path;
        int lambdaDepth = 0;
        auto visit = [&](auto& self, CXCursor cursor) -> void {
            CXCursorKind k = lib_.clang_getCursorKind(cursor);
            if (k == CXCursor_VarDecl && lambdaDepth == 0) {
                if (auto candidate = heapCandidate(cursor))
                    candidates.push_back(std::move(*candidate));
            }
            path.push_back(cursor);
            if (k == CXCursor_DeclRefExpr || k == CXCursor_VariableRef) {
                std::string usr = takeCxString(
                    lib_, lib_.clang_getCursorUSR(lib_.clang_getCanonicalCursor(lib_.clang_getCursorReferenced(cursor))));
                for (HeapCandidate& candidate : candidates) {
                    if (!usr.empty() && candidate.usr == usr &&
                        (lambdaDepth > 0 || k == CXCursor_VariableRef || !isStackCompatibleUse(candidate, path)))
                        candidate.escaped = true;
                }
            }
            if (k == CXCursor_LambdaExpr)
                ++lambdaDepth;
            visitCursorChildren(lib_, cursor, [&](CXCursor child) {
                self(self, child);
                return CXChildVisit_Continue;
            });
            if (k == CXCursor_LambdaExpr)
                --lambdaDepth;
            path.pop_back();
        };
        visitCursorChildren(lib_, fn, [&](CXCursor child) {
            visit(visit, child);
            return CXChildVisit_Continue;
        });
        for (const HeapCandidate& candidate : candidates) {
            if (!candidate.escaped)
                addFinding(TrapKind::needlessHeap, candidate.var, context, candidate.detail);
        }
    }

    // --- Record & Function Traversal ---

    void inspectInitList(CXCursor initList, const std::string& context)
    {
        if (!enabled(TrapKind::boundaryNarrowing))
            return;
        CXType recType = canonicalValueType(lib_, lib_.clang_getCursorType(initList));
        if (recType.kind != CXType_Record)
            return;
        CXCursor recDecl = lib_.clang_getCursorDefinition(lib_.clang_getTypeDeclaration(recType));
        if (lib_.clang_Cursor_isNull(recDecl))
            return;

        std::vector<CXCursor> fields;
        bool hasBase = false;
        visitCursorChildren(lib_, recDecl, [&](CXCursor ch) {
            CXCursorKind ck = lib_.clang_getCursorKind(ch);
            if (ck == CXCursor_CXXBaseSpecifier)
                hasBase = true;
            else if (ck == CXCursor_FieldDecl)
                fields.push_back(ch);
            return CXChildVisit_Continue;
        });

        auto elements = directChildren(lib_, initList);
        for (std::size_t i = 0; i < elements.size(); ++i) {
            CXCursor elem = elements[i];
            if (lib_.clang_getCursorKind(elem) == CXCursor_UnexposedExpr) {
                auto sub = directChildren(lib_, elem);
                if (sub.size() == 2 && lib_.clang_getCursorKind(sub[0]) == CXCursor_MemberRef) {
                    CXCursor refField = lib_.clang_getCursorReferenced(sub[0]);
                    if (lib_.clang_getCursorKind(refField) == CXCursor_FieldDecl) {
                        checkBoundaryNarrowing(sub[1], lib_.clang_getCursorType(refField), sub[1], context);
                        continue;
                    }
                }
            }
            if (!hasBase && i < fields.size())
                checkBoundaryNarrowing(elem, lib_.clang_getCursorType(fields[i]), elem, context);
        }
    }

    void inspectCall(CXCursor call, CXCursor enclosingFn, const std::string& context, bool inNoexcept, bool inCaughtTry)
    {
        CXCursor callee = lib_.clang_getCursorReferenced(call);
        if (enabled(TrapKind::noexceptThrow) && inNoexcept && !inCaughtTry) {
            if (!lib_.clang_Cursor_isNull(callee)) {
                std::string calleeName = takeCxString(lib_, lib_.clang_getCursorSpelling(callee));
                if (!calleeName.starts_with("__builtin_") && !isExternC(callee)) {
                    int exc = resolvedExceptionSpec(callee);
                    if (isThrowingSpec(exc)) {
                        addFinding(TrapKind::noexceptThrow, call, context,
                                   "noexcept function calls potentially-throwing '" + calleeName + "'");
                    }
                }
            } else {
                auto children = directChildren(lib_, call);
                if (!children.empty()) {
                    CXType fnPtrType = lib_.clang_getCanonicalType(lib_.clang_getCursorType(children[0]));
                    if (fnPtrType.kind == CXType_Pointer) {
                        CXType fnType = lib_.clang_getCanonicalType(lib_.clang_getPointeeType(fnPtrType));
                        if (fnType.kind == CXType_FunctionProto) {
                            int exc = lib_.clang_getExceptionSpecificationType(fnType);
                            if (isThrowingSpec(exc)) {
                                addFinding(TrapKind::noexceptThrow, call, context,
                                           "noexcept function makes potentially-throwing indirect call");
                            }
                        }
                    }
                }
            }
        }

        if (!lib_.clang_Cursor_isNull(callee)) {
            checkObjectSlicing(call, callee, context);
            checkNondeterministicCall(call, callee, context);

            CXCursorKind calleeKind = lib_.clang_getCursorKind(callee);
            if (enabled(TrapKind::danglingView) && calleeKind == CXCursor_CXXMethod &&
                takeCxString(lib_, lib_.clang_getCursorSpelling(callee)) == "operator=") {
                CXCursor owner = lib_.clang_getCursorSemanticParent(callee);
                int numCallArgs = lib_.clang_Cursor_getNumArguments(call);
                if (isViewType(lib_.clang_getCursorType(owner)) && numCallArgs >= 1) {
                    CXCursor lhs = lib_.clang_getNullCursor();
                    if (numCallArgs >= 2) {
                        lhs = unwrapImplicit(lib_, lib_.clang_Cursor_getArgument(call, 0));
                    } else {
                        auto children = directChildren(lib_, call);
                        if (!children.empty() && lib_.clang_getCursorKind(children[0]) == CXCursor_MemberRefExpr) {
                            auto mch = directChildren(lib_, children[0]);
                            if (!mch.empty())
                                lhs = unwrapImplicit(lib_, mch[0]);
                        }
                    }
                    if (!lib_.clang_Cursor_isNull(lhs) && lib_.clang_getCursorKind(lhs) == CXCursor_MemberRefExpr &&
                        lib_.clang_getCursorKind(lib_.clang_getCursorReferenced(lhs)) == CXCursor_FieldDecl) {
                        CXCursor rhs = lib_.clang_Cursor_getArgument(call, static_cast<unsigned>(numCallArgs - 1));
                        ViewSource src = classifyViewSource(rhs, enclosingFn);
                        if (src != ViewSource::safe) {
                            addFinding(TrapKind::danglingView, call, context,
                                       std::string("view member assigned from ") + std::string(viewSourceLabel(src)));
                        }
                    }
                }
            }

            if (enabled(TrapKind::boundaryNarrowing) && isFunctionLike(calleeKind)) {
                CXType calleeType = lib_.clang_getCursorType(callee);
                int numFnArgs = lib_.clang_getNumArgTypes(calleeType);
                int numCallArgs = lib_.clang_Cursor_getNumArguments(call);
                if (numFnArgs > 0 && numCallArgs >= numFnArgs) {
                    int offset = 0;
                    if (calleeKind == CXCursor_CXXMethod && numCallArgs == numFnArgs + 1)
                        offset = 1;
                    for (int i = 0; i < numFnArgs && (i + offset) < numCallArgs; ++i) {
                        CXType paramType = lib_.clang_getArgType(calleeType, static_cast<unsigned>(i));
                        CXCursor arg = lib_.clang_Cursor_getArgument(call, static_cast<unsigned>(i + offset));
                        checkBoundaryNarrowing(arg, paramType, arg, context);
                    }
                }
            }
        }
    }

    // loopDepth: the number of loop bodies around cursor within the function (0 outside loops).
    void walkFunctionBody(CXCursor cursor, CXCursor enclosingFn, const std::string& context, bool inNoexcept,
                          bool inCaughtTry, int loopDepth)
    {
        CXCursorKind k = lib_.clang_getCursorKind(cursor);

        if (k == CXCursor_ForStmt || k == CXCursor_CXXForRangeStmt || k == CXCursor_WhileStmt || k == CXCursor_DoStmt) {
            // libclang omits absent parts of a for statement, so the body is located by position:
            // last for for/range-for/while, first for do. Only the body repeats per iteration as
            // far as these checks are concerned; a for-init or range expression runs once.
            auto children = directChildren(lib_, cursor);
            if (k == CXCursor_CXXForRangeStmt && children.size() >= 3 && enabled(TrapKind::nondeterminism)) {
                if (auto problem = iterationOrderProblem(lib_.clang_getCursorType(children[children.size() - 2])))
                    addFinding(TrapKind::nondeterminism, cursor, context, "range-for: " + *problem);
            }
            const std::size_t body = k == CXCursor_DoStmt ? 0 : children.size() - 1;
            for (std::size_t i = 0; i < children.size(); ++i) {
                walkFunctionBody(children[i], enclosingFn, context, inNoexcept, inCaughtTry,
                                 loopDepth + (i == body ? 1 : 0));
            }
            return;
        }

        if (k == CXCursor_CXXTryStmt) {
            auto children = directChildren(lib_, cursor);
            bool hasCatchAll = false;
            for (std::size_t i = 1; i < children.size(); ++i) {
                if (lib_.clang_getCursorKind(children[i]) == CXCursor_CXXCatchStmt) {
                    bool hasParam = false;
                    visitCursorChildren(lib_, children[i], [&](CXCursor ch) {
                        if (lib_.clang_getCursorKind(ch) == CXCursor_VarDecl) {
                            hasParam = true;
                            return CXChildVisit_Break;
                        }
                        return CXChildVisit_Continue;
                    });
                    if (!hasParam) {
                        hasCatchAll = true;
                        break;
                    }
                }
            }
            if (!children.empty())
                walkFunctionBody(children[0], enclosingFn, context, inNoexcept, inCaughtTry || hasCatchAll, loopDepth);
            for (std::size_t i = 1; i < children.size(); ++i)
                walkFunctionBody(children[i], enclosingFn, context, inNoexcept, inCaughtTry, loopDepth);
            return;
        }

        if (k == CXCursor_CXXThrowExpr && enabled(TrapKind::noexceptThrow) && inNoexcept && !inCaughtTry) {
            addFinding(TrapKind::noexceptThrow, cursor, context, "throw expression inside noexcept function");
        } else if (k == CXCursor_CallExpr) {
            inspectCall(cursor, enclosingFn, context, inNoexcept, inCaughtTry);
            if (loopDepth > 0 && enabled(TrapKind::heapInLoop)) {
                std::string callee = calleeName(cursor);
                if (isAllocationFunction(callee)) {
                    addFinding(TrapKind::heapInLoop, cursor, context,
                               callee + " allocates on every iteration (" + loopDepthText(loopDepth) +
                                   "); allocate once before the loop and reuse it");
                }
            }
        } else if (k == CXCursor_CXXNewExpr) {
            if (loopDepth > 0 && enabled(TrapKind::heapInLoop) && newExprForm(cursor) != NewForm::placement) {
                addFinding(TrapKind::heapInLoop, cursor, context,
                           "new allocates on every iteration (" + loopDepthText(loopDepth) +
                               "); allocate once before the loop and reuse it");
            }
        } else if (k == CXCursor_OMPAtomicDirective) {
            checkOmpAtomic(cursor, context);
        } else if (k == CXCursor_InitListExpr) {
            inspectInitList(cursor, context);
        } else if (k == CXCursor_ReturnStmt) {
            auto children = directChildren(lib_, cursor);
            if (!children.empty()) {
                CXType retType = lib_.clang_getResultType(lib_.clang_getCursorType(enclosingFn));
                if (enabled(TrapKind::danglingView) && isViewType(retType)) {
                    ViewSource src = classifyViewSource(children[0], enclosingFn);
                    if (src != ViewSource::safe) {
                        addFinding(TrapKind::danglingView, cursor, context,
                                   std::string("returning view bound to ") + std::string(viewSourceLabel(src)));
                    }
                }
                checkBoundaryNarrowing(children[0], retType, cursor, context);
            }
        } else if (k == CXCursor_VarDecl) {
            checkVectorBool(lib_.clang_getCursorType(cursor), cursor, context,
                            "'" + takeCxString(lib_, lib_.clang_getCursorSpelling(cursor)) + "'");
            checkLoopContainer(cursor, context, loopDepth);
            if (enabled(TrapKind::danglingView) && isViewType(lib_.clang_getCursorType(cursor))) {
                CXCursor init = lib_.clang_Cursor_getVarDeclInitializer(cursor);
                if (!lib_.clang_Cursor_isNull(init)) {
                    ViewSource src = classifyViewSource(init, enclosingFn);
                    if (src == ViewSource::temporary) {
                        addFinding(TrapKind::danglingView, cursor, context,
                                   "local view bound to temporary object that ends after initialization");
                    }
                }
            }
        }

        if (k == CXCursor_LambdaExpr) {
            auto children = directChildren(lib_, cursor);
            for (CXCursor ch : children) {
                if (lib_.clang_getCursorKind(ch) == CXCursor_CXXMethod)
                    inspectFunction(ch);
            }
            return;
        }

        visitCursorChildren(lib_, cursor, [&](CXCursor child) {
            CXCursorKind ck = lib_.clang_getCursorKind(child);
            if (isTemplateDecl(ck))
                return CXChildVisit_Continue;
            if (isFunctionLike(ck)) {
                inspectFunction(child);
                return CXChildVisit_Continue;
            }
            walkFunctionBody(child, enclosingFn, context, inNoexcept, inCaughtTry, loopDepth);
            return CXChildVisit_Continue;
        });
    }

    void inspectFunction(CXCursor fn)
    {
        if (lib_.clang_isCursorDefinition(fn) == 0 || lib_.clang_CXXMethod_isDefaulted(fn) != 0)
            return;
        if (!inScopeFile(fn))
            return;

        std::string fnName = logicalQualifiedName(lib_, fn);
        if (fnName.empty())
            fnName = takeCxString(lib_, lib_.clang_getCursorSpelling(fn));
        const bool inNoexcept = isNonThrowingSpec(resolvedExceptionSpec(fn));
        checkVectorBool(lib_.clang_getResultType(lib_.clang_getCursorType(fn)), fn, fnName, "the return type");
        checkNeedlessHeap(fn, fnName);

        auto children = directChildren(lib_, fn);
        for (std::size_t i = 0; i < children.size(); ++i) {
            CXCursor child = children[i];
            CXCursorKind ck = lib_.clang_getCursorKind(child);
            if (ck == CXCursor_MemberRef) {
                CXCursor field = lib_.clang_getCursorReferenced(child);
                if (lib_.clang_getCursorKind(field) == CXCursor_FieldDecl && i + 1 < children.size()) {
                    CXCursor initExpr = children[i + 1];
                    CXType fieldType = lib_.clang_getCursorType(field);
                    if (enabled(TrapKind::danglingView) && isViewType(fieldType)) {
                        ViewSource src = classifyViewSource(initExpr, fn);
                        if (src != ViewSource::safe) {
                            addFinding(TrapKind::danglingView, initExpr, fnName,
                                       std::string("member view '") +
                                           takeCxString(lib_, lib_.clang_getCursorSpelling(field)) +
                                           "' initialized from " + std::string(viewSourceLabel(src)));
                        }
                    }
                    checkBoundaryNarrowing(initExpr, fieldType, initExpr, fnName);
                }
                continue;
            }
            if (ck == CXCursor_ParmDecl) {
                checkVectorBool(lib_.clang_getCursorType(child), child, fnName,
                                "parameter '" + takeCxString(lib_, lib_.clang_getCursorSpelling(child)) + "'");
                continue;
            }
            if (ck == CXCursor_TypeRef || ck == CXCursor_NamespaceRef ||
                ck == CXCursor_TemplateRef || ck == CXCursor_CXXBaseSpecifier)
                continue;
            walkFunctionBody(child, fn, fnName, inNoexcept, false, 0);
        }
    }

    void inspectFieldDefaultInit(CXCursor field)
    {
        if (!enabled(TrapKind::danglingView) && !enabled(TrapKind::boundaryNarrowing))
            return;
        if (!inScopeFile(field))
            return;
        CXCursor parent = lib_.clang_getCursorSemanticParent(field);
        std::string ctx = logicalQualifiedName(lib_, parent);
        if (ctx.empty())
            ctx = takeCxString(lib_, lib_.clang_getCursorSpelling(field));
        CXType fieldType = lib_.clang_getCursorType(field);
        auto children = directChildren(lib_, field);
        for (CXCursor ch : children) {
            CXCursorKind ck = lib_.clang_getCursorKind(ch);
            if (ck == CXCursor_TypeRef || ck == CXCursor_NamespaceRef || ck == CXCursor_TemplateRef ||
                ck == CXCursor_AlignedAttr)
                continue;
            if (enabled(TrapKind::danglingView) && isViewType(fieldType)) {
                ViewSource src = classifyViewSource(ch, lib_.clang_getNullCursor());
                if (src == ViewSource::temporary) {
                    addFinding(TrapKind::danglingView, ch, ctx,
                               "member view '" + takeCxString(lib_, lib_.clang_getCursorSpelling(field)) +
                                   "' default-initialized from temporary");
                }
            }
            checkBoundaryNarrowing(ch, fieldType, ch, ctx);
            walkFunctionBody(ch, lib_.clang_getNullCursor(), ctx, false, false, 0);
        }
    }

    void walkTopLevel(CXCursor parent)
    {
        visitCursorChildren(lib_, parent, [&](CXCursor cursor) {
            CXCursorKind k = lib_.clang_getCursorKind(cursor);
            if (isTemplateDecl(k))
                return CXChildVisit_Continue;
            if (k == CXCursor_Namespace || k == CXCursor_LinkageSpec || k == CXCursor_StructDecl ||
                k == CXCursor_ClassDecl || k == CXCursor_UnionDecl) {
                walkTopLevel(cursor);
                return CXChildVisit_Continue;
            }
            if (k == CXCursor_FieldDecl) {
                if (inScopeFile(cursor)) {
                    checkVectorBool(lib_.clang_getCursorType(cursor), cursor,
                                    logicalQualifiedName(lib_, lib_.clang_getCursorSemanticParent(cursor)),
                                    "field '" + takeCxString(lib_, lib_.clang_getCursorSpelling(cursor)) + "'");
                }
                inspectFieldDefaultInit(cursor);
                return CXChildVisit_Continue;
            }
            if (isFunctionLike(k)) {
                inspectFunction(cursor);
                return CXChildVisit_Continue;
            }
            if (k == CXCursor_VarDecl && inScopeFile(cursor)) {
                std::string ctx = logicalQualifiedName(lib_, cursor);
                walkFunctionBody(cursor, lib_.clang_getNullCursor(), ctx, false, false, 0);
            }
            return CXChildVisit_Continue;
        });
    }
};

// reads: gains the files the parse read.
UnitTraps analyzeUnit(const LibClangApi& lib, CXIndex index, const DatabaseUnit& unit, std::string_view root,
                      const TrapsOptions& opts, UnitReads& reads)
{
    UnitTraps result;
    auto args = libClangApiArguments(lib, unit.command);
    if (!args) {
        result.error = args.error();
        return result;
    }
    const std::string source = unitSourcePath(unit.command);
    ParsedLibClangTu parsed(&lib);
    void* rawTu = nullptr;
    auto ok = parseLibClangTu(*lib.module, index, source, *args, rawTu);
    parsed.tu = static_cast<CXTranslationUnit>(rawTu);
    if (!ok) {
        result.error = ok.error();
        return result;
    }
    addParsedFiles(lib, parsed.tu, reads.parsed);
    if (unitIsC(lib, parsed.tu)) {
        result.isC = true;
        return result;
    }

    UnitTrapAnalyzer analyzer(lib, parsed.tu, root, opts);
    result.findings = analyzer.run();
    return result;
}

// A unit's result as the report reads it, for the result cache.
void writeUnitTraps(JsonWriter& json, const UnitTraps& unit)
{
    json.beginObject().key("isC").boolean(unit.isC).key("findings").beginArray();
    for (const TrapFinding& f : unit.findings) {
        json.beginObject().key("kind").string(f.kind).key("where");
        writeCursorLocation(json, f.where);
        json.key("context").string(f.context).key("detail").string(f.detail).endObject();
    }
    json.endArray().endObject();
}

// What writeUnitTraps wrote, or nothing when stored lacks or mistypes a field.
std::optional<UnitTraps> readUnitTraps(const JsonValue& stored)
{
    StoredReader read;
    UnitTraps unit;
    unit.isC = read.boolean(stored, "isC");
    for (const JsonValue& f : read.array(stored, "findings"))
        unit.findings.push_back({ read.string(f, "kind"), readCursorLocation(read, f, "where"), read.string(f, "context"), read.string(f, "detail") });
    if (!read.ok)
        return std::nullopt;
    return unit;
}

// The options of forge traps that take the next argument as their value, and those that only select
// units or shape the report: every other option, --check and --include-all, is in the key of its
// results.
constexpr std::string_view trapsValuedOptions[] = { "--base", "--check", "-j", "--jobs", "--compile-commands" };
constexpr std::string_view trapsUnkeyedOptions[] = { "--changed", "--all", "--base", "--text", "-j", "--jobs", "--compile-commands" };

int trapsFailure(Sink err, std::string_view message)
{
    std::string output = "forge traps: ";
    for (std::size_t i = 0; i < message.size(); ++i) {
        output += message[i];
        if (message[i] == '\n' && i + 1 < message.size())
            output += "forge traps: ";
    }
    say(err, output + "\n");
    return 2;
}

void writeTrapsJson(Sink out, std::size_t unitsAnalyzed, std::size_t cUnitsSkipped,
                    const std::vector<TrapFinding>& findings, std::span<const FailedUnit> failed)
{
    JsonWriter json;
    json.beginObject()
        .key("units")
        .integer(unitsAnalyzed)
        .key("skipped")
        .beginObject()
        .key("cUnits")
        .integer(cUnitsSkipped)
        .endObject()
        .key("findings")
        .beginArray();
    for (const TrapFinding& f : findings) {
        json.beginObject()
            .key("kind")
            .string(f.kind)
            .key("file")
            .string(f.where.file)
            .key("line")
            .integer(f.where.line)
            .key("column")
            .integer(f.where.column)
            .key("context")
            .string(f.context)
            .key("detail")
            .string(f.detail)
            .endObject();
    }
    json.endArray();
    writeFailedUnitsJson(json, failed);
    json.key("summary").beginObject();
    for (std::string_view k : trapKindNames) {
        std::size_t cnt = static_cast<std::size_t>(
            std::count_if(findings.begin(), findings.end(), [&](const TrapFinding& f) { return f.kind == k; }));
        json.key(k).integer(cnt);
    }
    json.endObject().endObject();
    say(out, json.text() + "\n");
}

void writeTrapsText(Sink out, std::size_t unitsAnalyzed, std::size_t cUnitsSkipped,
                    const std::vector<TrapFinding>& findings, std::size_t failedUnits)
{
    std::string text;
    for (const TrapFinding& f : findings) {
        text += f.where.file + ":" + std::to_string(f.where.line) + ":" + std::to_string(f.where.column) + ": " +
                f.kind + (f.context.empty() ? "" : " [" + f.context + "]") + ": " + f.detail + "\n";
    }
    text += "forge traps: " + std::to_string(unitsAnalyzed) + " unit" + (unitsAnalyzed == 1 ? "" : "s") + ", " +
            std::to_string(findings.size()) + " finding" + (findings.size() == 1 ? "" : "s");
    if (cUnitsSkipped > 0)
        text += ", " + std::to_string(cUnitsSkipped) + " C unit" + (cUnitsSkipped == 1 ? "" : "s") + " skipped";
    if (failedUnits > 0)
        text += ", " + std::to_string(failedUnits) + " failed to parse";
    text += '\n';
    say(out, text);
}

} // namespace

int trapsCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    auto parsed = parseTrapsArgs(args);
    if (!parsed)
        return trapsFailure(err, parsed.error());
    const TrapsOptions& opts = *parsed;
    if (opts.help) {
        sayHelp(out, trapsHelp());
        return 0;
    }

    auto setup = prepareLibClangCommand(opts.targets, opts.jobs, "forge traps", err,
                                        LibClangProgressTiming::afterLoad);
    if (!setup)
        return trapsFailure(err, setup.error());

    const std::size_t total = setup->units.size();
    const auto started = std::chrono::steady_clock::now();
    CachedUnitResults<UnitTraps> run;
    if (total > 0) {
        auto cache = openResultCache(*setup, "traps", args, trapsValuedOptions, trapsUnkeyedOptions, opts.targets.paths);
        if (!cache)
            return trapsFailure(err, cache.error());
        run = runCachedLibClangUnits<UnitTraps>(
            *setup, **cache, "forge traps", err,
            [&](const LibClangApi& lib, CXIndex index, std::size_t i, UnitReads& reads) -> std::expected<UnitTraps, std::string> {
                UnitTraps unit = analyzeUnit(lib, index, *setup->units[i], setup->position.root, opts, reads);
                if (!unit.error.empty())
                    return std::unexpected(std::move(unit.error));
                return unit;
            },
            writeUnitTraps, [](const JsonValue& stored, std::size_t) { return readUnitTraps(stored); },
            [&](std::size_t doneCount, std::size_t i, bool cached, const std::expected<UnitTraps, std::string>& result) {
                say(err, "forge traps: [" + std::to_string(doneCount) + "/" + std::to_string(total) + "] " +
                             setup->units[i]->file +
                             (!result ? " (failed)" : result->isC ? " (C, skipped)"
                                                                  : "") +
                             (cached ? " (from the cache)" : "") +
                             "\n");
            });
    }

    std::size_t analyzed = 0;
    std::size_t cached = 0;
    std::size_t cUnits = 0;
    std::vector<TrapFinding> all;
    std::vector<FailedUnit> failed;
    for (std::size_t i = 0; i < total; ++i) {
        auto& result = run.results[i];
        if (!result) {
            failed.push_back({ setup->units[i]->file, result.error() });
            continue;
        }
        if (result->isC) {
            ++cUnits;
            continue;
        }
        ++analyzed;
        cached += run.fromCache[i];
        all.insert(all.end(), std::make_move_iterator(result->findings.begin()), std::make_move_iterator(result->findings.end()));
    }

    auto keyOf = [](const TrapFinding& f) {
        return std::tie(f.where.file, f.where.line, f.where.column, f.kind, f.context, f.detail);
    };
    std::sort(all.begin(), all.end(), [&](const TrapFinding& a, const TrapFinding& b) { return keyOf(a) < keyOf(b); });
    all.erase(std::unique(all.begin(), all.end(), [&](const TrapFinding& a, const TrapFinding& b) { return keyOf(a) == keyOf(b); }),
              all.end());

    opts.text ? writeTrapsText(out, analyzed, cUnits, all, failed.size())
              : writeTrapsJson(out, analyzed, cUnits, all, failed);
    reportFailedUnits("forge traps", failed, total, err);
    char timing[96];
    std::snprintf(timing, sizeof timing, " (%.2f s wall)\n",
                  std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    say(err, "forge traps: " + std::to_string(analyzed) + " unit" + (analyzed == 1 ? "" : "s") + " (" + std::to_string(cached) +
                 " from the cache), " + std::to_string(all.size()) + " finding" + (all.size() == 1 ? "" : "s") + timing);
    return !failed.empty() ? 2 : all.empty() ? 0
                                             : 1;
}

#ifdef FORGE_TESTS
namespace {

int trapsChecks = 0;
int trapsFailures = 0;

void trapsCheck(bool ok, const char* expr, const char* file, int line)
{
    ++trapsChecks;
    if (ok)
        return;
    ++trapsFailures;
    std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expr);
}

#define TRAP_CHECK(expr) trapsCheck(static_cast<bool>(expr), #expr, __FILE__, __LINE__)

struct TrapsResult {
    int code = 0;
    std::string out;
    std::string err;
};

void trapsWriteSink(void* ctx, std::string_view text)
{
    static_cast<std::string*>(ctx)->append(text);
}

TrapsResult runTraps(std::vector<std::string_view> args)
{
    TrapsResult r;
    r.code = trapsCommand(args, Sink{ &r.out, trapsWriteSink, false }, Sink{ &r.err, trapsWriteSink, false });
    return r;
}

std::string makeTrapsTempDir()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::error_code ec;
    for (int attempt = 0; attempt < 100; ++attempt) {
        std::filesystem::path dir = std::filesystem::temp_directory_path(ec) /
                                    ("forge-traps-" + std::to_string(stamp) + "-" + std::to_string(attempt));
        if (std::filesystem::create_directories(dir, ec)) {
            std::string s = pathToUtf8(dir);
            if (!s.empty() && s.back() != '/' && s.back() != '\\')
                s += '/';
            return s;
        }
    }
    return {};
}

void writeTrapsFile(const std::string& path, std::string_view text)
{
    std::ofstream f(pathFromUtf8(path), std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

// Writes dir/compile_commands.json with one C++23 unit per {subdirectory, file} (subdirectory
// relative to dir, "" for dir itself), compiled with exceptions and OpenMP pragmas on.
void writeTrapsDatabase(const std::string& dir, const std::vector<std::pair<std::string, std::string>>& units)
{
    std::vector<std::string> flags = { "clang++", "-std=c++23", "-fexceptions", "-fopenmp", "-Wno-c++11-narrowing", "-c" };
    std::vector<std::string> cFlags = { "clang", "-c" }; // for a file ending in .c
#ifdef _WIN32
    flags = { "clang-cl.exe", "/clang:-std=c++23", "/EHsc", "/clang:-fopenmp", "/clang:-Wno-c++11-narrowing", "/c" };
    cFlags = { "clang-cl.exe", "/c" };
#endif
    std::string dirSlash = slashes(dir);
    if (dirSlash.size() > 1 && dirSlash.back() == '/')
        dirSlash.pop_back();
    JsonWriter db;
    db.beginArray();
    for (const auto& [subdirectory, file] : units) {
        db.beginObject()
            .key("directory")
            .string(subdirectory.empty() ? dirSlash : dirSlash + "/" + subdirectory)
            .key("file")
            .string(file)
            .key("arguments")
            .beginArray();
        for (const std::string& flag : file.ends_with(".c") ? cFlags : flags)
            db.string(flag);
        db.string(file).endArray().endObject();
    }
    db.endArray();
    writeTrapsFile(dir + "compile_commands.json", db.text() + "\n");
}

template <class Fn>
void inDirectory(const std::string& dir, Fn&& fn)
{
    std::error_code ec;
    auto prev = std::filesystem::current_path(ec);
    std::filesystem::current_path(pathFromUtf8(dir), ec);
    fn();
    std::filesystem::current_path(prev, ec);
}

bool hasFinding(const JsonValue& doc, std::string_view kind, std::string_view fileSubstr, int line)
{
    const JsonValue* arr = doc.get("findings");
    if (!arr || !arr->isArray())
        return false;
    for (const JsonValue& item : arr->arrVal) {
        const JsonValue* k = item.get("kind");
        const JsonValue* f = item.get("file");
        const JsonValue* l = item.get("line");
        if (k && k->strVal == kind && f && f->strVal.find(fileSubstr) != std::string::npos && l &&
            l->intOr(-1) == line)
            return true;
    }
    return false;
}

int countKind(const JsonValue& doc, std::string_view kind)
{
    const JsonValue* arr = doc.get("findings");
    if (!arr || !arr->isArray())
        return -1;
    int n = 0;
    for (const JsonValue& item : arr->arrVal) {
        if (const JsonValue* k = item.get("kind"); k && k->strVal == kind)
            ++n;
    }
    return n;
}

void trapsCliAndHelp()
{
    TrapsResult h = runTraps({ "--help" });
    TRAP_CHECK(h.code == 0 && h.err.empty() && h.out.starts_with("usage: forge traps"));
    TRAP_CHECK(runTraps({ "--bogus" }).code == 2);
    TRAP_CHECK(runTraps({ "--check", "nope" }).code == 2);
    TRAP_CHECK(runTraps({ "--all", "--changed" }).code == 2);
    TRAP_CHECK(runTraps({ "--jobs", "0" }).code == 2);
}

void trapsEndToEndAllFourChecksAndCleanGate()
{
    std::string dir = makeTrapsTempDir();
    TRAP_CHECK(!dir.empty());

    // File 1: traps across all 4 categories + contrastive safe cases on specific lines.
    const std::string trapsCpp =
        "#include <cstddef>\n"                                                // 1
        "#include <cstdint>\n"                                                // 2
        "#include <span>\n"                                                   // 3
        "#include <string>\n"                                                 // 4
        "#include <string_view>\n"                                            // 5
        "#include <vector>\n"                                                 // 6
        "\n"                                                                  // 7
        "extern \"C\" void cRuntimeFn(int);\n"                                // 8
        "void mayThrow();\n"                                                  // 9
        "void safeFn() noexcept;\n"                                           // 10
        "void notNoexcept() noexcept(false) { mayThrow(); }\n"                // 11: safe (noexcept(false))
        "void checkNoexcept() noexcept {\n"                                   // 12
        "    safeFn();\n"                                                     // 13: safe
        "    cRuntimeFn(1);\n"                                                // 14: safe (extern "C")
        "    try { mayThrow(); } catch (...) {}\n"                            // 15: safe (caught)
        "    mayThrow();\n"                                                   // 16: TRAP noexcept-throw
        "    try { mayThrow(); } catch (...) { throw; }\n"                    // 17: TRAP noexcept-throw (`throw;`)
        "    throw 42;\n"                                                     // 18: TRAP noexcept-throw
        "}\n"                                                                 // 19
        "void computedNoexcept() noexcept(1 + 1 == 2) {\n"                    // 20
        "    mayThrow();\n"                                                   // 21: TRAP noexcept-throw
        "}\n"                                                                 // 22
        "\n"                                                                  // 23
        "struct Base { virtual ~Base() = default; int a = 1; };\n"            // 24
        "struct Derived : Base { int b = 2; };\n"                             // 25
        "struct Tag {};\n"                                                    // 26
        "struct Tagged : Tag { int x = 0; };\n"                               // 27
        "void takeBase(Base b);\n"                                            // 28
        "void takeBaseRef(const Base& b);\n"                                  // 29
        "Base sliceCases(Derived d, Tagged tg) {\n"                           // 30
        "    takeBaseRef(d);\n"                                               // 31: safe (ref)
        "    Tag t = tg;\n"                                                   // 32: safe (non-polymorphic)
        "    Base b = d;\n"                                                   // 33: TRAP object-slicing
        "    b = d;\n"                                                        // 34: TRAP object-slicing
        "    takeBase(d);\n"                                                  // 35: TRAP object-slicing
        "    return d;\n"                                                     // 36: TRAP object-slicing
        "}\n"                                                                 // 37
        "\n"                                                                  // 38
        "std::string makeStr();\n"                                            // 39
        "std::vector<int> makeVec();\n"                                       // 40
        "std::string_view retLocalView() {\n"                                 // 41
        "    std::string s = \"hi\";\n"                                       // 42
        "    return s;\n"                                                     // 43: TRAP dangling-view
        "}\n"                                                                 // 44
        "std::string_view retTempView() {\n"                                  // 45
        "    return makeStr();\n"                                             // 46: TRAP dangling-view
        "}\n"                                                                 // 47
        "std::string_view retByValParam(std::string s) {\n"                   // 48
        "    return s;\n"                                                     // 49: TRAP dangling-view
        "}\n"                                                                 // 50
        "std::span<const int> retTempSpan() {\n"                              // 51
        "    return makeVec();\n"                                             // 52: TRAP dangling-view
        "}\n"                                                                 // 53
        "std::string_view safeView(const std::string& s, std::string_view sv) {\n" // 54
        "    if (s.empty()) return \"empty\";\n"                              // 55: safe (literal)
        "    return sv;\n"                                                    // 56: safe (pass-through view)
        "}\n"                                                                 // 57
        "struct ViewHolder {\n"                                               // 58
        "    std::string_view sv;\n"                                          // 59
        "    std::string_view defTemp = makeStr();\n"                         // 60: TRAP dangling-view
        "    ViewHolder(std::string s) : sv(s) {}\n"                          // 61: TRAP dangling-view
        "    ViewHolder(std::string_view v) : sv(v) {}\n"                     // 62: safe
        "};\n"                                                                // 63
        "void viewLocalAndMember() {\n"                                       // 64
        "    std::string_view vTemp = makeStr();\n"                           // 65: TRAP dangling-view
        "    std::string_view vLit = \"ok\";\n"                               // 66: safe
        "    ViewHolder h(vLit);\n"                                           // 67: safe
        "    h.sv = makeStr();\n"                                             // 68: TRAP dangling-view
        "    (void)vTemp;\n"                                                  // 69
        "}\n"                                                                 // 70
        "\n"                                                                  // 71
        "void takeInt(int);\n"                                                // 72
        "void takeU8(std::uint8_t);\n"                                        // 73
        "void takeSize(std::size_t);\n"                                       // 74
        "void takeFloat(float);\n"                                            // 75
        "void takeBool(bool);\n"                                              // 76
        "struct Pod { int n; float x; bool ok; };\n"                          // 77
        "int retNarrow(std::size_t sz) { return sz; }\n"                      // 78: TRAP boundary-narrowing
        "void narrowCases(std::size_t sz, double d, const char* p) {\n"       // 79
        "    int localNarrow = sz;\n"                                         // 80: safe (local, not API boundary)
        "    (void)localNarrow;\n"                                            // 81
        "    takeInt(42);\n"                                                  // 82: safe constant
        "    takeInt(100ULL);\n"                                              // 83: safe in-range constant
        "    takeU8(200);\n"                                                  // 84: safe in-range constant
        "    takeU8(300);\n"                                                  // 85: TRAP boundary-narrowing (out-of-range const)
        "    takeSize(-1);\n"                                                 // 86: TRAP boundary-narrowing (negative -> unsigned)
        "    takeInt(static_cast<int>(sz));\n"                                // 87: safe (explicit cast)
        "    takeInt((int)sz);\n"                                             // 88: safe (explicit cast)
        "    takeInt(sz);\n"                                                  // 89: TRAP boundary-narrowing
        "    takeFloat(0.5);\n"                                               // 90: safe constant
        "    takeFloat(0.1);\n"                                               // 91: safe finite-range float literal
        "    takeFloat(d);\n"                                                 // 92: TRAP boundary-narrowing
        "    takeBool(p != nullptr);\n"                                       // 93: safe
        "    takeBool(p);\n"                                                  // 94: TRAP boundary-narrowing
        "    Pod p1{sz, d, p};\n"                                             // 95: TRAP boundary-narrowing (3 fields)
        "    Pod p2{.n = sz, .x = 1.0, .ok = p};\n"                           // 96: TRAP boundary-narrowing (n and ok)
        "    (void)p1; (void)p2;\n"                                           // 97
        "}\n";                                                                // 98

    const std::string cleanCpp =
        "#include <string>\n"
        "#include <string_view>\n"
        "#include <vector>\n"
        "int add(int a, int b) noexcept { return a + b; }\n"
        "std::string_view viewFromVecElem(const std::vector<std::string>& v) { return v[0]; }\n"
        "struct Range { int* b; int* e; int* begin() const { return b; } int* end() const { return e; } };\n"
        "int sumRange(Range r) { int s = 0; for (int x : r) s += x; return s; }\n";

    writeTrapsFile(dir + "traps.cpp", trapsCpp);
    std::filesystem::create_directories(pathFromUtf8(dir + "sub"));
    writeTrapsFile(dir + "sub/clean.cpp", cleanCpp);

    // Put clean.cpp in a subdirectory with directory=.../sub and file=clean.cpp so unit.file
    // ("sub/clean.cpp") differs from unit.command.file ("clean.cpp").
    writeTrapsDatabase(dir, { { "", "traps.cpp" }, { "sub", "clean.cpp" } });

    inDirectory(dir, [&] {
        TrapsResult cleanOnly = runTraps({ "sub/clean.cpp" });
        TRAP_CHECK(cleanOnly.code == 0);
        auto cleanJson = parseJson(cleanOnly.out);
        TRAP_CHECK(cleanJson && cleanJson->get("findings") && cleanJson->get("findings")->arrVal.empty());

        TrapsResult full1 = runTraps({ "traps.cpp", "--jobs", "1" });
        TrapsResult full2 = runTraps({ "traps.cpp", "-j", "2" });
        TRAP_CHECK(full1.code == 1);
        TRAP_CHECK(full1.out == full2.out);

        auto doc = parseJson(full1.out);
        TRAP_CHECK(doc.has_value());
        if (doc) {
            // noexcept-throw
            TRAP_CHECK(hasFinding(*doc, "noexcept-throw", "traps.cpp", 16));
            TRAP_CHECK(hasFinding(*doc, "noexcept-throw", "traps.cpp", 17));
            TRAP_CHECK(hasFinding(*doc, "noexcept-throw", "traps.cpp", 18));
            TRAP_CHECK(hasFinding(*doc, "noexcept-throw", "traps.cpp", 21));
            TRAP_CHECK(countKind(*doc, "noexcept-throw") == 4);

            // object-slicing
            TRAP_CHECK(hasFinding(*doc, "object-slicing", "traps.cpp", 33));
            TRAP_CHECK(hasFinding(*doc, "object-slicing", "traps.cpp", 34));
            TRAP_CHECK(hasFinding(*doc, "object-slicing", "traps.cpp", 35));
            TRAP_CHECK(hasFinding(*doc, "object-slicing", "traps.cpp", 36));
            TRAP_CHECK(countKind(*doc, "object-slicing") == 4);

            // dangling-view
            TRAP_CHECK(hasFinding(*doc, "dangling-view", "traps.cpp", 43));
            TRAP_CHECK(hasFinding(*doc, "dangling-view", "traps.cpp", 46));
            TRAP_CHECK(hasFinding(*doc, "dangling-view", "traps.cpp", 49));
            TRAP_CHECK(hasFinding(*doc, "dangling-view", "traps.cpp", 52));
            TRAP_CHECK(hasFinding(*doc, "dangling-view", "traps.cpp", 60));
            TRAP_CHECK(hasFinding(*doc, "dangling-view", "traps.cpp", 61));
            TRAP_CHECK(hasFinding(*doc, "dangling-view", "traps.cpp", 65));
            TRAP_CHECK(hasFinding(*doc, "dangling-view", "traps.cpp", 68));
            TRAP_CHECK(countKind(*doc, "dangling-view") == 8);

            // boundary-narrowing
            TRAP_CHECK(hasFinding(*doc, "boundary-narrowing", "traps.cpp", 78));
            TRAP_CHECK(hasFinding(*doc, "boundary-narrowing", "traps.cpp", 85));
            TRAP_CHECK(hasFinding(*doc, "boundary-narrowing", "traps.cpp", 86));
            TRAP_CHECK(hasFinding(*doc, "boundary-narrowing", "traps.cpp", 89));
            TRAP_CHECK(hasFinding(*doc, "boundary-narrowing", "traps.cpp", 92));
            TRAP_CHECK(hasFinding(*doc, "boundary-narrowing", "traps.cpp", 94));
            TRAP_CHECK(hasFinding(*doc, "boundary-narrowing", "traps.cpp", 95));
            TRAP_CHECK(hasFinding(*doc, "boundary-narrowing", "traps.cpp", 96));
            TRAP_CHECK(countKind(*doc, "boundary-narrowing") == 11);
        }

        // --check filter isolates a single kind.
        TrapsResult onlySlice = runTraps({ "traps.cpp", "--check", "object-slicing" });
        TRAP_CHECK(onlySlice.code == 1);
        auto sliceDoc = parseJson(onlySlice.out);
        TRAP_CHECK(sliceDoc && countKind(*sliceDoc, "object-slicing") == 4 &&
                   countKind(*sliceDoc, "noexcept-throw") == 0 && countKind(*sliceDoc, "dangling-view") == 0 &&
                   countKind(*sliceDoc, "boundary-narrowing") == 0);

        // --text output includes location, kind, and summary.
        TrapsResult text = runTraps({ "traps.cpp", "--text" });
        TRAP_CHECK(text.code == 1 && text.out.find("noexcept-throw") != std::string::npos &&
                   text.out.find("object-slicing") != std::string::npos &&
                   text.out.find("dangling-view") != std::string::npos &&
                   text.out.find("boundary-narrowing") != std::string::npos &&
                   text.out.find("forge traps:") != std::string::npos);

        // The result cache, with a project header only sub/clean.cpp includes. Its declaration is
        // in a namespace: a unit whose first declaration is a plain function is taken for C
        // (unitIsC). The C unit is skipped, and not counted among the units or those from the
        // cache.
        writeTrapsFile(dir + "sub/clean.h", "#pragma once\nnamespace clean {\nint helper();\n}\n");
        writeTrapsFile(dir + "sub/clean.cpp", "#include \"clean.h\"\n" + cleanCpp);
        writeTrapsFile(dir + "c.c", "int cfunc(void) { return 1; }\n");
        writeTrapsDatabase(dir, { { "", "traps.cpp" }, { "sub", "clean.cpp" }, { "", "c.c" } });
        checkResultCache(trapsCommand, { "--all", "-j", "1" }, { "--check", "noexcept-throw" }, pathFromUtf8(dir + "build/traps"),
                         pathFromUtf8(dir + "sub/clean.h"),
                         { "sub/clean.cpp" }, 2, [](bool ok, const char* what) { trapsCheck(ok, what, __FILE__, __LINE__); });
    });

    std::error_code ec;
    std::filesystem::remove_all(pathFromUtf8(dir), ec);
}

// nondeterminism, vector-bool, heap-in-loop and needless-heap: each flagged line beside a
// contrasting safe line that differs in the one property the check keys on.
void trapsDeterminismAndHeap()
{
    std::string dir = makeTrapsTempDir();
    TRAP_CHECK(!dir.empty());

    const std::string source =
        "#include <algorithm>\n"                                                                      // 1
        "#include <atomic>\n"                                                                         // 2
        "#include <cstdlib>\n"                                                                        // 3
        "#include <functional>\n"                                                                     // 4
        "#include <map>\n"                                                                            // 5
        "#include <memory>\n"                                                                         // 6
        "#include <numeric>\n"                                                                        // 7
        "#include <set>\n"                                                                            // 8
        "#include <string>\n"                                                                         // 9
        "#include <unordered_map>\n"                                                                  // 10
        "#include <vector>\n"                                                                         // 11
        "struct Node { int v; };\n"                                                                   // 12
        "struct Big { char bytes[8192]; };\n"                                                         // 13
        "std::vector<bool> globalMask;\n"                                                             // 14: TRAP vector-bool
        "struct Holder { std::vector<bool> bits; std::vector<char> ok; };\n"                          // 15: TRAP vector-bool (field)
        "double ordering(std::vector<Node*>& ptrs, std::vector<Node>& nodes, Node** raw, int n,\n"    // 16
        "                std::unordered_map<int, double>& um, std::map<Node*, int>& pm,\n"            // 17
        "                std::map<int, int>& im, std::set<Node*, std::less<>>& ps,\n"                 // 18
        "                std::atomic<double>& ad, std::atomic<int>& ai, double& d,\n"                 // 19
        "                std::vector<double>& xs) {\n"                                                // 20
        "    std::sort(ptrs.begin(), ptrs.end());\n"                                                  // 21: TRAP nondeterminism
        "    std::sort(raw, raw + n);\n"                                                              // 22: TRAP nondeterminism
        "    std::ranges::sort(ptrs);\n"                                                              // 23: TRAP nondeterminism
        "    std::stable_sort(ptrs.begin(), ptrs.end(), std::greater<>{});\n"                         // 24: TRAP nondeterminism
        "    std::sort(ptrs.begin(), ptrs.end(), [](const Node* a, const Node* b) { return a < b; });\n" // 25: TRAP nondeterminism
        "    std::sort(ptrs.begin(), ptrs.end(), [](const Node* a, const Node* b) { return a->v < b->v; });\n" // 26: safe
        "    std::sort(nodes.begin(), nodes.end(), [](const Node& a, const Node& b) { return a.v < b.v; });\n" // 27: safe
        "    double s = 0;\n"                                                                         // 28
        "    for (auto& [k, v] : um) s += v;\n"                                                       // 29: TRAP nondeterminism
        "    for (auto& kv : pm) s += kv.second;\n"                                                   // 30: TRAP nondeterminism
        "    for (auto& kv : im) s += kv.second;\n"                                                   // 31: safe (int keys)
        "    auto first = ps.begin();\n"                                                              // 32: TRAP nondeterminism
        "    auto found = um.find(3);\n"                                                              // 33: safe (lookup)
        "    ad.fetch_add(1.0);\n"                                                                    // 34: TRAP nondeterminism
        "    ad += 2.0;\n"                                                                            // 35: TRAP nondeterminism
        "    ai.fetch_add(1);\n"                                                                      // 36: safe (integer)
        "    std::atomic_ref<double>(d).fetch_sub(1.0);\n"                                            // 37: TRAP nondeterminism
        "    s += std::reduce(xs.begin(), xs.end());\n"                                               // 38: TRAP nondeterminism
        "    s += std::accumulate(xs.begin(), xs.end(), 0.0);\n"                                      // 39: safe (fixed order)
        "#pragma omp atomic\n"                                                                        // 40: TRAP nondeterminism
        "    s += 1.0;\n"                                                                             // 41
        "    return s + (*first)->v + (found == um.end() ? 0 : 1);\n"                                 // 42
        "}\n"                                                                                         // 43
        "int flagsUse(const std::vector<bool>& in) {\n"                                               // 44: TRAP vector-bool (parameter)
        "    std::vector<bool> local(in);\n"                                                          // 45: TRAP vector-bool
        "    return static_cast<int>(local.size());\n"                                                // 46
        "}\n"                                                                                         // 47
        "std::vector<bool> maskOf(int n) { return std::vector<bool>(static_cast<std::size_t>(n)); }\n" // 48: TRAP vector-bool (return)
        "void consume(std::vector<int>&);\n"                                                          // 49
        "void consumeStr(const std::string&);\n"                                                      // 50
        "void loops(int n, const std::vector<int>& src, std::vector<std::unique_ptr<Node>>& keep) {\n" // 51
        "    std::vector<int> hoisted;\n"                                                             // 52: safe (outside loop)
        "    for (int i = 0; i < n; ++i) {\n"                                                         // 53
        "        std::vector<int> scratch(src);\n"                                                    // 54: TRAP heap-in-loop
        "        consume(scratch);\n"                                                                 // 55
        "        keep.push_back(std::make_unique<Node>());\n"                                         // 56: TRAP heap-in-loop
        "        std::vector<int> moved = std::move(scratch);\n"                                      // 57: safe (move)
        "        std::string name = std::to_string(i);\n"                                             // 58: safe (function result)
        "        consumeStr(name); consume(moved); consume(hoisted);"
        " std::string picked = i > 0 ? name : std::to_string(i); consumeStr(picked);\n"                // 59: safe (conditional)
        "        for (int j = 0; j < n; ++j) {\n"                                                     // 60
        "            void* m = std::malloc(16);\n"                                                    // 61: TRAP heap-in-loop (depth 2)
        "            std::free(m);\n"                                                                 // 62
        "        }\n"                                                                                 // 63
        "    }\n"                                                                                     // 64
        "    int k = 0;\n"                                                                            // 65
        "    while (k++ < n)\n"                                                                       // 66
        "        consume(*new std::vector<int>(3));\n"                                                // 67: TRAP heap-in-loop
        "    do {\n"                                                                                  // 68
        "        std::string label;\n"                                                                // 69: TRAP heap-in-loop
        "        consumeStr(label);\n"                                                                // 70
        "    } while (--k > 0);\n"                                                                    // 71
        "    for (std::vector<int> once; k < n; ++k)\n"                                               // 72: safe (for-init runs once)
        "        consume(once);\n"                                                                    // 73
        "    alignas(Node) unsigned char buf[sizeof(Node)];\n"                                        // 74
        "    for (int i = 0; i < n; ++i)\n"                                                           // 75
        "        new (buf) Node{ i };\n"                                                              // 76: safe (placement new)
        "    for (int i = 0; i < n; ++i) {\n"                                                         // 77
        "        auto make = [] { return std::make_unique<Node>(); };\n"                              // 78: safe (lambda body)
        "        keep.push_back(make());\n"                                                           // 79
        "    }\n"                                                                                     // 80
        "}\n"                                                                                         // 81
        "void take(std::vector<double>&);\n"                                                          // 82
        "void keepNode(std::unique_ptr<Node>);\n"                                                     // 83
        "void keepRaw(Node*);\n"                                                                      // 84
        "double stackable(int n) {\n"                                                                 // 85
        "    Node* q = new Node{ n };\n"                                                              // 86: TRAP needless-heap
        "    q->v += 1;\n"                                                                            // 87
        "    int r = q->v;\n"                                                                         // 88
        "    delete q;\n"                                                                             // 89
        "    auto u = std::make_unique<Node>();\n"                                                    // 90: TRAP needless-heap
        "    u->v = r;\n"                                                                             // 91
        "    std::unique_ptr<Node> w(new Node{ 2 });\n"                                               // 92: TRAP needless-heap
        "    r += (*w).v;\n"                                                                          // 93
        "    std::vector<double> small(3, 0.0);\n"                                                    // 94: TRAP needless-heap
        "    small[0] = 1.0;\n"                                                                       // 95
        "    std::vector<double> listed{ 1.0, 2.0 };\n"                                               // 96: TRAP needless-heap
        "    for (double x : listed) r += static_cast<int>(x);\n"                                     // 97
        "    std::vector<double> grown(2);\n"                                                         // 98: safe (resized)
        "    grown.push_back(1.0);\n"                                                                 // 99
        "    auto kept = std::make_unique<Node>();\n"                                                 // 100: safe (moved out)
        "    Node* leaked = new Node{};\n"                                                            // 101: safe (passed on)
        "    std::vector<double> huge(1024);\n"                                                       // 102: safe (8 KiB)
        "    auto big = std::make_unique<Big>();\n"                                                   // 103: safe (8 KiB)
        "    auto arr = std::make_unique<Node[]>(4);\n"                                               // 104: safe (array)
        "    std::vector<double> passed(2);\n"                                                        // 105: safe (passed by reference)
        "    take(passed); keepNode(std::move(kept)); keepRaw(leaked);\n"                             // 106
        "    std::vector<double> sized(static_cast<std::size_t>(n));\n"                               // 107: safe (runtime count)
        "    std::vector<double> copied(sized);\n"                                                    // 108: safe (copy: runtime size)
        "    auto captured = std::make_unique<Node>();\n"                                             // 109: safe (used in a lambda)
        "    auto f = [&] { return captured->v; };\n"                                                 // 110
        "    return r + u->v + small[0] + grown[0] + huge[0] + big->bytes[0] + arr[0].v + copied[0] + f();\n" // 111
        "}\n";                                                                                        // 112

    writeTrapsFile(dir + "heap.cpp", source);
    writeTrapsDatabase(dir, { { "", "heap.cpp" } });

    inDirectory(dir, [&] {
        TrapsResult r = runTraps({ "heap.cpp", "--check", "nondeterminism", "--check", "vector-bool", "--check",
                                   "heap-in-loop", "--check", "needless-heap" });
        TRAP_CHECK(r.code == 1);
        auto doc = parseJson(r.out);
        TRAP_CHECK(doc.has_value());
        if (!doc)
            return;
        for (int line : { 21, 22, 23, 24, 25, 29, 30, 32, 34, 35, 37, 38, 40 })
            TRAP_CHECK(hasFinding(*doc, "nondeterminism", "heap.cpp", line));
        TRAP_CHECK(countKind(*doc, "nondeterminism") == 13);
        for (int line : { 14, 15, 44, 45, 48 })
            TRAP_CHECK(hasFinding(*doc, "vector-bool", "heap.cpp", line));
        TRAP_CHECK(countKind(*doc, "vector-bool") == 5);
        for (int line : { 54, 56, 61, 67, 69 })
            TRAP_CHECK(hasFinding(*doc, "heap-in-loop", "heap.cpp", line));
        TRAP_CHECK(countKind(*doc, "heap-in-loop") == 5);
        for (int line : { 86, 90, 92, 94, 96 })
            TRAP_CHECK(hasFinding(*doc, "needless-heap", "heap.cpp", line));
        TRAP_CHECK(countKind(*doc, "needless-heap") == 5);
        TrapsResult text = runTraps({ "heap.cpp", "--check", "heap-in-loop", "--text" });
        TRAP_CHECK(text.out.find("heap.cpp:61:") != std::string::npos &&
                   text.out.find("loop depth 2") != std::string::npos);
    });

    std::error_code ec;
    std::filesystem::remove_all(pathFromUtf8(dir), ec);
}

void trapsFailedUnitKeepsGoing()
{
    std::string dir = makeTrapsTempDir();
    TRAP_CHECK(!dir.empty());
    writeTrapsFile(dir + "good.cpp", "#include <vector>\nstd::vector<bool> mask;\n");
    // A namespace keeps libclang from classing clean.cpp as C, which traps skips without counting.
    writeTrapsFile(dir + "clean.cpp", "namespace clean { int fine() { return 1; } }\n");
    writeTrapsFile(dir + "bad.cpp", "int broken( {\n");
    writeTrapsDatabase(dir, { { "", "good.cpp" }, { "", "bad.cpp" }, { "", "clean.cpp" } });

    inDirectory(dir, [&] {
        TrapsResult r = runTraps({ "--all", "--check", "vector-bool", "--jobs", "1" });
        TRAP_CHECK(r.code == 2);
        auto doc = parseJson(r.out);
        TRAP_CHECK(doc.has_value());
        if (doc) {
            TRAP_CHECK(hasFinding(*doc, "vector-bool", "good.cpp", 2));
            const JsonValue* units = doc->get("units");
            TRAP_CHECK(units && units->intOr(-1) == 2);
            const JsonValue* failed = doc->get("failed");
            TRAP_CHECK(failed && failed->isArray() && failed->arrVal.size() == 1);
            if (failed && failed->arrVal.size() == 1) {
                const JsonValue* file = failed->arrVal[0].get("file");
                const JsonValue* error = failed->arrVal[0].get("error");
                TRAP_CHECK(file && file->strVal == "bad.cpp");
                TRAP_CHECK(error && !error->strVal.empty());
            }
        }
        TRAP_CHECK(r.err.find("forge traps: bad.cpp: ") != std::string::npos);
        TRAP_CHECK(r.err.find("1 of 3 units failed to parse") != std::string::npos);

        // Text mode keeps the findings on `stdout` and the failure on stderr, still exit 2.
        TrapsResult text = runTraps({ "--all", "--check", "vector-bool", "--text" });
        TRAP_CHECK(text.code == 2);
        TRAP_CHECK(text.out.find("good.cpp:2:") != std::string::npos);
        TRAP_CHECK(text.err.find("forge traps: bad.cpp: ") != std::string::npos);

        // A failure with no findings anywhere is still not clean.
        TrapsResult noFindings = runTraps({ "clean.cpp", "bad.cpp" });
        TRAP_CHECK(noFindings.code == 2);

        TrapsResult allFail = runTraps({ "bad.cpp" });
        TRAP_CHECK(allFail.code == 2);
        TRAP_CHECK(allFail.err.find("every unit failed to parse") != std::string::npos);
        auto failDoc = parseJson(allFail.out);
        TRAP_CHECK(failDoc && failDoc->get("failed") && failDoc->get("failed")->arrVal.size() == 1);

        // The result cache (runCachedLibClangUnits): bad.cpp, which does not parse, is never
        // stored, and a slot that does not hold what a store writes is a miss and is written again.
        const std::filesystem::path slots = pathFromUtf8(dir + "build/traps");
        const auto slotFiles = [&] {
            std::error_code listError;
            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::directory_iterator(slots, listError))
                files.push_back(entry.path());
            return files;
        };
        std::error_code removeError;
        std::filesystem::remove_all(slots, removeError);
        TrapsResult cold = runTraps({ "--all", "--jobs", "1" });
        TRAP_CHECK(cold.code == 2 && slotFiles().size() == 2);
        for (const std::filesystem::path& slot : slotFiles())
            writeTrapsFile(pathToUtf8(slot), "{\"key\":");
        TrapsResult corrupt = runTraps({ "--all", "--jobs", "1" });
        TRAP_CHECK(corrupt.code == 2 && corrupt.out == cold.out && corrupt.err.find("2 units (0 from the cache)") != std::string::npos);
        TrapsResult rewritten = runTraps({ "--all", "--jobs", "1" });
        TRAP_CHECK(rewritten.code == 2 && rewritten.out == cold.out && rewritten.err.find("2 units (2 from the cache)") != std::string::npos &&
                   rewritten.err.find("bad.cpp (failed)\n") != std::string::npos);
    });

    std::error_code ec;
    std::filesystem::remove_all(pathFromUtf8(dir), ec);
}

} // namespace

int runTrapsTests()
{
    int before = trapsChecks, failedBefore = trapsFailures;
    trapsCliAndHelp();
    trapsEndToEndAllFourChecksAndCleanGate();
    trapsDeterminismAndHeap();
    trapsFailedUnitKeepsGoing();
    std::fprintf(stderr, "traps: %d checks, %d failures\n", trapsChecks - before, trapsFailures - failedBefore);
    return trapsFailures == failedBefore ? 0 : 1;
}
#endif
