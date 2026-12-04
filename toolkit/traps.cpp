// forge traps: focused libclang audit for noexcept->terminate, polymorphic object slicing, dangling
// std::string_view/std::span views, and lossy API-boundary implicit narrowing.
#include "forge.h"

#include "libclang.h"

#include <algorithm>
#include <array>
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
};

constexpr std::array<std::string_view, 4> trapKindNames = {
    "noexcept-throw",
    "object-slicing",
    "dangling-view",
    "boundary-narrowing",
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
    std::array<bool, 4> enabled = { true, true, true, true };
    bool hasExplicitChecks = false;
    bool includeAll = false;
    bool text = false;
    bool help = false;
    std::size_t jobs = 0;
};

std::string trapsHelp()
{
    return "usage: forge traps [--changed | --base <rev> | --all | <path>...]\n"
           "                   [--check <kind>]... [--include-all] [--jobs <N>] [--text]\n"
           "\n"
           "Audit C++ translation units with libclang " +
           std::string(clangFormatVersion) +
           " for high-bug-rate footguns:\n"
           "  noexcept-throw      noexcept functions calling potentially-throwing callees or throwing\n"
           "  object-slicing      pass/assign/return-by-value slicing of polymorphic derived objects\n"
           "  dangling-view       std::string_view / std::span bound to temporaries or locals across\n"
           "                      returns, struct/class members, or immediate temporary init\n"
           "  boundary-narrowing  lossy implicit conversions (e.g. size_t->int, double->float,\n"
           "                      pointer->bool) at call, return, or struct-init boundaries\n"
           "\n"
           "  --changed           Analyze units changed from HEAD plus untracked units (default).\n"
           "  --base <rev>        Analyze units changed between the merge base and HEAD.\n"
           "  --all               Analyze all units in compile_commands.json.\n"
           "  <path>...           Analyze specific source files relative to the working directory.\n"
           "  --check <kind>      Enable only the named check kind (repeatable).\n"
           "  --include-all       Include findings in all non-system headers (default: repo root only).\n"
           "  --jobs <N>          Parse worker count (default: available hardware threads).\n"
           "  --text              Show a human-readable report instead of compact JSON.\n"
           "  -h, --help          Show this help.\n"
           "\n"
           "Needs compile_commands.json at the repository root (or working directory outside Git)\n"
           "and libclang " +
           std::string(clangFormatVersion) +
           " in the toolchain cache (bash toolkit/fetchLlvm.sh).\n"
           "Read-only. Exit 0 when clean, 1 when findings exist, 2 for invalid input or parse errors.\n";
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
    auto parseJobs = [](std::string_view raw) -> std::expected<std::size_t, std::string> {
        auto parsed = parsePositiveJobs(raw);
        if (!parsed)
            return std::unexpected("--jobs requires a positive integer");
        return *parsed;
    };
    auto enableCheck = [&](std::string_view name) -> std::expected<void, std::string> {
        auto kind = parseTrapKind(name);
        if (!kind) {
            return std::unexpected("unknown check '" + std::string(name) +
                                   "' (expected noexcept-throw, object-slicing, dangling-view, or boundary-narrowing)");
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
        } else if (arg == "--jobs") {
            if (i + 1 >= args.size())
                return std::unexpected("--jobs requires a positive integer");
            auto j = parseJobs(args[++i]);
            if (!j)
                return std::unexpected(j.error());
            opts.jobs = *j;
        } else if (arg.starts_with("--jobs=")) {
            auto j = parseJobs(arg.substr(7));
            if (!j)
                return std::unexpected(j.error());
            opts.jobs = *j;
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

    void walkFunctionBody(CXCursor cursor, CXCursor enclosingFn, const std::string& context, bool inNoexcept,
                          bool inCaughtTry)
    {
        CXCursorKind k = lib_.clang_getCursorKind(cursor);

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
                walkFunctionBody(children[0], enclosingFn, context, inNoexcept, inCaughtTry || hasCatchAll);
            for (std::size_t i = 1; i < children.size(); ++i)
                walkFunctionBody(children[i], enclosingFn, context, inNoexcept, inCaughtTry);
            return;
        }

        if (k == CXCursor_CXXThrowExpr && enabled(TrapKind::noexceptThrow) && inNoexcept && !inCaughtTry) {
            addFinding(TrapKind::noexceptThrow, cursor, context, "throw expression inside noexcept function");
        } else if (k == CXCursor_CallExpr) {
            inspectCall(cursor, enclosingFn, context, inNoexcept, inCaughtTry);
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
            walkFunctionBody(child, enclosingFn, context, inNoexcept, inCaughtTry);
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
            if (ck == CXCursor_ParmDecl || ck == CXCursor_TypeRef || ck == CXCursor_NamespaceRef ||
                ck == CXCursor_TemplateRef || ck == CXCursor_CXXBaseSpecifier)
                continue;
            walkFunctionBody(child, fn, fnName, inNoexcept, false);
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
            walkFunctionBody(ch, lib_.clang_getNullCursor(), ctx, false, false);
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
                inspectFieldDefaultInit(cursor);
                return CXChildVisit_Continue;
            }
            if (isFunctionLike(k)) {
                inspectFunction(cursor);
                return CXChildVisit_Continue;
            }
            if (k == CXCursor_VarDecl && inScopeFile(cursor)) {
                std::string ctx = logicalQualifiedName(lib_, cursor);
                walkFunctionBody(cursor, lib_.clang_getNullCursor(), ctx, false, false);
            }
            return CXChildVisit_Continue;
        });
    }
};

UnitTraps analyzeUnit(const LibClangApi& lib, CXIndex index, const DatabaseUnit& unit, std::string_view root,
                      const TrapsOptions& opts)
{
    UnitTraps result;
    std::vector<std::string> args = libClangApiArguments(lib, unit.command);
    const std::string source = unitSourcePath(unit.command);
    ParsedLibClangTu parsed(&lib);
    void* rawTu = nullptr;
    auto ok = parseLibClangTu(*lib.module, index, source, args, rawTu);
    parsed.tu = static_cast<CXTranslationUnit>(rawTu);
    if (!ok) {
        result.error = ok.error();
        return result;
    }
    if (unitIsC(lib, parsed.tu)) {
        result.isC = true;
        return result;
    }

    UnitTrapAnalyzer analyzer(lib, parsed.tu, root, opts);
    result.findings = analyzer.run();
    return result;
}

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
                    const std::vector<TrapFinding>& findings)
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
    json.endArray().key("summary").beginObject();
    for (std::string_view k : trapKindNames) {
        std::size_t cnt = static_cast<std::size_t>(
            std::count_if(findings.begin(), findings.end(), [&](const TrapFinding& f) { return f.kind == k; }));
        json.key(k).integer(cnt);
    }
    json.endObject().endObject();
    say(out, json.text() + "\n");
}

void writeTrapsText(Sink out, std::size_t unitsAnalyzed, std::size_t cUnitsSkipped,
                    const std::vector<TrapFinding>& findings)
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
    std::vector<UnitTraps> results(total);
    runLibClangUnits(
        *setup,
        [&](const LibClangApi& lib, CXIndex index, std::size_t i) {
            results[i] = analyzeUnit(lib, index, *setup->units[i], setup->position.root, opts);
        },
        [&](std::size_t doneCount, std::size_t i) {
            say(err, "forge traps: [" + std::to_string(doneCount) + "/" + std::to_string(total) + "] " +
                         setup->units[i]->file +
                         (results[i].isC ? " (C, skipped)" : results[i].error.empty() ? ""
                                                                                      : " (failed)") +
                         "\n");
        });

    std::size_t analyzed = 0;
    std::size_t cUnits = 0;
    std::vector<TrapFinding> all;
    for (std::size_t i = 0; i < total; ++i) {
        if (!results[i].error.empty())
            return trapsFailure(err, setup->units[i]->file + ": " + results[i].error);
        if (results[i].isC) {
            ++cUnits;
            continue;
        }
        ++analyzed;
        all.insert(all.end(), std::make_move_iterator(results[i].findings.begin()),
                   std::make_move_iterator(results[i].findings.end()));
    }

    auto keyOf = [](const TrapFinding& f) {
        return std::tie(f.where.file, f.where.line, f.where.column, f.kind, f.context, f.detail);
    };
    std::sort(all.begin(), all.end(), [&](const TrapFinding& a, const TrapFinding& b) { return keyOf(a) < keyOf(b); });
    all.erase(std::unique(all.begin(), all.end(), [&](const TrapFinding& a, const TrapFinding& b) { return keyOf(a) == keyOf(b); }),
              all.end());

    opts.text ? writeTrapsText(out, analyzed, cUnits, all) : writeTrapsJson(out, analyzed, cUnits, all);
    char timing[96];
    std::snprintf(timing, sizeof timing, " (%.2f s wall)\n",
                  std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    say(err, "forge traps: " + std::to_string(analyzed) + " unit" + (analyzed == 1 ? "" : "s") + ", " +
                 std::to_string(all.size()) + " finding" + (all.size() == 1 ? "" : "s") + timing);
    return all.empty() ? 0 : 1;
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
        "std::string_view viewFromVecElem(const std::vector<std::string>& v) { return v[0]; }\n";

    writeTrapsFile(dir + "traps.cpp", trapsCpp);
    std::filesystem::create_directories(pathFromUtf8(dir + "sub"));
    writeTrapsFile(dir + "sub/clean.cpp", cleanCpp);

    // Put clean.cpp in a subdirectory with directory=.../sub and file=clean.cpp so unit.file
    // ("sub/clean.cpp") differs from unit.command.file ("clean.cpp").
    {
        std::string compiler = "clang++";
        std::string stdFlag = "-std=c++23";
        std::string excFlag = "-fexceptions";
        std::string narFlag = "-Wno-c++11-narrowing";
        std::string cFlag = "-c";
#ifdef _WIN32
        compiler = "clang-cl.exe";
        stdFlag = "/clang:-std=c++23";
        excFlag = "/EHsc";
        narFlag = "/clang:-Wno-c++11-narrowing";
        cFlag = "/c";
#endif
        std::string dirSlash = slashes(dir);
        if (dirSlash.size() > 1 && dirSlash.back() == '/')
            dirSlash.pop_back();
        JsonWriter db;
        db.beginArray()
            .beginObject()
            .key("directory")
            .string(dirSlash)
            .key("file")
            .string("traps.cpp")
            .key("arguments")
            .beginArray()
            .string(compiler)
            .string(stdFlag)
            .string(excFlag)
            .string(narFlag)
            .string(cFlag)
            .string("traps.cpp")
            .endArray()
            .endObject()
            .beginObject()
            .key("directory")
            .string(dirSlash + "/sub")
            .key("file")
            .string("clean.cpp")
            .key("arguments")
            .beginArray()
            .string(compiler)
            .string(stdFlag)
            .string(excFlag)
            .string(narFlag)
            .string(cFlag)
            .string("clean.cpp")
            .endArray()
            .endObject()
            .endArray();
        writeTrapsFile(dir + "compile_commands.json", db.text() + "\n");
    }

    inDirectory(dir, [&] {
        TrapsResult cleanOnly = runTraps({ "sub/clean.cpp" });
        TRAP_CHECK(cleanOnly.code == 0);
        auto cleanJson = parseJson(cleanOnly.out);
        TRAP_CHECK(cleanJson && cleanJson->get("findings") && cleanJson->get("findings")->arrVal.empty());

        TrapsResult full1 = runTraps({ "traps.cpp", "--jobs", "1" });
        TrapsResult full2 = runTraps({ "traps.cpp", "--jobs", "2" });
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
    std::fprintf(stderr, "traps: %d checks, %d failures\n", trapsChecks - before, trapsFailures - failedBefore);
    return trapsFailures == failedBefore ? 0 : 1;
}
#endif
