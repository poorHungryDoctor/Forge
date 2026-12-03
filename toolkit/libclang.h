// The run-time loaded libclang C API and the cursor helpers shared by forge layout and forge traits,
// which both walk the records of compile_commands.json units. forge.h stays free of libclang's
// header; only these two sources include this one.
#pragma once

#include "forge.h"

#include <clang-c/Index.h>

#include <algorithm>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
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
    X(clang_getSpellingLocation)                 \
    X(clang_getExpansionLocation)                \
    X(clang_getFileName)                         \
    X(clang_File_tryGetRealPathName)             \
    X(clang_Location_isFromMainFile)             \
    X(clang_Location_isInSystemHeader)           \
    X(clang_getTranslationUnitCursor)            \
    X(clang_visitChildren)                       \
    X(clang_getCursorKind)                       \
    X(clang_getCursorSpelling)                   \
    X(clang_getCursorUSR)                        \
    X(clang_getCursorLocation)                   \
    X(clang_getCursorExtent)                     \
    X(clang_getCursorReferenced)                 \
    X(clang_getCursorSemanticParent)             \
    X(clang_getCursorType)                       \
    X(clang_getCanonicalCursor)                  \
    X(clang_isCursorDefinition)                  \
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
    X(clang_Cursor_getStorageClass)              \
    X(clang_getCursorTLSKind)                    \
    X(clang_getCursorBinaryOperatorKind)         \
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
    X(clang_getCursorPrintingPolicy)             \
    X(clang_PrintingPolicy_setProperty)          \
    X(clang_PrintingPolicy_dispose)              \
    X(clang_getCursorPrettyPrinted)

// The libclang functions forge layout and forge traits call, resolved at run time.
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

// The path of file: its real path, else the name it was reached by; empty for no file.
inline std::string cxFileName(const LibClangApi& lib, CXFile file)
{
    if (file == nullptr)
        return {};
    std::string real = takeCxString(lib, lib.clang_File_tryGetRealPathName(file));
    return real.empty() ? takeCxString(lib, lib.clang_getFileName(file)) : real;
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

// libClangArguments of command without forge keys' -DFORGE_KEYS, with the library's resource
// directory.
inline std::vector<std::string> libClangApiArguments(const LibClangApi& lib, const CompileCommand& command)
{
    std::vector<std::string> args = libClangArguments(command);
    args.erase(std::remove(args.begin(), args.end(), std::string("-DFORGE_KEYS")), args.end());
    args.push_back("-resource-dir=" + lib.resourceDirectory);
    return args;
}

// A place in a source file. file: relative to the repository root when under it, else absolute,
// '/' separators.
struct CursorLocation {
    std::string file;
    unsigned line = 0;
    unsigned column = 0;
};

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

// Calls visitor(child) for each child of parent; visitor returns a CXChildVisitResult.
template <class Visitor>
void visitCursorChildren(const LibClangApi& lib, CXCursor parent, Visitor&& visitor)
{
    auto trampoline = [](CXCursor cursor, CXCursor, CXClientData data) -> CXChildVisitResult {
        return (*static_cast<std::remove_reference_t<Visitor>*>(data))(cursor);
    };
    lib.clang_visitChildren(parent, trampoline, &visitor);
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
