// forge keys: the schema reference on a parameter, the key paths it allows, libclang loaded at run
// time, and parsing one unit (keys design, "The contract", "Command" and "Decisions").
#include "forge.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <clang-c/Index.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <set>
#include <tuple>
#include <type_traits>

// --- Schema references and key sets (keys design, "The contract") ---

namespace {

// Why following a `$ref` or resolving a pointer failed. foreign: the reference leaves the file,
// which a pointer in an annotation rejects and a key walk reports as unchecked.
struct RefFailure {
    enum class Kind {
        foreign,
        cycle,
        unresolved
    };
    Kind kind;
    std::string message;
};

// The `$ref` values being resolved, outermost first: one met again is a cycle.
using RefChain = std::vector<std::string>;

std::string replaceAll(std::string text, std::string_view from, std::string_view to)
{
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
        text.replace(at, from.size(), to);
    return text;
}

// The reference tokens of a JSON Pointer, escapes decoded: "~1" to '/' first and then "~0" to '~'
// (RFC 6901 section 4), so "~01" is the two characters "~1", not '/'.
std::expected<std::vector<std::string>, std::string> pointerTokens(std::string_view pointer)
{
    std::vector<std::string> tokens;
    if (pointer.empty())
        return tokens;
    if (pointer.front() != '/')
        return std::unexpected("pointer \"" + std::string(pointer) + "\" does not start with '/'");
    for (std::size_t start = 1; start <= pointer.size();) {
        std::size_t end = pointer.find('/', start);
        if (end == std::string_view::npos)
            end = pointer.size();
        std::string token(pointer.substr(start, end - start));
        for (std::size_t at = token.find('~'); at != std::string::npos; at = token.find('~', at + 1))
            if (at + 1 >= token.size() || (token[at + 1] != '0' && token[at + 1] != '1'))
                return std::unexpected("pointer \"" + std::string(pointer) + "\" has a '~' not followed by 0 or 1");
        tokens.push_back(replaceAll(replaceAll(std::move(token), "~1", "/"), "~0", "~"));
        start = end + 1;
    }
    return tokens;
}

std::expected<const JsonValue*, RefFailure> followRefs(const JsonValue& document, const JsonValue* value, RefChain& chain);

// What pointer reaches in document, following local `$ref`s at every token and at the target.
std::expected<const JsonValue*, RefFailure> resolveIn(const JsonValue& document, std::string_view pointer, RefChain& chain)
{
    auto tokens = pointerTokens(pointer);
    if (!tokens)
        return std::unexpected(RefFailure{ RefFailure::Kind::unresolved, tokens.error() });
    const JsonValue* current = &document;
    if (tokens->empty())
        return followRefs(document, current, chain);
    for (const std::string& token : *tokens) {
        const JsonValue* next = nullptr;
        if (current->isObject())
            next = current->get(token);
        else if (current->isArray() && !token.empty() && std::all_of(token.begin(), token.end(), [](char c) { return c >= '0' && c <= '9'; }) &&
                 (token.size() == 1 || token.front() != '0')) {
            // RFC 6901: an index is decimal digits without a leading zero. Past the end reaches
            // nothing.
            std::size_t index = token.size() > 9 ? current->arrVal.size() : static_cast<std::size_t>(std::stoul(token));
            if (index < current->arrVal.size())
                next = &current->arrVal[index];
        }
        if (next == nullptr)
            return std::unexpected(RefFailure{ RefFailure::Kind::unresolved,
                                               "pointer \"" + std::string(pointer) + "\" reaches nothing at \"" + token + "\"" });
        auto followed = followRefs(document, next, chain);
        if (!followed)
            return followed;
        current = *followed;
    }
    return current;
}

// value, or what its `$ref` reaches when it is an object holding a local one (a value starting with
// '#'; siblings of `$ref` are ignored).
std::expected<const JsonValue*, RefFailure> followRefs(const JsonValue& document, const JsonValue* value, RefChain& chain)
{
    if (!value->isObject())
        return value;
    const JsonValue* ref = value->get("$ref");
    if (ref == nullptr || !ref->isString())
        return value;
    const std::string& target = ref->strVal;
    if (!target.starts_with('#'))
        return std::unexpected(RefFailure{ RefFailure::Kind::foreign, "$ref to another file (\"" + target + "\")" });
    if (std::find(chain.begin(), chain.end(), target) != chain.end())
        return std::unexpected(RefFailure{ RefFailure::Kind::cycle, "$ref cycle through \"" + target + "\"" });
    chain.push_back(target);
    auto reached = resolveIn(document, std::string_view(target).substr(1), chain);
    chain.pop_back();
    return reached;
}

const char* kindName(const JsonValue& value)
{
    switch (value.kind) {
    case JsonValue::Kind::nullValue: return "null";
    case JsonValue::Kind::boolean:   return "a boolean";
    case JsonValue::Kind::number:    return "a number";
    case JsonValue::Kind::string:    return "a string";
    case JsonValue::Kind::array:     return "an array";
    case JsonValue::Kind::object:    return "an object";
    }
    return "a value";
}

// Fails on a property name containing '.' in properties or in any `properties` object under it,
// through nested `properties` and local `$ref`s: a path cannot reach such a name. path: where
// properties is, for the message. visited: the `$ref`s already followed, since a recursive schema
// reaches itself again. A `$ref` to another file is not followed: a key walk reports it as
// unchecked.
std::expected<void, std::string> rejectDottedNames(const JsonValue& document, const JsonValue& properties, const std::string& path,
                                                   std::vector<std::string>& visited)
{
    for (std::size_t i = 0; i < properties.objKeys.size(); ++i) {
        const std::string& name = properties.objKeys[i];
        if (name.find('.') != std::string::npos)
            return std::unexpected("property name \"" + name + "\" contains '.', which a key path cannot reach (at " + path + ")");
        const JsonValue* schema = &properties.objVals[i];
        std::string where = path + "/" + name;
        const JsonValue* ref = schema->isObject() ? schema->get("$ref") : nullptr;
        if (ref != nullptr && ref->isString() && ref->strVal.starts_with('#')) {
            if (std::find(visited.begin(), visited.end(), ref->strVal) != visited.end())
                continue;
            visited.push_back(ref->strVal);
            where = ref->strVal.substr(1);
        }
        RefChain chain;
        auto followed = followRefs(document, schema, chain);
        if (!followed) {
            if (followed.error().kind == RefFailure::Kind::foreign)
                continue;
            return std::unexpected(followed.error().message);
        }
        const JsonValue* nested = (*followed)->isObject() ? (*followed)->get("properties") : nullptr;
        if (nested != nullptr && nested->isObject())
            if (auto inner = rejectDottedNames(document, *nested, where + "/properties", visited); !inner)
                return inner;
    }
    return {};
}

} // namespace

std::expected<std::optional<KeysAnnotation>, std::string> parseKeysAnnotation(std::string_view text)
{
    using Kind = KeysAnnotation::Kind;
    constexpr std::string_view parameterOfPrefix = "forge.keys.parameterOf:";
    if (text.starts_with(parameterOfPrefix)) {
        std::string_view digits = text.substr(parameterOfPrefix.size());
        std::string quoted = "annotation \"" + std::string(text) + "\" has an index ";
        if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
            return std::unexpected(quoted + "that is not a number");
        // Nine digits keep the value in 32 bits; no function has so many parameters.
        if (digits.size() > 9)
            return std::unexpected(quoted + "too large to name a parameter");
        return std::optional<KeysAnnotation>(KeysAnnotation{ Kind::parameterOf, {}, static_cast<std::size_t>(std::stoul(std::string(digits))) });
    }
    constexpr std::string_view classKeyText = "forge.keys.classKey";
    if (text.starts_with(classKeyText)) {
        if (text.size() != classKeyText.size())
            return std::unexpected("annotation \"" + std::string(text) + "\" has text after forge.keys.classKey");
        return std::optional<KeysAnnotation>(KeysAnnotation{ Kind::classKey, {} });
    }
    constexpr std::string_view keysPrefix = "forge.keys:";
    constexpr std::string_view objectPrefix = "forge.keys.object:";
    constexpr std::string_view classPrefix = "forge.keys.class:";
    Kind kind = Kind::keys;
    std::string_view reference;
    if (text.starts_with(keysPrefix))
        reference = text.substr(keysPrefix.size());
    else if (text.starts_with(objectPrefix)) {
        reference = text.substr(objectPrefix.size());
        kind = Kind::object;
    } else if (text.starts_with(classPrefix)) {
        reference = text.substr(classPrefix.size());
        kind = Kind::classSet;
    } else
        return std::optional<KeysAnnotation>();
    std::size_t hash = reference.find('#');
    if (hash == std::string_view::npos)
        return std::unexpected("annotation \"" + std::string(text) + "\" has no '#' between the file and the pointer");
    if (hash == 0)
        return std::unexpected("annotation \"" + std::string(text) + "\" has an empty file");
    if (hash + 1 == reference.size())
        return std::unexpected("annotation \"" + std::string(text) + "\" has an empty pointer");
    return std::optional<KeysAnnotation>(KeysAnnotation{ kind, KeysReference{ std::string(reference.substr(0, hash)), std::string(reference.substr(hash + 1)) } });
}

std::expected<const JsonValue*, std::string> resolveJsonPointer(const JsonValue& document, std::string_view pointer)
{
    RefChain chain;
    auto reached = resolveIn(document, pointer, chain);
    if (!reached)
        return std::unexpected(reached.error().message);
    return *reached;
}

std::expected<KeySet, std::string> keySetFromDocument(std::shared_ptr<const JsonValue> document, const KeysReference& reference)
{
    std::string where = reference.file + "#" + reference.pointer;
    auto target = resolveJsonPointer(*document, reference.pointer);
    if (!target)
        return std::unexpected(where + ": " + target.error());
    const JsonValue& value = **target;
    KeySet set;
    set.document = document;
    if (value.isArray()) {
        for (std::size_t i = 0; i < value.arrVal.size(); ++i) {
            if (!value.arrVal[i].isString())
                return std::unexpected(where + ": element " + std::to_string(i) + " is " + kindName(value.arrVal[i]) + ", not a string");
            set.values.push_back(value.arrVal[i].strVal);
        }
        return set;
    }
    if (!value.isObject())
        return std::unexpected(where + ": reaches " + kindName(value) + ", neither a properties object nor an array of strings");
    // A properties object maps names to schemas; a schema holds keywords such as "type" with other
    // values.
    for (std::size_t i = 0; i < value.objKeys.size(); ++i)
        if (!value.objVals[i].isObject() && !value.objVals[i].isBool())
            return std::unexpected(where + ": reaches an object that is not a properties object (member \"" + value.objKeys[i] +
                                   "\" is " + kindName(value.objVals[i]) + ", not a schema)");
    std::vector<std::string> visited;
    if (auto dotted = rejectDottedNames(*document, value, reference.pointer, visited); !dotted)
        return std::unexpected(where + ": " + dotted.error());
    set.paths = true;
    set.properties = &value;
    return set;
}

std::expected<KeySet, std::string> loadKeySet(const KeysReference& reference, std::string_view baseDirectory)
{
    std::string path = joinPath(baseDirectory, reference.file);
    auto text = readFile(path);
    if (!text)
        return std::unexpected(text.error());
    auto document = parseJson(*text);
    if (!document)
        return std::unexpected(path + " is not valid JSON");
    return keySetFromDocument(std::make_shared<const JsonValue>(std::move(*document)), reference);
}

namespace {

// The `properties` object below a member of a properties object, after its local `$ref`s: null when
// its schema has none. A construct that can widen or narrow the names, or a `$ref` that cannot be
// followed, gives an unchecked verdict naming it.
std::expected<const JsonValue*, KeyVerdict> propertiesBelow(const KeySet& set, const JsonValue* member)
{
    RefChain chain;
    auto schema = followRefs(*set.document, member, chain);
    if (!schema)
        return std::unexpected(KeyVerdict{ KeyVerdict::Kind::unchecked, schema.error().kind == RefFailure::Kind::foreign ? "$ref to another file" : schema.error().message });
    // Each of these can widen or narrow the names the member's schema declares.
    for (const char* construct : { "allOf", "anyOf", "oneOf", "not", "patternProperties", "if", "then", "else", "dependentSchemas", "items" })
        if ((*schema)->get(construct) != nullptr)
            return std::unexpected(KeyVerdict{ KeyVerdict::Kind::unchecked, construct });
    const JsonValue* next = (*schema)->get("properties");
    return next != nullptr && next->isObject() ? next : nullptr;
}

// Whether a member of a properties object is an object or a parameter (keys design, "Objects and
// handles"). detail: for unchecked, why it cannot be told.
struct MemberClass {
    enum class Kind {
        object,
        parameter,
        unchecked
    };
    Kind kind;
    std::string detail;
};

MemberClass classifyMember(const KeySet& set, const JsonValue* member)
{
    RefChain chain;
    auto schema = followRefs(*set.document, member, chain);
    if (!schema)
        return { MemberClass::Kind::unchecked, "its schema cannot be read: " + schema.error().message };
    const JsonValue* type = (*schema)->get("type");
    if (type != nullptr && type->isArray()) {
        bool holdsObject = std::any_of(type->arrVal.begin(), type->arrVal.end(), [](const JsonValue& entry) { return entry.isString() && entry.strVal == "object"; });
        if (holdsObject && type->arrVal.size() > 1)
            return { MemberClass::Kind::unchecked, "its type is an array holding \"object\" and another type" };
        if (holdsObject)
            return { MemberClass::Kind::object, "" };
    }
    const JsonValue* properties = (*schema)->get("properties");
    if ((properties != nullptr && properties->isObject()) || (type != nullptr && type->isString() && type->strVal == "object"))
        return { MemberClass::Kind::object, "" };
    return { MemberClass::Kind::parameter, "" };
}

} // namespace

KeyVerdict checkKey(const KeySet& set, std::string_view key)
{
    using Kind = KeyVerdict::Kind;
    if (!set.paths)
        return std::find(set.values.begin(), set.values.end(), key) != set.values.end() ? KeyVerdict{ Kind::valid, "" }
                                                                                        : KeyVerdict{ Kind::notValid, std::string(key) };
    std::vector<std::string> segments;
    for (std::size_t start = 0; start <= key.size();) {
        std::size_t end = key.find('.', start);
        if (end == std::string_view::npos)
            end = key.size();
        segments.emplace_back(key.substr(start, end - start));
        start = end + 1;
    }
    const JsonValue* properties = set.properties;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const JsonValue* member = properties->get(segments[i]);
        if (member == nullptr)
            return { Kind::notValid, segments[i] };
        if (i + 1 == segments.size())
            return { Kind::valid, "", member };
        auto below = propertiesBelow(set, member);
        if (!below)
            return below.error();
        if (*below == nullptr)
            return { Kind::notValid, segments[i + 1] };
        properties = *below;
    }
    return { Kind::valid, "" };
}

// --- libclang at run time (keys design, "Decisions": forge.exe does not link it) ---

// Every libclang function forge uses. The declared types come from clang-c/Index.h, so a signature
// cannot drift from the header the pinned LLVM ships.
#define FORGE_LIBCLANG_FUNCTIONS(X)         \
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
    X(clang_getFileName)                    \
    X(clang_File_tryGetRealPathName)        \
    X(clang_getExpansionLocation)           \
    X(clang_Location_isInSystemHeader)      \
    X(clang_Range_isNull)                   \
    X(clang_getTranslationUnitCursor)       \
    X(clang_visitChildren)                  \
    X(clang_getCursorKind)                  \
    X(clang_getCursorSpelling)              \
    X(clang_getCursorUSR)                   \
    X(clang_getCursorLocation)              \
    X(clang_getCursorExtent)                \
    X(clang_getCursorReferenced)            \
    X(clang_getCursorSemanticParent)        \
    X(clang_getCursorType)                  \
    X(clang_getCursorResultType)            \
    X(clang_Cursor_getStorageClass)         \
    X(clang_getCursorBinaryOperatorKind)    \
    X(clang_getCursorUnaryOperatorKind)     \
    X(clang_getTypeSpelling)                \
    X(clang_getCanonicalType)               \
    X(clang_getPointeeType)                 \
    X(clang_getTypeDeclaration)             \
    X(clang_getArrayElementType)            \
    X(clang_Type_getTemplateArgumentAsType) \
    X(clang_isConstQualifiedType)           \
    X(clang_isExpression)                   \
    X(clang_Cursor_isNull)                  \
    X(clang_equalCursors)                   \
    X(clang_Cursor_getNumArguments)         \
    X(clang_Cursor_getArgument)             \
    X(clang_Cursor_getVarDeclInitializer)   \
    X(clang_getOverriddenCursors)           \
    X(clang_disposeOverriddenCursors)       \
    X(clang_getSpecializedCursorTemplate)   \
    X(clang_CXXMethod_isStatic)             \
    X(clang_tokenize)                       \
    X(clang_getTokenKind)                   \
    X(clang_getTokenSpelling)               \
    X(clang_disposeTokens)                  \
    X(clang_getRangeStart)                  \
    X(clang_getInclusions)                  \
    X(clang_getCursorDefinition)            \
    X(clang_getTemplateCursorKind)          \
    X(clang_visitCXXBaseClasses)

struct LibClangModule {
    void* handle = nullptr;
    // lib/clang/<major> of the LLVM the library came from, where clang's own headers (stddef.h)
    // are. Passed on every parse: libclang loaded into forge on Linux could not find its own
    // install directory ("InstalledDir:" empty under -v) and searched the relative
    // lib/clang/23/include, failing every unit with "'stddef.h' file not found" (seen on Linux CI).
    std::string resourceDirectory;
    decltype(&clang_getClangVersion) clang_getClangVersion = nullptr;
    decltype(&clang_getCString) clang_getCString = nullptr;
    decltype(&clang_disposeString) clang_disposeString = nullptr;
    decltype(&clang_parseTranslationUnit2) clang_parseTranslationUnit2 = nullptr;
    decltype(&clang_getNumDiagnostics) clang_getNumDiagnostics = nullptr;
    decltype(&clang_getDiagnostic) clang_getDiagnostic = nullptr;
    decltype(&clang_disposeDiagnostic) clang_disposeDiagnostic = nullptr;
    decltype(&clang_getDiagnosticSeverity) clang_getDiagnosticSeverity = nullptr;
    decltype(&clang_getDiagnosticLocation) clang_getDiagnosticLocation = nullptr;
    decltype(&clang_getDiagnosticSpelling) clang_getDiagnosticSpelling = nullptr;
    decltype(&clang_getSpellingLocation) clang_getSpellingLocation = nullptr;
    decltype(&clang_getFileName) clang_getFileName = nullptr;
};

void LibClangModuleDeleter::operator()(LibClangModule* module) const
{
    if (module == nullptr)
        return;
    if (module->handle != nullptr) {
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(module->handle));
#else
        dlclose(module->handle);
#endif
    }
    delete module;
}

std::string_view libClangResourceDirectory(const LibClangModule& module)
{
    return module.resourceDirectory;
}

namespace {

std::string takeModuleString(const LibClangModule& module, CXString string)
{
    const char* text = module.clang_getCString(string);
    std::string copy = text != nullptr ? text : "";
    module.clang_disposeString(string);
    return copy;
}

} // namespace

std::expected<LibClangModuleHandle, std::string> openLibClangModule(std::string_view path,
                                                                    std::string_view version,
                                                                    std::span<const LibClangSymbolSlot> slots)
{
    LibClangModuleHandle module(new LibClangModule);
    std::string name(path);
    // The library is bin/libclang.dll or lib/libclang.so.<version>, two levels below the LLVM root.
    std::u8string root = pathFromUtf8(name).parent_path().parent_path().generic_u8string();
    module->resourceDirectory = std::string(root.begin(), root.end()) + "/lib/clang/" +
                                std::string(version.substr(0, version.find('.')));
#ifdef _WIN32
    module->handle = LoadLibraryW(utf8ToUtf16(name).c_str());
    std::string reason = "Windows error " + std::to_string(GetLastError());
#else
    module->handle = dlopen(name.c_str(), RTLD_NOW | RTLD_LOCAL);
    const char* loadError = dlerror();
    std::string reason = loadError != nullptr ? loadError : "unknown error";
#endif
    if (module->handle == nullptr)
        return std::unexpected("cannot load libclang from " + name + " (" + reason +
                               "); bash toolkit/fetchLlvm.sh puts LLVM " + std::string(version) +
                               " in the toolchain cache");
    auto symbol = [&](const char* fn) -> void* {
#ifdef _WIN32
        return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(module->handle), fn));
#else
        return dlsym(module->handle, fn);
#endif
    };
    auto resolveInto = [&](const char* fn, void** target) -> std::expected<void, std::string> {
        *target = symbol(fn);
        if (*target == nullptr)
            return std::unexpected(name + " lacks the function " + fn + ", so it is not libclang");
        return {};
    };
    const std::array<LibClangSymbolSlot, 12> coreSlots = { {
        { "clang_getClangVersion", reinterpret_cast<void**>(&module->clang_getClangVersion) },
        { "clang_getCString", reinterpret_cast<void**>(&module->clang_getCString) },
        { "clang_disposeString", reinterpret_cast<void**>(&module->clang_disposeString) },
        { "clang_parseTranslationUnit2", reinterpret_cast<void**>(&module->clang_parseTranslationUnit2) },
        { "clang_getNumDiagnostics", reinterpret_cast<void**>(&module->clang_getNumDiagnostics) },
        { "clang_getDiagnostic", reinterpret_cast<void**>(&module->clang_getDiagnostic) },
        { "clang_disposeDiagnostic", reinterpret_cast<void**>(&module->clang_disposeDiagnostic) },
        { "clang_getDiagnosticSeverity", reinterpret_cast<void**>(&module->clang_getDiagnosticSeverity) },
        { "clang_getDiagnosticLocation", reinterpret_cast<void**>(&module->clang_getDiagnosticLocation) },
        { "clang_getDiagnosticSpelling", reinterpret_cast<void**>(&module->clang_getDiagnosticSpelling) },
        { "clang_getSpellingLocation", reinterpret_cast<void**>(&module->clang_getSpellingLocation) },
        { "clang_getFileName", reinterpret_cast<void**>(&module->clang_getFileName) },
    } };
    for (const LibClangSymbolSlot& slot : coreSlots) {
        if (auto ok = resolveInto(slot.name, slot.target); !ok)
            return std::unexpected(ok.error());
    }
    for (const LibClangSymbolSlot& slot : slots) {
        if (auto ok = resolveInto(slot.name, slot.target); !ok)
            return std::unexpected(ok.error());
    }
    std::string reported = takeModuleString(*module, module->clang_getClangVersion());
    if (auto checked = checkLibClangVersion(reported, version); !checked)
        return std::unexpected(name + ": " + checked.error());
    return module;
}

std::string formatLibClangError(const LibClangError& error)
{
    return error.file + ":" + std::to_string(error.line) + ":" + std::to_string(error.column) + ": " +
           (error.fatal ? "fatal error: " : "error: ") + error.message;
}

std::expected<std::vector<LibClangError>, std::string> parseLibClangTuErrors(
    const LibClangModule& module, void* index, std::string_view source, std::span<const std::string> arguments,
    void*& tuOut, unsigned parseOptions, const std::string* mainContents)
{
    std::vector<const char*> pointers;
    pointers.reserve(arguments.size());
    for (const std::string& argument : arguments)
        pointers.push_back(argument.c_str());
    std::string sourceCopy(source);
    CXUnsavedFile unsaved{ sourceCopy.c_str(), mainContents != nullptr ? mainContents->data() : nullptr,
                           mainContents != nullptr ? static_cast<unsigned long>(mainContents->size()) : 0 };
    CXTranslationUnit tu = nullptr;
    CXErrorCode code = module.clang_parseTranslationUnit2(static_cast<CXIndex>(index), sourceCopy.c_str(),
                                                          pointers.data(), static_cast<int>(pointers.size()),
                                                          mainContents != nullptr ? &unsaved : nullptr,
                                                          mainContents != nullptr ? 1 : 0, parseOptions, &tu);
    tuOut = tu;
    if (code != CXError_Success || tu == nullptr)
        return std::unexpected(sourceCopy + ": libclang could not parse the unit (error code " +
                               std::to_string(static_cast<int>(code)) + ")");
    std::vector<LibClangError> errors;
    unsigned count = module.clang_getNumDiagnostics(tu);
    for (unsigned i = 0; i < count; ++i) {
        CXDiagnostic diagnostic = module.clang_getDiagnostic(tu, i);
        CXDiagnosticSeverity severity = module.clang_getDiagnosticSeverity(diagnostic);
        if (severity == CXDiagnostic_Error || severity == CXDiagnostic_Fatal) {
            CXFile file = nullptr;
            LibClangError error;
            module.clang_getSpellingLocation(module.clang_getDiagnosticLocation(diagnostic), &file, &error.line,
                                             &error.column, nullptr);
            error.file = file != nullptr ? takeModuleString(module, module.clang_getFileName(file)) : sourceCopy;
            error.fatal = severity == CXDiagnostic_Fatal;
            error.message = takeModuleString(module, module.clang_getDiagnosticSpelling(diagnostic));
            errors.push_back(std::move(error));
        }
        module.clang_disposeDiagnostic(diagnostic);
    }
    return errors;
}

std::expected<void, std::string> parseLibClangTu(const LibClangModule& module, void* index,
                                                 std::string_view source,
                                                 std::span<const std::string> arguments,
                                                 void*& tuOut, unsigned parseOptions)
{
    auto errors = parseLibClangTuErrors(module, index, source, arguments, tuOut, parseOptions);
    if (!errors)
        return std::unexpected(errors.error());
    std::string text;
    for (const LibClangError& error : *errors) {
        if (!text.empty())
            text += '\n';
        text += formatLibClangError(error);
    }
    if (!text.empty())
        return std::unexpected(std::move(text));
    return {};
}

struct LibClang {
    LibClangModuleHandle module;
    std::string resourceDirectory;
#define FORGE_LIBCLANG_MEMBER(name) decltype(&name) name = nullptr;
    FORGE_LIBCLANG_FUNCTIONS(FORGE_LIBCLANG_MEMBER)
#undef FORGE_LIBCLANG_MEMBER
};

void LibClangDeleter::operator()(LibClang* library) const
{
    delete library;
}

std::string libClangPath(std::string_view cacheRoot)
{
    std::string directory = toolchainDirectory(cacheRoot);
    if (directory.empty())
        return std::string();
#ifdef _WIN32
    return directory + "\\libclang.dll";
#else
    return directory.substr(0, directory.size() - std::string_view("/bin").size()) + "/lib/libclang.so." + std::string(clangFormatVersion);
#endif
}

std::expected<void, std::string> checkLibClangVersion(std::string_view reported, std::string_view expected)
{
    std::string version = parseToolVersion(reported);
    if (version.empty() || version != expected)
        return std::unexpected("libclang reports \"" + std::string(reported) + "\", not LLVM " + std::string(expected));
    return {};
}

namespace {

// A C string from a libclang string, which is disposed.
std::string takeString(const LibClang& library, CXString string)
{
    const char* text = library.clang_getCString(string);
    std::string copy = text != nullptr ? text : "";
    library.clang_disposeString(string);
    return copy;
}

// The path of a file libclang reports: its real path, else the name it was reached by.
std::string fileNameOf(const LibClang& library, CXFile file)
{
    if (file == nullptr)
        return std::string();
    std::string real = takeString(library, library.clang_File_tryGetRealPathName(file));
    return real.empty() ? takeString(library, library.clang_getFileName(file)) : real;
}

} // namespace

std::expected<LibClangHandle, std::string> loadLibClang(std::string_view path, std::string_view version)
{
    LibClangHandle library(new LibClang);
    std::vector<LibClangSymbolSlot> slots;
#define FORGE_LIBCLANG_SLOT(fn) slots.push_back({ #fn, reinterpret_cast<void**>(&library->fn) });
    FORGE_LIBCLANG_FUNCTIONS(FORGE_LIBCLANG_SLOT)
#undef FORGE_LIBCLANG_SLOT
    auto opened = openLibClangModule(path, version, slots);
    if (!opened)
        return std::unexpected(opened.error());
    library->resourceDirectory = std::string(libClangResourceDirectory(**opened));
    library->module = std::move(*opened);
    return library;
}

std::string libClangVersion(const LibClang& library)
{
    return takeString(library, library.clang_getClangVersion());
}

// --- Parsing one unit (keys design, "Command") ---

namespace {

// Whether argument names the unit's source file, however the database spells it.
bool namesUnit(const CompileCommand& command, std::string_view argument)
{
    auto absolute = [&](std::string_view path) {
        std::string joined = slashes(isAbsolutePath(path) ? std::string(path) : joinPath(command.directory, path));
#ifdef _WIN32
        // Windows paths are case-insensitive, so a database may spell the file in another case.
        for (char& c : joined)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
        return joined;
    };
    return absolute(argument) == absolute(command.file);
}

// Whether argument makes warnings errors. forge keys reads only what is an error anyway: libclang
// adds -fno-spell-checking and -fallow-editor-placeholders itself, clang-cl warns that it ignores
// them, and /WX made each of those an error that ended the unit (2026-10-27, Windows: all 14 units
// of forge's own database).
bool promotesWarnings(std::string_view argument)
{
    return argument == "/WX" || argument.starts_with("-Werror") || argument.starts_with("/clang:-Werror");
}

} // namespace

std::vector<std::string> libClangArguments(const CompileCommand& command)
{
    std::vector<std::string> result;
    const bool clStyle = isClStyle(command);
    if (clStyle)
        result.push_back("--driver-mode=cl");
    for (std::size_t i = 1; i < command.arguments.size(); ++i) {
        std::string arg = slashedOpenMp(command.arguments[i], clStyle);
        // Drop depfile and object-output flags so read-only libclang parses never try to write
        // `.d`/`.o` files relative to a different build directory when run from repo root.
        if (arg == "-MF" || arg == "-MT" || arg == "-MQ" || arg == "-o") {
            ++i;
            continue;
        }
        if (arg == "-M" || arg == "-MM" || arg == "-MD" || arg == "-MMD" || arg == "-MP" || arg == "-MG" ||
            arg == "-MV" || arg.starts_with("-MF") || arg.starts_with("-MT") || arg.starts_with("-MQ") ||
            arg.starts_with("-o") || arg.starts_with("/Fo") || arg.starts_with("/Fd") ||
            arg.starts_with("/Fp") || arg == "/FS")
            continue;
        if (!namesUnit(command, arg) && !promotesWarnings(arg))
            result.push_back(std::move(arg));
    }
    result.push_back("-DFORGE_KEYS");
    // clang-cl's driver ignores a bare -working-directory (measured 2026-10-22: a relative /I then
    // resolved against forge's directory); /clang: passes it through.
    if (clStyle) {
        result.push_back("/clang:-working-directory=" + command.directory);
    } else {
        result.push_back("-working-directory");
        result.push_back(command.directory);
    }
    return result;
}

struct ParsedUnit {
    const LibClang* library;
    CXIndex index;
    CXTranslationUnit unit;
};

void ParsedUnitDeleter::operator()(ParsedUnit* parsed) const
{
    // The translation unit goes before the index it was made in.
    if (parsed->unit != nullptr)
        parsed->library->clang_disposeTranslationUnit(parsed->unit);
    parsed->library->clang_disposeIndex(parsed->index);
    delete parsed;
}

std::expected<ParsedUnitHandle, std::string> parseUnit(const LibClang& library, const CompileCommand& command)
{
    std::vector<std::string> arguments = libClangArguments(command);
    arguments.push_back("-resource-dir=" + library.resourceDirectory);
    // libclang runs in forge's working directory, so the source path is made absolute here.
    std::string source = isAbsolutePath(command.file) ? command.file : joinPath(command.directory, command.file);
    ParsedUnitHandle parsed(new ParsedUnit{ &library, library.clang_createIndex(0, 0), nullptr });
    void* rawTu = nullptr;
    auto ok = parseLibClangTu(*library.module, parsed->index, source, arguments, rawTu);
    parsed->unit = static_cast<CXTranslationUnit>(rawTu);
    if (!ok)
        return std::unexpected(ok.error());
    return parsed;
}

// --- Checking one parsed unit (keys design, "The check") ---

namespace {

// Calls visitor(child) for each child of parent in order; visitor returns a CXChildVisitResult.
template <class Visitor>
void visitChildren(const LibClang& library, CXCursor parent, Visitor&& visitor)
{
    auto trampoline = [](CXCursor cursor, CXCursor, CXClientData data) -> CXChildVisitResult {
        return (*static_cast<std::remove_reference_t<Visitor>*>(data))(cursor);
    };
    library.clang_visitChildren(parent, trampoline, &visitor);
}

std::vector<CXCursor> childrenOf(const LibClang& library, CXCursor parent)
{
    std::vector<CXCursor> children;
    visitChildren(library, parent, [&](CXCursor child) {
        children.push_back(child);
        return CXChildVisit_Continue;
    });
    return children;
}

bool isFunctionLike(CXCursorKind kind)
{
    return kind == CXCursor_FunctionDecl || kind == CXCursor_CXXMethod || kind == CXCursor_Constructor || kind == CXCursor_Destructor ||
           kind == CXCursor_ConversionFunction || kind == CXCursor_FunctionTemplate;
}

// The declarations that can carry a class key set and be the class of an object.
bool isClass(CXCursorKind kind)
{
    return kind == CXCursor_StructDecl || kind == CXCursor_ClassDecl || kind == CXCursor_ClassTemplate;
}

// The annotation prefix a kind is written with, for messages.
const char* annotationName(KeysAnnotation::Kind kind)
{
    switch (kind) {
    case KeysAnnotation::Kind::keys:        return "forge.keys";
    case KeysAnnotation::Kind::object:      return "forge.keys.object";
    case KeysAnnotation::Kind::parameterOf: return "forge.keys.parameterOf";
    case KeysAnnotation::Kind::classSet:    return "forge.keys.class";
    case KeysAnnotation::Kind::classKey:    return "forge.keys.classKey";
    }
    return "forge.keys";
}

// The string a string literal's spelling holds, as libclang prints it: an optional prefix, then the
// characters in quotes with C escapes (octal for what is not printable). The value ends at its
// first NUL, as the C runtime reads it (keys design, "Survived"). Nothing for a spelling it cannot
// read.
std::optional<std::string> decodeLiteral(std::string_view spelling)
{
    std::size_t open = spelling.find('"');
    std::size_t close = spelling.rfind('"');
    if (open == std::string_view::npos || close <= open)
        return std::nullopt;
    std::string value;
    for (std::size_t i = open + 1; i < close; ++i) {
        char c = spelling[i];
        if (c != '\\') {
            value += c;
            continue;
        }
        if (++i >= close)
            return std::nullopt;
        constexpr std::string_view escapes = "abfnrtv\\\"'?";
        constexpr std::string_view values = "\a\b\f\n\r\t\v\\\"'?";
        std::size_t escape = escapes.find(spelling[i]);
        if (escape != std::string_view::npos) {
            value += values[escape];
        } else if (spelling[i] >= '0' && spelling[i] <= '7') {
            int octal = 0;
            for (int digits = 0; digits < 3 && i < close && spelling[i] >= '0' && spelling[i] <= '7'; ++digits, ++i)
                octal = octal * 8 + (spelling[i] - '0');
            --i;
            value += static_cast<char>(octal);
        } else {
            return std::nullopt;
        }
    }
    value.resize(value.find('\0') == std::string::npos ? value.size() : value.find('\0'));
    return value;
}

// The directory part of path, or "." when it has none.
std::string directoryOf(const std::string& path)
{
    std::size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? "." : path.substr(0, slash);
}

// Checks one unit in two passes (keys design, "The check"): collectDeclaration reads every rule,
// then checkNode looks at every call, so where a declaration sits relative to a call does not
// matter.
class UnitChecker
{
public:
    UnitChecker(const ParsedUnit& parsed, KeysSchemaCache& schemas) : library(*parsed.library), unit(parsed.unit), cache(schemas) {}

    KeysUnitResult run()
    {
        CXCursor root = library.clang_getTranslationUnitCursor(unit);
        visitChildren(library, root, [&](CXCursor cursor) {
            collectDeclaration(cursor);
            return CXChildVisit_Recurse;
        });
        combineRules();
        scope = root;
        checkTree(root);
        std::stable_sort(result.findings.begin(), result.findings.end(), [](const KeysFinding& a, const KeysFinding& b) {
            return std::tie(a.location.file, a.location.line, a.location.column) < std::tie(b.location.file, b.location.line, b.location.column);
        });
        return std::move(result);
    }

private:
    // One annotation on a parameter or a class. identity: what makes two annotations the same, the
    // kind with the schema's absolute path and the pointer, or the index. set: null for parameterOf
    // and classKey, which read no schema, and when the schema failed to load or an object rule's
    // does not reach a properties object; error then says why.
    struct Annotation {
        KeysAnnotation parsed;
        std::string identity;
        const KeySet* set;
        KeysLocation where;
        std::string error;

        // How a message about two different annotations on one parameter names this one.
        std::string describe() const
        {
            if (parsed.kind == KeysAnnotation::Kind::parameterOf)
                return "parameterOf " + std::to_string(parsed.index);
            if (parsed.kind == KeysAnnotation::Kind::classKey)
                return "classKey";
            return (parsed.kind == KeysAnnotation::Kind::object ? "object " : "") + parsed.reference.file + "#" + parsed.reference.pointer;
        }
    };

    // The rule of one parameter after every declaration of its function is combined.
    struct Slot {
        Annotation annotation;
        bool conflicted = false;

        bool usable() const
        {
            KeysAnnotation::Kind kind = annotation.parsed.kind;
            return !conflicted && (kind == KeysAnnotation::Kind::parameterOf || kind == KeysAnnotation::Kind::classKey || annotation.set != nullptr);
        }
    };

    // A forge annotation among a declaration's children: what it says, or why it cannot be read,
    // and where it is written.
    struct Written {
        std::expected<KeysAnnotation, std::string> parsed;
        KeysLocation where;
    };

    // The key sets a class takes (keys design, "Class key sets"): each with the class it is written
    // on, and why the class's set cannot be known.
    struct ClassSets {
        std::vector<std::pair<Annotation, std::string>> sets;
        std::vector<std::string> reasons;
    };

    // The rules of one function, or of every method linked by overriding, by parameter index.
    using Group = std::vector<std::optional<Slot>>;

    // A declaration with at least one annotated parameter. defaults: each parameter's default
    // argument, if it has one.
    struct Declaration {
        std::string usr;
        std::string name;
        std::vector<std::vector<Annotation>> annotations;
        std::vector<std::optional<CXCursor>> defaults;
    };

    // What an argument can be: the keys it may hold and the reasons it cannot be known.
    struct Folded {
        struct Candidate {
            std::string key;
            std::optional<KeysLocation> spelling;
        };
        std::vector<Candidate> candidates;
        std::vector<std::string> reasons;
    };

    const LibClang& library;
    CXTranslationUnit unit;
    KeysSchemaCache& cache;
    KeysUnitResult result;
    std::vector<Declaration> declarations;
    std::vector<std::pair<std::string, std::string>> overrideLinks;
    std::map<std::string, std::string> linked;
    std::map<std::string, Group> groups;
    std::set<std::string> names;
    // Where the references that are the callee of a call are, so that any other reference to an
    // annotated function is reported (keys design, "The check", "rule lost").
    std::set<std::pair<void*, unsigned>> called;
    // Why a local variable cannot be traced as a handle because its function writes it, by where it
    // is declared; nothing when it is not written. Each variable's function is scanned once.
    std::map<std::pair<void*, unsigned>, std::optional<std::string>> writes;
    // In pass 2, the innermost function or class around the cursor being checked: the class of an
    // implicit this.
    CXCursor scope{};
    // Where the class annotations already reported in pass 1 are, so a class's redeclarations do
    // not repeat them.
    std::set<std::string> classAnnotationsSeen;

    std::string text(CXString string) const { return takeString(library, string); }
    CXCursorKind kindOf(CXCursor cursor) const { return library.clang_getCursorKind(cursor); }
    std::string spellingOf(CXCursor cursor) const { return text(library.clang_getCursorSpelling(cursor)); }
    CXCursor referenced(CXCursor cursor) const { return library.clang_getCursorReferenced(cursor); }

    KeysLocation expansionOf(CXSourceLocation location) const
    {
        CXFile file = nullptr;
        KeysLocation where;
        library.clang_getExpansionLocation(location, &file, &where.line, &where.column, nullptr);
        where.file = fileNameOf(library, file);
        return where;
    }

    KeysLocation spellingLocationOf(CXSourceLocation location) const
    {
        CXFile file = nullptr;
        KeysLocation where;
        library.clang_getSpellingLocation(location, &file, &where.line, &where.column, nullptr);
        where.file = fileNameOf(library, file);
        return where;
    }

    // Where cursor's text starts, which for `holder.key` is not where its member name is.
    KeysLocation startOf(CXCursor cursor) const { return expansionOf(library.clang_getRangeStart(library.clang_getCursorExtent(cursor))); }

    std::pair<void*, unsigned> offsetOf(CXCursor cursor) const
    {
        CXFile file = nullptr;
        unsigned offset = 0;
        library.clang_getSpellingLocation(library.clang_getCursorLocation(cursor), &file, nullptr, nullptr, &offset);
        return { file, offset };
    }

    void report(KeysFinding::Kind kind, const KeysLocation& where, std::string message, std::optional<KeysLocation> spelling = std::nullopt)
    {
        result.findings.push_back(KeysFinding{ kind, where, std::move(message), std::move(spelling) });
    }

    // The representative of the methods linked to usr by overriding.
    std::string find(const std::string& usr)
    {
        auto it = linked.find(usr);
        if (it == linked.end())
            return usr;
        return it->second = find(it->second);
    }

    // Whether cursor is declared in namespace std, however deeply or inline-namespaced.
    bool inStd(CXCursor cursor) const
    {
        for (CXCursor scope = library.clang_getCursorSemanticParent(cursor); !library.clang_Cursor_isNull(scope) && kindOf(scope) != CXCursor_TranslationUnit;
             scope = library.clang_getCursorSemanticParent(scope))
            if (kindOf(scope) == CXCursor_Namespace && spellingOf(scope) == "std")
                return true;
        return false;
    }

    // Whether a variable of type is const, which for an array is its elements.
    bool isConstVariable(CXType type) const
    {
        if (library.clang_isConstQualifiedType(type))
            return true;
        CXType element = library.clang_getArrayElementType(type);
        return element.kind != CXType_Invalid && library.clang_isConstQualifiedType(element);
    }

    bool narrowCharacter(CXType type) const
    {
        CXTypeKind kind = library.clang_getCanonicalType(type).kind;
        return kind == CXType_Char_S || kind == CXType_Char_U;
    }

    // Whether a key can be passed as type: char pointers, std::string, std::string_view and
    // references to them (keys design, "The contract").
    bool narrowString(CXType type) const
    {
        CXType canonical = library.clang_getCanonicalType(type);
        if (canonical.kind == CXType_LValueReference || canonical.kind == CXType_RValueReference)
            canonical = library.clang_getCanonicalType(library.clang_getPointeeType(canonical));
        if (canonical.kind == CXType_Pointer)
            return narrowCharacter(library.clang_getPointeeType(canonical));
        if (canonical.kind == CXType_Record) {
            CXCursor declaration = library.clang_getTypeDeclaration(canonical);
            std::string name = spellingOf(declaration);
            if ((name == "basic_string" || name == "basic_string_view") && inStd(declaration))
                return narrowCharacter(library.clang_Type_getTemplateArgumentAsType(canonical, 0));
        }
        return false;
    }

    // The schema reference an annotation names, read relative to the directory of the file holding
    // the declaration (keys design, "The contract"); a failure is in the result's error, for the
    // caller to report at the annotation.
    Annotation loadAnnotation(const KeysAnnotation& parsed, const KeysLocation& where)
    {
        if (parsed.kind == KeysAnnotation::Kind::parameterOf)
            return Annotation{ parsed, "parameterOf:" + std::to_string(parsed.index), nullptr, where, {} };
        if (parsed.kind == KeysAnnotation::Kind::classKey)
            return Annotation{ parsed, "classKey", nullptr, where, {} };
        const KeysReference& reference = parsed.reference;
        std::string path = slashes(joinPath(directoryOf(where.file), reference.file));
        std::string setIdentity = path + "#" + reference.pointer;
        Annotation annotation{ parsed, (parsed.kind == KeysAnnotation::Kind::object ? "object:" : "") + setIdentity, nullptr, where, {} };
        // Kept whether the file loads or not: a missing one that later appears changes the unit's
        // cache key (keys design, "The cache").
        result.schemaFiles.insert(path);
        auto set = cache.sets.find(setIdentity);
        if (set == cache.sets.end()) {
            auto document = cache.documents.find(path);
            if (document == cache.documents.end()) {
                std::expected<std::shared_ptr<const JsonValue>, std::string> loaded = std::unexpected(std::string());
                if (auto content = readFile(path); !content)
                    loaded = std::unexpected(content.error());
                else if (auto parsed = parseJson(*content); !parsed)
                    loaded = std::unexpected(path + " is not valid JSON");
                else
                    loaded = std::make_shared<const JsonValue>(std::move(*parsed));
                document = cache.documents.emplace(path, std::move(loaded)).first;
            }
            std::expected<KeySet, std::string> keys = std::unexpected(std::string());
            if (document->second)
                keys = keySetFromDocument(*document->second, reference);
            else
                keys = std::unexpected(document->second.error());
            set = cache.sets.emplace(setIdentity, std::move(keys)).first;
        }
        if (!set->second)
            annotation.error = set->second.error();
        else if (parsed.kind == KeysAnnotation::Kind::object && !set->second->paths)
            annotation.error = reference.file + "#" + reference.pointer + ": reaches an array of strings, not a properties object, which forge.keys.object needs";
        else
            annotation.set = &*set->second;
        return annotation;
    }

    // The forge annotations on declaration (a parameter or a class) in the order written; other
    // tools' are left out. The one reader of annotations for parameters and classes alike.
    std::vector<Written> annotationsOn(CXCursor declaration)
    {
        std::vector<Written> found;
        for (CXCursor child : childrenOf(library, declaration)) {
            if (kindOf(child) != CXCursor_AnnotateAttr)
                continue;
            auto parsed = parseKeysAnnotation(spellingOf(child));
            KeysLocation where = expansionOf(library.clang_getCursorLocation(child));
            if (!parsed)
                found.push_back(Written{ std::unexpected(parsed.error()), where });
            else if (*parsed)
                found.push_back(Written{ **parsed, where });
        }
        return found;
    }

    // The key set an annotation on the class named name gives, or why it gives none.
    std::expected<Annotation, std::string> classSetOf(const Written& written, const std::string& name)
    {
        if (!written.parsed)
            return std::unexpected(written.parsed.error());
        if (written.parsed->kind != KeysAnnotation::Kind::classSet)
            return std::unexpected(std::string(annotationName(written.parsed->kind)) + " on the class " + name + ": it belongs on a parameter");
        Annotation annotation = loadAnnotation(*written.parsed, written.where);
        if (!annotation.error.empty())
            return std::unexpected(annotation.error);
        return annotation;
    }

    // How messages name the class record: its type as written (`Mixin<MeshTag>`), or the name of a
    // class template, which has no type.
    std::string classNameOf(CXCursor record) const
    {
        CXType type = library.clang_getCursorType(record);
        return type.kind != CXType_Invalid ? text(library.clang_getTypeSpelling(type)) : spellingOf(record);
    }

    // The definition of a class, or the declaration itself when the unit has none.
    CXCursor definitionOf(CXCursor record) const
    {
        CXCursor definition = library.clang_getCursorDefinition(record);
        return library.clang_Cursor_isNull(definition) ? record : definition;
    }

    // Pass 1 for a class: reports each forge annotation on it that cannot give a key set, and two
    // different sets, once however many declarations of the class carry them.
    void collectClass(CXCursor record)
    {
        std::string name = classNameOf(record);
        std::optional<Annotation> first;
        for (const Written& written : annotationsOn(record)) {
            bool fresh = classAnnotationsSeen.insert(written.where.file + ":" + std::to_string(written.where.line) + ":" + std::to_string(written.where.column)).second;
            auto set = classSetOf(written, name);
            if (!set) {
                if (fresh)
                    report(KeysFinding::Kind::error, written.where, set.error());
            } else if (!first) {
                first = *set;
            } else if (first->identity != set->identity && fresh) {
                report(KeysFinding::Kind::error, written.where,
                       "class " + name + " has two different forge.keys.class references, " + first->describe() + " and " + set->describe());
            }
        }
    }

    // Whether function is a method with an object: not static, not a constructor, not free.
    bool hasObject(CXCursor function) const
    {
        CXCursorKind kind = kindOf(function) == CXCursor_FunctionTemplate ? library.clang_getTemplateCursorKind(function) : kindOf(function);
        return kind == CXCursor_CXXMethod && !library.clang_CXXMethod_isStatic(function);
    }

    // Pass 1 for one cursor: the annotations a function declaration's parameters carry, and the
    // links to the methods a method overrides.
    void collectDeclaration(CXCursor cursor)
    {
        if (isClass(kindOf(cursor)))
            return collectClass(cursor);
        if (!isFunctionLike(kindOf(cursor)))
            return;
        std::vector<CXCursor> parameters;
        for (CXCursor child : childrenOf(library, cursor))
            if (kindOf(child) == CXCursor_ParmDecl)
                parameters.push_back(child);
        Declaration declaration;
        declaration.annotations.resize(parameters.size());
        declaration.defaults.resize(parameters.size());
        bool annotated = false;
        for (std::size_t i = 0; i < parameters.size(); ++i) {
            for (CXCursor child : childrenOf(library, parameters[i]))
                if (library.clang_isExpression(kindOf(child)) && !declaration.defaults[i])
                    declaration.defaults[i] = child;
            for (const Written& written : annotationsOn(parameters[i])) {
                const KeysLocation& where = written.where;
                if (!written.parsed) {
                    report(KeysFinding::Kind::error, where, written.parsed.error());
                    continue;
                }
                const KeysAnnotation& annotation = *written.parsed;
                CXType type = library.clang_getCursorType(parameters[i]);
                std::string spelled = "forge.keys.parameterOf:" + std::to_string(annotation.index);
                if (annotation.kind == KeysAnnotation::Kind::classSet)
                    report(KeysFinding::Kind::error, where, "forge.keys.class on a parameter of " + spellingOf(cursor) + ": it belongs on a class");
                else if (!narrowString(type))
                    report(KeysFinding::Kind::error, where,
                           "forge.keys on a parameter of type \"" + text(library.clang_getTypeSpelling(type)) +
                               "\", which is not a narrow string (const char*, char*, std::string or std::string_view)");
                else if (annotation.kind == KeysAnnotation::Kind::parameterOf && annotation.index >= parameters.size())
                    report(KeysFinding::Kind::error, where,
                           spelled + " is past the " + std::to_string(parameters.size()) + " parameters of " + spellingOf(cursor));
                else if (annotation.kind == KeysAnnotation::Kind::parameterOf && annotation.index == i)
                    report(KeysFinding::Kind::error, where, spelled + " names the parameter it annotates");
                else if (annotation.kind == KeysAnnotation::Kind::object && library.clang_getCursorResultType(cursor).kind == CXType_Void)
                    report(KeysFinding::Kind::error, where,
                           "forge.keys.object on " + spellingOf(cursor) + ", which returns void, so there is no handle");
                else if (annotation.kind == KeysAnnotation::Kind::classKey && !hasObject(cursor))
                    report(KeysFinding::Kind::error, where,
                           "forge.keys.classKey on a parameter of " + spellingOf(cursor) +
                               ", which is not a non-static method, so there is no object to take a key set from");
                else {
                    Annotation loaded = loadAnnotation(annotation, where);
                    if (!loaded.error.empty())
                        report(KeysFinding::Kind::error, where, loaded.error);
                    declaration.annotations[i].push_back(std::move(loaded));
                }
                annotated = true;
            }
        }
        CXCursor* overridden = nullptr;
        unsigned count = 0;
        if (kindOf(cursor) == CXCursor_CXXMethod)
            library.clang_getOverriddenCursors(cursor, &overridden, &count);
        if (annotated || count > 0) {
            declaration.usr = text(library.clang_getCursorUSR(cursor));
            for (unsigned i = 0; i < count; ++i)
                overrideLinks.emplace_back(declaration.usr, text(library.clang_getCursorUSR(overridden[i])));
        }
        if (overridden != nullptr)
            library.clang_disposeOverriddenCursors(overridden);
        if (annotated) {
            declaration.name = spellingOf(cursor);
            declarations.push_back(std::move(declaration));
        }
    }

    // Between the passes: joins the methods linked by overriding, merges the annotations of every
    // declaration of a function and reports two different references for one parameter, then checks
    // each default argument once, at its declaration.
    void combineRules()
    {
        for (const auto& [derived, base] : overrideLinks) {
            std::string a = find(derived);
            std::string b = find(base);
            if (a != b)
                linked[b] = a;
        }
        // The parameter holding the object rule of each group, and the groups with two.
        std::map<std::string, std::size_t> objectParameter;
        std::set<std::string> twoObjects;
        for (const Declaration& declaration : declarations) {
            std::string groupName = find(declaration.usr);
            Group& group = groups[groupName];
            if (group.size() < declaration.annotations.size())
                group.resize(declaration.annotations.size());
            names.insert(declaration.name);
            for (std::size_t i = 0; i < declaration.annotations.size(); ++i) {
                for (const Annotation& annotation : declaration.annotations[i]) {
                    if (!group[i]) {
                        group[i] = Slot{ annotation };
                    } else if (group[i]->annotation.identity != annotation.identity) {
                        group[i]->conflicted = true;
                        report(KeysFinding::Kind::error, annotation.where,
                               "parameter " + std::to_string(i + 1) + " of " + declaration.name + " has two different forge.keys references, " +
                                   group[i]->annotation.describe() + " and " + annotation.describe());
                    }
                    if (annotation.parsed.kind != KeysAnnotation::Kind::object)
                        continue;
                    // The return value cannot be a handle to two objects (keys design, "Objects and
                    // handles").
                    auto first = objectParameter.emplace(groupName, i).first;
                    if (first->second != i && twoObjects.insert(groupName).second)
                        report(KeysFinding::Kind::error, annotation.where,
                               declaration.name + " has two forge.keys.object parameters, " + std::to_string(first->second + 1) + " and " + std::to_string(i + 1));
                }
            }
        }
        for (const std::string& groupName : twoObjects)
            for (std::optional<Slot>& slot : groups[groupName])
                if (slot && slot->annotation.parsed.kind == KeysAnnotation::Kind::object)
                    slot->conflicted = true;
        // A parameter is named by the smallest USR among the declarations of its group that
        // annotate it, which is the same in every unit that reads them (the group's own
        // representative depends on the order of the links a unit saw).
        std::map<std::pair<std::string, std::size_t>, std::string> named;
        for (const Declaration& declaration : declarations)
            for (std::size_t i = 0; i < declaration.annotations.size(); ++i)
                if (!declaration.annotations[i].empty()) {
                    std::string& name = named[{ find(declaration.usr), i }];
                    if (name.empty() || declaration.usr < name)
                        name = declaration.usr;
                }
        for (const auto& [parameter, name] : named)
            result.annotatedParameters.insert(name + "#" + std::to_string(parameter.second));
        for (const Declaration& declaration : declarations) {
            const Group& group = groups[find(declaration.usr)];
            for (std::size_t i = 0; i < declaration.defaults.size(); ++i) {
                if (!declaration.defaults[i] || !group[i] || !group[i]->usable())
                    continue;
                // A default key of a parameterOf parameter has no handle at the declaration to be
                // checked against.
                if (group[i]->annotation.parsed.kind == KeysAnnotation::Kind::parameterOf)
                    report(KeysFinding::Kind::unchecked, startOf(*declaration.defaults[i]), "default key of a forge.keys.parameterOf parameter: no handle to check it against");
                else if (group[i]->annotation.parsed.kind == KeysAnnotation::Kind::classKey)
                    report(KeysFinding::Kind::unchecked, startOf(*declaration.defaults[i]), "default key of a forge.keys.classKey parameter: no object to check it against");
                else
                    checkArgument(*declaration.defaults[i], *group[i]);
            }
        }
    }

    // The rules of callee, looked up by its USR or, for a template specialization, its template's.
    const Group* groupOf(CXCursor callee)
    {
        if (!names.contains(spellingOf(callee)))
            return nullptr;
        CXCursor templated = library.clang_getSpecializedCursorTemplate(callee);
        for (CXCursor candidate : { callee, templated }) {
            if (library.clang_Cursor_isNull(candidate))
                continue;
            auto group = groups.find(find(text(library.clang_getCursorUSR(candidate))));
            if (group != groups.end())
                return &group->second;
        }
        return nullptr;
    }

    // Pass 2 below parent, keeping scope the innermost function or class around each cursor.
    void checkTree(CXCursor parent)
    {
        visitChildren(library, parent, [&](CXCursor cursor) {
            checkNode(cursor);
            if (!isFunctionLike(kindOf(cursor)) && !isClass(kindOf(cursor)))
                return CXChildVisit_Recurse;
            CXCursor outer = scope;
            scope = cursor;
            checkTree(cursor);
            scope = outer;
            return CXChildVisit_Continue;
        });
    }

    // Pass 2 for one cursor.
    void checkNode(CXCursor cursor)
    {
        CXCursorKind kind = kindOf(cursor);
        if (kind == CXCursor_CallExpr)
            checkCall(cursor);
        else if (kind == CXCursor_DeclRefExpr || kind == CXCursor_MemberRefExpr)
            checkReference(cursor);
    }

    // Marks the reference to callee among call's children as a call, looking through parentheses
    // and implicit conversions.
    void markCalled(CXCursor call, CXCursor callee)
    {
        for (CXCursor child : childrenOf(library, call)) {
            for (;;) {
                CXCursorKind kind = kindOf(child);
                if (kind == CXCursor_DeclRefExpr || kind == CXCursor_MemberRefExpr) {
                    if (library.clang_equalCursors(referenced(child), callee))
                        called.insert(offsetOf(child));
                    break;
                }
                std::vector<CXCursor> inner = childrenOf(library, child);
                if ((kind != CXCursor_ParenExpr && kind != CXCursor_UnexposedExpr) || inner.size() != 1)
                    break;
                child = inner.front();
            }
        }
    }

    // The name a call spells before its argument list, from the tokens of the call: the last
    // identifier outside angle brackets before the first parenthesis.
    std::string calleeName(CXCursor call) const
    {
        CXToken* tokens = nullptr;
        unsigned count = 0;
        library.clang_tokenize(unit, library.clang_getCursorExtent(call), &tokens, &count);
        std::string name;
        int angles = 0;
        for (unsigned i = 0; i < count; ++i) {
            std::string spelling = text(library.clang_getTokenSpelling(unit, tokens[i]));
            if (library.clang_getTokenKind(tokens[i]) == CXToken_Identifier) {
                if (angles == 0)
                    name = spelling;
            } else if (spelling == "<") {
                ++angles;
            } else if (spelling == ">" || spelling == ">>") {
                angles = std::max(0, angles - static_cast<int>(spelling.size()));
            } else if (spelling == "(" && angles == 0) {
                break;
            }
        }
        if (tokens != nullptr)
            library.clang_disposeTokens(unit, tokens, count);
        return name;
    }

    // How many arguments a call to callee has before the first parameter: an operator call's
    // argument 0 is the object, so parameter i is argument i + 1 (keys design, "The check").
    // arguments and parameters: how many the call and the callee have; the name test keeps a
    // variadic method called with one extra argument from being shifted.
    std::size_t argumentOffset(CXCursor callee, std::size_t arguments, std::size_t parameters) const
    {
        bool isOperator = kindOf(callee) == CXCursor_CXXMethod && !library.clang_CXXMethod_isStatic(callee) && spellingOf(callee).starts_with("operator");
        return isOperator && arguments == parameters + 1 ? 1 : 0;
    }

    void checkCall(CXCursor call)
    {
        CXCursor callee = referenced(call);
        CXCursorKind calleeKind = kindOf(callee);
        if (library.clang_Cursor_isNull(callee) || calleeKind == CXCursor_OverloadedDeclRef) {
            // A call libclang left unresolved (inside a template, with a dependent argument) is
            // known only by the name written. Calls in system headers are not looked at.
            CXSourceLocation location = library.clang_getCursorLocation(call);
            if (names.empty() || library.clang_Location_isInSystemHeader(location))
                return;
            std::string name = calleeName(call);
            if (names.contains(name))
                report(KeysFinding::Kind::unchecked, expansionOf(location),
                       "call to " + name + " cannot be resolved here and a function of that name has forge.keys; its keys are not checked");
            return;
        }
        if (!isFunctionLike(calleeKind))
            return;
        const Group* group = groupOf(callee);
        if (group == nullptr)
            return;
        markCalled(call, callee);
        int count = library.clang_Cursor_getNumArguments(call);
        if (count < 0)
            return;
        std::size_t offset = argumentOffset(callee, static_cast<std::size_t>(count), group->size());
        bool checked = false;
        for (std::size_t i = 0; i < group->size(); ++i) {
            if (!(*group)[i] || !(*group)[i]->usable() || i + offset >= static_cast<std::size_t>(count))
                continue;
            const Slot& slot = *(*group)[i];
            CXCursor argument = library.clang_Cursor_getArgument(call, static_cast<unsigned>(i + offset));
            if (isDefaultArgument(argument))
                continue;
            bool compared = false;
            if (slot.annotation.parsed.kind == KeysAnnotation::Kind::parameterOf)
                compared = checkParameterOf(call, static_cast<std::size_t>(count), offset, argument, slot);
            else if (slot.annotation.parsed.kind == KeysAnnotation::Kind::classKey)
                compared = checkClassKey(call, offset, argument);
            else
                compared = checkArgument(argument, slot);
            checked = checked || compared;
        }
        if (checked) {
            KeysLocation where = expansionOf(library.clang_getCursorLocation(call));
            result.callsChecked.insert(where.file + ":" + std::to_string(where.line) + ":" + std::to_string(where.column));
        }
    }

    // A reference to an annotated function that is not the callee of a call: its address is taken
    // or it is passed on, and the rule does not follow it.
    void checkReference(CXCursor reference)
    {
        CXCursor target = referenced(reference);
        if (!isFunctionLike(kindOf(target)))
            return;
        const Group* group = groupOf(target);
        if (group == nullptr || called.contains(offsetOf(reference)))
            return;
        report(KeysFinding::Kind::unchecked, expansionOf(library.clang_getCursorLocation(reference)),
               "rule lost: " + spellingOf(target) + " has forge.keys but is used here other than as the callee of a call");
    }

    // Whether argument is the default a call took for an omitted argument, which is checked once at
    // the declaration instead.
    bool isDefaultArgument(CXCursor argument) const { return library.clang_Range_isNull(library.clang_getCursorExtent(argument)) != 0; }

    // --- Class key sets (keys design, "Class key sets") ---

    // The class of the object a call of a method is made on: argument 0 of an operator call (offset
    // 1), the object before `.` or `->` as written, or for an implicit this the class of the
    // innermost enclosing method or class. Or why it cannot be found.
    std::expected<CXCursor, std::string> objectClass(CXCursor call, std::size_t offset) const
    {
        std::optional<CXCursor> object;
        if (offset == 1) {
            object = library.clang_Cursor_getArgument(call, 0);
        } else {
            std::vector<CXCursor> children = childrenOf(library, call);
            if (children.empty() || kindOf(children.front()) != CXCursor_MemberRefExpr)
                return std::unexpected("the object the method is called on cannot be found");
            std::vector<CXCursor> base = childrenOf(library, children.front());
            if (!base.empty())
                object = base.front();
        }
        if (!object) {
            CXCursor owner = isFunctionLike(kindOf(scope)) ? library.clang_getCursorSemanticParent(scope) : scope;
            if (!isClass(kindOf(owner)))
                return std::unexpected("the class of this cannot be found here");
            return definitionOf(owner);
        }
        // The type before the implicit conversion to the method's class: through parentheses and
        // implicit casts, which libclang leaves unexposed.
        CXCursor expression = *object;
        for (std::vector<CXCursor> inner = childrenOf(library, expression);
             (kindOf(expression) == CXCursor_ParenExpr || kindOf(expression) == CXCursor_UnexposedExpr) && inner.size() == 1;
             inner = childrenOf(library, expression))
            expression = inner.front();
        CXType type = library.clang_getCanonicalType(library.clang_getCursorType(expression));
        if (type.kind == CXType_Pointer)
            type = library.clang_getCanonicalType(library.clang_getPointeeType(type));
        CXCursor record = library.clang_getTypeDeclaration(type);
        if (!isClass(kindOf(record)))
            return std::unexpected("the class of the object cannot be found");
        return definitionOf(record);
    }

    // The types record derives from directly. A class template has no type, so its written base
    // specifiers are read; any other class is asked through its type, which for an instantiation
    // gives its own bases where libclang shows none among its children.
    std::vector<CXType> basesOf(CXCursor record) const
    {
        std::vector<CXType> bases;
        CXType type = library.clang_getCursorType(record);
        if (type.kind == CXType_Invalid) {
            for (CXCursor child : childrenOf(library, record))
                if (kindOf(child) == CXCursor_CXXBaseSpecifier)
                    bases.push_back(library.clang_getCursorType(child));
            return bases;
        }
        struct Collect {
            const LibClang* library;
            std::vector<CXType>* bases;
        } collect{ &library, &bases };
        library.clang_visitCXXBaseClasses(
            type,
            [](CXCursor base, CXClientData data) {
                Collect& into = *static_cast<Collect*>(data);
                into.bases->push_back(into.library->clang_getCursorType(base));
                return CXVisit_Continue;
            },
            &collect);
        return bases;
    }

    // Adds to found the key sets record takes: its own, else those that each path through its bases
    // meets first. One set reached twice is kept once. name: how messages name record.
    void classSets(CXCursor record, const std::string& name, ClassSets& found)
    {
        std::vector<Written> own = annotationsOn(record);
        for (const Written& written : own) {
            auto set = classSetOf(written, name);
            if (!set)
                addReason(found.reasons, "the forge.keys.class annotation of " + name + " is in error");
            else if (std::none_of(found.sets.begin(), found.sets.end(), [&](const auto& known) { return known.first.identity == set->identity; }))
                found.sets.emplace_back(std::move(*set), name);
        }
        if (!own.empty())
            return;
        for (CXType base : basesOf(record)) {
            CXCursor declaration = library.clang_getTypeDeclaration(library.clang_getCanonicalType(base));
            if (!isClass(kindOf(declaration))) {
                addReason(found.reasons, "base " + text(library.clang_getTypeSpelling(base)) + " of " + name + " cannot be resolved, so its key set is unknown");
                continue;
            }
            CXCursor definition = definitionOf(declaration);
            classSets(definition, classNameOf(definition), found);
        }
    }

    // A class key at a call: argument against the key set of the static class of the object the
    // method is called on. Returns whether a key was compared.
    bool checkClassKey(CXCursor call, std::size_t offset, CXCursor argument)
    {
        KeysLocation where = startOf(argument);
        auto record = objectClass(call, offset);
        if (!record) {
            report(KeysFinding::Kind::unchecked, where, record.error());
            return false;
        }
        std::string name = classNameOf(*record);
        ClassSets found;
        classSets(*record, name, found);
        for (const std::string& reason : found.reasons)
            report(KeysFinding::Kind::unchecked, where, reason);
        if (!found.reasons.empty())
            return false;
        if (found.sets.empty()) {
            report(KeysFinding::Kind::unchecked, where, name + " has no forge.keys.class key set, nor has any of its bases");
            return false;
        }
        if (found.sets.size() > 1) {
            std::string message = name + " has " + std::to_string(found.sets.size()) + " key sets: ";
            for (std::size_t i = 0; i < found.sets.size(); ++i)
                message += (i == 0 ? "" : ", ") + found.sets[i].first.describe() + " from " + found.sets[i].second;
            report(KeysFinding::Kind::unchecked, where, message);
            return false;
        }
        return checkArgument(argument, Slot{ found.sets.front().first });
    }

    // --- Tracing a handle (keys design, "Objects and handles", "Tracing a handle") ---

    // The object a handle can be to: set and member are the object rule's key set and the schema of
    // the object; path and source name them in messages.
    struct Handle {
        const KeySet* set;
        const JsonValue* member;
        std::string path;
        std::string source;
    };

    // Every object an argument can be a handle to, and why it cannot be known otherwise.
    struct Handles {
        std::vector<Handle> objects;
        std::vector<std::string> reasons;
    };

    // How a key stands against a rule. fail: the key is wrong. unchecked: forge cannot tell.
    // member: for a pass of an object rule, the schema of the object the key names.
    struct Judgement {
        enum class Kind {
            pass,
            fail,
            unchecked
        };
        Kind kind;
        std::string message;
        const JsonValue* member = nullptr;
    };

    static std::string sourceOf(const KeysReference& reference) { return reference.file + "#" + reference.pointer; }

    // key against the set of a `forge.keys` or `forge.keys.object` slot: any key that resolves for
    // the first, a path ending at an object for the second (keys design, "Objects and handles").
    Judgement judgeKey(const Slot& slot, const std::string& key) const
    {
        using Kind = Judgement::Kind;
        const KeySet& set = *slot.annotation.set;
        std::string source = sourceOf(slot.annotation.parsed.reference);
        KeyVerdict verdict = checkKey(set, key);
        if (verdict.kind == KeyVerdict::Kind::unchecked)
            return { Kind::unchecked, "\"" + key + "\" in " + source + ": the walk reaches " + verdict.detail };
        if (verdict.kind == KeyVerdict::Kind::notValid)
            return { Kind::fail, "\"" + key + "\" is not in " + source + (verdict.detail == key ? "" : " (segment \"" + verdict.detail + "\")") };
        if (slot.annotation.parsed.kind != KeysAnnotation::Kind::object)
            return { Kind::pass, "" };
        MemberClass member = classifyMember(set, verdict.member);
        if (member.kind == MemberClass::Kind::unchecked)
            return { Kind::unchecked, "\"" + key + "\" in " + source + ": " + member.detail };
        if (member.kind == MemberClass::Kind::parameter)
            return { Kind::fail, "\"" + key + "\" is not an object in " + source };
        return { Kind::pass, "", verdict.member };
    }

    // key against the parameters one level below an object a handle is to (keys design, "Objects
    // and handles"): a member of that object's `properties` whose schema is not an object.
    Judgement judgeParameter(const Handle& handle, const std::string& key) const
    {
        using Kind = Judgement::Kind;
        std::string wrong = "\"" + key + "\" is not a parameter of " + handle.path + " in " + handle.source;
        std::string within = "\"" + key + "\" in " + handle.path + " of " + handle.source + ": ";
        if (key.find('.') != std::string::npos)
            return { Kind::fail, wrong + " (a parameter is one name, not a path)" };
        auto below = propertiesBelow(*handle.set, handle.member);
        if (!below)
            return { Kind::unchecked, within + "the walk reaches " + below.error().detail };
        if (*below == nullptr)
            return { Kind::fail, wrong };
        // One level is a key set of its own, and checkKey is the only walk.
        KeySet level;
        level.paths = true;
        level.document = handle.set->document;
        level.properties = *below;
        KeyVerdict verdict = checkKey(level, key);
        if (verdict.kind != KeyVerdict::Kind::valid)
            return { Kind::fail, wrong };
        MemberClass member = classifyMember(level, verdict.member);
        if (member.kind == MemberClass::Kind::unchecked)
            return { Kind::unchecked, within + member.detail };
        if (member.kind == MemberClass::Kind::object)
            return { Kind::fail, wrong + " (it is an object)" };
        return { Kind::pass, "" };
    }

    // Folds argument, compares each key it can hold with the slot's set and reports the failures
    // and what it cannot know. Returns whether any key was compared.
    bool checkArgument(CXCursor argument, const Slot& slot)
    {
        Folded folded;
        fold(argument, 0, folded);
        KeysLocation where = startOf(argument);
        bool compared = false;
        for (const std::string& reason : folded.reasons)
            report(KeysFinding::Kind::unchecked, where, reason);
        for (const Folded::Candidate& candidate : folded.candidates) {
            Judgement judgement = judgeKey(slot, candidate.key);
            if (judgement.kind == Judgement::Kind::unchecked) {
                report(KeysFinding::Kind::unchecked, where, judgement.message, candidate.spelling);
                continue;
            }
            compared = true;
            if (judgement.kind == Judgement::Kind::fail)
                report(KeysFinding::Kind::notValid, where, judgement.message, candidate.spelling);
        }
        return compared;
    }

    // A `parameterOf` slot at a call: key, the argument for the annotated parameter, against the
    // parameters of each object the handle (argument n) can be to. Returns whether any pair was
    // compared.
    bool checkParameterOf(CXCursor call, std::size_t arguments, std::size_t offset, CXCursor key, const Slot& slot)
    {
        std::size_t handleIndex = slot.annotation.parsed.index + offset;
        if (handleIndex >= arguments)
            return false;
        CXCursor handleArgument = library.clang_Cursor_getArgument(call, static_cast<unsigned>(handleIndex));
        if (isDefaultArgument(handleArgument))
            return false;
        Handles handles;
        traceHandle(handleArgument, 0, handles);
        Folded folded;
        fold(key, 0, folded);
        for (const std::string& reason : handles.reasons)
            report(KeysFinding::Kind::unchecked, startOf(handleArgument), reason);
        KeysLocation where = startOf(key);
        for (const std::string& reason : folded.reasons)
            report(KeysFinding::Kind::unchecked, where, reason);
        bool compared = false;
        for (const Folded::Candidate& candidate : folded.candidates)
            for (const Handle& handle : handles.objects) {
                Judgement judgement = judgeParameter(handle, candidate.key);
                if (judgement.kind == Judgement::Kind::unchecked) {
                    report(KeysFinding::Kind::unchecked, where, judgement.message, candidate.spelling);
                    continue;
                }
                compared = true;
                if (judgement.kind == Judgement::Kind::fail)
                    report(KeysFinding::Kind::notValid, where, judgement.message, candidate.spelling);
            }
        return compared;
    }

    // The call of a function with an object rule that creates a handle: one handle for each key its
    // argument can hold that names an object.
    void traceCreation(CXCursor call, Handles& handles)
    {
        CXCursor callee = referenced(call);
        const Group* group = isFunctionLike(kindOf(callee)) ? groupOf(callee) : nullptr;
        std::size_t parameter = 0;
        if (group != nullptr)
            while (parameter < group->size() &&
                   !((*group)[parameter] && (*group)[parameter]->usable() && (*group)[parameter]->annotation.parsed.kind == KeysAnnotation::Kind::object))
                ++parameter;
        if (group == nullptr || parameter == group->size()) {
            addReason(handles.reasons, "handle comes from a call to " + calleeName(call) + ", which has no object rule");
            return;
        }
        const Slot& slot = *(*group)[parameter];
        std::size_t arguments = static_cast<std::size_t>(std::max(library.clang_Cursor_getNumArguments(call), 0));
        std::size_t index = parameter + argumentOffset(callee, arguments, group->size());
        if (index >= arguments || isDefaultArgument(library.clang_Cursor_getArgument(call, static_cast<unsigned>(index)))) {
            addReason(handles.reasons, "handle created from a key that is not a constant");
            return;
        }
        Folded folded;
        fold(library.clang_Cursor_getArgument(call, static_cast<unsigned>(index)), 0, folded);
        if (!folded.reasons.empty())
            addReason(handles.reasons, "handle created from a key that is not a constant");
        std::string source = sourceOf(slot.annotation.parsed.reference);
        for (const Folded::Candidate& candidate : folded.candidates) {
            Judgement judgement = judgeKey(slot, candidate.key);
            if (judgement.kind == Judgement::Kind::fail) {
                addReason(handles.reasons, "handle created from an invalid key");
            } else if (judgement.kind == Judgement::Kind::unchecked) {
                addReason(handles.reasons, "handle created from a key that cannot be checked");
            } else if (std::none_of(handles.objects.begin(), handles.objects.end(),
                                    [&](const Handle& handle) { return handle.path == candidate.key && handle.source == source; })) {
                handles.objects.push_back(Handle{ slot.annotation.set, judgement.member, candidate.key, source });
            }
        }
    }

    // Whether expression is a reference to variable, however parenthesised or converted.
    bool isVariable(CXCursor expression, CXCursor variable) const
    {
        for (;;) {
            CXCursorKind kind = kindOf(expression);
            if (kind == CXCursor_DeclRefExpr)
                return library.clang_equalCursors(referenced(expression), variable) != 0;
            std::vector<CXCursor> inner = childrenOf(library, expression);
            if ((kind != CXCursor_ParenExpr && kind != CXCursor_UnexposedExpr) || inner.size() != 1)
                return false;
            expression = inner.front();
        }
    }

    // Whether argument number argument of call is bound to a parameter that is a reference to
    // non-const, which the callee can write through. An unresolved callee may have one.
    bool boundToMutableReference(CXCursor call, std::size_t argument) const
    {
        CXCursor callee = referenced(call);
        if (!isFunctionLike(kindOf(callee)))
            return true;
        std::vector<CXCursor> parameters;
        for (CXCursor child : childrenOf(library, callee))
            if (kindOf(child) == CXCursor_ParmDecl)
                parameters.push_back(child);
        std::size_t arguments = static_cast<std::size_t>(std::max(library.clang_Cursor_getNumArguments(call), 0));
        std::size_t offset = argumentOffset(callee, arguments, parameters.size());
        if (argument < offset || argument - offset >= parameters.size())
            return false;
        CXType type = library.clang_getCanonicalType(library.clang_getCursorType(parameters[argument - offset]));
        return type.kind == CXType_LValueReference && !library.clang_isConstQualifiedType(library.clang_getPointeeType(type));
    }

    // Sets reason to why node, or something below it, writes variable, binds it to a non-const
    // reference or takes its address: the first such place.
    void scanForWrites(CXCursor node, CXCursor variable, std::optional<std::string>& reason)
    {
        visitChildren(library, node, [&](CXCursor cursor) {
            std::vector<CXCursor> children;
            switch (kindOf(cursor)) {
            case CXCursor_BinaryOperator:
            case CXCursor_CompoundAssignOperator:
                children = childrenOf(library, cursor);
                if (!children.empty() && isVariable(children.front(), variable) &&
                    (kindOf(cursor) == CXCursor_CompoundAssignOperator || library.clang_getCursorBinaryOperatorKind(cursor) == CXBinaryOperator_Assign))
                    reason = "handle is written in the function";
                break;
            case CXCursor_UnaryOperator: {
                children = childrenOf(library, cursor);
                if (children.empty() || !isVariable(children.front(), variable))
                    break;
                CXUnaryOperatorKind operation = library.clang_getCursorUnaryOperatorKind(cursor);
                if (operation == CXUnaryOperator_AddrOf)
                    reason = "handle's address is taken";
                else if (operation == CXUnaryOperator_PreInc || operation == CXUnaryOperator_PostInc || operation == CXUnaryOperator_PreDec ||
                         operation == CXUnaryOperator_PostDec)
                    reason = "handle is written in the function";
                break;
            }
            case CXCursor_CallExpr: {
                int count = library.clang_Cursor_getNumArguments(cursor);
                for (int i = 0; i < count && !reason; ++i)
                    if (isVariable(library.clang_Cursor_getArgument(cursor, static_cast<unsigned>(i)), variable) &&
                        boundToMutableReference(cursor, static_cast<std::size_t>(i)))
                        reason = "handle is bound to a non-const reference";
                break;
            }
            case CXCursor_VarDecl: {
                // A reference variable initialised from the handle writes through it.
                CXType type = library.clang_getCanonicalType(library.clang_getCursorType(cursor));
                CXCursor initialiser = library.clang_Cursor_getVarDeclInitializer(cursor);
                if (type.kind == CXType_LValueReference && !library.clang_isConstQualifiedType(library.clang_getPointeeType(type)) &&
                    !library.clang_Cursor_isNull(initialiser) && isVariable(initialiser, variable))
                    reason = "handle is bound to a non-const reference";
                break;
            }
            default:
                break;
            }
            if (!reason)
                scanForWrites(cursor, variable, reason);
            return reason ? CXChildVisit_Break : CXChildVisit_Continue;
        });
    }

    // A reference to a variable as a handle: a local, not static, that nothing in its function
    // writes (a const one cannot be) and whose initialiser traces.
    void traceVariable(CXCursor variable, int depth, Handles& handles)
    {
        CXCursor scope = library.clang_getCursorSemanticParent(variable);
        if (!isFunctionLike(kindOf(scope)) || library.clang_Cursor_getStorageClass(variable) != CX_SC_None) {
            addReason(handles.reasons, "handle is a global or static variable");
            return;
        }
        if (!library.clang_isConstQualifiedType(library.clang_getCursorType(variable))) {
            auto written = writes.find(offsetOf(variable));
            if (written == writes.end()) {
                std::optional<std::string> reason;
                scanForWrites(scope, variable, reason);
                written = writes.emplace(offsetOf(variable), std::move(reason)).first;
            }
            if (written->second) {
                addReason(handles.reasons, *written->second);
                return;
            }
        }
        CXCursor initialiser = library.clang_Cursor_getVarDeclInitializer(variable);
        if (library.clang_Cursor_isNull(initialiser))
            addReason(handles.reasons, "handle variable has no initializer");
        else
            traceHandle(initialiser, depth + 1, handles);
    }

    // The objects expression can be a handle to (keys design, "Tracing a handle", cases 1 to 4).
    void traceHandle(CXCursor expression, int depth, Handles& handles)
    {
        if (depth > 32) {
            addReason(handles.reasons, "handle is not a call or a local variable (initialisers nest too deeply)");
            return;
        }
        std::vector<CXCursor> children;
        switch (kindOf(expression)) {
        case CXCursor_ParenExpr:
        case CXCursor_UnexposedExpr:
            children = childrenOf(library, expression);
            if (children.size() == 1)
                return traceHandle(children.front(), depth, handles);
            break;
        case CXCursor_CStyleCastExpr:
        case CXCursor_CXXStaticCastExpr:
        case CXCursor_CXXFunctionalCastExpr:
            children = childrenOf(library, expression);
            if (!children.empty())
                return traceHandle(children.back(), depth, handles);
            break;
        case CXCursor_ConditionalOperator:
            children = childrenOf(library, expression);
            if (children.size() == 3) {
                traceHandle(children[1], depth, handles);
                traceHandle(children[2], depth, handles);
                return;
            }
            break;
        case CXCursor_CallExpr:
            return traceCreation(expression, handles);
        case CXCursor_MemberRefExpr:
            addReason(handles.reasons, "handle is a member");
            return;
        case CXCursor_DeclRefExpr: {
            CXCursor variable = referenced(expression);
            if (kindOf(variable) == CXCursor_ParmDecl) {
                addReason(handles.reasons, "handle is a function parameter");
                return;
            }
            if (kindOf(variable) == CXCursor_VarDecl)
                return traceVariable(variable, depth, handles);
            break;
        }
        default:
            break;
        }
        addReason(handles.reasons, "handle is not a call or a local variable");
    }

    static void addReason(std::vector<std::string>& reasons, std::string reason)
    {
        if (std::find(reasons.begin(), reasons.end(), reason) == reasons.end())
            reasons.push_back(std::move(reason));
    }

    static void addReason(Folded& folded, std::string reason) { addReason(folded.reasons, std::move(reason)); }

    // The keys expression can hold (keys design, "The check", folding steps 1 to 5).
    void fold(CXCursor expression, int depth, Folded& folded)
    {
        if (depth > 32) {
            addReason(folded, "not a constant (initialisers nest too deeply)");
            return;
        }
        std::vector<CXCursor> children;
        switch (kindOf(expression)) {
        case CXCursor_ParenExpr:
        case CXCursor_UnexposedExpr:
            children = childrenOf(library, expression);
            if (children.size() == 1)
                return fold(children.front(), depth, folded);
            break;
        case CXCursor_CStyleCastExpr:
        case CXCursor_CXXStaticCastExpr:
        case CXCursor_CXXFunctionalCastExpr:
            children = childrenOf(library, expression);
            if (!children.empty())
                return fold(children.back(), depth, folded);
            break;
        case CXCursor_StringLiteral:
            return foldLiteral(expression, folded);
        case CXCursor_DeclRefExpr: {
            CXCursor variable = referenced(expression);
            if (kindOf(variable) == CXCursor_VarDecl && isConstVariable(library.clang_getCursorType(variable))) {
                CXCursor initialiser = library.clang_Cursor_getVarDeclInitializer(variable);
                if (!library.clang_Cursor_isNull(initialiser))
                    return fold(initialiser, depth + 1, folded);
            }
            break;
        }
        case CXCursor_ConditionalOperator:
            children = childrenOf(library, expression);
            if (children.size() == 3) {
                fold(children[1], depth, folded);
                fold(children[2], depth, folded);
                return;
            }
            break;
        case CXCursor_CallExpr: {
            // A std::string or std::string_view built from one argument holds that argument.
            CXCursor constructor = referenced(expression);
            if (kindOf(constructor) == CXCursor_Constructor && library.clang_Cursor_getNumArguments(expression) >= 1 &&
                requiredParameters(constructor) == 1) {
                CXCursor owner = library.clang_getCursorSemanticParent(constructor);
                std::string name = spellingOf(owner);
                if ((name == "basic_string" || name == "basic_string_view") && inStd(owner))
                    return fold(library.clang_Cursor_getArgument(expression, 0), depth, folded);
            }
            break;
        }
        default:
            break;
        }
        addReason(folded, "not a constant");
    }

    // How many parameters of function have no default argument.
    std::size_t requiredParameters(CXCursor function) const
    {
        std::size_t required = 0;
        for (CXCursor parameter : childrenOf(library, function)) {
            if (kindOf(parameter) != CXCursor_ParmDecl)
                continue;
            bool hasDefault = false;
            for (CXCursor child : childrenOf(library, parameter))
                hasDefault = hasDefault || library.clang_isExpression(kindOf(child));
            if (!hasDefault)
                ++required;
        }
        return required;
    }

    void foldLiteral(CXCursor literal, Folded& folded)
    {
        CXType type = library.clang_getCursorType(literal);
        if (!narrowCharacter(library.clang_getArrayElementType(type))) {
            addReason(folded, "not a constant (not a narrow string literal)");
            return;
        }
        // clang_Cursor_Evaluate gave nothing for the literal's own cursor and a string only for the
        // pointer conversion around it (measured on the pinned libclang, Windows, 2026-10-27), and
        // an array initialiser has no such conversion, so the literal's spelling is decoded.
        std::optional<std::string> key = decodeLiteral(spellingOf(literal));
        if (!key) {
            addReason(folded, "not a constant (unreadable string literal)");
            return;
        }
        Folded::Candidate candidate{ *key, std::nullopt };
        CXSourceLocation location = library.clang_getCursorLocation(literal);
        KeysLocation spelled = spellingLocationOf(location);
        // A key built by `#` has no file, and one written in a macro body is shown where it is
        // written.
        if (!spelled.file.empty() && !(spelled == expansionOf(location)))
            candidate.spelling = spelled;
        for (const Folded::Candidate& existing : folded.candidates)
            if (existing.key == candidate.key)
                return;
        folded.candidates.push_back(std::move(candidate));
    }
};

} // namespace

KeysUnitResult checkUnit(const ParsedUnit& unit, KeysSchemaCache& cache)
{
    return UnitChecker(unit, cache).run();
}

std::vector<std::string> unitInclusions(const ParsedUnit& unit)
{
    struct Visit {
        const LibClang* library;
        std::set<std::string> files;
    } visit{ unit.library, {} };
    unit.library->clang_getInclusions(
        unit.unit,
        [](CXFile file, CXSourceLocation*, unsigned, CXClientData data) {
            Visit& visit = *static_cast<Visit*>(data);
            visit.files.insert(fileNameOf(*visit.library, file));
        },
        &visit);
    return std::vector<std::string>(visit.files.begin(), visit.files.end());
}

// --- The cache (keys design, "Command": "The cache") ---

// The key of a unit (keys design, "The cache"): the libclang version, the unit's arguments as
// passed to libclang, the path and contents of each file the parse read and each schema file the
// annotations reached (a missing one hashed as missing), and the entries of each include directory
// and of the directory of each file the parse read. The counts keep the end of one list from
// running into the start of the next.
std::string unitKey(std::string_view version, const CompileCommand& command, const std::vector<std::string>& inclusions,
                    const std::set<std::string>& schemaFiles)
{
    Hasher hasher;
    hasher.add(version);
    std::vector<std::string> arguments = libClangArguments(command);
    hasher.add(static_cast<std::uint64_t>(arguments.size()));
    for (const std::string& argument : arguments)
        hasher.add(argument);
    hasher.add(static_cast<std::uint64_t>(inclusions.size()));
    for (const std::string& path : inclusions)
        (void)hashFile(hasher, path);
    hasher.add(static_cast<std::uint64_t>(schemaFiles.size()));
    for (const std::string& path : schemaFiles)
        (void)hashFile(hasher, path);
    hashIncludeDirectories(hasher, command, command.directory);
    hashDirectoriesOf(hasher, inclusions);
    return hasher.hex();
}

namespace {

// What one unit's slot in build/keys/ holds: the key the result was stored under, the files the
// parse read, and the result. Everything the summary and the output need from the unit is in
// result.
struct KeysSlot {
    std::string key;
    std::vector<std::string> inclusions;
    KeysUnitResult result;
};

const char* const findingKindNames[] = { "notValid", "unchecked", "error" };

void writeLocation(JsonWriter& json, const KeysLocation& location)
{
    json.beginObject().key("file").string(location.file).key("line").integer(location.line).key("column").integer(location.column).endObject();
}

template <class Strings>
void writeStrings(JsonWriter& json, const Strings& strings)
{
    json.beginArray();
    for (const std::string& text : strings)
        json.string(text);
    json.endArray();
}

std::string slotText(const KeysSlot& slot)
{
    JsonWriter json;
    json.beginObject().key("key").string(slot.key).key("inclusions");
    writeStrings(json, slot.inclusions);
    json.key("schemas");
    writeStrings(json, slot.result.schemaFiles);
    json.key("parameters");
    writeStrings(json, slot.result.annotatedParameters);
    json.key("calls");
    writeStrings(json, slot.result.callsChecked);
    json.key("findings").beginArray();
    for (const KeysFinding& finding : slot.result.findings) {
        json.beginObject().key("kind").string(findingKindNames[static_cast<int>(finding.kind)]).key("location");
        writeLocation(json, finding.location);
        json.key("message").string(finding.message).key("spelling");
        if (finding.spelling)
            writeLocation(json, *finding.spelling);
        else
            json.null();
        json.endObject();
    }
    json.endArray().endObject();
    return json.text();
}

std::optional<std::vector<std::string>> readStrings(const JsonValue* value)
{
    if (value == nullptr || !value->isArray())
        return std::nullopt;
    std::vector<std::string> strings;
    for (const JsonValue& element : value->arrVal) {
        if (!element.isString())
            return std::nullopt;
        strings.push_back(element.strVal);
    }
    return strings;
}

std::optional<KeysLocation> readLocation(const JsonValue* value)
{
    if (value == nullptr || !value->isObject())
        return std::nullopt;
    const JsonValue* file = value->get("file");
    const JsonValue* line = value->get("line");
    const JsonValue* column = value->get("column");
    auto count = [](const JsonValue* number) { return number != nullptr && number->isNumber() && number->intVal && *number->intVal >= 0 && *number->intVal <= UINT32_MAX; };
    if (file == nullptr || !file->isString() || !count(line) || !count(column))
        return std::nullopt;
    return KeysLocation{ file->strVal, static_cast<unsigned>(*line->intVal), static_cast<unsigned>(*column->intVal) };
}

// The slot text holds, or nothing unless it has exactly the shape slotText writes: a slot that does
// not parse, or lacks or mistypes a field, is never trusted.
std::optional<KeysSlot> parseSlot(std::string_view text)
{
    auto document = parseJson(text);
    if (!document || !document->isObject())
        return std::nullopt;
    const JsonValue* key = document->get("key");
    auto inclusions = readStrings(document->get("inclusions"));
    auto schemas = readStrings(document->get("schemas"));
    auto parameters = readStrings(document->get("parameters"));
    auto calls = readStrings(document->get("calls"));
    const JsonValue* findings = document->get("findings");
    if (key == nullptr || !key->isString() || !inclusions || !schemas || !parameters || !calls || findings == nullptr || !findings->isArray())
        return std::nullopt;
    KeysSlot slot;
    slot.key = key->strVal;
    slot.inclusions = std::move(*inclusions);
    slot.result.schemaFiles.insert(schemas->begin(), schemas->end());
    slot.result.annotatedParameters.insert(parameters->begin(), parameters->end());
    slot.result.callsChecked.insert(calls->begin(), calls->end());
    for (const JsonValue& entry : findings->arrVal) {
        if (!entry.isObject())
            return std::nullopt;
        const JsonValue* kind = entry.get("kind");
        const JsonValue* message = entry.get("message");
        const JsonValue* spelling = entry.get("spelling");
        auto location = readLocation(entry.get("location"));
        if (kind == nullptr || !kind->isString() || message == nullptr || !message->isString() || !location || spelling == nullptr)
            return std::nullopt;
        KeysFinding finding{ KeysFinding::Kind::error, *location, message->strVal, std::nullopt };
        bool known = false;
        for (int i = 0; i < 3; ++i)
            if (kind->strVal == findingKindNames[i]) {
                finding.kind = static_cast<KeysFinding::Kind>(i);
                known = true;
            }
        if (!known)
            return std::nullopt;
        if (!spelling->isNull()) {
            finding.spelling = readLocation(spelling);
            if (!finding.spelling)
                return std::nullopt;
        }
        slot.result.findings.push_back(std::move(finding));
    }
    return slot;
}

// Where a unit's result is kept: one file per unit under root, named by a hash of the unit. The
// arguments give each database entry of one source its own slot: keyed by the source alone, each
// entry's result replaced the other's, and a second run over a 27-entry database took only its 11
// sources listed once from the cache, not all 27 entries (2026-12-08).
std::string slotPath(std::string_view root, const CompileCommand& command)
{
    Hasher hasher;
    hasher.add(command.directory);
    hasher.add(command.file);
    for (const std::string& argument : command.arguments)
        hasher.add(argument);
    return joinPath(joinPath(root, "build/keys"), hasher.hex() + ".json");
}

// The stored result of a unit whose key still matches what is on disk, else nothing.
std::optional<KeysUnitResult> cachedResult(const LibClang& library, const CompileCommand& command, const std::string& path)
{
    auto text = readFile(path);
    if (!text)
        return std::nullopt;
    auto slot = parseSlot(*text);
    if (!slot || slot->key != unitKey(libClangVersion(library), command, slot->inclusions, slot->result.schemaFiles))
        return std::nullopt;
    return std::move(slot->result);
}

// Stores result under the key of the files the parse of unit read and the annotations reached.
// Returns a named error when the slot cannot be written.
std::expected<void, std::string> storeResult(const LibClang& library, const CompileCommand& command, const ParsedUnit& unit, const KeysUnitResult& result,
                                             const std::string& path)
{
    KeysSlot slot{ "", unitInclusions(unit), result };
    slot.key = unitKey(libClangVersion(library), command, slot.inclusions, slot.result.schemaFiles);
    std::error_code error;
    std::filesystem::create_directories(pathFromUtf8(path).parent_path(), error);
    if (error)
        return std::unexpected("cannot create " + slashes(pathFromUtf8(path).parent_path().string()) + ": " + error.message());
    std::ofstream file(pathFromUtf8(path), std::ios::binary);
    file << slotText(slot);
    file.close();
    if (!file)
        return std::unexpected("cannot write " + path);
    return {};
}

} // namespace

// --- forge keys: the command (keys design, "Command") ---

std::string formatKeysFinding(const KeysFinding& finding, std::string_view root)
{
    auto place = [&](const KeysLocation& location) {
        return underRoot(location.file, root).value_or(slashes(location.file)) + ":" + std::to_string(location.line) + ":" +
               std::to_string(location.column) + ": ";
    };
    std::string text = place(finding.location) + (finding.kind == KeysFinding::Kind::unchecked ? "unchecked: " : "error: ") + finding.message + "\n";
    if (finding.spelling)
        text += place(*finding.spelling) + "note: the key is written here\n";
    return text;
}

namespace {

std::string keysHelp()
{
    std::string version(clangFormatVersion);
    return "usage: forge keys\n"
           "       forge keys <path>...\n"
           "       forge keys --help | -h\n"
           "\n"
           "forge keys checks the string arguments of annotated functions against a JSON\n"
           "Schema. A parameter marked with the codebase's FORGE_KEY macro (README, \"forge\n"
           "keys\") names the schema and the JSON Pointer of the key set its argument must\n"
           "belong to (the paths through a `properties` object, or the strings of an\n"
           "`enum` array). Each unit of compile_commands.json is parsed with\n"
           "libclang " +
           version +
           " with FORGE_KEYS defined, and every call of an annotated\n"
           "function is checked. A class may carry its own key set (forge.keys.class), and a\n"
           "method parameter marked forge.keys.classKey is checked against the set of the\n"
           "static class of the object each call is made on.\n"
           "\n"
           "  (no path)  every unit of the database\n"
           "  <path>     the units the database has for these paths, relative to the\n"
           "             working directory\n"
           "  --compile-commands <p>\n"
           "             explicit compile_commands.json path or build directory\n"
           "\n"
           "It needs git, a compile_commands.json at the repository root (git's top level of\n"
           "the working directory) with \"arguments\" arrays, and libclang " +
           version +
           " in the\n"
           "toolchain cache (bash toolkit/fetchLlvm.sh).\n"
           "stdout: <path>:<line>:<column>: error: \"<key>\" is not in <file>#<pointer>\n"
           "    for a key outside its set,\n"
           "    <path>:<line>:<column>: unchecked: <reason> for a place that could not be\n"
           "    checked, and after a key written inside a macro\n"
           "    <path>:<line>:<column>: note: the key is written here. Paths are relative\n"
           "    to the root; a finding in a header appears once per run.\n"
           "stderr: progress, each error (an unparsable unit, a bad schema reference) as\n"
           "    <path>:<line>:<column>: error: <message>, then a summary. A unit's result is\n"
           "    kept in build/keys/ under the root and reused while the libclang version,\n"
           "    the unit's arguments, the contents of every file its parse read and of\n"
           "    every schema file its annotations reached, and the file names in its\n"
           "    include directories are unchanged; the summary says how many units came\n"
           "    from the cache.\n"
           "Exit 0 when no key is outside its set and there are no errors, 1 otherwise.\n"
           "Unchecked places do not fail the run. A run that finds no annotated parameter\n"
           "is an error.\n";
}

// line with the repository root removed from its start, as formatKeysFinding does for a location.
std::string relativeLine(const std::string& line, std::string_view root)
{
    return underRoot(line.substr(0, root.size() + 2), root) ? line.substr(root.size() + 1) : line;
}

} // namespace

int keysCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    const std::string name = "forge keys: ";
    for (std::string_view argument : args) {
        if (argument == "--help" || argument == "-h") {
            sayHelp(out, keysHelp());
            return 0;
        }
    }
    std::vector<std::string> paths;
    std::string compileCommands;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view argument = args[i];
        auto cc = parseCompileCommandsFlag(args, i, compileCommands);
        if (!cc) {
            say(err, name + cc.error() + "\n");
            return 1;
        }
        if (*cc)
            continue;
        if (argument.starts_with("-")) {
            say(err, name + "unknown option " + std::string(argument) + "\n");
            return 1;
        }
        paths.emplace_back(argument);
    }

    auto position = repositoryPosition();
    if (!position) {
        say(err, name + position.error() + "\n");
        return 1;
    }
    const std::string& root = position->root;
    auto database = readDatabaseUnits(root, compileCommands);
    if (!database) {
        say(err, name + database.error() + "\n");
        return 1;
    }
    std::vector<const DatabaseUnit*> selected;
    if (paths.empty()) {
        for (const DatabaseUnit& unit : *database)
            selected.push_back(&unit);
    }
    for (const std::string& path : paths) {
        auto unit = unitForPath(*database, root, position->prefix, path);
        if (!unit) {
            say(err, name + unit.error() + "\n");
            return 1;
        }
        selected.push_back(*unit);
    }
    auto library = loadLibClang(libClangPath(toolchainCacheRoot()), clangFormatVersion);
    if (!library) {
        say(err, name + library.error() + "\n");
        return 1;
    }

    KeysSchemaCache cache;
    std::set<std::string> reported;
    // Identities, not counts: a header's parameter and calls are the same in every unit that
    // includes it (keys design, "Command").
    std::set<std::string> annotated;
    std::set<std::string> callsChecked;
    std::size_t fromCache = 0;
    std::size_t notInSet = 0;
    std::size_t unchecked = 0;
    std::size_t errors = 0;
    std::size_t unparsable = 0;
    for (std::size_t u = 0; u < selected.size(); ++u) {
        const DatabaseUnit& unit = *selected[u];
        say(err, name + std::to_string(u + 1) + " of " + std::to_string(selected.size()) + ": " + unit.file + "\n");
        std::string slot = slotPath(root, unit.command);
        std::optional<KeysUnitResult> stored = cachedResult(**library, unit.command, slot);
        if (stored) {
            ++fromCache;
        } else {
            auto parsed = parseUnit(**library, unit.command);
            if (!parsed) {
                ++unparsable;
                ++errors;
                std::string_view lines = parsed.error();
                while (!lines.empty()) {
                    std::size_t newline = lines.find('\n');
                    say(err, relativeLine(std::string(lines.substr(0, newline)), root) + "\n");
                    lines = newline == std::string_view::npos ? std::string_view() : lines.substr(newline + 1);
                }
                continue;
            }
            stored = checkUnit(**parsed, cache);
            if (auto written = storeResult(**library, unit.command, **parsed, *stored, slot); !written) {
                ++errors;
                say(err, name + written.error() + "\n");
            }
        }
        const KeysUnitResult& result = *stored;
        annotated.insert(result.annotatedParameters.begin(), result.annotatedParameters.end());
        callsChecked.insert(result.callsChecked.begin(), result.callsChecked.end());
        for (const KeysFinding& finding : result.findings) {
            std::string text = formatKeysFinding(finding, root);
            if (!reported.insert(text).second)
                continue;
            if (finding.kind == KeysFinding::Kind::error) {
                ++errors;
                say(err, text);
            } else {
                ++(finding.kind == KeysFinding::Kind::notValid ? notInSet : unchecked);
                say(out, text);
            }
        }
    }
    if (annotated.empty() && unparsable == 0) {
        ++errors;
        say(err, name + "no parameter carries forge.keys: is the codebase's macro defined when FORGE_KEYS is?\n");
    }
    say(err, name + std::to_string(selected.size()) + " units (" + std::to_string(fromCache) + " from the cache), " + std::to_string(annotated.size()) +
                 " annotated parameters, " + std::to_string(callsChecked.size()) + " calls checked, " + std::to_string(notInSet) + " keys not in their set, " + std::to_string(unchecked) + " unchecked, " +
                 std::to_string(errors) + " errors\n");
    return notInSet == 0 && errors == 0 ? 0 : 1;
}
