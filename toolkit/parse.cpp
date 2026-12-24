// C and C++ parsed from the preprocessor's tokens, without a compiler: the declarations of a
// repository (pass 1), function bodies as statement and expression trees (pass 2), and what each
// name refers to. `forge tokens --resolved` and `--facts` print it.
#include "forge.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>

namespace {

constexpr std::uint32_t none32 = std::numeric_limits<std::uint32_t>::max();

// The work a unit may take, as Reader::work counts it (scopes searched by lookup, tokens read again
// after a rewind or scanned ahead for a bracket's end): workPerToken for each token of the unit,
// and workBase more. Measured 2026-12-13 with `--all --resolved`: at most 1.345 per token on this
// repository, 1.546 on `Ipopt`, 3.802 on folly (2,408 units, 303 million tokens); the limit is
// about 17 times the most, so only a unit far from any measured one reaches it, and it ends that
// unit's reading, named as truncated, where a hang would otherwise follow.
constexpr std::uint64_t workPerToken = 64;
constexpr std::uint64_t workBase = std::uint64_t{ 1 } << 20;

// The least capacity of the buffer `--all --facts` writes the merged rows from, a part of half of
// it at a time (FunctionMerge::finish): with units whose rows are small, the section is still
// written in parts of 32 KiB or more rather than a write for each few rows.
constexpr std::size_t mergedPart = std::size_t{ 1 } << 16;

// How deep the parser's recursion may go (statements, expressions, declarators, template arguments,
// classes, braced lists, each a level): deeper input is read as flat tokens, so that no input
// exhausts the stack. Measured 2026-12-13: the deepest real code went is 47 (this repository;
// `Ipopt` 21, folly 38), and 1,000 nested parentheses (more than 2,000 levels) still read on the
// main thread's stack where 3,000 overflowed it; 256 is over five times the deepest measured and
// far under that, and clang's own default depth of nested brackets (-fbracket-depth) is 256 as
// well.
constexpr int nestingLimit = 256;

// Memory that lives as long as the index: tree nodes, declarations and types are made here, so a
// token costs no allocation of its own. Only trivially destructible objects go in: nothing is
// destroyed one by one.
class Arena
{
public:
    template <class T, class... Arguments>
    T* make(Arguments&&... arguments)
    {
        static_assert(std::is_trivially_destructible_v<T>);
        return new (allocate(sizeof(T), alignof(T))) T{ std::forward<Arguments>(arguments)... };
    }

    // A copy of items that lives as long as the arena.
    template <class T>
    std::span<T> copy(std::span<const T> items)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        if (items.empty())
            return {};
        T* place = static_cast<T*>(allocate(sizeof(T) * items.size(), alignof(T)));
        std::memcpy(static_cast<void*>(place), items.data(), sizeof(T) * items.size());
        return { place, items.size() };
    }

    std::size_t bytes() const { return blocks.size() * blockSize + largeBytes; }

    // Forgets what was made, keeping the blocks to make the next objects in from the first (a
    // larger block is freed). A block is not cleared, here or when made: make and copy write the
    // whole of each object, and nothing reads the arena's bytes otherwise.
    void rewind()
    {
        large.clear();
        largeBytes = 0;
        filling = 0;
        used = 0;
    }

private:
    // 1 MiB blocks: a repository's index is tens of MB, so the blocks are few; a larger request
    // gets a block of its own.
    static constexpr std::size_t blockSize = std::size_t{ 1 } << 20;

    void* allocate(std::size_t size, std::size_t alignment)
    {
        if (size > blockSize) {
            large.push_back(std::make_unique_for_overwrite<std::byte[]>(size));
            largeBytes += size;
            return large.back().get();
        }
        std::size_t at = (used + alignment - 1) & ~(alignment - 1);
        if (filling == 0 || at + size > blockSize) {
            if (filling == blocks.size())
                blocks.push_back(std::make_unique_for_overwrite<std::byte[]>(blockSize));
            ++filling;
            at = 0;
        }
        used = at + size;
        return blocks[filling - 1].get() + at;
    }

    std::vector<std::unique_ptr<std::byte[]>> blocks; // of blockSize bytes, kept by rewind
    std::vector<std::unique_ptr<std::byte[]>> large;  // one for each request larger than a block
    std::size_t largeBytes = 0;
    std::size_t filling = 0; // blocks[filling - 1] is filled, 0 before the first
    std::size_t used = 0;    // its bytes in use
};

// --- Words ---

// The keywords and the extension words the parser acts on, by name. A word is one of them when its
// token is a keyword of the unit's dialect, or for the `extension` ones when it is spelled so
// whatever its kind (a dialect without them makes them names that no declaration has).
enum class Word : std::uint8_t {
    none,
    // Types.
    void_,
    bool_,
    char_,
    char8,
    char16,
    char32,
    wcharT,
    short_,
    int_,
    long_,
    signed_,
    unsigned_,
    float_,
    double_,
    int128,
    int64ms,
    float16,
    bfloat16,
    cBool,
    complex,
    auto_,
    decltype_,
    typeof_,
    typeofUnqual,
    atomic,
    underlyingType,
    builtinVaList,
    // Qualifiers and specifiers.
    const_,
    volatile_,
    restrict,
    static_,
    extern_,
    inline_,
    virtual_,
    explicit_,
    friend_,
    constexpr_,
    consteval_,
    constinit_,
    mutable_,
    threadLocal,
    register_,
    typedef_,
    noreturn,
    thread,
    // Declarations.
    class_,
    struct_,
    union_,
    enum_,
    namespace_,
    using_,
    template_,
    typename_,
    operator_,
    concept_,
    requires_,
    staticAssert,
    asm_,
    export_,
    module_,
    import_,
    alignas_,
    noexcept_,
    throw_,
    public_,
    protected_,
    private_,
    this_,
    // Statements and expressions (pass 2).
    if_,
    else_,
    switch_,
    case_,
    default_,
    for_,
    while_,
    do_,
    return_,
    break_,
    continue_,
    goto_,
    try_,
    catch_,
    coReturn,
    coAwait,
    coYield,
    sizeof_,
    alignof_,
    typeid_,
    new_,
    delete_,
    staticCast,
    dynamicCast,
    constCast,
    reinterpretCast,
    true_,
    false_,
    nullptr_,
    generic,
    // Extensions spelled as words.
    attribute,
    declspec,
    extension,
    cdecl,
    stdcall,
    fastcall,
    vectorcall,
    thiscall,
    clrcall,
    regcall,
    forceinline,
    msInline,
    gnuInline,
    gnuRestrict,
    msRestrict,
    unaligned,
    ptr32,
    ptr64,
    w64,
    sptr,
    uptr,
    gnuAsm,
    gnuAsmUnderscore,
    gnuConst,
    gnuVolatile,
    gnuSigned,
    gnuTypeof,
    gnuAlignof,
    msAlignof,
    msInt8,
    msInt16,
    msInt32,
    ifExists,
    ifNotExists,
    final_,
    override_,
    // Clang's keyword attributes, which stand where `[[...]]` does; the second kind takes `(...)`.
    keywordAttribute,
    keywordAttributeArguments,
    count
};

struct WordSpelling {
    Word word;
    std::string_view spelling;
    bool extension; // matched by spelling whatever the token's kind
};

constexpr WordSpelling wordSpellings[] = {
    { Word::void_, "void", false },
    { Word::bool_, "bool", false },
    { Word::char_, "char", false },
    { Word::char8, "char8_t", false },
    { Word::char16, "char16_t", false },
    { Word::char32, "char32_t", false },
    { Word::wcharT, "wchar_t", false },
    { Word::short_, "short", false },
    { Word::int_, "int", false },
    { Word::long_, "long", false },
    { Word::signed_, "signed", false },
    { Word::unsigned_, "unsigned", false },
    { Word::float_, "float", false },
    { Word::double_, "double", false },
    { Word::int128, "__int128", true },
    { Word::int64ms, "__int64", true },
    { Word::float16, "_Float16", true },
    { Word::bfloat16, "__bf16", true },
    { Word::cBool, "_Bool", false },
    { Word::complex, "_Complex", false },
    { Word::auto_, "auto", false },
    { Word::decltype_, "decltype", false },
    { Word::typeof_, "typeof", false },
    { Word::typeofUnqual, "typeof_unqual", false },
    { Word::atomic, "_Atomic", false },
    { Word::underlyingType, "__underlying_type", true },
    { Word::builtinVaList, "__builtin_va_list", true },
    { Word::const_, "const", false },
    { Word::volatile_, "volatile", false },
    { Word::restrict, "restrict", false },
    { Word::static_, "static", false },
    { Word::extern_, "extern", false },
    { Word::inline_, "inline", false },
    { Word::virtual_, "virtual", false },
    { Word::explicit_, "explicit", false },
    { Word::friend_, "friend", false },
    { Word::constexpr_, "constexpr", false },
    { Word::consteval_, "consteval", false },
    { Word::constinit_, "constinit", false },
    { Word::mutable_, "mutable", false },
    { Word::threadLocal, "thread_local", false },
    { Word::register_, "register", false },
    { Word::typedef_, "typedef", false },
    { Word::noreturn, "_Noreturn", false },
    { Word::thread, "__thread", true },
    { Word::class_, "class", false },
    { Word::struct_, "struct", false },
    { Word::union_, "union", false },
    { Word::enum_, "enum", false },
    { Word::namespace_, "namespace", false },
    { Word::using_, "using", false },
    { Word::template_, "template", false },
    { Word::typename_, "typename", false },
    { Word::operator_, "operator", false },
    { Word::concept_, "concept", false },
    { Word::requires_, "requires", false },
    { Word::staticAssert, "static_assert", false },
    { Word::staticAssert, "_Static_assert", false },
    { Word::asm_, "asm", false },
    { Word::export_, "export", false },
    { Word::module_, "module", true },
    { Word::import_, "import", true },
    { Word::alignas_, "alignas", false },
    { Word::alignas_, "_Alignas", false },
    { Word::noexcept_, "noexcept", false },
    { Word::throw_, "throw", false },
    { Word::public_, "public", false },
    { Word::protected_, "protected", false },
    { Word::private_, "private", false },
    { Word::this_, "this", false },
    { Word::if_, "if", false },
    { Word::else_, "else", false },
    { Word::switch_, "switch", false },
    { Word::case_, "case", false },
    { Word::default_, "default", false },
    { Word::for_, "for", false },
    { Word::while_, "while", false },
    { Word::do_, "do", false },
    { Word::return_, "return", false },
    { Word::break_, "break", false },
    { Word::continue_, "continue", false },
    { Word::goto_, "goto", false },
    { Word::try_, "try", false },
    { Word::catch_, "catch", false },
    { Word::coReturn, "co_return", false },
    { Word::coAwait, "co_await", false },
    { Word::coYield, "co_yield", false },
    { Word::sizeof_, "sizeof", false },
    { Word::alignof_, "alignof", false },
    { Word::alignof_, "_Alignof", false },
    { Word::typeid_, "typeid", false },
    { Word::new_, "new", false },
    { Word::delete_, "delete", false },
    { Word::staticCast, "static_cast", false },
    { Word::dynamicCast, "dynamic_cast", false },
    { Word::constCast, "const_cast", false },
    { Word::reinterpretCast, "reinterpret_cast", false },
    { Word::true_, "true", false },
    { Word::false_, "false", false },
    { Word::nullptr_, "nullptr", false },
    { Word::generic, "_Generic", false },
    { Word::attribute, "__attribute__", true },
    { Word::attribute, "__attribute", true },
    { Word::declspec, "__declspec", true },
    { Word::extension, "__extension__", true },
    { Word::cdecl, "__cdecl", true },
    { Word::cdecl, "_cdecl", true },
    { Word::stdcall, "__stdcall", true },
    { Word::stdcall, "_stdcall", true },
    { Word::fastcall, "__fastcall", true },
    { Word::fastcall, "_fastcall", true },
    { Word::vectorcall, "__vectorcall", true },
    { Word::thiscall, "__thiscall", true },
    { Word::clrcall, "__clrcall", true },
    { Word::regcall, "__regcall", true },
    { Word::forceinline, "__forceinline", true },
    { Word::msInline, "__inline", true },
    { Word::gnuInline, "__inline__", true },
    { Word::gnuRestrict, "__restrict__", true },
    { Word::msRestrict, "__restrict", true },
    { Word::unaligned, "__unaligned", true },
    { Word::ptr32, "__ptr32", true },
    { Word::ptr64, "__ptr64", true },
    { Word::w64, "__w64", true },
    { Word::sptr, "__sptr", true },
    { Word::uptr, "__uptr", true },
    { Word::gnuAsm, "__asm__", true },
    { Word::gnuAsmUnderscore, "__asm", true },
    { Word::gnuConst, "__const", true },
    { Word::gnuConst, "__const__", true },
    { Word::gnuVolatile, "__volatile__", true },
    { Word::gnuVolatile, "__volatile", true },
    { Word::gnuSigned, "__signed", true },
    { Word::gnuSigned, "__signed__", true },
    { Word::gnuTypeof, "__typeof__", true },
    { Word::gnuTypeof, "__typeof", true },
    { Word::gnuAlignof, "__alignof__", true },
    { Word::msAlignof, "__alignof", true },
    { Word::msInt8, "__int8", true },
    { Word::msInt16, "__int16", true },
    { Word::msInt32, "__int32", true },
    { Word::ifExists, "__if_exists", true },
    { Word::ifNotExists, "__if_not_exists", true },
    { Word::final_, "final", true },
    { Word::override_, "override", true },
    // The keyword attributes of clang 23.1.1: the nine `__arm_` words its tokenizer makes keywords
    // in every C and C++ dialect (the keyword answers of predefines.txt). Clang rejects `(...)`
    // after the first three and requires it after the other six.
    { Word::keywordAttribute, "__arm_streaming", false },
    { Word::keywordAttribute, "__arm_streaming_compatible", false },
    { Word::keywordAttribute, "__arm_locally_streaming", false },
    { Word::keywordAttributeArguments, "__arm_in", false },
    { Word::keywordAttributeArguments, "__arm_out", false },
    { Word::keywordAttributeArguments, "__arm_inout", false },
    { Word::keywordAttributeArguments, "__arm_preserves", false },
    { Word::keywordAttributeArguments, "__arm_new", false },
    { Word::keywordAttributeArguments, "__arm_agnostic", false },
};

// Which Word each spelling is, by spelling id; the words are given ids before any unit is read, so
// the table is complete from the start.
class Words
{
public:
    explicit Words(SourceNames& names)
    {
        for (const WordSpelling& spelling : wordSpellings) {
            const std::uint32_t id = names.id(spelling.spelling);
            if (id >= table.size())
                table.resize(id + 1, { Word::none, false });
            table[id] = { spelling.word, spelling.extension };
        }
    }

    Word of(const SourceToken& token) const
    {
        if (token.spelling >= table.size() || (token.kind != TokenKind::keyword && token.kind != TokenKind::name && token.kind != TokenKind::literal))
            return Word::none;
        const auto [word, extension] = table[token.spelling];
        // A keyword is one by the unit's dialect; `true`, `false` and `nullptr` are literals.
        return token.kind == TokenKind::keyword || token.kind == TokenKind::literal || extension ? word : Word::none;
    }

private:
    std::vector<std::pair<Word, bool>> table;
};

// --- Types and declarations ---

struct Decl;
struct Type;

// The types of the language. The scalar classes keep their width where the platform decides it:
// long and unsigned long differ between Windows and Linux, so they are classes of their own.
enum class Builtin : std::uint8_t {
    none,
    void_,
    bool_,
    char_,
    i8,
    u8,
    i16,
    u16,
    i32,
    u32,
    long_,
    ulong,
    i64,
    u64,
    i128,
    u128,
    f16,
    bf16,
    f32,
    f64,
    longDouble,
    wchar,
    char8,
    char16,
    char32,
    nullptr_,
    vaList
};

constexpr std::string_view builtinNames[] = { "?", "void", "bool", "char", "i8", "u8", "i16", "u16", "i32", "u32", "long", "ulong", "i64", "u64",
                                              "i128", "u128", "f16", "bf16", "f32", "f64", "longdouble", "wchar", "char8_t", "char16_t", "char32_t",
                                              "nullptr_t", "__builtin_va_list" };
static_assert(std::size(builtinNames) == static_cast<std::size_t>(Builtin::vaList) + 1);

// What a type is made of. builtin: one of the language's; declared: a class, union, enum, typedef
// or alias of the index (with template arguments for a template-id); parameter: a template's type
// parameter; unresolved: a name the index does not have (its spellings kept); dependent: a name
// that depends on a template parameter (`typename T::type`); deduced: `auto`, `decltype(auto)`, or
// a `decltype`/`typeof` the parser has not typed. The others are made by declarators; pack: `T...`.
enum class TypeKind : std::uint8_t { builtin,
                                     declared,
                                     parameter,
                                     unresolved,
                                     dependent,
                                     deduced,
                                     pointer,
                                     lvalueReference,
                                     rvalueReference,
                                     array,
                                     function,
                                     memberPointer,
                                     pack };

// Bits of Type::qualifiers.
constexpr std::uint8_t qualifierConst = 1;
constexpr std::uint8_t qualifierVolatile = 2;
constexpr std::uint8_t qualifierRestrict = 4;

// Bits of Type::flags.
constexpr std::uint8_t functionVariadic = 1;        // `...` after the parameters
constexpr std::uint8_t functionNoexcept = 2;        // noexcept, noexcept(...) or throw()
constexpr std::uint8_t functionLvalueQualified = 4; // `&` after the parameters
constexpr std::uint8_t functionRvalueQualified = 8; // `&&` after the parameters
constexpr std::uint8_t functionTrailing = 16;       // its return type is written after `->`
constexpr std::uint8_t functionNoPrototype = 32;    // a C function declared without a prototype
constexpr std::uint8_t deducedDecltypeAuto = 1;     // `decltype(auto)`
constexpr std::uint8_t deducedDecltype = 2;         // `decltype(...)`, `typeof(...)` and the like
constexpr std::uint8_t typeComplex = 32;            // `_Complex`, of a built-in type
constexpr std::uint8_t typeAtomic = 64;             // `_Atomic`, of a built-in or named type

// Type::extent of an array whose bound is an expression the parser has not evaluated.
constexpr std::uint64_t unknownExtent = none32 - 1;

// A template argument: a type, or an expression kept as its spellings.
struct TemplateArgument {
    const Type* type = nullptr;
    std::span<const std::uint32_t> spellings;
};

// A type. inner: what a pointer, reference, array, pack or member pointer is of, a function's
// return type. owner: the class of a member pointer. decl: a declared type's declaration, a type
// parameter's. arguments: a declared template-id's. parameters: a function type's parameter
// declarations. names: an unresolved or dependent name's spellings, outermost first. extent: an
// array's element count, none for none or unknown.
struct Type {
    TypeKind kind = TypeKind::builtin;
    Builtin builtin = Builtin::none;
    std::uint8_t qualifiers = 0;
    std::uint8_t flags = 0;
    const Type* inner = nullptr;
    const Type* owner = nullptr;
    const Decl* decl = nullptr;
    std::span<const TemplateArgument> arguments;
    std::span<Decl* const> parameters;
    std::span<const std::uint32_t> names;
    std::uint64_t extent = none32;
};

// What a declaration declares, as `--facts` names it (README "forge tokens --resolved").
enum class DeclKind : std::uint8_t {
    namespace_,
    namespaceAlias,
    class_,
    struct_,
    union_,
    enum_,
    enumerator,
    typedef_,
    alias,
    function,
    method,
    constructor,
    destructor,
    conversion,
    field,
    variable,
    local,
    parameter,
    templateParameter,
    binding,
    label,
    concept_,
    using_,
    deductionGuide,
    count
};

constexpr std::string_view declKindNames[] = { "namespace", "namespaceAlias", "class", "struct", "union", "enum", "enumerator", "typedef",
                                               "alias", "function", "method", "constructor", "destructor", "conversion", "field", "variable",
                                               "local", "parameter", "templateParameter", "binding", "label", "concept", "using",
                                               "deductionGuide" };
static_assert(std::size(declKindNames) == static_cast<std::size_t>(DeclKind::count));

bool isRecord(DeclKind kind)
{
    return kind == DeclKind::class_ || kind == DeclKind::struct_ || kind == DeclKind::union_;
}

bool isTypeDecl(DeclKind kind)
{
    return isRecord(kind) || kind == DeclKind::enum_ || kind == DeclKind::typedef_ || kind == DeclKind::alias;
}

bool isFunctionDecl(DeclKind kind)
{
    return kind == DeclKind::function || kind == DeclKind::method || kind == DeclKind::constructor || kind == DeclKind::destructor ||
           kind == DeclKind::conversion || kind == DeclKind::deductionGuide;
}

// Bits of Decl::flags.
enum : std::uint64_t {
    declStatic = 1ull << 0,
    declExtern = 1ull << 1,
    declInline = 1ull << 2,
    declVirtual = 1ull << 3,
    declExplicit = 1ull << 4,
    declFriend = 1ull << 5,
    declConstexpr = 1ull << 6,
    declConsteval = 1ull << 7,
    declConstinit = 1ull << 8,
    declMutable = 1ull << 9,
    declThreadLocal = 1ull << 10,
    declPure = 1ull << 11,     // `= 0`
    declDefaulted = 1ull << 12, // `= default`
    declDeleted = 1ull << 13,  // `= delete`
    declDefinition = 1ull << 14, // a body, a class body, an enum body, a namespace's braces
    declScoped = 1ull << 15,   // `enum class`
    declSpecialization = 1ull << 16,
    declEntered = 1ull << 17, // entered by its name in its parent (Reader::link)
    declPack = 1ull << 18,     // a template parameter or parameter pack
    declHasDefault = 1ull << 19,
    declInlineNamespace = 1ull << 20,
    declComplete = 1ull << 21, // a class whose closing brace was read
    declDependentBase = 1ull << 22,
    declUnreadBase = 1ull << 23, // a base the index does not have
    declOverride = 1ull << 24,
    declFinal = 1ull << 25,
    declExternC = 1ull << 26,
    declBitField = 1ull << 27,
    declTypeParameter = 1ull << 28,     // a template's type parameter
    declTemplateParameter = 1ull << 29, // a template's template parameter
    declTemplate = 1ull << 30,          // has template parameters
    declFriendOnly = 1ull << 31,        // declared by a friend declaration alone: not found by ordinary lookup
    declInstantiation = 1ull << 32,     // an explicit instantiation
    declTypedefName = 1ull << 33,       // an unnamed class named by the typedef that declares it
    declKnR = 1ull << 34,               // a C function defined with an identifier list
    declImplicitInt = 1ull << 35,       // a C declaration with no type specifier
    declConstraintUnknown = 1ull << 36, // a template parameter whose constraint or type the index does not have
    declLoopVariable = 1ull << 37,      // a range-for's variable
    declCapture = 1ull << 38,           // a lambda's init-capture
    declClosure = 1ull << 39,           // a lambda's function: made where the lambda is read, in each unit anew
    declUnknownScope = 1ull << 40,      // a function defined after a qualifier the index does not have (`A::f`), entered nowhere
};

// A base class. access: 1 public, 2 protected, 3 private.
struct Base {
    const Type* type = nullptr;
    std::uint8_t access = 0;
    bool isVirtual = false;
    bool pack = false;
};

// One declaration. name: its spelling id, 0 for none; file, offset: where its name is, or for one
// without a name where it starts. parent: the namespace, class, function or enum it is declared in.
// previous: the declaration of the same entity this one redeclares. type: a variable's, field's,
// parameter's or function's type, a typedef's or alias's target, an enum's underlying type. depth,
// index: a template parameter's place (`$depth.index`). target: a namespace alias's or
// using-declaration's namespace or first declaration, a specialization's primary template. unit:
// the last unit that read it, so that lookup sees what the unit at hand declares before the place
// it reads.
struct Decl {
    DeclKind kind = DeclKind::variable;
    std::uint8_t access = 0;
    std::uint16_t depth = 0;
    std::uint16_t index = 0;
    std::uint64_t flags = 0;
    std::uint32_t name = 0;
    std::uint32_t file = 0;
    std::uint32_t offset = 0;
    std::uint32_t id = 0;
    std::uint32_t unit = 0;
    std::uint32_t token = 0; // the index of its name's token in the unit
    Decl* parent = nullptr;
    Decl* previous = nullptr;
    Decl* target = nullptr; // a using-declaration's entity; a specialization's template; a friend-only function's class
    const Type* type = nullptr;
    std::span<Decl* const> templateParameters;
    std::span<const Base> bases;
    std::span<const TemplateArgument> specialization;
};

// Where a declaration could not be read: the construct, and where it starts.
struct Unread {
    std::string_view construct;
    std::uint32_t file = 0;
    std::uint32_t offset = 0;
};

// The declarations of a repository. byScope: (scope id, name, tag) to the newest entry of that name
// there, whose `next` leads to the older ones; C's tags (and C++'s, under their elaborated name)
// are apart from the ordinary names by the tag bit. A declaration has an entry in its parent, and
// also in each scope its name is found in without a qualifier: an enumerator of an enum without
// `class` in the enum's scope, a member of an inline namespace or an anonymous union in the scope
// around it.
class Index
{
public:
    Index() { clear(); }

    // Empties the index to what a new one holds, the global namespace alone, keeping its memory
    // (Arena::rewind, the room of its vectors and tables) for the declarations made next.
    void clear()
    {
        arena.rewind();
        decls.clear();
        entries.clear();
        byScope.clear();
        global = make(DeclKind::namespace_, 0, nullptr, 0, 0);
        global->flags |= declDefinition;
    }

    Decl* make(DeclKind kind, std::uint32_t name, Decl* parent, std::uint32_t file, std::uint32_t offset)
    {
        Decl* decl = arena.make<Decl>();
        decl->kind = kind;
        decl->name = name;
        decl->parent = parent;
        decl->file = file;
        decl->offset = offset;
        decl->id = static_cast<std::uint32_t>(decls.size());
        decls.push_back(decl);
        return decl;
    }

    // Where a name is entered: among ordinary names, among C's tags, or among constructors and
    // deduction guides, which lookup never finds (a class's own name inside it is the class) and
    // only a redeclaration looks for.
    // specialization: a class template's specializations, under the template's entity and name,
    // which lookup does not find (it finds the template).
    enum class Space : std::uint32_t { ordinary = 0,
                                       tag = 1,
                                       constructor = 2,
                                       specialization = 3 };

    static std::uint64_t scopeKey(const Decl* parent, std::uint32_t name, Space space)
    {
        return (std::uint64_t{ parent->id } << 32) | (std::uint64_t{ static_cast<std::uint32_t>(space) } << 30) | name;
    }

    // Makes decl findable by its name in scope.
    void enter(Decl* decl, const Decl* scope, Space space)
    {
        const auto entry = static_cast<std::uint32_t>(entries.size());
        entries.push_back({ decl, byScope.put(scopeKey(scope, decl->name, space), entry) });
    }

    // Calls each(decl) for the declarations of name in scope, newest first, until it returns false.
    template <class Each>
    void each(const Decl* scope, std::uint32_t name, Space space, Each each) const
    {
        for (std::uint32_t entry = byScope.find(scopeKey(scope, name, space)); entry != none32; entry = entries[entry].next)
            if (!each(entries[entry].decl))
                return;
    }

    struct Entry {
        Decl* decl;
        std::uint32_t next;
    };

    Arena arena;
    std::vector<Decl*> decls;
    std::vector<Entry> entries;
    KeyTable byScope;
    Decl* global = nullptr;
};

// The entity a declaration declares: its first declaration.
Decl* entityOf(Decl* decl)
{
    while (decl->previous != nullptr)
        decl = decl->previous;
    return decl;
}

const Decl* entityOf(const Decl* decl)
{
    while (decl->previous != nullptr)
        decl = decl->previous;
    return decl;
}

// --- Units ---

// The units of a repository as a SourceSession reads them. unit: the unit read last, valid until
// the next read.
struct Units {
    SourceSession session;
    SourceUnit unit;

    // path as forge shows it: below the repository's top when it is there.
    std::string_view shown(std::string_view path) const { return session.shown(path); }
};

// --- Rows ---

// What the rows of a unit are printed with. mainFile: the unit's own file, whose places are printed
// without a path. c: the unit is C.
struct Printer {
    const SourceNames& names;
    SourceSession* session; // null: places are not printed
    std::uint32_t mainFile = 0;
    bool c = false;

    Printer(const SourceNames& names, SourceSession* session, std::uint32_t mainFile, bool c)
        : names(names), session(session), mainFile(mainFile), c(c)
    {
    }

    // The 1-based line and column, in characters, of offset in file.
    std::pair<int, int> position(std::uint32_t file, std::uint32_t offset) const
    {
        const SourceText text = session->text(file);
        return { static_cast<int>(text.lines->line(offset)), static_cast<int>(text.lines->column(offset)) };
    }

    void appendPlace(std::string& text, std::uint32_t file, std::uint32_t offset) const
    {
        if (session == nullptr) {
            text += '?';
            return;
        }
        if (file != mainFile) {
            text += session->shown(session->path(file));
            text += ':';
        }
        const auto [line, column] = position(file, offset);
        appendInteger(text, static_cast<std::uint64_t>(line));
        text += ':';
        appendInteger(text, static_cast<std::uint64_t>(column));
    }

    static void appendInteger(std::string& text, std::uint64_t value)
    {
        char digits[20];
        text.append(digits, std::to_chars(digits, digits + sizeof digits, value).ptr);
    }

    // A declaration's name as the rows give it: qualified from the global namespace for one at
    // namespace or class scope, alone for a parameter, local, template parameter, binding or label.
    void appendName(std::string& text, const Decl* decl) const
    {
        switch (decl->kind) {
        case DeclKind::parameter:
        case DeclKind::local:
        case DeclKind::templateParameter:
        case DeclKind::binding:
        case DeclKind::label:             text += names.text(decl->name); return;
        default:                          break;
        }
        // clang's names leave out an inline namespace around a declaration and the enum without
        // `class` around an enumerator, as lookup does not need them.
        const Decl* chain[64];
        std::size_t count = 0;
        for (const Decl* at = decl; at != nullptr && at->parent != nullptr && count < std::size(chain); at = at->parent) {
            const bool transparent = at != decl && ((at->kind == DeclKind::namespace_ && (at->flags & declInlineNamespace)) ||
                                                    (at->kind == DeclKind::enum_ && !(at->flags & declScoped) && decl->kind == DeclKind::enumerator));
            if (!transparent)
                chain[count++] = at;
        }
        for (std::size_t i = count; i-- > 0;) {
            if (i == 0 && (decl->flags & declUnknownScope))
                text += "?::"; // the qualifier, which the index does not have
            appendOwnName(text, chain[i]);
            if (i > 0)
                text += "::";
        }
    }

    void appendOwnName(std::string& text, const Decl* decl) const
    {
        if (decl->name != 0) {
            text += names.text(decl->name);
            return;
        }
        if ((decl->flags & declTypedefName) && decl->target != nullptr) {
            text += names.text(decl->target->name);
            return;
        }
        switch (decl->kind) {
        case DeclKind::namespace_: text += "(anonymous namespace)"; break;
        case DeclKind::union_:     text += "(anonymous union)"; break;
        case DeclKind::enum_:      text += "(anonymous enum)"; break;
        default:                   text += decl->kind == DeclKind::class_ ? "(anonymous class)" : "(anonymous struct)"; break;
        }
    }

    // A type as the rows give it (README "forge tokens --resolved"): canonical, C-style, with the
    // scalar classes' names; `?` for what the index does not have.
    void appendType(std::string& text, const Type* type) const
    {
        if (insideDepth == insides.size())
            insides.emplace_back();
        std::string& inside = insides[insideDepth++];
        inside.clear();
        appendDeclarator(text, type, inside, 0);
        --insideDepth;
    }

    static void appendQualifiers(std::string& text, std::uint8_t qualifiers, bool before)
    {
        constexpr std::pair<std::uint8_t, std::string_view> words[] = { { qualifierConst, "const" }, { qualifierVolatile, "volatile" }, { qualifierRestrict, "restrict" } };
        for (const auto& [bit, word] : words) {
            if (!(qualifiers & bit))
                continue;
            if (!before)
                text += ' ';
            text += word;
            if (before)
                text += ' ';
        }
    }

    // The arguments of the alias templates being printed, innermost last: a template parameter of
    // one stands for its argument.
    struct Substitution {
        std::span<Decl* const> parameters;
        std::span<const TemplateArgument> arguments;
    };
    mutable std::vector<Substitution> substitutions;
    // The declarator texts of the types being printed (appendType), innermost last, kept from type
    // to type: a deque, whose strings stay where they are while a nested type adds one.
    mutable std::deque<std::string> insides;
    mutable std::size_t insideDepth = 0;

    // The argument a template parameter stands for while an alias template is printed, or null.
    const TemplateArgument* substituted(const Decl* parameter) const
    {
        for (std::size_t frame = substitutions.size(); frame-- > 0;)
            for (std::size_t i = 0; i < substitutions[frame].parameters.size() && i < substitutions[frame].arguments.size(); ++i)
                if (substitutions[frame].parameters[i] == parameter)
                    return &substitutions[frame].arguments[i];
        return nullptr;
    }

    // Writes type around inside, the declarator text of what it is part of.
    void appendDeclarator(std::string& text, const Type* type, std::string& inside, std::uint8_t extra) const
    {
        const std::size_t frames = substitutions.size();
        struct Pop {
            std::vector<Substitution>& list;
            std::size_t size;
            ~Pop() { list.resize(size); }
        } pop{ substitutions, frames };
        for (int depth = 0; type != nullptr && depth < 64; ++depth) {
            const std::uint8_t qualifiers = type->qualifiers | extra;
            extra = 0;
            switch (type->kind) {
            case TypeKind::pointer:
            case TypeKind::lvalueReference:
            case TypeKind::rvalueReference:
            case TypeKind::memberPointer:   {
                // What it adds goes before inside: written after it, then turned to the front, so
                // that no string is made for it.
                const std::size_t was = inside.size();
                if (type->kind == TypeKind::memberPointer) {
                    appendBase(inside, type->owner, 0);
                    inside += "::*";
                } else {
                    inside += type->kind == TypeKind::pointer ? "*" : type->kind == TypeKind::lvalueReference ? "&"
                                                                                                              : "&&";
                }
                appendQualifiers(inside, qualifiers, false);
                std::rotate(inside.begin(), inside.begin() + static_cast<std::ptrdiff_t>(was), inside.end());
                type = type->inner;
                continue;
            }
            case TypeKind::array: {
                if (!inside.empty() && !inside.starts_with('[')) {
                    inside.insert(inside.begin(), '(');
                    inside += ')';
                }
                inside += '[';
                if (type->extent == unknownExtent)
                    inside += '?';
                else if (type->extent != none32)
                    appendInteger(inside, type->extent);
                inside += ']';
                type = type->inner;
                continue;
            }
            case TypeKind::function: {
                if (!inside.empty()) {
                    inside.insert(inside.begin(), '(');
                    inside += ')';
                }
                inside += '(';
                for (std::size_t i = 0; i < type->parameters.size(); ++i) {
                    if (i > 0)
                        inside += ',';
                    if (type->parameters[i]->type == nullptr)
                        inside += '?';
                    else
                        appendType(inside, type->parameters[i]->type);
                }
                if (type->flags & functionVariadic)
                    inside += type->parameters.empty() ? "..." : ",...";
                else if (type->parameters.empty() && c && !(type->flags & functionNoPrototype))
                    inside += "void";
                inside += ')';
                appendQualifiers(inside, qualifiers, false);
                if (type->flags & functionLvalueQualified)
                    inside += " &";
                if (type->flags & functionRvalueQualified)
                    inside += " &&";
                type = type->inner;
                continue;
            }
            case TypeKind::declared:
                if (const Decl* decl = type->decl; (decl->kind == DeclKind::typedef_ || decl->kind == DeclKind::alias) && decl->type != nullptr) {
                    if (!decl->templateParameters.empty()) {
                        // An alias template: its target with the arguments for its parameters. One
                        // whose arguments are not all written (defaults) is not substituted.
                        if (type->arguments.size() != decl->templateParameters.size()) {
                            text += '?';
                            text += inside;
                            return;
                        }
                        substitutions.push_back({ decl->templateParameters, type->arguments });
                    }
                    extra = qualifiers;
                    type = decl->type;
                    continue;
                }
                break;
            case TypeKind::pack:
                inside.insert(0, "...");
                type = type->inner;
                continue;
            case TypeKind::parameter:
                if (const TemplateArgument* argument = substituted(type->decl); argument != nullptr) {
                    if (argument->type == nullptr) {
                        text += '?';
                        text += inside;
                        return;
                    }
                    extra = qualifiers;
                    type = argument->type;
                    continue;
                }
                break;
            default: break;
            }
            appendBase(text, type, qualifiers);
            if (!inside.empty() && (std::isalnum(static_cast<unsigned char>(inside[0])) || inside[0] == '_' || inside[0] == '?'))
                text += ' ';
            text += inside;
            return;
        }
        text += '?';
    }

    // A type that is no declarator: a scalar class, a class or enum by name, a template parameter.
    void appendBase(std::string& text, const Type* type, std::uint8_t qualifiers) const
    {
        if (type == nullptr) {
            text += '?';
            return;
        }
        appendQualifiers(text, qualifiers, true);
        switch (type->kind) {
        case TypeKind::builtin:
            if (type->flags & typeComplex)
                text += "_Complex ";
            text += builtinNames[static_cast<std::size_t>(type->builtin)];
            return;
        case TypeKind::declared: {
            const Decl* decl = entityOf(type->decl);
            if (decl->name == 0 && !(decl->flags & declTypedefName)) {
                text += "unnamed@";
                appendPlace(text, decl->file, decl->offset);
                return;
            }
            appendName(text, decl);
            if (!type->arguments.empty()) {
                text += '<';
                for (std::size_t i = 0; i < type->arguments.size(); ++i) {
                    if (i > 0)
                        text += ',';
                    const TemplateArgument& argument = type->arguments[i];
                    if (argument.type != nullptr) {
                        appendType(text, argument.type);
                    } else if (argument.spellings.size() == 1) {
                        text += names.text(argument.spellings[0]);
                    } else {
                        text += '?';
                    }
                }
                text += '>';
            }
            return;
        }
        case TypeKind::parameter:
            text += '$';
            appendInteger(text, type->decl->depth);
            text += '.';
            appendInteger(text, type->decl->index);
            return;
        default: text += '?'; return;
        }
    }
};

// --- The tree ---

// What a node of a function's tree is: a statement, or an expression.
enum class NodeKind : std::uint8_t {
    function,
    compound,
    nullStatement,
    expressionStatement,
    declarationStatement,
    ifStatement,
    switchStatement,
    caseLabel,
    defaultLabel,
    whileStatement,
    doStatement,
    forStatement,
    rangeForStatement,
    returnStatement,
    breakStatement,
    continueStatement,
    gotoStatement,
    label,
    tryStatement,
    catchClause,
    staticAssert,
    asmStatement,
    ambiguous,
    fallback,
    initializers,
    memberInitializer,
    conditionDeclaration,
    name,
    literal,
    thisExpression,
    unary,
    binary,
    assignment,
    conditional,
    call,
    arguments,
    placement,
    subscript,
    member,
    arrow,
    cast,
    functionalCast,
    namedCast,
    compoundLiteral,
    sizeofExpression,
    alignofExpression,
    typeidExpression,
    noexceptExpression,
    newExpression,
    deleteExpression,
    throwExpression,
    coAwait,
    coYield,
    lambda,
    capture,
    initializerList,
    designated,
    fold,
    requiresExpression,
    parenthesised,
    statementExpression,
    genericSelection,
    count
};

constexpr std::string_view nodeKindNames[] = {
    "function", "compound", "null", "expression", "declaration", "if", "switch", "case", "default", "while", "do", "for", "range-for", "return",
    "break", "continue", "goto", "label", "try", "catch", "static_assert", "asm", "ambiguous", "fallback", "initializers", "member initializer", "condition declaration",
    "name", "literal", "this", "unary", "binary", "assignment", "conditional", "call", "arguments", "placement", "subscript", "member", "arrow",
    "cast", "functional cast", "named cast", "compound literal", "sizeof", "alignof", "typeid", "noexcept", "new", "delete", "throw",
    "co_await", "co_yield", "lambda", "capture", "initializer list", "designated", "fold", "requires", "parenthesised", "statement expression",
    "_Generic"
};
static_assert(std::size(nodeKindNames) == static_cast<std::size_t>(NodeKind::count));

// What a token does where it stands. The operators, from mul to conditional, are the roles the rows
// name (README "forge tokens --resolved"); the others are what the parser decided of a bracket, a
// colon or a declarator's token.
enum class Role : std::uint8_t {
    none,
    mul,
    div,
    rem,
    add,
    sub,
    shl,
    shr,
    lt,
    gt,
    le,
    ge,
    cmp,
    eq,
    ne,
    bitand_,
    bitxor,
    bitor_,
    and_,
    or_,
    comma,
    assign,
    mulAssign,
    divAssign,
    remAssign,
    addAssign,
    subAssign,
    shlAssign,
    shrAssign,
    andAssign,
    xorAssign,
    orAssign,
    memberPointer,
    arrowPointer,
    deref,
    addrof,
    plus,
    minus,
    not_,
    compl_,
    preinc,
    predec,
    postinc,
    postdec,
    conditional,
    labelAddress,
    call,
    subscript,
    member,
    arrow,
    cast,
    functionalCast,
    grouping,
    templateOpen,
    templateClose,
    lambdaIntroducer,
    structuredBinding,
    rangeForColon,
    labelColon,
    constructorInitializer,
    initializer,
    destructor,
    arrayDeclarator,
    count
};

constexpr std::string_view roleNames[] = {
    "-", "mul", "div", "rem", "add", "sub", "shl", "shr", "lt", "gt", "le", "ge", "cmp", "eq", "ne", "bitand", "bitxor", "bitor", "and", "or",
    "comma", "assign", "mulAssign", "divAssign", "remAssign", "addAssign", "subAssign", "shlAssign", "shrAssign", "andAssign", "xorAssign",
    "orAssign", "memberPointer", "arrowPointer", "deref", "addrof", "plus", "minus", "not", "compl", "preinc", "predec", "postinc", "postdec",
    "conditional", "labelAddress", "call", "subscript", "member", "arrow", "cast", "functionalCast", "grouping", "templateOpen",
    "templateClose", "lambdaIntroducer", "structuredBinding", "rangeForColon", "labelColon", "constructorInitializer", "initializer",
    "destructor", "arrayDeclarator"
};
static_assert(std::size(roleNames) == static_cast<std::size_t>(Role::count));

bool isOperatorRole(Role role)
{
    return role >= Role::mul && role <= Role::conditional;
}

// How far a token was read: resolved, ambiguous (two readings the tables cannot choose between),
// unresolved (a name the index does not have), synthetic (made by `##`), fallback (in a statement
// the parser could not read).
enum class Status : std::uint8_t { none,
                                   resolved,
                                   ambiguous,
                                   unresolved,
                                   synthetic,
                                   fallback };

// What a name refers to: none for a token that is no name the parser looked up; declaration: decl,
// the one entity lookup found, by its first declaration; overloads: several (decl is the first
// lookup found); unknown: none in the index; implicit: a special member the class does not declare,
// which the language declares for it (`a.operator=(b)`).
enum class Ref : std::uint8_t { none,
                                declaration,
                                overloads,
                                unknown,
                                implicit };

// What the parser says of one token of a unit.
struct Note {
    Role role = Role::none;
    Status status = Status::none;
    Ref ref = Ref::none;
    const Decl* decl = nullptr;
};

// A node of a function's tree. first, last: the unit's tokens it spans; token: its main token (an
// operator, a name, a literal, a statement's keyword). child: its first child, whose `next` leads
// to the others. decl: a declaration statement's first declaration, a lambda's function, the class
// of a member access's object (`.`, `->`; null where the tables do not give it). type: a cast's,
// `new`'s, `sizeof`'s type, a member access's object's (references looked through; null: unknown).
struct Node {
    NodeKind kind = NodeKind::fallback;
    Role role = Role::none;
    std::uint32_t first = 0;
    std::uint32_t last = 0;
    std::uint32_t token = 0;
    Node* child = nullptr;
    Node* next = nullptr;
    Decl* decl = nullptr;
    const Type* type = nullptr;
};

// A function a unit defines: its declaration, the unit's tokens of its body (from its `{`, `try` or
// `:`), and its tree.
struct Function {
    Decl* decl = nullptr;
    std::uint32_t first = 0;
    std::uint32_t last = 0;
    Node* body = nullptr;
};

// How a call reaches what it calls: direct, a function named (qualified or not, found by
// argument-dependent lookup, a static member); member, a non-static member function through an
// object, `.`, `->` or `this` (a virtual one by its static target, `p->B::f()` by `B::f`); pointer,
// through anything that is not a function (a variable, parameter or field, `*fp`, a call's result,
// a subscript).
enum class CallKind : std::uint8_t { direct,
                                     member,
                                     pointer };

constexpr std::string_view callKindNames[] = { "direct", "member", "pointer" };

// What the parser makes of a call, for the call accounting (README "forge tokens --resolved"):
// resolved, to one function, or a special member the language declares; pointer, through a pointer,
// whose targets pointer flow gives; or unresolved, of one kind. The rules are
// Reader::resolutionOf's. The kinds the index design also names that a unit alone cannot give are
// not among them: castPointer and emptyPointerSet (pointer flow), and multipleDefinitions, which
// the merge of the units counts (FunctionMerge).
enum class CallResolution : std::uint8_t { resolved,
                                           pointer,
                                           unknownName,
                                           overloadSet,
                                           memberOfUnknownClass,
                                           deducedType,
                                           dependent,
                                           count };

constexpr std::string_view callResolutionNames[] = { "resolved", "pointer", "unknownName", "overloadSet", "memberOfUnknownClass", "deducedType", "dependent" };
static_assert(std::size(callResolutionNames) == static_cast<std::size_t>(CallResolution::count));

// A call a unit's trees hold. file, offset: its place in the program (programPlace) of token, the
// unit's token of the callee's name, or of the callee expression's first token when that has no
// name (`(*fp)(x)`, `get()(x)`). macro: the name of the outermost macro token came from
// (outerInvocation), 0 for a token written in a file. caller: the function or lambda whose body
// holds the call, null outside a body (a namespace-scope initializer). callee, ref: what the name
// the call goes through refers to, as its note says (the function, or the variable, parameter or
// field called through); ref none when the callee expression names nothing. resolution: what the
// parser makes of it (Reader::resolutionOf).
struct Call {
    std::uint32_t file = 0;
    std::uint32_t offset = 0;
    std::uint32_t token = 0;
    std::uint32_t macro = 0;
    const Decl* caller = nullptr;
    const Decl* callee = nullptr;
    Ref ref = Ref::none;
    CallKind kind = CallKind::direct;
    CallResolution resolution = CallResolution::resolved;
};

// --- Pass 1: the declarations of a unit ---

// The macro call written in a file's own text that a token of a macro's text (and one `##`, `#` or
// the preprocessor made) came from, the outermost (in `F(G(x))` the tokens of G's body came from
// F): its index in the unit's invocations; 0 for a token written in a file's text, also as a
// macro's argument.
std::uint32_t outerInvocation(const SourceUnit& unit, const SourceToken& token)
{
    if (!(token.flags & tokenBody) && token.origin == TokenOrigin::written)
        return 0;
    if (token.invocation == 0 || token.invocation >= unit.invocations.size())
        return 0;
    return unit.invocations[token.invocation].outer;
}

// Where a token stands in the program, as clang's expansion location has it: a token written in a
// file's text, also as a macro's argument, where it is written; a token of a macro's text (and one
// `##`, `#` or the preprocessor made) at the call written in a file's own text that it came from,
// the outermost (in `F(G(x))` the tokens of G's body stand at F).
// outer: the token's outerInvocation.
std::pair<std::uint32_t, std::uint32_t> programPlace(const SourceUnit& unit, const SourceToken& token, std::uint32_t outer)
{
    if (outer == 0)
        return { token.file, token.offset };
    return { unit.invocations[outer].file, unit.invocations[outer].begin };
}

std::pair<std::uint32_t, std::uint32_t> programPlace(const SourceUnit& unit, const SourceToken& token)
{
    return programPlace(unit, token, outerInvocation(unit, token));
}

// A token of the program as the parser reads it: the tokens of inactive branches and pragmas are
// left out. index: its place in the unit's tokens.
struct Tok {
    std::uint32_t spelling = 0;
    std::uint32_t index = 0;
    Punctuator punctuator = Punctuator::none;
    TokenKind kind = TokenKind::other;
    Word word = Word::none;
    LiteralClass literal = LiteralClass::none;
    std::uint8_t flags = 0;
};

// What reading the declarations of the units came to.
struct Totals {
    std::size_t units = 0;
    std::size_t unreadable = 0;
    std::size_t truncated = 0;
    std::size_t tokens = 0;
    std::size_t inactiveTokens = 0;
    std::size_t readings = 0; // declarations read, a header's once for each unit that reads it
    std::vector<Unread> unread;
    // Pass 2.
    std::size_t functions = 0;
    std::size_t lambdas = 0;
    std::size_t statements = 0;
    std::size_t nodes = 0;
    std::size_t ambiguousStatements = 0; // declaration or expression: the tables cannot tell
    std::size_t ambiguousCasts = 0;      // `(x) - y`: a cast or a difference
    std::size_t ambiguousLess = 0;       // `x < y`: a template's arguments or a comparison
    std::size_t macroNames = 0;          // names the index does not have where the grammar has no place for one
    double workPerToken = 0;             // the most work a unit took per token it has (see Reader::work)
    int deepest = 0;                     // the deepest the parser's recursion went (see nestingLimit)
    std::size_t tooDeep = 0;             // constructs read flat for going deeper than nestingLimit
    std::uint32_t workUnit = 0;          // that unit's number
    std::vector<Unread> fallbacks;       // statements and expressions read as flat tokens
    double readSeconds = 0;
    double parseSeconds = 0;
    double bodySeconds = 0;

    // Zeroes the totals, keeping the room of the lists.
    void clear()
    {
        std::vector<Unread> keptUnread = std::move(unread);
        std::vector<Unread> keptFallbacks = std::move(fallbacks);
        *this = Totals{};
        unread = std::move(keptUnread);
        unread.clear();
        fallbacks = std::move(keptFallbacks);
        fallbacks.clear();
    }
};

// How a declarator may be: with a name (a declaration), without one (a type-id), or either (a
// parameter).
enum class Naming : std::uint8_t { named,
                                   abstract,
                                   either };

// The name a declarator declares. token: the parser's index of its last token (`f`, `~`, or
// `operator`); name: its spelling id, for an operator or a conversion function the id of its whole
// name; scope: the class or namespace a qualified name is in; unknownScope: a qualifier the index
// does not have, or one that depends on a template parameter.
struct DeclaratorName {
    enum class Kind : std::uint8_t { none,
                                     identifier,
                                     operatorFunction,
                                     conversion,
                                     destructor,
                                     literalOperator } kind = Kind::none;
    std::size_t token = 0;
    std::uint32_t name = 0;
    Decl* scope = nullptr;
    bool qualified = false;
    bool unknownScope = false;
    bool arguments = false; // a template-id: `f<int>`, `S<T*>`
};

// The specifiers of a declaration before its declarators.
struct Specifiers {
    std::uint64_t flags = 0;
    bool typedefSpecifier = false;
    std::uint8_t qualifiers = 0;
    std::uint8_t typeFlags = 0;
    const Type* named = nullptr; // a type named or declared, without the qualifiers
    Decl* tag = nullptr;         // the class or enum the specifiers declare or define
    bool tagDefinition = false;
    bool tagAlone = false; // an elaborated `struct S` that may declare S
    // The words of a built-in type, counted.
    int longs = 0, shorts = 0, signs = 0, unsigns = 0;
    Word base = Word::none;
    bool any = false;
    bool conflict = false; // two types named
    std::size_t unknownAt = none32; // the token of a name the index does not have that `named` is, if so

    bool hasType() const { return named != nullptr || base != Word::none || longs || shorts || signs || unsigns; }
};

// The result of looking a name up. decl: the newest declaration found; entities: how many distinct
// entities were found (overloads count each); types, templates, namespaces, values: what kinds they
// are; uncertain: a base or a scope on the way the index cannot search (dependent or unread), or a
// using-declaration of a name the index does not have, so that a name found nowhere is not known to
// be absent and one found is not known to be all there is.
struct Found {
    Decl* decl = nullptr;
    int entities = 0;
    bool types = false;
    bool templates = false;
    bool namespaces = false;
    bool values = false;
    bool concepts = false;
    bool uncertain = false;
};

bool isTemplateDecl(const Decl* decl)
{
    return (decl->flags & (declTemplate | declTemplateParameter)) != 0 && !(decl->flags & declSpecialization);
}

// What a declaration in parent belongs to across units: parent, or through a lambda's function,
// which each unit makes anew, the declaration around the lambda. A local of a lambda in a header is
// then the same declaration in every unit, as one of a function is; matched by parent alone, it was
// made again in each unit, and declaring it walked one more each time (folly: 1,233 declarations at
// one place).
const Decl* owner(const Decl* parent)
{
    while (parent != nullptr && (parent->flags & declClosure))
        parent = parent->parent;
    return parent;
}

class Reader
{
public:
    Reader(Index& index, SourceNames& names, const Words& words, Totals& totals)
        : index(index), names(names), words(words), totals(totals), conversionPrinter(names, nullptr, 0, false)
    {
        builtins.resize(std::size(builtinNames));
        for (std::size_t i = 0; i < builtins.size(); ++i) {
            builtins[i].kind = TypeKind::builtin;
            builtins[i].builtin = static_cast<Builtin>(i);
        }
        unknown.kind = TypeKind::deduced;
        unknown.flags = deducedDecltype;
    }

    // Which parts of a unit a reading reads: the declarations only (pass 1, which counts the
    // tokens), the bodies too after an index of the repository was made (pass 2), or both in one
    // reading.
    enum class Pass : std::uint8_t { declarations,
                                     bodies,
                                     both };

    // Reads one unit. unit: its number, from 1, a new one for each reading. mode: its dialect.
    // declared: given each declaration the unit reads, in the order it reads them. notes,
    // functions: with the bodies, given a note for each of the unit's tokens and each function it
    // defines.
    void read(const SourceUnit& made, std::uint32_t unit, const SourceMode& mode, std::vector<Decl*>& declared, Pass pass = Pass::declarations,
              std::vector<Note>* notes = nullptr, std::vector<Function>* functions = nullptr)
    {
        bodies = pass != Pass::declarations;
        this->notes = notes;
        this->functions = functions;
        if (notes != nullptr)
            notes->assign(made.tokens.size(), Note{});
        const std::span<const SourceToken> tokens = made.tokens;
        source = tokens;
        sourceUnit = &made;
        unitNumber = unit;
        isC = mode.c;
        cStandard = mode.standard;
        this->declared = &declared;
        t.clear();
        for (std::uint32_t i = 0; i < tokens.size(); ++i) {
            const SourceToken& token = tokens[i];
            if (token.flags & tokenInactive) {
                totals.inactiveTokens += pass != Pass::bodies;
                continue;
            }
            if (token.kind == TokenKind::pragma || token.kind == TokenKind::header)
                continue;
            t.push_back(Tok{ token.spelling, i, token.kind == TokenKind::punctuator ? token.punctuator : Punctuator::none, token.kind, words.of(token), token.literal, token.flags });
        }
        if (pass != Pass::bodies)
            totals.tokens += t.size();
        t.push_back(Tok{ 0, static_cast<std::uint32_t>(tokens.size()), Punctuator::none, TokenKind::other, Word::none, LiteralClass::none, 0 });
        at = 0;
        splits.clear();
        directives.clear();
        directivesByScope.clear();
        clearNominations();
        scopes.clear();
        scopes.push_back(Scope{ ScopeKind::namespace_, index.global, {}, 0 });
        see(index.global);
        deferred.clear();
        labelUses.clear();
        labels.clear();
        looseTrees.clear();
        looseCallers.clear();
        work = 0;
        cutShort = false;
        workLimit = workPerToken * t.size() + workBase;
        locals.clear();
        localScopes.clear();
        function = nullptr;
        greaterStops = 0;
        noteJournal.clear();
        while (!atEnd()) {
            declaration();
            noteJournal.clear(); // between declarations nothing read can be rewound
        }
        const double perToken = static_cast<double>(work) / static_cast<double>(std::max<std::size_t>(t.size(), 1));
        if (perToken > totals.workPerToken) {
            totals.workPerToken = perToken;
            totals.workUnit = unit;
        }
    }

    // Passes over, unread, the body of a function defined in a file below no repository top of
    // session (null: every body is read), unless the file is the unit's own or the body decides the
    // function's type (`skipsBody`). Such a body gives no function to compare and no note a row of
    // the repository's shows: on RocksDB most of a unit's bodies are the system headers'.
    void bodiesOutside(SourceSession* session) { outsideSession = session; }

    // Returns the parser to the state a new one is in, keeping its memory, where read does not
    // reset a member itself: knr, and what each declaration restores as it ends (depth, linkage,
    // noDeclarations, readingDeferred, pendingTemplates, explicitSpecialization). Kept as they are:
    // builtins and unknown (never changed), the session given (bodiesOutside), outsideFiles (by
    // file of that session, whose files do not change), and the scratch spellings and text (each
    // use empties them first).
    void renew()
    {
        knr = false;
        knrNames.clear();
        depth = 0;
        linkage = 0;
        noDeclarations = 0;
        readingDeferred = false;
        pendingTemplates.clear();
        explicitSpecialization = false;
    }

    // Whether the unit read last reached the work limit and was cut short.
    bool workLimited() const { return cutShort; }

    // The trees read outside function bodies in the unit read last: initializers, enumerators'
    // values, bit-fields' widths, array bounds, constraints.
    std::span<Node* const> loose() const { return looseTrees; }

    // The calls of the unit read last with its bodies (Call), from its functions' trees and the
    // trees read outside them, into calls, emptied first and its memory kept. Not among them, as
    // clang's syntax tree has no call expression of its own for them: overloaded operators, a call
    // of an object of class type (its `operator()`), constructors and functional casts,
    // destructors, conversions. unread: the program places (file, offset) of the statements and
    // expressions of those trees the parser did not read (`NodeKind::fallback`), each of which may
    // hide calls, emptied first and its memory kept. ambiguous: likewise, the places of the
    // statements left ambiguous between a declaration and an expression (`NodeKind::ambiguous`:
    // `helper(t);` with `helper` unknown), which hide a call when the expression is the reading.
    // file: the unit's own, the only file whose calls and places are given: the unit reads its
    // headers' bodies too, but their calls are their own units' (`--all`), and building a Call,
    // with its resolution, for each of them was work every consumer threw away.
    void readCalls(std::vector<Call>& calls, std::vector<std::pair<std::uint32_t, std::uint32_t>>& unread,
                   std::vector<std::pair<std::uint32_t, std::uint32_t>>& ambiguous, std::uint32_t file)
    {
        calls.clear();
        unread.clear();
        ambiguous.clear();
        callStack.clear();
        callNodes.clear();
        dependentBefore.clear();
        callsFile = file;
        if (notes == nullptr || sourceUnit == nullptr)
            return;
        // Reading the calls may take as much work again as reading the unit may (workLimit): the
        // lookups of memberNotFound and the dependent tokens' counts are work, and a unit past it
        // is cut short, named as truncated, with the calls read so far.
        const std::uint64_t limit = work + workLimit;
        if (functions != nullptr)
            for (const Function& made : *functions)
                callStack.emplace_back(made.body, made.decl);
        for (std::size_t i = 0; i < looseTrees.size(); ++i)
            callStack.emplace_back(looseTrees[i], looseCallers[i]);
        while (!callStack.empty()) {
            if (work > limit) {
                cutShort = true;
                break;
            }
            const auto [node, caller] = callStack.back();
            callStack.pop_back();
            if (node == nullptr)
                continue;
            // A lambda's body is its own function's; its captures' initializers are the caller's.
            for (const Node* child = node->child; child != nullptr; child = child->next)
                callStack.emplace_back(child, node->kind == NodeKind::lambda && child->kind == NodeKind::compound ? node->decl : caller);
            if (node->kind == NodeKind::call) {
                addCall(node, caller, calls);
            } else if (node->kind == NodeKind::fallback || node->kind == NodeKind::ambiguous) {
                const auto place = programPlace(*sourceUnit, source[node->token]);
                if (place.first == file)
                    (node->kind == NodeKind::fallback ? unread : ambiguous).push_back(place);
            }
        }
        // Then what the parser makes of each, the dependent tokens counted over the calls' tokens
        // alone (mentionsDependent).
        dependentFrom = none32;
        dependentTo = 0;
        for (const auto& [call, through] : callNodes) {
            dependentFrom = std::min(dependentFrom, call->first);
            dependentTo = std::max(dependentTo, call->last);
        }
        for (std::size_t i = 0; i < calls.size(); ++i) {
            if (work > limit) {
                cutShort = true;
                calls.resize(i);
                break;
            }
            calls[i].resolution = resolutionOf(callNodes[i].first, callNodes[i].second, calls[i]);
        }
    }

private:
    enum class ScopeKind : std::uint8_t { namespace_,
                                          class_,
                                          templateParameters,
                                          block };

    // A scope the parser is in. decl: the namespace or class (its entity), or a block's function;
    // parameters: a template parameter list's; access: the access a class member declared now
    // gets. A block is one while a declaration in a function's body is read (localDeclaration).
    struct Scope {
        ScopeKind kind;
        Decl* decl;
        std::span<Decl* const> parameters;
        std::uint8_t access;
    };

    // A `using namespace` read in the unit: from scope, target's members are found.
    struct Directive {
        Decl* scope;
        Decl* target;
        std::uint32_t earlier; // the directive read before it from the same scope, or none32
    };

    // Marks on declarations by id, for a walk that must meet each once (a set): a declaration is
    // marked when its mark is the current stamp, so emptying the set is one increment. The marks
    // are kept from walk to walk and unit to unit; a stamp is never reused while one is left.
    struct Marks {
        std::vector<std::uint32_t> stamps; // by Decl::id
        std::uint32_t stamp = 0;

        // Empties the set.
        void clear()
        {
            if (++stamp == 0) {
                std::ranges::fill(stamps, 0);
                stamp = 1;
            }
        }

        // Adds decl; returns whether it was not in the set. count: the index's declarations, which
        // number them (Index::make), so the marks grow at most to the largest unit's.
        bool add(const Decl* decl, std::size_t count)
        {
            if (decl->id >= stamps.size())
                stamps.resize(std::max<std::size_t>(count, decl->id + 1), 0);
            return std::exchange(stamps[decl->id], stamp) != stamp;
        }
    };

    // A list one call makes at the end of a stack shared with the calls nested in it: a nested
    // call's list goes after it and is taken off when that call returns, and this one is taken off
    // when it ends. So the stack's memory is kept from call to call and unit to unit, and no call
    // allocates once the stack has grown to the deepest nesting. Only the innermost list grows, and
    // nothing holds a pointer into the stack across a nested call, which can move it.
    template <class T>
    class Stretch
    {
    public:
        explicit Stretch(std::vector<T>& stack)
            : stack(stack), start(stack.size())
        {
        }
        Stretch(const Stretch&) = delete;
        Stretch& operator=(const Stretch&) = delete;
        ~Stretch() { stack.erase(stack.begin() + static_cast<std::ptrdiff_t>(start), stack.end()); }

        void push_back(const T& item) { stack.push_back(item); }
        bool empty() const { return stack.size() == start; }
        std::size_t size() const { return stack.size() - start; }
        const T& operator[](std::size_t i) const { return stack[start + i]; }
        std::span<const T> items() const { return { stack.data() + start, size() }; }

    private:
        std::vector<T>& stack;
        std::size_t start;
    };

    // --- Tokens ---

    const Tok& peek(std::size_t ahead = 0) const { return t[std::min(at + ahead, t.size() - 1)]; }
    bool is(Punctuator punctuator, std::size_t ahead = 0) const { return peek(ahead).punctuator == punctuator; }
    bool isWord(Word word, std::size_t ahead = 0) const { return peek(ahead).word == word; }
    bool atEnd() const { return at + 1 >= t.size(); }

    // Whether the token is an identifier: a name, the contextual words among them.
    static bool identifier(const Tok& token)
    {
        if (token.kind != TokenKind::name)
            return false;
        switch (token.word) {
        case Word::none:
        case Word::final_:
        case Word::override_:
        case Word::module_:
        case Word::import_:   return true;
        default:              return false;
        }
    }
    bool isIdentifier(std::size_t ahead = 0) const { return identifier(peek(ahead)); }

    const SourceToken& sourceOf(std::size_t token) const { return source[std::min<std::size_t>(t[token].index, source.size() - 1)]; }

    // The place in the program of the parser's token at index token: see programPlace.
    std::pair<std::uint32_t, std::uint32_t> placeOf(std::size_t token) const { return programPlace(*sourceUnit, sourceOf(token)); }

    bool accept(Punctuator punctuator)
    {
        if (!is(punctuator))
            return false;
        ++at;
        return true;
    }

    // Takes one `>` from the token at hand: a `>`, or the first half of `>>`, `>=` or `>>=`, which
    // then leaves the rest as the token at hand (undone by `rewind`).
    bool acceptGreater()
    {
        Tok& token = t[at];
        Punctuator rest = Punctuator::none;
        switch (token.punctuator) {
        case Punctuator::greater:             ++at; return true;
        case Punctuator::greaterGreater:      rest = Punctuator::greater; break;
        case Punctuator::greaterEqual:        rest = Punctuator::equal; break;
        case Punctuator::greaterGreaterEqual: rest = Punctuator::greaterEqual; break;
        default:                              return false;
        }
        splits.push_back({ at, token });
        token.punctuator = rest;
        token.spelling = static_cast<std::uint32_t>(rest);
        return true;
    }

    struct Mark {
        std::size_t at;
        std::size_t splits;
        std::size_t notes;
    };
    Mark mark() const { return { at, splits.size(), noteJournal.size() }; }
    void rewind(Mark to)
    {
        work += at > to.at ? at - to.at : 0;
        while (splits.size() > to.splits) {
            t[splits.back().first] = splits.back().second;
            splits.pop_back();
        }
        // What a reading wrote of the tokens it read is undone with it.
        while (noteJournal.size() > to.notes) {
            (*notes)[noteJournal.back().first] = noteJournal.back().second;
            noteJournal.pop_back();
        }
        at = to.at;
    }

    // From an opening bracket to one past the bracket that closes it; at the end when none does.
    void skipBalanced()
    {
        int depth = 0;
        for (; !atEnd(); ++at) {
            switch (t[at].punctuator) {
            case Punctuator::leftParen:
            case Punctuator::leftBracket:
            case Punctuator::leftBrace:    ++depth; break;
            case Punctuator::rightParen:
            case Punctuator::rightBracket:
            case Punctuator::rightBrace:
                if (--depth <= 0) {
                    ++at;
                    return;
                }
                break;
            default: break;
            }
        }
    }

    // The index of the bracket that closes the one at from, or the end.
    std::size_t closing(std::size_t from) const
    {
        int depth = 0;
        for (std::size_t i = from; i + 1 < t.size(); ++i) {
            switch (t[i].punctuator) {
            case Punctuator::leftParen:
            case Punctuator::leftBracket:
            case Punctuator::leftBrace:    ++depth; break;
            case Punctuator::rightParen:
            case Punctuator::rightBracket:
            case Punctuator::rightBrace:
                if (--depth <= 0) {
                    work += i - from; // a scan ahead, read again when the parser gets there
                    return i;
                }
                break;
            default: break;
            }
        }
        work += t.size() - from;
        return t.size() - 1;
    }

    // Passes attributes and the words that only say how to compile or call: `[[...]]`,
    // `__attribute__((...))`, `__declspec(...)`, `alignas(...)`, calling conventions, keyword
    // attributes (`__arm_streaming`, `__arm_inout("za")`). Returns whether any stood here.
    bool skipAttributes()
    {
        const std::size_t from = at;
        for (;;) {
            if (is(Punctuator::leftBracket) && is(Punctuator::leftBracket, 1)) {
                skipBalanced();
                continue;
            }
            switch (peek().word) {
            case Word::attribute:
            case Word::declspec:
            case Word::alignas_:
            case Word::keywordAttributeArguments:
                ++at;
                if (is(Punctuator::leftParen))
                    skipBalanced();
                continue;
            case Word::keywordAttribute:
            case Word::extension:
            case Word::cdecl:
            case Word::stdcall:
            case Word::fastcall:
            case Word::vectorcall:
            case Word::thiscall:
            case Word::clrcall:
            case Word::regcall:
            case Word::w64:
            case Word::ptr32:
            case Word::ptr64:
            case Word::sptr:
            case Word::uptr:
            case Word::unaligned:        ++at; continue;
            default:                     return at != from;
            }
        }
    }

    // Records the declaration from `from` as one the parser could not read, and passes it: to its
    // `;`, or past a braced block, stopping before a `}` that closes the scope around it. A call of
    // a macro no file of the repository defines (a name, its parentheses, and a new line after
    // them) is passed alone.
    void unread(std::size_t from, std::string_view construct)
    {
        const auto [file, offset] = placeOf(from);
        totals.unread.push_back(Unread{ construct, file, offset });
        at = from;
        if (identifier(t[at]) && t[at + 1].punctuator == Punctuator::leftParen) {
            const std::size_t close = closing(at + 1);
            if (close + 1 < t.size() && (t[close + 1].flags & tokenLineStart) && t[close + 1].punctuator != Punctuator::semicolon) {
                at = close + 1;
                return;
            }
        }
        while (!atEnd()) {
            switch (t[at].punctuator) {
            case Punctuator::semicolon:  ++at; return;
            case Punctuator::rightBrace: return;
            case Punctuator::leftBrace:
                skipBalanced();
                if (accept(Punctuator::semicolon) || !is(Punctuator::comma))
                    return;
                break;
            case Punctuator::leftParen:
            case Punctuator::leftBracket: skipBalanced(); break;
            default:                      ++at; break;
            }
        }
    }

    // --- Lookup ---

    bool visible(const Decl* decl) const { return decl->unit == unitNumber; }

    // Makes decl visible in the unit from now on.
    void see(Decl* decl) { decl->unit = unitNumber; }

    void note(Found& found, Decl* decl) const
    {
        if (decl->kind == DeclKind::using_ && decl->target == nullptr) {
            // A using-declaration of a name the index does not have: what it names is unknown,
            // neither a type nor a value.
            found.uncertain = true;
            return;
        }
        // A specialization is never found by its name: lookup finds the template.
        if (decl->flags & declSpecialization)
            return;
        // A using-declaration is the entity it brings in.
        const auto named = [](const Decl* d) { return d->kind == DeclKind::using_ && d->target != nullptr ? d->target : d; };
        const Decl* entity = entityOf(named(decl));
        if (found.decl == nullptr)
            found.decl = decl;
        else if (entityOf(named(found.decl)) == entity)
            return;
        ++found.entities;
        if (decl->kind == DeclKind::using_ && decl->target != nullptr)
            decl = decl->target;
        if (decl->kind == DeclKind::namespace_ || decl->kind == DeclKind::namespaceAlias)
            found.namespaces = true;
        else if (decl->kind == DeclKind::concept_)
            found.concepts = true;
        else if (isTypeDecl(decl->kind) || (decl->kind == DeclKind::templateParameter && (decl->flags & (declTypeParameter | declTemplateParameter))))
            found.types = true;
        else if (decl->kind == DeclKind::templateParameter && (decl->flags & declConstraintUnknown))
            found.types = found.values = true; // `std::integral T` or `std::size_t N`: the place it is used in decides
        else
            found.values = true;
        if (isTemplateDecl(decl) || (decl->kind == DeclKind::templateParameter && (decl->flags & declTemplateParameter)))
            found.templates = true;
    }

    // The members named name of scope (a namespace's or a class's entity), visible in the unit.
    // tag: look among C's tags. Returns whether any was found.
    bool members(const Decl* scope, std::uint32_t name, bool tag, Found& found) const
    {
        ++work;
        bool any = false;
        eachVisible(scope, name, tag ? Index::Space::tag : Index::Space::ordinary, [&](Decl* decl) {
            if (!(decl->flags & declFriendOnly)) {
                note(found, decl);
                any = true;
            }
            return true;
        });
        return any;
    }

    // Looks name up in a class and, when not found there, in its bases, each class once
    // (classesSeen): a class reached again by another path finds what it found the first time,
    // which note does not count twice. Each class was looked in again for each path to it, so a
    // lattice of d diamonds (`struct L0 : A0, B0`, A0 and B0 both of L1, and so on) took 2^d
    // lookups for a member none has, in one statement, the work limit checked only after it: `--all
    // --facts` of `x.absent()` took 1.3 s for d 24, 4.0 s for 26, 13.6 s for 28 (one run each), and
    // 1.05 s for 28 walking each class once.
    bool inClass(const Decl* cls, std::uint32_t name, bool tag, Found& found) const
    {
        if (members(cls, name, tag, found))
            return true;
        if (cls->bases.empty() && !(cls->flags & (declDependentBase | declUnreadBase)))
            return false;
        classesSeen.clear();
        classesSeen.push_back(cls);
        return inBases(cls, name, tag, found, 0);
    }

    // Whether a class not seen before (seen marks it) is one of those classesSeen holds; the scan
    // is work.
    bool seenBefore(const Decl* cls) const
    {
        work += classesSeen.size();
        if (std::ranges::find(classesSeen, cls) != classesSeen.end())
            return true;
        classesSeen.push_back(cls);
        return false;
    }

    // inClass in cls's bases, depth classes below the class looked in.
    bool inBases(const Decl* cls, std::uint32_t name, bool tag, Found& found, int depth) const
    {
        if (depth > 64) {
            found.uncertain = true;
            return false;
        }
        if (cls->flags & (declDependentBase | declUnreadBase))
            found.uncertain = true;
        bool any = false;
        for (const Base& base : cls->bases) {
            const Decl* baseClass = classOf(base.type);
            if (baseClass == nullptr)
                found.uncertain = true; // a base the tables do not give
            else if (!seenBefore(baseClass))
                any = (members(baseClass, name, tag, found) || inBases(baseClass, name, tag, found, depth + 1)) || any;
        }
        return any;
    }

    // The class entity a type names, through typedefs and aliases; null for any other type.
    const Decl* classOf(const Type* type) const
    {
        for (int hops = 0; type != nullptr && hops < 64; ++hops) {
            if (type->kind != TypeKind::declared || type->decl == nullptr)
                return nullptr;
            const Decl* decl = type->decl;
            if (isRecord(decl->kind))
                return specializationFor(entityOf(decl), type->arguments);
            if (decl->kind != DeclKind::typedef_ && decl->kind != DeclKind::alias)
                return nullptr;
            type = decl->type;
        }
        return nullptr;
    }

    // The class a template-id names: the explicit specialization of the template whose arguments
    // are these, else the template itself when it has no partial specialization; null when one
    // could match, which choosing would take deduction the parser does not do.
    const Decl* specializationFor(const Decl* cls, std::span<const TemplateArgument> arguments) const
    {
        if (arguments.empty() || cls->name == 0)
            return cls;
        const Decl* exact = nullptr;
        bool partial = false;
        eachVisible(cls, cls->name, Index::Space::specialization, [&](const Decl* candidate) {
            if (candidate->flags & declTemplate) { // a partial specialization: it has template parameters
                partial = true;
                return true;
            }
            bool same = candidate->specialization.size() == arguments.size();
            for (std::size_t i = 0; same && i < arguments.size(); ++i) {
                const TemplateArgument& a = arguments[i];
                const TemplateArgument& b = candidate->specialization[i];
                same = (a.type != nullptr && b.type != nullptr) ? sameType(a.type, b.type, false)
                                                                : a.type == nullptr && b.type == nullptr && std::ranges::equal(a.spellings, b.spellings);
            }
            if (same)
                exact = entityOf(candidate);
            return !same;
        });
        return exact != nullptr ? exact : partial ? nullptr
                                                  : cls;
    }

    // The namespace a namespace or a namespace alias declares, as its entity.
    static Decl* namespaceOf(Decl* decl)
    {
        for (int hops = 0; decl != nullptr && decl->kind == DeclKind::namespaceAlias && hops < 64; ++hops)
            decl = decl->target;
        return decl != nullptr && decl->kind == DeclKind::namespace_ ? entityOf(decl) : nullptr;
    }

    // Whether outer encloses inner, or is it.
    static bool encloses(const Decl* outer, const Decl* inner)
    {
        for (; inner != nullptr; inner = inner->parent)
            if (inner == outer)
                return true;
        return false;
    }

    // The innermost namespace that encloses both.
    Decl* commonNamespace(Decl* a, const Decl* b) const
    {
        for (; a != nullptr; a = a->parent)
            if (a->kind == DeclKind::namespace_ && encloses(a, b))
                return a;
        return index.global;
    }

    // The namespaces whose members unqualified lookup finds as if in `in`: those that directives
    // read so far in the unit nominate from a scope the reading is in, and those their own
    // directives nominate in turn ([namespace.udir]/2 and 4).
    // Cost: computed once for each (in, from) while the unit's directives do not change; each
    // computation walks each directive's closure once (a seen set, so cycles end). Returns where
    // they are in nominatedDecls: (first, count), read by index, since a lookup in one of them may
    // compute another (in, from) and grow nominatedDecls.
    std::pair<std::uint32_t, std::uint32_t> nominated(const Decl* in, const Decl* from) const
    {
        const std::uint64_t key = (std::uint64_t{ in->id } << 32) | from->id;
        if (const std::uint32_t cached = nominations.find(key); cached != none32)
            return nominationRanges[cached];
        nominations.put(key, static_cast<std::uint32_t>(nominationRanges.size()));
        const auto first = static_cast<std::uint32_t>(nominatedDecls.size());
        nominatedMarks.clear();
        const Stretch<Decl*> pending(declStack);
        for (const Directive& directive : directives) {
            if (!encloses(directive.scope, from))
                continue;
            directiveMarks.clear();
            declStack.push_back(directive.target);
            while (!pending.empty()) {
                Decl* target = declStack.back();
                declStack.pop_back();
                if (!directiveMarks.add(target, index.decls.size()))
                    continue;
                if (commonNamespace(directive.scope, target) == in && nominatedMarks.add(target, index.decls.size()))
                    nominatedDecls.push_back(target);
                pushDirectiveTargets(target);
            }
        }
        nominationRanges.emplace_back(first, static_cast<std::uint32_t>(nominatedDecls.size()) - first);
        return nominationRanges.back();
    }

    // Pushes on declStack the targets of the directives read from scope, in the order they were
    // read.
    void pushDirectiveTargets(const Decl* scope) const
    {
        const std::size_t start = declStack.size();
        for (std::uint32_t d = directivesByScope.find(scope->id); d != none32; d = directives[d].earlier)
            declStack.push_back(directives[d].target);
        std::reverse(declStack.begin() + static_cast<std::ptrdiff_t>(start), declStack.end());
    }

    // Adds a `using namespace` read in the unit, once: from scope, target's members are found.
    void addDirective(Decl* scope, Decl* target)
    {
        const std::uint32_t latest = directivesByScope.find(scope->id);
        for (std::uint32_t d = latest; d != none32; d = directives[d].earlier)
            if (directives[d].target == target)
                return;
        directivesByScope.put(scope->id, static_cast<std::uint32_t>(directives.size()));
        directives.push_back(Directive{ scope, target, latest });
        clearNominations();
    }

    // Forgets what nominated computed: the directives have changed.
    void clearNominations()
    {
        nominations.clear();
        nominationRanges.clear();
        nominatedDecls.clear();
    }

    // Unqualified lookup from where the parser is: template parameters, classes and their bases,
    // namespaces with the directives in effect, out to the global namespace.
    Found lookup(std::uint32_t name, bool tag = false) const
    {
        Found found;
        // The innermost namespace or class: directives are found by it (nominated), a block's being
        // its function's namespace's or class's (usingDeclaration).
        const Decl* innermost = index.global;
        for (std::size_t i = scopes.size(); i-- > 0;)
            if (scopes[i].kind == ScopeKind::namespace_ || scopes[i].kind == ScopeKind::class_) {
                innermost = scopes[i].decl;
                break;
            }
        for (std::size_t i = scopes.size(); i-- > 0;) {
            const Scope& scope = scopes[i];
            switch (scope.kind) {
            case ScopeKind::templateParameters:
                for (Decl* parameter : scope.parameters)
                    if (parameter->name == name && name != 0)
                        note(found, parameter);
                break;
            case ScopeKind::class_:     inClass(scope.decl, name, tag, found); break;
            case ScopeKind::block:      members(scope.decl, name, tag, found); break;
            case ScopeKind::namespace_: {
                members(scope.decl, name, tag, found);
                const auto [first, count] = nominated(scope.decl, innermost);
                for (std::uint32_t k = first; k < first + count; ++k)
                    members(nominatedDecls[k], name, tag, found);
                break;
            }
            }
            if (found.decl != nullptr)
                return found;
        }
        return found;
    }

    // Qualified lookup of name in scope: a namespace's members with those of the namespaces its
    // directives nominate, or a class's with its bases'.
    Found lookupIn(Decl* scope, std::uint32_t name, bool tag = false) const
    {
        Found found;
        if (isRecord(scope->kind)) {
            inClass(entityOf(scope), name, tag, found);
            return found;
        }
        if (scope->kind == DeclKind::enum_) {
            members(entityOf(scope), name, false, found);
            return found;
        }
        // Breadth first, a level at a time: the namespaces of a level are [begin, end) of the
        // walk's list on declStack, the next level's pushed after them.
        const Stretch<Decl*> walk(declStack);
        declStack.push_back(entityOf(scope));
        lookupMarks.clear();
        for (std::size_t begin = 0, end = walk.size(); begin < end && found.decl == nullptr; begin = std::exchange(end, walk.size()))
            for (std::size_t k = begin; k < end; ++k) {
                Decl* namespace_ = walk[k];
                if (!lookupMarks.add(namespace_, index.decls.size()))
                    continue;
                members(namespace_, name, tag, found);
                pushDirectiveTargets(namespace_);
            }
        return found;
    }

    // The innermost namespace or class the parser is in, or the function of a block.
    Decl* context() const
    {
        for (std::size_t i = scopes.size(); i-- > 0;)
            if (scopes[i].kind != ScopeKind::templateParameters)
                return scopes[i].decl;
        return index.global;
    }

    // The innermost namespace the parser is in.
    Decl* enclosingNamespace() const
    {
        for (std::size_t i = scopes.size(); i-- > 0;)
            if (scopes[i].kind == ScopeKind::namespace_)
                return scopes[i].decl;
        return index.global;
    }

    Scope* classScope()
    {
        for (std::size_t i = scopes.size(); i-- > 0;) {
            if (scopes[i].kind == ScopeKind::class_)
                return &scopes[i];
            if (scopes[i].kind == ScopeKind::namespace_ || scopes[i].kind == ScopeKind::block)
                return nullptr;
        }
        return nullptr;
    }

    // How many template parameter lists the parser is inside: the depth of the next one.
    std::uint16_t templateDepth() const
    {
        std::uint16_t depth = 0;
        for (const Scope& scope : scopes)
            depth += scope.kind == ScopeKind::templateParameters;
        return depth;
    }

    // --- Declarations made ---

    // A declaration read at the token `at`, entered in its scope: always a new one, as each unit is
    // read with an index of its own (README "Each unit read alone") and no earlier unit's
    // declaration is there to be read again.
    Decl* declare(DeclKind kind, std::uint32_t name, Decl* parent, std::size_t token, bool enter = true)
    {
        const auto [placeFile, placeOffset] = placeOf(token);
        Decl* decl = index.make(kind, name, parent, placeFile, placeOffset);
        see(decl);
        decl->token = t[token].index;
        ++totals.readings;
        if (enter && parent != nullptr && name != 0)
            enterName(decl, parent);
        declared->push_back(decl);
        return decl;
    }

    // Links decl, just declared, to previous: the entity of the earlier declaration this unit's
    // lookup found, null when there is none and decl declares a new entity of scope. decl may be
    // one another unit read first and linked to an earlier declaration there: this unit's link
    // replaces that one, as clang's canonical declaration is per translation unit. Kept, it made a
    // unit that reads another earlier declaration (fwd2.h's `struct N;` where another unit read
    // fwd1.h's) see two entities named N. A declaration that is an entity in some unit is entered
    // by its name once: lookup finds it in no other unit, where it is not visible.
    void link(Decl* decl, Decl* previous, Decl* scope)
    {
        if (previous == decl || (previous != nullptr && entityOf(previous) == decl))
            return;
        decl->previous = previous;
        if (previous == nullptr && !(decl->flags & declEntered) && decl->name != 0)
            enterName(decl, scope);
    }

    // Enters decl under its name in scope and, while scope is an inline namespace, the namespace
    // around it; a class or enum also among the tags.
    void enterName(Decl* decl, Decl* scope)
    {
        decl->flags |= declEntered;
        if (decl->kind == DeclKind::constructor || decl->kind == DeclKind::deductionGuide) {
            index.enter(decl, entityOf(scope), Index::Space::constructor);
            return;
        }
        const bool tag = isRecord(decl->kind) || decl->kind == DeclKind::enum_;
        for (Decl* in = entityOf(scope); in != nullptr; in = in->parent) {
            if (tag)
                index.enter(decl, in, Index::Space::tag);
            if (!tag || !isC)
                index.enter(decl, in, Index::Space::ordinary);
            if (!(in->flags & declInlineNamespace))
                break;
        }
    }

    const Type* makeType(TypeKind kind, const Type* inner = nullptr, std::uint8_t qualifiers = 0)
    {
        Type* type = index.arena.make<Type>();
        type->kind = kind;
        type->inner = inner;
        type->qualifiers = qualifiers;
        return type;
    }

    // type with more qualifiers.
    const Type* qualified(const Type* type, std::uint8_t qualifiers)
    {
        if (qualifiers == 0 || (type->qualifiers & qualifiers) == qualifiers)
            return type;
        Type* copy = index.arena.make<Type>(*type);
        copy->qualifiers |= qualifiers;
        return copy;
    }

    const Type* builtinType(Builtin builtin) const { return &builtins[static_cast<std::size_t>(builtin)]; }

    // A type for the spellings of a qualified name the index does not have.
    const Type* unresolvedType(std::size_t from, std::size_t to, bool dependent)
    {
        spellings.clear();
        for (std::size_t i = from; i < to; ++i)
            if (identifier(t[i]))
                spellings.push_back(t[i].spelling);
        Type* type = index.arena.make<Type>();
        type->kind = dependent ? TypeKind::dependent : TypeKind::unresolved;
        type->names = index.arena.copy<std::uint32_t>(spellings);
        return type;
    }

    // --- Names ---

    // Reads template arguments from `<` to the `>` that closes them. Returns false (where it
    // started) when they do not close.
    bool templateArguments(std::span<const TemplateArgument>& out)
    {
        const Nest nest(*this);
        if (nest.over)
            return false;
        const Mark start = mark();
        ++at;
        Stretch<TemplateArgument> arguments(argumentStack);
        while (!acceptGreater()) {
            if (atEnd() || is(Punctuator::semicolon) || is(Punctuator::rightBrace)) {
                rewind(start);
                return false;
            }
            TemplateArgument argument;
            const Mark before = mark();
            ++noDeclarations;
            const Type* type = startsType() ? typeId() : nullptr;
            --noDeclarations;
            if (type != nullptr && (is(Punctuator::comma) || is(Punctuator::ellipsis) || isClosingAngle())) {
                argument.type = type;
            } else {
                rewind(before);
                const std::size_t from = at;
                if (!skipExpression(true)) {
                    rewind(start);
                    return false;
                }
                spellings.clear();
                for (std::size_t i = from; i < at && i - from < 8; ++i)
                    spellings.push_back(t[i].spelling);
                argument.spellings = index.arena.copy<std::uint32_t>(spellings);
            }
            accept(Punctuator::ellipsis);
            arguments.push_back(argument);
            if (!accept(Punctuator::comma) && !isClosingAngle()) {
                rewind(start);
                return false;
            }
        }
        out = index.arena.copy<TemplateArgument>(arguments.items());
        return true;
    }

    bool isClosingAngle() const
    {
        const Punctuator p = peek().punctuator;
        return p == Punctuator::greater || p == Punctuator::greaterGreater || p == Punctuator::greaterEqual || p == Punctuator::greaterGreaterEqual;
    }

    // Passes an expression to a `,` or `;` (with templateArgument also a closing `>`) outside every
    // bracket, or to the `)`, `]` or `}` that closes the brackets around it. A `<` after a
    // template's name opens a template argument list. A `<` after a name the index does not have is
    // a template's only when its `>` comes before any `,`; when a `,` stands between, the two
    // readings end the expression in different places and it is not read (returns false).
    bool skipExpression(bool templateArgument)
    {
        int angles = 0;
        while (!atEnd()) {
            const Tok& token = t[at];
            switch (token.punctuator) {
            case Punctuator::leftParen:
            case Punctuator::leftBracket:
            case Punctuator::leftBrace:    skipBalanced(); continue;
            case Punctuator::rightParen:
            case Punctuator::rightBracket:
            case Punctuator::rightBrace:
            case Punctuator::semicolon:    return angles == 0;
            case Punctuator::comma:
                if (angles == 0)
                    return true;
                break;
            case Punctuator::greater:
            case Punctuator::greaterGreater:
            case Punctuator::greaterEqual:
            case Punctuator::greaterGreaterEqual:
                if (angles > 0) {
                    acceptGreater();
                    --angles;
                    continue;
                }
                if (templateArgument)
                    return true;
                break;
            case Punctuator::less:
                if (at > 0 && (identifier(t[at - 1]) || t[at - 1].word == Word::operator_)) {
                    const Found found = at >= 2 && t[at - 2].punctuator == Punctuator::colonColon ? Found{} : lookupName(t[at - 1].spelling);
                    if (found.templates) {
                        ++angles;
                        break;
                    }
                    if (found.decl == nullptr) {
                        const int reading = unknownLess();
                        if (reading < 0)
                            return false;
                        angles += reading;
                    }
                }
                break;
            default: break;
            }
            ++at;
        }
        return angles == 0;
    }

    // At a `<` after a name the index does not have: 1 when it can only open a template argument
    // list or both readings end the expression in one place, 0 when it can only be less-than, -1
    // when the two readings differ.
    int unknownLess() const
    {
        int depth = 0;
        bool comma = false;
        for (std::size_t i = at + 1; i + 1 < t.size(); ++i) {
            switch (t[i].punctuator) {
            case Punctuator::leftParen:
            case Punctuator::leftBracket:
            case Punctuator::leftBrace:    ++depth; break;
            case Punctuator::rightParen:
            case Punctuator::rightBracket:
            case Punctuator::rightBrace:
                if (--depth < 0)
                    return 0;
                break;
            case Punctuator::semicolon: return 0;
            case Punctuator::comma:
                comma = comma || depth == 0;
                break;
            case Punctuator::greater:
            case Punctuator::greaterGreater:
            case Punctuator::greaterGreaterEqual:
                if (depth == 0)
                    return comma ? -1 : 1;
                break;
            default: break;
            }
        }
        return 0;
    }

    // A qualified name as the parser read it. decl: what it names when the index has it; scope: the
    // namespace or class its qualifier names; first: its first token; dependent: a qualifier that
    // depends on a template parameter; unknown: a qualifier the index does not have.
    struct NameRead {
        std::size_t first = 0;
        std::size_t last = 0; // the index of its last identifier
        Decl* scope = nullptr;
        bool qualified = false;
        bool dependent = false;
        bool unknown = false;
        bool hasArguments = false;
        std::span<const TemplateArgument> arguments;
        Found found;
    };

    // Reads `[::] (name [<args>] ::)* name [<args>]` at the parser's place. typePosition: a name
    // followed by `<` there opens template arguments even when the index does not know it (in
    // decl-specifiers and qualifiers, where `<` cannot be less-than). Stops before a `~` or
    // `operator` that follows a qualifier, for a declarator. Returns false where it started when no
    // name stands here. objectClass: for a member's name after `.` or `->` (`p->B::f`), the class
    // of the object, in which the qualifier's first name is looked up before the scopes around
    // ([basic.lookup.qual.general], a member-qualified name); null elsewhere or when the tables do
    // not give it.
    bool qualifiedName(NameRead& read, bool typePosition, bool tag = false, const Decl* objectClass = nullptr)
    {
        const Mark start = mark();
        read = NameRead();
        read.first = at;
        Decl* scope = nullptr;
        bool global = false;
        if (accept(Punctuator::colonColon)) {
            scope = index.global;
            global = true;
            read.qualified = true;
        }
        if (isWord(Word::decltype_) && is(Punctuator::leftParen, 1)) {
            ++at;
            skipBalanced();
            if (!accept(Punctuator::colonColon)) {
                rewind(start);
                return false;
            }
            read.qualified = read.dependent = true;
        }
        for (;;) {
            if (isWord(Word::template_) && read.qualified)
                ++at;
            if (!isIdentifier()) {
                if ((is(Punctuator::tilde) || isWord(Word::operator_)) && read.qualified) {
                    read.scope = scope;
                    return true;
                }
                rewind(start);
                return false;
            }
            const std::uint32_t name = peek().spelling;
            read.last = at;
            ++at;
            Found found;
            if (objectClass != nullptr && read.last == read.first && (objectClass->flags & declComplete))
                inClass(objectClass, name, false, found);
            if (found.decl != nullptr && !found.uncertain) {
                // a member of the object's class
            } else if (read.dependent || read.unknown)
                found = Found{};
            else if (scope != nullptr)
                found = lookupIn(scope, name, tag && !is(Punctuator::colonColon));
            else if (tag && !is(Punctuator::colonColon))
                found = lookup(name, true);
            else
                found = lookupName(name); // in a body, its locals first: a local type is a block's
            refer(read.last, found);
            std::span<const TemplateArgument> arguments;
            bool hasArguments = false;
            // `<` after a template's name, or after a name the index does not have where only
            // template arguments can stand: in a type, or before `::`
            // (`std::numeric_limits<T>::max`).
            const bool qualifierAhead = is(Punctuator::less) && angleEnd(at) != none32 && t[angleEnd(at)].punctuator == Punctuator::colonColon;
            if (is(Punctuator::less) && (found.templates || (found.decl == nullptr && (typePosition || qualifierAhead)))) {
                if (templateArguments(arguments))
                    hasArguments = true;
            }
            if (is(Punctuator::colonColon) && !(isIdentifier(1) || isWord(Word::template_, 1) || is(Punctuator::tilde, 1) || isWord(Word::operator_, 1) || is(Punctuator::star, 1))) {
                // `::` then something that is no name: the name read is the whole of it.
            } else if (is(Punctuator::colonColon) && !is(Punctuator::star, 1)) {
                ++at;
                read.qualified = true;
                Decl* next = nullptr;
                if (found.decl != nullptr) {
                    Decl* decl = found.decl->kind == DeclKind::using_ && found.decl->target != nullptr ? found.decl->target : found.decl;
                    if (Decl* namespace_ = namespaceOf(decl))
                        next = namespace_;
                    else if (decl->kind == DeclKind::templateParameter)
                        read.dependent = true;
                    else if (const Decl* cls = classOf(typeOf(decl, arguments)))
                        next = const_cast<Decl*>(cls);
                    else if (decl->kind == DeclKind::enum_)
                        next = entityOf(decl);
                    else if (decl->kind == DeclKind::typedef_ || decl->kind == DeclKind::alias)
                        read.dependent = dependsOnParameter(decl->type) || read.dependent, read.unknown = !read.dependent;
                    if (next == nullptr && !read.dependent)
                        read.unknown = true; // an alias of a namespace the index does not have, a type it cannot search
                    if (hasArguments && next != nullptr && isRecord(next->kind) && argumentsDependent(arguments))
                        read.dependent = true;
                } else if (!read.dependent) {
                    read.unknown = true;
                }
                scope = next;
                continue;
            }
            read.scope = scope;
            read.found = found;
            read.arguments = arguments;
            read.hasArguments = hasArguments;
            (void)global;
            return true;
        }
    }

    // The type a declaration names, with template arguments for a template-id.
    const Type* typeOf(const Decl* decl, std::span<const TemplateArgument> arguments)
    {
        if (decl == nullptr)
            return nullptr;
        if (decl->kind == DeclKind::templateParameter && (decl->flags & (declTypeParameter | declConstraintUnknown))) {
            Type* type = index.arena.make<Type>();
            type->kind = TypeKind::parameter;
            type->decl = decl;
            return type;
        }
        if (!isTypeDecl(decl->kind))
            return nullptr;
        Type* type = index.arena.make<Type>();
        type->kind = TypeKind::declared;
        type->decl = decl;
        type->arguments = arguments;
        return type;
    }

    static bool dependsOnParameter(const Type* type)
    {
        for (int hops = 0; type != nullptr && hops < 64; ++hops) {
            if (type->kind == TypeKind::parameter || type->kind == TypeKind::dependent)
                return true;
            for (const TemplateArgument& argument : type->arguments)
                if (dependsOnParameter(argument.type))
                    return true;
            type = type->inner;
        }
        return false;
    }

    // Whether a type names a template parameter pack, so that `...` after it expands it.
    static bool mentionsPack(const Type* type, int depth = 0)
    {
        if (type == nullptr || depth > 64)
            return false;
        if (type->kind == TypeKind::parameter && type->decl != nullptr && (type->decl->flags & declPack))
            return true;
        for (const TemplateArgument& argument : type->arguments)
            if (mentionsPack(argument.type, depth + 1))
                return true;
        for (const Decl* parameter : type->parameters)
            if (mentionsPack(parameter->type, depth + 1))
                return true;
        return mentionsPack(type->inner, depth + 1) || mentionsPack(type->owner, depth + 1);
    }

    static bool argumentsDependent(std::span<const TemplateArgument> arguments)
    {
        for (const TemplateArgument& argument : arguments)
            if (argument.type == nullptr || dependsOnParameter(argument.type))
                return true;
        return false;
    }

    // --- Specifiers ---

    // Whether a type-id can start at the parser's place.
    bool startsType() const
    {
        switch (peek().word) {
        case Word::const_:
        case Word::volatile_:
        case Word::void_:
        case Word::bool_:
        case Word::char_:
        case Word::char8:
        case Word::char16:
        case Word::char32:
        case Word::wcharT:
        case Word::short_:
        case Word::int_:
        case Word::long_:
        case Word::signed_:
        case Word::unsigned_:
        case Word::float_:
        case Word::double_:
        case Word::int128:
        case Word::int64ms:
        case Word::msInt8:
        case Word::msInt16:
        case Word::msInt32:
        case Word::float16:
        case Word::bfloat16:
        case Word::cBool:
        case Word::complex:
        case Word::auto_:
        case Word::decltype_:
        case Word::typeof_:
        case Word::gnuTypeof:
        case Word::typeofUnqual:
        case Word::atomic:
        case Word::underlyingType:
        case Word::builtinVaList:
        case Word::class_:
        case Word::struct_:
        case Word::union_:
        case Word::enum_:
        case Word::typename_:
        case Word::gnuConst:
        case Word::gnuVolatile:
        case Word::gnuSigned:      return true;
        default:                   break;
        }
        std::size_t ahead = is(Punctuator::colonColon) ? 1 : 0;
        if (!identifier(peek(ahead)))
            return false;
        if (ahead == 0) {
            const Found found = lookupName(peek().spelling);
            if (found.decl != nullptr && !found.types && !found.namespaces)
                return false;
            if (found.decl == nullptr)
                return !(is(Punctuator::equal, 1) || is(Punctuator::leftParen, 1) || is(Punctuator::plus, 1) || is(Punctuator::minus, 1) ||
                         is(Punctuator::slash, 1) || is(Punctuator::percent, 1) || is(Punctuator::equalEqual, 1) || is(Punctuator::pipePipe, 1) ||
                         is(Punctuator::ampAmp, 1) || is(Punctuator::question, 1) || is(Punctuator::dot, 1) || is(Punctuator::arrow, 1));
        }
        return true;
    }

    // Reads the decl-specifier-seq of a declaration, or with typeOnly the type-specifier-seq of a
    // type-id. A class or enum written in them is read whole. Returns false when they cannot be
    // read; the parser is then where the failure was.
    bool specifiers(Specifiers& s, bool typeOnly = false)
    {
        for (;;) {
            if (skipAttributes())
                continue;
            const Tok& token = peek();
            switch (token.word) {
            case Word::static_: s.flags |= declStatic; break;
            case Word::extern_:
                if (peek(1).kind == TokenKind::literal && peek(1).literal == LiteralClass::string)
                    return true;
                s.flags |= declExtern;
                break;
            case Word::inline_:
            case Word::forceinline:
            case Word::msInline:
            case Word::gnuInline:   s.flags |= declInline; break;
            case Word::virtual_:    s.flags |= declVirtual; break;
            case Word::explicit_:
                s.flags |= declExplicit;
                if (is(Punctuator::leftParen, 1)) {
                    ++at;
                    skipBalanced();
                    s.any = true;
                    continue;
                }
                break;
            case Word::friend_:     s.flags |= declFriend; break;
            case Word::constexpr_:  s.flags |= declConstexpr; break;
            case Word::consteval_:  s.flags |= declConsteval; break;
            case Word::constinit_:  s.flags |= declConstinit; break;
            case Word::mutable_:    s.flags |= declMutable; break;
            case Word::threadLocal:
            case Word::thread:      s.flags |= declThreadLocal; break;
            case Word::register_:
            case Word::noreturn:    break;
            case Word::typedef_:    s.typedefSpecifier = true; break;
            case Word::const_:
            case Word::gnuConst:    s.qualifiers |= qualifierConst; break;
            case Word::volatile_:
            case Word::gnuVolatile: s.qualifiers |= qualifierVolatile; break;
            case Word::restrict:
            case Word::gnuRestrict:
            case Word::msRestrict:  s.qualifiers |= qualifierRestrict; break;
            case Word::complex:     s.typeFlags |= typeComplex; break;
            case Word::long_:       ++s.longs; break;
            case Word::short_:      ++s.shorts; break;
            case Word::signed_:
            case Word::gnuSigned:   ++s.signs; break;
            case Word::unsigned_:   ++s.unsigns; break;
            case Word::void_:
            case Word::bool_:
            case Word::cBool:
            case Word::char_:
            case Word::char8:
            case Word::char16:
            case Word::char32:
            case Word::wcharT:
            case Word::int_:
            case Word::float_:
            case Word::double_:
            case Word::int128:
            case Word::int64ms:
            case Word::msInt8:
            case Word::msInt16:
            case Word::msInt32:
            case Word::float16:
            case Word::bfloat16:
            case Word::builtinVaList:
                if (s.named != nullptr && s.unknownAt != none32 && s.base == Word::none) {
                    // `EXPORT void f()`: the name before the type is no type.
                    macroName(s.unknownAt);
                    s.named = nullptr;
                    s.unknownAt = none32;
                } else if (s.base != Word::none || s.named != nullptr) {
                    s.conflict = true;
                }
                s.base = token.word;
                break;
            case Word::auto_:
                if (isC && cStorageAuto(s)) {
                    break;
                }
                if (s.hasType())
                    s.conflict = true;
                s.named = makeType(TypeKind::deduced);
                break;
            case Word::decltype_:
            case Word::typeof_:
            case Word::gnuTypeof:
            case Word::typeofUnqual:
            case Word::underlyingType: {
                if (s.hasType())
                    s.conflict = true;
                ++at;
                if (!is(Punctuator::leftParen))
                    return false;
                const bool decltypeAuto = token.word == Word::decltype_ && isWord(Word::auto_, 1) && is(Punctuator::rightParen, 2);
                skipBalanced();
                if (is(Punctuator::colonColon)) {
                    // `decltype(x)::type`: a name in a type the parser has not typed.
                    at -= 1;
                    at = closingStart(at);
                    NameRead read;
                    if (!qualifiedName(read, true))
                        return false;
                    s.named = unresolvedType(read.first, at, true);
                    s.any = true;
                    continue;
                }
                Type* type = index.arena.make<Type>();
                type->kind = TypeKind::deduced;
                type->flags = decltypeAuto ? deducedDecltypeAuto : deducedDecltype;
                s.named = type;
                s.any = true;
                continue;
            }
            case Word::atomic:
                if (is(Punctuator::leftParen, 1)) {
                    ++at;
                    ++at;
                    const Type* inner = typeId();
                    if (inner == nullptr || !accept(Punctuator::rightParen))
                        return false;
                    if (s.hasType())
                        s.conflict = true;
                    s.named = inner;
                    s.typeFlags |= typeAtomic;
                    s.any = true;
                    continue;
                }
                s.typeFlags |= typeAtomic;
                break;
            case Word::class_:
            case Word::struct_:
            case Word::union_:
            case Word::enum_:   {
                if (s.hasType())
                    s.conflict = true;
                const std::size_t from = at;
                if (!(token.word == Word::enum_ ? enumSpecifier(s) : classSpecifier(s, typeOnly)))
                    return at = std::max(at, from), false;
                s.any = true;
                continue;
            }
            case Word::typename_: {
                ++at;
                NameRead read;
                if (!qualifiedName(read, true))
                    return false;
                if (s.hasType())
                    s.conflict = true;
                s.named = read.found.decl != nullptr && !read.dependent ? typeOf(read.found.decl, read.arguments) : nullptr;
                if (s.named == nullptr)
                    s.named = unresolvedType(read.first, at, read.dependent || read.found.decl == nullptr);
                s.any = true;
                continue;
            }
            default: {
                if (s.unknownAt != none32 && identifier(token) && s.base == Word::none &&
                    (isIdentifier(1) || ((is(Punctuator::star, 1) || is(Punctuator::amp, 1)) && isIdentifier(2))) &&
                    lookupName(token.spelling).types) {
                    // `EXPORT T f()` with T a type the index has: the name before it is no type.
                    // With T unknown too (`BOOL WINAPI f()`) either could be the macro: no rule
                    // applies.
                    macroName(s.unknownAt);
                    s.named = nullptr;
                    s.unknownAt = none32;
                }
                if (s.hasType() || (!identifier(token) && !is(Punctuator::colonColon) && !(token.word == Word::decltype_)))
                    return true;
                if (!typeOnly && declaratorAhead(s))
                    return true;
                NameRead read;
                const Mark before = mark();
                if (!qualifiedName(read, true))
                    return true;
                if ((is(Punctuator::tilde) || isWord(Word::operator_)) && at > 0 && t[at - 1].punctuator == Punctuator::colonColon) {
                    // `A::~A` or `A::operator=`: the declarator's name.
                    rewind(before);
                    return true;
                }
                if (read.found.decl != nullptr && !read.found.types && !read.dependent && !read.unknown) {
                    // A name that is no type: not a declaration's specifiers.
                    rewind(before);
                    return true;
                }
                if (read.found.decl != nullptr && read.found.types && !read.dependent && !read.unknown) {
                    Decl* decl = read.found.decl->kind == DeclKind::using_ && read.found.decl->target != nullptr ? read.found.decl->target : read.found.decl;
                    s.named = typeOf(decl, read.arguments);
                }
                if (s.named == nullptr) {
                    s.named = unresolvedType(read.first, at, read.dependent);
                    if (!read.qualified && !read.hasArguments && read.found.decl == nullptr && read.first == read.last)
                        s.unknownAt = read.first;
                }
                s.any = true;
                continue;
            }
            }
            s.any = true;
            ++at;
        }
    }

    // The name at token is no part of the declaration: the grammar has no place for it there, so it
    // is a macro of a header forge does not read (an export or calling-convention macro).
    void macroName(std::size_t token)
    {
        ++totals.macroNames;
        if (notes != nullptr && token + 1 < t.size())
            noteOf(token).status = Status::unresolved;
    }

    // The start of the `decltype` whose `)` is at close.
    std::size_t closingStart(std::size_t close) const
    {
        int depth = 0;
        for (std::size_t i = close + 1; i-- > 0;) {
            if (t[i].punctuator == Punctuator::rightParen)
                ++depth;
            else if (t[i].punctuator == Punctuator::leftParen && --depth == 0)
                return i > 0 ? i - 1 : 0;
        }
        return close;
    }

    // In C before C23, `auto` is a storage class; from C23 on it is one when a type follows.
    bool cStorageAuto(const Specifiers& s) const
    {
        (void)s;
        return true;
    }

    // Whether the name at the parser's place starts the declarator rather than naming the type:
    // a constructor (`C(` in C, `A::A(` out of it), a destructor or operator after a qualifier, a
    // deduction guide, or in C a function with no type (`main()`).
    bool declaratorAhead(const Specifiers& s) const
    {
        if (!identifier(peek()) && !is(Punctuator::colonColon))
            return false;
        // The qualified name's components, by a syntactic scan.
        std::size_t i = at;
        if (t[i].punctuator == Punctuator::colonColon)
            ++i;
        std::uint32_t previous = 0;
        std::uint32_t last = 0;
        for (;;) {
            if (t[i].word == Word::template_)
                ++i;
            if (!identifier(t[i]))
                return false;
            previous = last;
            last = t[i].spelling;
            ++i;
            if (t[i].punctuator == Punctuator::less) {
                const std::size_t end = angleEnd(i);
                if (end == none32)
                    break;
                i = end;
            }
            if (t[i].punctuator == Punctuator::colonColon) {
                ++i;
                if (t[i].punctuator == Punctuator::tilde || t[i].word == Word::operator_)
                    return true;
                continue;
            }
            break;
        }
        if (t[i].punctuator != Punctuator::leftParen)
            return false;
        if (previous != 0 && previous == last)
            return true; // `A::A(`
        if (previous == 0) {
            if (const Scope* scope = const_cast<Reader*>(this)->classScope(); scope != nullptr && scope->decl->name == last)
                return true; // `A(` in A
            if (isC && !s.hasType())
                return true;
            const Found found = lookup(last);
            if (found.templates && found.types && t[closing(i) + 1].punctuator == Punctuator::arrow)
                return true; // a deduction guide
        }
        return false;
    }

    // One past the `>` that closes the `<` at from, by brackets alone, or none32.
    std::size_t angleEnd(std::size_t from) const
    {
        int angles = 0;
        for (std::size_t i = from; i + 1 < t.size(); ++i, ++work) { // each token scanned ahead is work
            switch (t[i].punctuator) {
            case Punctuator::less: ++angles; break;
            case Punctuator::greater:
                if (--angles == 0)
                    return i + 1;
                break;
            case Punctuator::greaterGreater:
                angles -= 2;
                if (angles <= 0)
                    return i + 1;
                break;
            case Punctuator::leftParen:
            case Punctuator::leftBracket: i = closing(i); break;
            case Punctuator::semicolon:
            case Punctuator::leftBrace:
            case Punctuator::rightBrace:
            case Punctuator::rightParen:  return none32;
            default:                      break;
            }
        }
        return none32;
    }

    // The type the specifiers name, with their qualifiers; null when they name none.
    const Type* typeOf(const Specifiers& s)
    {
        const Type* type = s.named;
        if (s.base != Word::none || s.longs || s.shorts || s.signs || s.unsigns) {
            if (s.named != nullptr)
                return nullptr;
            const bool isUnsigned = s.unsigns > 0;
            Builtin builtin = Builtin::none;
            switch (s.base) {
            case Word::void_: builtin = Builtin::void_; break;
            case Word::bool_:
            case Word::cBool: builtin = Builtin::bool_; break;
            case Word::char_:
                builtin = s.signs ? Builtin::i8 : isUnsigned ? Builtin::u8
                                                             : Builtin::char_;
                break;
            case Word::msInt8:
                builtin = s.signs ? Builtin::i8 : isUnsigned ? Builtin::u8
                                                             : Builtin::char_;
                break;
            case Word::char8:         builtin = Builtin::char8; break;
            case Word::char16:        builtin = Builtin::char16; break;
            case Word::char32:        builtin = Builtin::char32; break;
            case Word::wcharT:        builtin = Builtin::wchar; break;
            case Word::float_:        builtin = Builtin::f32; break;
            case Word::double_:       builtin = s.longs ? Builtin::longDouble : Builtin::f64; break;
            case Word::float16:       builtin = Builtin::f16; break;
            case Word::bfloat16:      builtin = Builtin::bf16; break;
            case Word::int128:        builtin = isUnsigned ? Builtin::u128 : Builtin::i128; break;
            case Word::int64ms:       builtin = isUnsigned ? Builtin::u64 : Builtin::i64; break;
            case Word::msInt16:       builtin = isUnsigned ? Builtin::u16 : Builtin::i16; break;
            case Word::msInt32:       builtin = isUnsigned ? Builtin::u32 : Builtin::i32; break;
            case Word::builtinVaList: builtin = Builtin::vaList; break;
            case Word::int_:
            case Word::none:
                builtin = s.shorts       ? (isUnsigned ? Builtin::u16 : Builtin::i16)
                          : s.longs >= 2 ? (isUnsigned ? Builtin::u64 : Builtin::i64)
                          : s.longs == 1 ? (isUnsigned ? Builtin::ulong : Builtin::long_)
                                         : (isUnsigned ? Builtin::u32 : Builtin::i32);
                break;
            default: break;
            }
            type = builtinType(builtin);
        }
        if (type == nullptr)
            return nullptr;
        if (s.typeFlags) {
            Type* copy = index.arena.make<Type>(*type);
            copy->flags |= s.typeFlags & (typeComplex | typeAtomic);
            type = copy;
        }
        return qualified(type, s.qualifiers);
    }

    // --- Classes and enums ---

    // Reads `class|struct|union [attributes] [name] [final] [: bases] [{ members }]`, at its key.
    bool classSpecifier(Specifiers& s, bool typeOnly)
    {
        const Nest nest(*this);
        if (nest.over)
            return false;
        const std::size_t keyAt = at;
        const DeclKind kind = isWord(Word::class_) ? DeclKind::class_ : isWord(Word::struct_) ? DeclKind::struct_
                                                                                              : DeclKind::union_;
        ++at;
        skipAttributes();
        // `class EXPORT C : B {`: two names before the head's end, the first a macro. In `class C
        // final {` the second is the `class-virt-specifier` ([class.pre]), and C the name.
        while (isIdentifier() && isIdentifier(1) && !isWord(Word::final_, 1) && lookupName(peek().spelling).decl == nullptr &&
               (is(Punctuator::colon, 2) || is(Punctuator::leftBrace, 2) || isWord(Word::final_, 2))) {
            macroName(at);
            ++at;
            skipAttributes();
        }
        NameRead read;
        bool named = false;
        if (isIdentifier() || is(Punctuator::colonColon)) {
            if (!qualifiedName(read, true, true))
                return false;
            named = true;
        }
        if (isWord(Word::final_) && (is(Punctuator::colon, 1) || is(Punctuator::leftBrace, 1)))
            ++at;
        const bool definition = !typeOnly && (is(Punctuator::leftBrace) || (is(Punctuator::colon) && !is(Punctuator::colonColon)));
        Decl* decl = nullptr;
        if (named) {
            const std::uint32_t name = t[read.last].spelling;
            Decl* parent = read.qualified ? read.scope : context();
            if (read.qualified && parent == nullptr) {
                s.named = unresolvedType(read.first, read.last + 1, read.dependent);
                if (definition)
                    return skipClassBody(), true;
                return true;
            }
            const bool alone = is(Punctuator::semicolon);
            Decl* previous = nullptr;
            if (read.found.decl != nullptr && (isRecord(read.found.decl->kind) || read.found.decl->kind == DeclKind::templateParameter || read.found.decl->kind == DeclKind::typedef_ || read.found.decl->kind == DeclKind::alias))
                previous = read.found.decl;
            const bool specialization = read.hasArguments;
            const bool redeclares = previous != nullptr && isRecord(previous->kind) && (read.qualified || entityOf(previous)->parent == entityOf(parent) || (!definition && !alone)) && !specialization;
            if ((s.flags & declFriend) && !definition && !read.qualified) {
                // `friend class X;`: the X lookup finds, else a new X of the namespace around,
                // which ordinary lookup does not find until it is declared there.
                if (previous != nullptr && isRecord(previous->kind)) {
                    s.named = typeOf(previous, read.arguments);
                    return true;
                }
                parent = enclosingNamespace();
            }
            if (!definition && !alone && previous != nullptr && !specialization) {
                // `struct S x;`: a use of S.
                s.named = typeOf(previous, read.arguments);
                return true;
            }
            if (!definition && !alone && previous == nullptr && !read.qualified) {
                // `struct S *p;` with no S: it declares S in the namespace around.
                parent = isC ? context() : enclosingNamespace();
            }
            decl = declare(kind, name, redeclares ? entityOf(previous)->parent : parent, read.last, !redeclares && !specialization);
            if (!specialization)
                link(decl, redeclares ? entityOf(previous) : nullptr, parent);
            if (specialization) {
                decl->flags |= declSpecialization;
                decl->specialization = read.arguments;
                // Entered once: a later unit reading the same specialization gets the same
                // declaration back from declare, and entering it again in each unit made the chain,
                // and every walk of it, grow with the units read (folly: parse 92.5 s to 138.0 s).
                if (previous != nullptr && decl->target != entityOf(previous)) {
                    decl->target = entityOf(previous);
                    if (decl->name != 0 && !redeclares)
                        index.enter(decl, decl->target, Index::Space::specialization);
                }
            }
        } else {
            decl = declare(kind, 0, context(), keyAt, false);
        }
        attachTemplate(decl);
        if (s.flags & declFriend)
            decl->flags |= declFriendOnly;
        s.tag = decl;
        s.named = typeOf(decl, read.arguments);
        if (!definition)
            return true;
        decl->flags |= declDefinition;
        Decl* entity = entityOf(decl);
        s.tagDefinition = true;
        if (accept(Punctuator::colon)) {
            if (!baseClause(entity))
                return false;
        }
        if (!is(Punctuator::leftBrace))
            return false;
        ++at;
        scopes.push_back(Scope{ ScopeKind::class_, entity, {}, static_cast<std::uint8_t>(kind == DeclKind::class_ ? 3 : 1) });
        while (!atEnd() && !is(Punctuator::rightBrace))
            declaration();
        scopes.pop_back();
        entity->flags |= declComplete;
        if (bodies && classScope() == nullptr) {
            // The outermost class is complete: its members' bodies and initializers are read now,
            // after its closing brace's place is kept.
            if (is(Punctuator::rightBrace)) {
                ++at;
                readDeferred();
                --at;
            }
        }
        if (!accept(Punctuator::rightBrace))
            return false;
        entity->flags |= declComplete;
        decl->flags |= declComplete;
        if (!named && is(Punctuator::semicolon)) {
            // An anonymous union or struct: its members are found in the scope around.
            for (Decl* member : *declared)
                if (member->parent == decl && member->name != 0)
                    enterName(member, context());
        }
        return true;
    }

    // Passes a class body the parser does not read (one of a class it cannot place).
    void skipClassBody()
    {
        while (!atEnd() && !is(Punctuator::leftBrace))
            ++at;
        skipBalanced();
    }

    // Reads the base classes after `:` up to the class body.
    bool baseClause(Decl* cls)
    {
        Stretch<Base> bases(baseStack);
        for (;;) {
            skipAttributes();
            Base base;
            for (;;) {
                if (isWord(Word::virtual_))
                    base.isVirtual = true;
                else if (isWord(Word::public_))
                    base.access = 1;
                else if (isWord(Word::protected_))
                    base.access = 2;
                else if (isWord(Word::private_))
                    base.access = 3;
                else
                    break;
                ++at;
            }
            NameRead read;
            if (isWord(Word::decltype_)) {
                const std::size_t from = at;
                ++at;
                skipBalanced();
                base.type = unresolvedType(from, at, true);
                cls->flags |= declDependentBase;
            } else {
                if (!qualifiedName(read, true))
                    return false;
                const Decl* found = read.found.decl;
                if (found != nullptr && found->kind == DeclKind::using_ && found->target != nullptr)
                    found = found->target;
                base.type = !read.dependent && !read.unknown && found != nullptr ? typeOf(found, read.arguments) : nullptr;
                if (base.type == nullptr)
                    base.type = unresolvedType(read.first, at, read.dependent);
                if (read.dependent || dependsOnParameter(base.type) || (found != nullptr && found->kind == DeclKind::templateParameter) ||
                    (read.hasArguments && argumentsDependent(read.arguments)))
                    cls->flags |= declDependentBase;
                else if (classOf(base.type) == nullptr)
                    cls->flags |= declUnreadBase;
            }
            base.pack = accept(Punctuator::ellipsis);
            bases.push_back(base);
            if (!accept(Punctuator::comma))
                break;
        }
        cls->bases = index.arena.copy<Base>(bases.items());
        return true;
    }

    // Reads `enum [class|struct] [attributes] [name] [: type] [{ enumerators }]`, at `enum`.
    bool enumSpecifier(Specifiers& s)
    {
        const std::size_t keyAt = at;
        ++at;
        bool scoped = false;
        if (isWord(Word::class_) || isWord(Word::struct_)) {
            scoped = true;
            ++at;
        }
        skipAttributes();
        NameRead read;
        bool named = false;
        if (isIdentifier() || is(Punctuator::colonColon)) {
            if (!qualifiedName(read, true, true))
                return false;
            named = true;
        }
        const Type* underlying = nullptr;
        if (is(Punctuator::colon) && !is(Punctuator::colonColon)) {
            ++at;
            Specifiers base;
            if (!specifiers(base, true))
                return false;
            underlying = typeOf(base);
            if (underlying == nullptr)
                return false;
        }
        const bool definition = is(Punctuator::leftBrace);
        const bool opaque = underlying != nullptr && is(Punctuator::semicolon);
        Decl* decl = nullptr;
        if (named) {
            Decl* previous = read.found.decl != nullptr && read.found.decl->kind == DeclKind::enum_ ? read.found.decl : nullptr;
            if (!definition && !opaque && previous != nullptr) {
                s.named = typeOf(previous, {});
                return true;
            }
            Decl* parent = read.qualified ? read.scope : context();
            if (parent == nullptr) {
                s.named = unresolvedType(read.first, read.last + 1, read.dependent);
                if (definition)
                    skipBalanced();
                return true;
            }
            decl = declare(DeclKind::enum_, t[read.last].spelling, previous != nullptr ? entityOf(previous)->parent : parent, read.last, previous == nullptr);
            link(decl, previous != nullptr ? entityOf(previous) : nullptr, parent);
        } else {
            decl = declare(DeclKind::enum_, 0, context(), keyAt, false);
        }
        if (scoped)
            decl->flags |= declScoped;
        decl->type = underlying;
        s.tag = decl;
        s.named = typeOf(decl, {});
        if (!definition)
            return true;
        decl->flags |= declDefinition | declComplete;
        s.tagDefinition = true;
        ++at;
        Decl* entity = entityOf(decl);
        while (!atEnd() && !is(Punctuator::rightBrace)) {
            if (!isIdentifier())
                return false;
            Decl* enumerator = declare(DeclKind::enumerator, peek().spelling, entity, at);
            if (!scoped)
                enterName(enumerator, decl->parent);
            ++at;
            skipAttributes();
            if (accept(Punctuator::equal) && (bodies ? keep(conditionalExpression()) == nullptr : !skipExpression(false)))
                return false;
            if (!accept(Punctuator::comma))
                break;
        }
        return accept(Punctuator::rightBrace);
    }

    // --- Declarators ---

    // A pointer operator of a declarator.
    struct PointerOperator {
        TypeKind kind;
        std::uint8_t qualifiers;
        const Type* owner;
    };

    // A suffix of a declarator: a function's parameters or an array's bounds.
    struct Suffix {
        bool function = false;
        std::uint8_t qualifiers = 0;
        std::uint8_t flags = 0;
        std::span<Decl* const> parameters;
        const Type* trailing = nullptr;
        std::uint64_t extent = none32;
    };

    const Type* applyPointers(const Type* type, std::span<const PointerOperator> operators)
    {
        for (const PointerOperator& op : operators) {
            Type* made = index.arena.make<Type>();
            made->kind = op.kind;
            made->inner = type;
            made->qualifiers = op.qualifiers;
            made->owner = op.owner;
            type = made;
        }
        return type;
    }

    const Type* applySuffixes(const Type* type, std::span<const Suffix> suffixes)
    {
        for (std::size_t i = suffixes.size(); i-- > 0;) {
            const Suffix& suffix = suffixes[i];
            Type* made = index.arena.make<Type>();
            if (suffix.function) {
                made->kind = TypeKind::function;
                made->inner = suffix.trailing != nullptr ? suffix.trailing : type;
                made->qualifiers = suffix.qualifiers;
                made->flags = suffix.flags;
                made->parameters = suffix.parameters;
            } else {
                made->kind = TypeKind::array;
                made->inner = type;
                made->extent = suffix.extent;
            }
            type = made;
        }
        return type;
    }

    // Reads the pointer operators at the parser's place: `*`, `&`, `&&`, `C::*` with their
    // qualifiers and attributes.
    bool pointerOperators(Stretch<PointerOperator>& out)
    {
        for (;;) {
            skipAttributes();
            PointerOperator op{ TypeKind::pointer, 0, nullptr };
            if (is(Punctuator::star)) {
                ++at;
            } else if (is(Punctuator::amp)) {
                op.kind = TypeKind::lvalueReference;
                ++at;
            } else if (is(Punctuator::ampAmp)) {
                op.kind = TypeKind::rvalueReference;
                ++at;
            } else if (memberPointerAhead()) {
                NameRead read;
                const std::size_t from = at;
                if (!qualifiedName(read, true))
                    return false;
                // qualifiedName stops at `::*`: the name before it is the class.
                const Decl* decl = read.found.decl;
                op.kind = TypeKind::memberPointer;
                op.owner = decl != nullptr && !read.dependent && !read.unknown ? typeOf(decl, read.arguments) : nullptr;
                if (op.owner == nullptr)
                    op.owner = unresolvedType(from, at, read.dependent);
                if (!accept(Punctuator::colonColon) || !accept(Punctuator::star))
                    return false;
            } else {
                return true;
            }
            for (;;) {
                if (isWord(Word::const_) || isWord(Word::gnuConst))
                    op.qualifiers |= qualifierConst;
                else if (isWord(Word::volatile_) || isWord(Word::gnuVolatile))
                    op.qualifiers |= qualifierVolatile;
                else if (isWord(Word::restrict) || isWord(Word::gnuRestrict) || isWord(Word::msRestrict))
                    op.qualifiers |= qualifierRestrict;
                else if (!skipAttributes())
                    break;
                else
                    continue;
                ++at;
            }
            out.push_back(op);
        }
    }

    // Whether `[::] name [<...>] :: ... ::*` stands here.
    bool memberPointerAhead() const
    {
        std::size_t i = at;
        if (t[i].punctuator == Punctuator::colonColon)
            ++i;
        bool any = false;
        for (;;) {
            if (!identifier(t[i]))
                return false;
            ++i;
            if (t[i].punctuator == Punctuator::less) {
                const std::size_t end = angleEnd(i);
                if (end == none32)
                    return false;
                i = end;
            }
            if (t[i].punctuator != Punctuator::colonColon)
                return false;
            ++i;
            any = true;
            if (t[i].punctuator == Punctuator::star)
                return any;
        }
    }

    // The declarator at the parser's place, applied to base. naming: whether it has a name. Returns
    // the declared type, or null when it cannot be read.
    const Type* declarator(const Type* base, Naming naming, DeclaratorName& name, std::span<Decl* const>* parameters = nullptr)
    {
        const Nest nest(*this);
        if (nest.over)
            return nullptr;
        const Type* type = nullptr;
        {
            Stretch<PointerOperator> operators(operatorStack);
            if (!pointerOperators(operators))
                return nullptr;
            type = applyPointers(base, operators.items());
        }
        skipAttributes();
        if (is(Punctuator::ellipsis) && identifier(peek(1))) {
            // A pack: `Ts&&... values`.
            ++at;
            Type* pack = index.arena.make<Type>();
            pack->kind = TypeKind::pack;
            pack->inner = type;
            type = pack;
        }
        if (is(Punctuator::leftParen) && groupingParenthesis(naming)) {
            const std::size_t open = at;
            const std::size_t close = closing(open);
            at = close + 1;
            std::span<Decl* const> ownParameters;
            {
                Stretch<Suffix> suffixes(suffixStack);
                if (!declaratorSuffixes(suffixes, ownParameters))
                    return nullptr;
                type = applySuffixes(type, suffixes.items());
            }
            const std::size_t after = at;
            at = open + 1;
            const Type* inner = declarator(type, naming, name, parameters);
            if (inner == nullptr || at != close)
                return nullptr;
            at = after;
            return inner;
        }
        if (naming != Naming::abstract && !declaratorId(name)) {
            if (naming == Naming::named)
                return nullptr;
        }
        Stretch<Suffix> suffixes(suffixStack);
        std::span<Decl* const> ownParameters;
        // A variable cannot have the type `void`, cv-qualified or not: parentheses after its name
        // open parameters.
        const bool voidType = type->kind == TypeKind::builtin && type->builtin == Builtin::void_;
        if (!declaratorSuffixes(suffixes, ownParameters, naming == Naming::named && name.kind == DeclaratorName::Kind::identifier && !inClassScope() && !isC,
                                voidType))
            return nullptr;
        if (parameters != nullptr && !suffixes.empty() && suffixes[0].function)
            *parameters = suffixes[0].parameters;
        return applySuffixes(type, suffixes.items());
    }

    // Whether the `(` at the parser's place groups a declarator rather than opening a function's
    // parameters.
    bool groupingParenthesis(Naming naming) const
    {
        const Tok& next = peek(1);
        switch (next.punctuator) {
        case Punctuator::star:
        case Punctuator::amp:
        case Punctuator::ampAmp:
        case Punctuator::caret:       return true;
        case Punctuator::rightParen:
        case Punctuator::ellipsis:    return false;
        case Punctuator::leftParen:   return naming == Naming::named;
        case Punctuator::leftBracket: return next.punctuator == Punctuator::leftBracket && peek(2).punctuator == Punctuator::leftBracket;
        default:                      break;
        }
        switch (next.word) {
        case Word::cdecl:
        case Word::stdcall:
        case Word::fastcall:
        case Word::vectorcall:
        case Word::thiscall:
        case Word::clrcall:
        case Word::regcall:
        case Word::attribute:
        case Word::declspec:   return true;
        case Word::operator_:  return naming != Naming::abstract;
        default:               break;
        }
        const std::size_t saved = at;
        Reader& self = const_cast<Reader&>(*this);
        self.at = saved + 1;
        const bool member = self.memberPointerAhead();
        self.at = saved;
        if (member)
            return true;
        if (naming == Naming::abstract)
            return false;
        if (next.punctuator == Punctuator::tilde)
            return true;
        if (!identifier(next) && next.punctuator != Punctuator::colonColon)
            return false;
        if (naming == Naming::named)
            return true;
        // A parameter: a name that is a type opens a function's parameters; any other names the
        // parameter.
        self.at = saved + 1;
        const bool type = self.startsType() && self.lookup(next.spelling).types;
        self.at = saved;
        return !type;
    }

    // Reads the name of a declarator: `[qualifier::] name`, `~C`, `operator @`, `operator T`,
    // `operator ""_x`, each optionally with template arguments. Returns false where it started when
    // there is none.
    bool declaratorId(DeclaratorName& name)
    {
        const Mark start = mark();
        name = DeclaratorName();
        if (isWord(Word::operator_) || is(Punctuator::tilde))
            return unqualifiedId(name);
        if (!isIdentifier() && !is(Punctuator::colonColon))
            return false;
        NameRead read;
        if (!qualifiedName(read, false)) {
            rewind(start);
            return false;
        }
        name.qualified = read.qualified;
        name.scope = read.scope;
        name.unknownScope = read.qualified && read.scope == nullptr;
        if (is(Punctuator::tilde) || isWord(Word::operator_)) {
            const DeclaratorName qualifier = name;
            if (!unqualifiedId(name)) {
                rewind(start);
                return false;
            }
            name.qualified = true;
            name.scope = qualifier.scope;
            name.unknownScope = qualifier.unknownScope;
            return true;
        }
        name.kind = DeclaratorName::Kind::identifier;
        name.token = read.last;
        name.name = t[read.last].spelling;
        name.arguments = read.hasArguments;
        return true;
    }

    // `~C`, `operator @`, `operator T` or `operator ""_x` at the parser's place.
    bool unqualifiedId(DeclaratorName& name)
    {
        if (accept(Punctuator::tilde)) {
            if (!isIdentifier())
                return false;
            name.kind = DeclaratorName::Kind::destructor;
            name.token = at - 1;
            text.assign("~").append(names.text(peek().spelling));
            name.name = names.id(text);
            ++at;
            if (is(Punctuator::less)) {
                std::span<const TemplateArgument> arguments;
                templateArguments(arguments);
            }
            return true;
        }
        name.token = at;
        ++at;
        text.assign("operator");
        if (peek().kind == TokenKind::literal && peek().literal == LiteralClass::string) {
            // `operator ""_x` or `operator "" _x`.
            name.kind = DeclaratorName::Kind::literalOperator;
            text += "\"\"";
            if (sourceOf(at).suffix != 0)
                text += names.text(sourceOf(at).suffix);
            ++at;
            if (isIdentifier()) {
                text += names.text(peek().spelling);
                ++at;
            }
        } else if (isWord(Word::new_) || isWord(Word::delete_) || isWord(Word::coAwait)) {
            name.kind = DeclaratorName::Kind::operatorFunction;
            text += ' ';
            text += names.text(peek().spelling);
            ++at;
            if (is(Punctuator::leftBracket) && is(Punctuator::rightBracket, 1)) {
                text += "[]";
                at += 2;
            }
        } else if (is(Punctuator::leftParen) && is(Punctuator::rightParen, 1)) {
            name.kind = DeclaratorName::Kind::operatorFunction;
            text += "()";
            at += 2;
        } else if (is(Punctuator::leftBracket) && is(Punctuator::rightBracket, 1)) {
            name.kind = DeclaratorName::Kind::operatorFunction;
            text += "[]";
            at += 2;
        } else if (peek().kind == TokenKind::punctuator) {
            name.kind = DeclaratorName::Kind::operatorFunction;
            text += names.text(static_cast<std::uint32_t>(peek().punctuator));
            ++at;
        } else {
            // A conversion function: `operator` type-specifiers pointer-operators.
            Specifiers s;
            if (!specifiers(s, true))
                return false;
            const Type* type = typeOf(s);
            if (type == nullptr)
                return false;
            Stretch<PointerOperator> operators(operatorStack);
            if (!pointerOperators(operators))
                return false;
            type = applyPointers(type, operators.items());
            name.kind = DeclaratorName::Kind::conversion;
            text += ' ';
            conversionPrinter.c = isC;
            conversionInside.clear();
            conversionPrinter.appendDeclarator(text, type, conversionInside, 0);
        }
        if (name.kind != DeclaratorName::Kind::conversion && is(Punctuator::less)) {
            std::span<const TemplateArgument> arguments;
            if (templateArguments(arguments))
                name.arguments = true;
        }
        name.name = names.id(text);
        return true;
    }

    // Reads a declarator's suffixes: `(parameters) qualifiers` and `[bound]`. parameters: given the
    // first function suffix's parameter declarations. named: the suffixes follow a declarator's
    // name, where `(` may open an initializer; voidType: that declarator's type is `void`.
    bool declaratorSuffixes(Stretch<Suffix>& suffixes, std::span<Decl* const>& parameters, bool named = false, bool voidType = false)
    {
        for (;;) {
            if (is(Punctuator::leftParen) && named && suffixes.empty()) {
                const int reading = parenthesisReading();
                // A variable's parenthesized initializer ends its declarator: `,` or `;` follows.
                // Anything else after the `)` (a body, `noexcept`, `= delete`) follows only
                // parameters.
                const Punctuator after = t[closing(at) + 1].punctuator;
                if (reading < 0 && !voidType && (after == Punctuator::comma || after == Punctuator::semicolon))
                    return false;
                if (reading == 0 && !voidType)
                    return true; // an initializer: `T x(1);`
            }
            if (is(Punctuator::leftParen)) {
                Suffix suffix;
                suffix.function = true;
                if (!parameterClause(suffix))
                    return false;
                if (suffixes.empty())
                    parameters = suffix.parameters;
                for (;;) {
                    // A member function's qualifiers, in the GNU spellings too (`__const`).
                    if (isWord(Word::const_) || isWord(Word::gnuConst)) {
                        suffix.qualifiers |= qualifierConst;
                        ++at;
                    } else if (isWord(Word::volatile_) || isWord(Word::gnuVolatile)) {
                        suffix.qualifiers |= qualifierVolatile;
                        ++at;
                    } else if (isWord(Word::gnuRestrict) || isWord(Word::msRestrict)) {
                        suffix.qualifiers |= qualifierRestrict;
                        ++at;
                    } else if (is(Punctuator::amp)) {
                        suffix.flags |= functionLvalueQualified;
                        ++at;
                    } else if (is(Punctuator::ampAmp)) {
                        suffix.flags |= functionRvalueQualified;
                        ++at;
                    } else if (isWord(Word::noexcept_)) {
                        suffix.flags |= functionNoexcept;
                        ++at;
                        if (is(Punctuator::leftParen))
                            skipBalanced();
                    } else if (isWord(Word::throw_)) {
                        suffix.flags |= functionNoexcept;
                        ++at;
                        if (is(Punctuator::leftParen))
                            skipBalanced();
                    } else if (!skipAttributes()) {
                        break;
                    }
                }
                if (accept(Punctuator::arrow)) {
                    suffix.trailing = typeId();
                    if (suffix.trailing == nullptr)
                        return false;
                    suffix.flags |= functionTrailing;
                }
                suffixes.push_back(suffix);
                continue;
            }
            if (is(Punctuator::leftBracket) && !is(Punctuator::leftBracket, 1)) {
                Suffix suffix;
                const std::size_t open = at;
                ++at;
                if (peek().kind == TokenKind::literal && is(Punctuator::rightBracket, 1) &&
                    (peek().literal == LiteralClass::integer || peek().literal == LiteralClass::one || peek().literal == LiteralClass::zero)) {
                    suffix.extent = sourceOf(at).value;
                } else if (!is(Punctuator::rightBracket)) {
                    suffix.extent = unknownExtent; // a bound the parser does not evaluate
                    if (bodies && noDeclarations == 0) {
                        const int stops = std::exchange(greaterStops, 0);
                        conditionalExpression();
                        greaterStops = stops;
                        if (!is(Punctuator::rightBracket))
                            return false;
                    }
                }
                at = closing(open) + 1;
                skipAttributes();
                suffixes.push_back(suffix);
                continue;
            }
            return true;
        }
    }

    // Whether the parser is directly in a class, where `(` after a member's name always opens
    // parameters.
    bool inClassScope() const { return function == nullptr && isRecord(context()->kind); }

    // At `(` after the name of a declarator outside a class: 1 when it opens the parameters of a
    // function, 0 when it opens an initializer (`std::string s("a");`), -1 when the index cannot
    // tell (a name it does not have first in them): the two readings declare a function or a
    // variable, and neither is guessed.
    int parenthesisReading() const
    {
        const Tok& first = peek(1);
        if (first.punctuator == Punctuator::rightParen || first.punctuator == Punctuator::ellipsis)
            return 1;
        if (first.punctuator == Punctuator::leftBracket && peek(2).punctuator == Punctuator::leftBracket)
            return 1;
        if (first.kind == TokenKind::literal)
            return 0;
        switch (first.word) {
        case Word::this_:
        case Word::sizeof_:
        case Word::alignof_:
        case Word::new_:
        case Word::delete_:
        case Word::true_:
        case Word::false_:
        case Word::nullptr_:
        case Word::staticCast:
        case Word::dynamicCast:
        case Word::constCast:
        case Word::reinterpretCast:
        case Word::typeid_:
        case Word::throw_:          return 0;
        default:                    break;
        }
        if (first.kind == TokenKind::punctuator && first.punctuator != Punctuator::colonColon)
            return 0;
        Reader& self = const_cast<Reader&>(*this);
        const std::size_t saved = self.at;
        self.at = saved + 1;
        const bool type = self.startsType();
        bool known = true;
        bool value = false;
        if (identifier(first)) {
            const Found found = self.lookupName(first.spelling);
            known = found.decl != nullptr;
            value = found.values && !found.types;
        }
        self.at = saved;
        if (value)
            return 0;
        if (!known)
            return expressionOnlyInside(saved) ? 0 : unknownNameReading(saved + 1);
        return type ? 1 : 0;
    }

    // Whether the parentheses at open hold what no parameter list holds, outside a default argument
    // (after `=`) and an array bound: `.`, `->`, a literal, an operator other than the declarator's
    // `*`, `&`, `&&`.
    bool expressionOnlyInside(std::size_t open) const
    {
        const std::size_t end = closing(open);
        int brackets = 0;
        bool defaulted = false;
        int depth = 0;
        for (std::size_t i = open + 1; i < end; ++i) {
            const Tok& token = t[i];
            if (token.punctuator == Punctuator::less && i > open + 1 && identifier(t[i - 1])) {
                // Template arguments: what they hold says nothing of the parentheses.
                const std::size_t close = angleEnd(i);
                if (close != none32 && close <= end) {
                    i = close - 1;
                    continue;
                }
            }
            // A name a body has as a value, alone as an argument of a call inside: an expression.
            if (depth > 0 && identifier(token) && (t[i - 1].punctuator == Punctuator::leftParen || t[i - 1].punctuator == Punctuator::comma) &&
                (t[i + 1].punctuator == Punctuator::rightParen || t[i + 1].punctuator == Punctuator::comma)) {
                const Found found = lookupName(token.spelling);
                if (found.values && !found.types)
                    return true;
            }
            switch (token.punctuator) {
            case Punctuator::leftParen:
            case Punctuator::leftBrace:    ++depth; continue;
            case Punctuator::rightParen:
            case Punctuator::rightBrace:   --depth; continue;
            case Punctuator::leftBracket:  ++brackets; continue;
            case Punctuator::rightBracket: --brackets; continue;
            case Punctuator::comma:
                if (depth == 0)
                    defaulted = false;
                continue;
            case Punctuator::equal:
                if (depth == 0)
                    defaulted = true;
                continue;
            default: break;
            }
            if (defaulted || brackets > 0)
                continue;
            if (token.kind == TokenKind::literal)
                return true;
            switch (token.punctuator) {
            case Punctuator::dot:
            case Punctuator::arrow:
            case Punctuator::plus:
            case Punctuator::minus:
            case Punctuator::slash:
            case Punctuator::percent:
            case Punctuator::pipe:
            case Punctuator::caret:
            case Punctuator::exclaim:
            case Punctuator::tilde:
            case Punctuator::plusPlus:
            case Punctuator::minusMinus:
            case Punctuator::equalEqual:
            case Punctuator::exclaimEqual:
            case Punctuator::pipePipe:
            case Punctuator::question:     return true;
            default:                       break;
            }
        }
        return false;
    }

    // The reading of parentheses whose first token, at from, starts a name the index does not have:
    // 1 when what follows the name can only be a declarator (another name, `const`, `*` or `&`
    // before `)`, `,` or a qualifier), -1 when an expression could stand there too (`X * y`,
    // `X(y)`).
    int unknownNameReading(std::size_t from) const
    {
        std::size_t i = from;
        if (t[i].punctuator == Punctuator::colonColon)
            ++i;
        for (;;) {
            if (t[i].word == Word::template_)
                ++i;
            if (!identifier(t[i]))
                return -1;
            ++i;
            if (t[i].punctuator == Punctuator::less) {
                const std::size_t end = angleEnd(i);
                if (end == none32)
                    return -1;
                i = end;
            }
            if (t[i].punctuator != Punctuator::colonColon)
                break;
            ++i;
        }
        // After the name: a declarator or the end of an abstract one.
        for (;;) {
            const Tok& next = t[i];
            if (identifier(next))
                return 1;
            switch (next.word) {
            case Word::const_:
            case Word::volatile_:
            case Word::restrict:
            case Word::gnuRestrict:
            case Word::msRestrict:  return 1;
            default:                break;
            }
            if (next.punctuator == Punctuator::star || next.punctuator == Punctuator::amp || next.punctuator == Punctuator::ampAmp) {
                const Punctuator after = t[i + 1].punctuator;
                if (after == Punctuator::rightParen || after == Punctuator::comma || after == Punctuator::ellipsis)
                    return 1; // `X*)`: no expression ends in `*`
                if (t[i + 1].word == Word::const_ || t[i + 1].word == Word::volatile_)
                    return 1;
                return -1;
            }
            return -1;
        }
    }

    // Reads `( parameter-declarations )` into suffix; in C also a K&R identifier list.
    bool parameterClause(Suffix& suffix)
    {
        ++at;
        Stretch<Decl*> parameters(declStack);
        if (isWord(Word::void_) && is(Punctuator::rightParen, 1)) {
            at += 2;
            return true;
        }
        if (isC && is(Punctuator::rightParen) && cStandard < 202311)
            suffix.flags |= functionNoPrototype; // `f()` before C23 says nothing of the parameters
        if (isC && isIdentifier() && (is(Punctuator::comma, 1) || is(Punctuator::rightParen, 1)) && !lookup(peek().spelling).types) {
            // An identifier list (K&R): the parameters are declared by the declarations after it,
            // where clang places them; one no declaration names is an int declared in the list.
            knrNames.clear();
            while (isIdentifier()) {
                Decl* parameter = index.arena.make<Decl>();
                parameter->kind = DeclKind::parameter;
                parameter->name = peek().spelling;
                parameter->type = builtinType(Builtin::i32);
                parameters.push_back(parameter);
                knrNames.push_back(at);
                ++at;
                if (!accept(Punctuator::comma))
                    break;
            }
            suffix.parameters = index.arena.copy<Decl*>(parameters.items());
            suffix.flags |= functionNoPrototype;
            knr = true;
            return accept(Punctuator::rightParen);
        }
        while (!is(Punctuator::rightParen)) {
            if (accept(Punctuator::ellipsis)) {
                suffix.flags |= functionVariadic;
                continue;
            }
            skipAttributes();
            const std::size_t from = at;
            if (isWord(Word::this_))
                ++at; // an explicit object parameter
            Specifiers s;
            if (!specifiers(s, false) || s.conflict)
                return false;
            const Type* base = typeOf(s);
            if (base == nullptr) {
                if (!(isC && s.any))
                    return false;
                base = builtinType(Builtin::i32);
            }
            DeclaratorName name;
            const Type* type = declarator(base, Naming::either, name);
            if (type == nullptr)
                return false;
            if (accept(Punctuator::ellipsis)) {
                if (mentionsPack(type)) {
                    Type* pack = index.arena.make<Type>();
                    pack->kind = TypeKind::pack;
                    pack->inner = type;
                    type = pack;
                } else {
                    suffix.flags |= functionVariadic; // `f(int...)` is `f(int, ...)`
                }
            }
            Decl* parameter = nullptr;
            if (name.kind == DeclaratorName::Kind::identifier && noDeclarations == 0) {
                parameter = declare(DeclKind::parameter, name.name, nullptr, name.token, false);
            } else {
                parameter = index.arena.make<Decl>();
                parameter->kind = DeclKind::parameter;
                const auto [file, offset] = placeOf(from);
                parameter->file = file;
                parameter->offset = offset;
            }
            parameter->type = type;
            if (accept(Punctuator::equal)) {
                parameter->flags |= declHasDefault;
                if (!skipExpression(false))
                    return false;
            }
            parameters.push_back(parameter);
            if (!accept(Punctuator::comma))
                break;
        }
        suffix.parameters = index.arena.copy<Decl*>(parameters.items());
        return accept(Punctuator::rightParen);
    }

    // A type-id: type specifiers and an abstract declarator.
    const Type* typeId()
    {
        Specifiers s;
        if (!specifiers(s, true) || s.conflict)
            return nullptr;
        const Type* base = typeOf(s);
        if (base == nullptr)
            return nullptr;
        DeclaratorName name;
        const Type* type = declarator(base, Naming::abstract, name);
        return type;
    }

    // --- Declarations ---

    // The template parameter lists read before the declaration at hand, innermost last.
    std::vector<std::span<Decl* const>> pendingTemplates;
    bool explicitSpecialization = false;

    // Gives decl the template parameters read before it.
    void attachTemplate(Decl* decl)
    {
        if (pendingTemplates.empty())
            return;
        const std::span<Decl* const> parameters = pendingTemplates.back();
        pendingTemplates.pop_back();
        if (parameters.empty() && explicitSpecialization) {
            decl->flags |= declSpecialization;
            return;
        }
        decl->templateParameters = parameters;
        decl->flags |= declTemplate;
        for (Decl* parameter : parameters)
            parameter->parent = decl;
    }

    // One level of the parser's recursion, while it lives; over: deeper than nestingLimit, where
    // the construct is not read.
    struct Nest {
        Reader& reader;
        bool over;
        explicit Nest(Reader& reader)
            : reader(reader), over(++reader.depth > nestingLimit)
        {
            reader.totals.deepest = std::max(reader.totals.deepest, reader.depth);
            reader.totals.tooDeep += over;
            // The work limit is checked at every level, so that one costly statement ends too.
            over = reader.overLimit() || over;
        }
        ~Nest() { --reader.depth; }
        Nest(const Nest&) = delete;
        Nest& operator=(const Nest&) = delete;
    };

    // Whether the unit has reached its work limit; when it has, the parser goes to the unit's end,
    // so that every loop over it ends.
    bool overLimit()
    {
        if (!cutShort && work > workLimit)
            cutShort = true;
        if (cutShort)
            at = t.size() - 1;
        return cutShort;
    }

    // One declaration at the parser's place, or a run of them in braces (a linkage specification,
    // an `export` block).
    void declaration()
    {
        if (overLimit())
            return;
        const std::size_t from = at;
        skipAttributes();
        const Tok& token = peek();
        if (is(Punctuator::semicolon)) {
            ++at;
            return;
        }
        if (is(Punctuator::rightBrace)) {
            // A `}` that closes nothing the parser opened.
            unread(from, "closing brace");
            ++at;
            return;
        }
        switch (token.word) {
        case Word::namespace_: namespaceDefinition(false); return;
        case Word::inline_:
            if (isWord(Word::namespace_, 1)) {
                ++at;
                namespaceDefinition(true);
                return;
            }
            break;
        case Word::using_:    usingDeclaration(from); return;
        case Word::template_: templateDeclaration(from); return;
        case Word::extern_:
            if (peek(1).kind == TokenKind::literal && peek(1).literal == LiteralClass::string) {
                at += 2;
                ++linkage;
                if (accept(Punctuator::leftBrace)) {
                    while (!atEnd() && !is(Punctuator::rightBrace))
                        declaration();
                    accept(Punctuator::rightBrace);
                } else {
                    declaration();
                }
                --linkage;
                return;
            }
            if (isWord(Word::template_, 1)) {
                ++at;
                templateDeclaration(from);
                return;
            }
            break;
        case Word::export_:
            ++at;
            if (accept(Punctuator::leftBrace)) {
                while (!atEnd() && !is(Punctuator::rightBrace))
                    declaration();
                accept(Punctuator::rightBrace);
            } else if (isWord(Word::module_)) {
                unread(from, "module declaration");
            } else {
                declaration();
            }
            return;
        case Word::module_:
        case Word::import_:
            if (peek().flags & tokenLineStart) {
                unread(from, "module declaration");
                return;
            }
            break;
        case Word::staticAssert:
            if (bodies) {
                keep(statement());
                return;
            }
            ++at;
            skipBalanced();
            if (!accept(Punctuator::semicolon))
                unread(from, "static_assert");
            return;
        case Word::asm_:
        case Word::gnuAsm:
        case Word::gnuAsmUnderscore:
            ++at;
            while (isWord(Word::volatile_) || isWord(Word::gnuVolatile))
                ++at;
            skipBalanced();
            if (!accept(Punctuator::semicolon))
                unread(from, "asm declaration");
            return;
        case Word::public_:
        case Word::protected_:
        case Word::private_:
            if (is(Punctuator::colon, 1)) {
                if (Scope* scope = classScope())
                    scope->access = token.word == Word::public_ ? 1 : token.word == Word::protected_ ? 2
                                                                                                     : 3;
                at += 2;
                return;
            }
            break;
        case Word::ifExists:
        case Word::ifNotExists:
            ++at;
            skipBalanced();
            skipBalanced();
            return;
        default: break;
        }
        simpleDeclaration(from);
    }

    void namespaceDefinition(bool isInline)
    {
        const std::size_t from = isInline ? at - 1 : at;
        ++at;
        skipAttributes();
        if (isIdentifier() && is(Punctuator::equal, 1)) {
            // `namespace A = B::C;`
            const std::size_t nameAt = at;
            at += 2;
            NameRead read;
            if (!qualifiedName(read, false) || !accept(Punctuator::semicolon)) {
                unread(from, "namespace alias");
                return;
            }
            Decl* alias = declare(DeclKind::namespaceAlias, t[nameAt].spelling, context(), nameAt);
            alias->target = read.found.decl != nullptr ? namespaceOf(read.found.decl) : nullptr;
            return;
        }
        std::size_t opened = 0;
        for (;;) {
            const bool inlineHere = isInline || (isWord(Word::inline_) && (++at, true));
            isInline = false;
            Decl* parent = context();
            Decl* decl = nullptr;
            if (isIdentifier()) {
                decl = declare(DeclKind::namespace_, peek().spelling, parent, at, false);
                ++at;
            } else {
                decl = declare(DeclKind::namespace_, 0, parent, at, false);
            }
            // A namespace's entity is its first declaration in the parent: members go there.
            Decl* entity = nullptr;
            index.each(parent, decl->name, Index::Space::ordinary, [&](Decl* other) {
                if (other->kind == DeclKind::namespace_ && other != decl) {
                    entity = entityOf(other);
                    return false;
                }
                return true;
            });
            // Entered by its first declaration only: a later one links to it, so a lookup of its
            // name finds one entry however often the namespace is reopened.
            if (entity != nullptr)
                decl->previous = entity;
            else
                enterName(decl, parent);
            entity = entityOf(decl);
            decl->flags |= declDefinition;
            if (inlineHere) {
                decl->flags |= declInlineNamespace;
                entity->flags |= declInlineNamespace;
            }
            if (decl->name == 0 || inlineHere)
                addDirective(parent, entity);
            scopes.push_back(Scope{ ScopeKind::namespace_, entity, {}, 0 });
            ++opened;
            skipAttributes();
            if (accept(Punctuator::colonColon))
                continue;
            break;
        }
        if (!accept(Punctuator::leftBrace)) {
            scopes.resize(scopes.size() - opened);
            unread(from, "namespace");
            return;
        }
        while (!atEnd() && !is(Punctuator::rightBrace))
            declaration();
        accept(Punctuator::rightBrace);
        scopes.resize(scopes.size() - opened);
    }

    void usingDeclaration(std::size_t from)
    {
        ++at;
        if (isWord(Word::namespace_)) {
            ++at;
            NameRead read;
            if (!qualifiedName(read, false) || !accept(Punctuator::semicolon)) {
                unread(from, "using-directive");
                return;
            }
            if (Decl* target = read.found.decl != nullptr ? namespaceOf(read.found.decl) : nullptr)
                // A block's directive is in effect from the function's scope (to the block's end).
                addDirective(function != nullptr && function->parent != nullptr ? function->parent : context(), target);
            return;
        }
        if (isWord(Word::enum_)) {
            unreadOrPass(from, "using enum");
            return;
        }
        if (isIdentifier() && (is(Punctuator::equal, 1) || (is(Punctuator::leftBracket, 1) && is(Punctuator::leftBracket, 2)))) {
            // `using X = type-id;`, an alias (template).
            const std::size_t nameAt = at;
            ++at;
            skipAttributes();
            if (!accept(Punctuator::equal)) {
                unread(from, "alias");
                return;
            }
            Decl* alias = declare(DeclKind::alias, t[nameAt].spelling, context(), nameAt);
            attachTemplate(alias);
            setAccess(alias);
            alias->type = typeId();
            if (alias->type == nullptr || !accept(Punctuator::semicolon))
                unread(from, "alias");
            return;
        }
        // `using [typename] A::b, C::d...;`
        for (;;) {
            if (isWord(Word::typename_))
                ++at;
            NameRead read;
            DeclaratorName name;
            const std::size_t nameFrom = at;
            if (!qualifiedName(read, false)) {
                unread(from, "using-declaration");
                return;
            }
            std::size_t nameAt = read.last;
            std::uint32_t spelling = t[read.last].spelling;
            if (is(Punctuator::tilde) || isWord(Word::operator_)) {
                if (!unqualifiedId(name)) {
                    unread(from, "using-declaration");
                    return;
                }
                nameAt = name.token;
                spelling = name.name;
            }
            (void)nameFrom;
            Decl* decl = declare(DeclKind::using_, spelling, context(), nameAt);
            setAccess(decl);
            decl->target = read.found.decl;
            accept(Punctuator::ellipsis);
            if (!accept(Punctuator::comma))
                break;
        }
        if (!accept(Punctuator::semicolon))
            unread(from, "using-declaration");
    }

    void unreadOrPass(std::size_t from, std::string_view construct) { unread(from, construct); }

    void templateDeclaration(std::size_t from)
    {
        ++at;
        if (!is(Punctuator::less)) {
            // An explicit instantiation: `template class X<int>;`, `template void f<int>(int);`.
            while (!atEnd() && !is(Punctuator::semicolon) && !is(Punctuator::leftBrace) && !is(Punctuator::rightBrace))
                if (is(Punctuator::leftParen))
                    skipBalanced();
                else
                    ++at;
            accept(Punctuator::semicolon);
            return;
        }
        ++at;
        Stretch<Decl*> parameters(declStack);
        const std::uint16_t depth = templateDepth();
        Scope& scope = scopes.emplace_back(Scope{ ScopeKind::templateParameters, nullptr, {}, 0 });
        const std::size_t scopeIndex = scopes.size() - 1;
        (void)scope;
        while (!acceptGreater()) {
            Decl* parameter = templateParameter(depth, static_cast<std::uint16_t>(parameters.size()));
            if (parameter == nullptr) {
                scopes.resize(scopeIndex);
                unread(from, "template parameters");
                return;
            }
            parameters.push_back(parameter);
            scopes[scopeIndex].parameters = index.arena.copy<Decl*>(parameters.items());
            if (!accept(Punctuator::comma) && !isClosingAngle()) {
                scopes.resize(scopeIndex);
                unread(from, "template parameters");
                return;
            }
        }
        scopes[scopeIndex].parameters = index.arena.copy<Decl*>(parameters.items());
        const bool wasSpecialization = explicitSpecialization;
        explicitSpecialization = parameters.empty();
        if (isWord(Word::requires_)) {
            ++at;
            if (!constraint()) {
                scopes.resize(scopeIndex);
                explicitSpecialization = wasSpecialization;
                unread(from, "requires-clause");
                return;
            }
        }
        const std::size_t pending = pendingTemplates.size();
        pendingTemplates.push_back(scopes[scopeIndex].parameters);
        if (isWord(Word::concept_)) {
            ++at;
            if (!isIdentifier()) {
                unread(from, "concept");
            } else {
                Decl* concept_ = declare(DeclKind::concept_, peek().spelling, context(), at);
                attachTemplate(concept_);
                ++at;
                if (!accept(Punctuator::equal) || !(bodies ? keep(assignmentExpression()) != nullptr : skipExpression(false)) || !accept(Punctuator::semicolon))
                    unread(from, "concept");
            }
        } else if (isWord(Word::template_)) {
            templateDeclaration(at);
        } else {
            declaration();
        }
        pendingTemplates.resize(pending);
        explicitSpecialization = wasSpecialization;
        scopes.resize(scopeIndex);
    }

    // One template parameter. depth, position: its place.
    Decl* templateParameter(std::uint16_t depth, std::uint16_t position)
    {
        skipAttributes();
        const std::size_t from = at;
        std::uint64_t flags = 0;
        if (isWord(Word::template_)) {
            // A template template parameter: its own parameter list is read and dropped.
            ++at;
            if (!is(Punctuator::less))
                return nullptr;
            const std::size_t end = angleEnd(at);
            if (end == none32)
                return nullptr;
            at = end;
            if (isWord(Word::requires_)) {
                ++at;
                if (!constraint())
                    return nullptr;
            }
            if (!isWord(Word::class_) && !isWord(Word::typename_))
                return nullptr;
            ++at;
            flags = declTemplateParameter;
        } else if ((isWord(Word::class_) || isWord(Word::typename_)) && !(isIdentifier(1) && is(Punctuator::colonColon, 2))) {
            ++at;
            flags = declTypeParameter;
        } else if (isConstraintAhead()) {
            NameRead read;
            qualifiedName(read, true);
            flags = declTypeParameter;
            if (read.found.decl == nullptr)
                flags |= declConstraintUnknown;
        }
        if (flags != 0) {
            if (accept(Punctuator::ellipsis))
                flags |= declPack;
            Decl* parameter = nullptr;
            if (isIdentifier()) {
                parameter = declare(DeclKind::templateParameter, peek().spelling, nullptr, at, false);
                ++at;
            } else {
                parameter = declare(DeclKind::templateParameter, 0, nullptr, from, false);
            }
            parameter->flags |= flags;
            parameter->depth = depth;
            parameter->index = position;
            if (accept(Punctuator::equal)) {
                parameter->flags |= declHasDefault;
                // A type's or a template's default is read when it stands whole up to the next
                // parameter or the list's end, so that its names refer; any other is passed.
                const Mark start = mark();
                bool read = false;
                if (flags & declTemplateParameter) {
                    NameRead name;
                    read = qualifiedName(name, true);
                } else {
                    read = typeId() != nullptr;
                }
                if (!read || !(is(Punctuator::comma) || is(Punctuator::greater))) {
                    rewind(start);
                    if (!skipExpression(true))
                        return nullptr;
                }
            }
            return parameter;
        }
        // A non-type parameter: a parameter declaration.
        Specifiers s;
        if (!specifiers(s, false) || s.conflict)
            return nullptr;
        const Type* base = typeOf(s);
        if (base == nullptr)
            return nullptr;
        DeclaratorName name;
        const Type* type = declarator(base, Naming::either, name);
        if (type == nullptr)
            return nullptr;
        if (accept(Punctuator::ellipsis))
            flags |= declPack;
        Decl* parameter = declare(DeclKind::templateParameter, name.kind == DeclaratorName::Kind::identifier ? name.name : 0, nullptr,
                                  name.kind == DeclaratorName::Kind::identifier ? name.token : from, false);
        parameter->flags |= flags;
        parameter->depth = depth;
        parameter->index = position;
        parameter->type = type;
        if (s.named != nullptr && s.named->kind == TypeKind::unresolved)
            parameter->flags |= declConstraintUnknown;
        if (accept(Punctuator::equal)) {
            parameter->flags |= declHasDefault;
            if (!skipExpression(true))
                return nullptr;
        }
        return parameter;
    }

    // Whether a type-constraint (`Concept T`, `ns::Concept<U> T`, `Concept auto`) stands here: a
    // name the index has as a concept, or one it does not have followed by a parameter's name with
    // no type between (`std::integral T`): the second could be a non-type parameter of a type the
    // index does not have, which is recorded on the parameter.
    bool isConstraintAhead() const
    {
        std::size_t i = at;
        if (t[i].punctuator == Punctuator::colonColon)
            ++i;
        std::uint32_t last = 0;
        for (;;) {
            if (!identifier(t[i]))
                return false;
            last = t[i].spelling;
            ++i;
            if (t[i].punctuator == Punctuator::less) {
                const std::size_t end = angleEnd(i);
                if (end == none32)
                    return false;
                i = end;
            }
            if (t[i].punctuator != Punctuator::colonColon)
                break;
            ++i;
        }
        const Found found = const_cast<Reader*>(this)->lookup(last);
        if (found.concepts)
            return true;
        return false;
    }

    // A constraint-expression after `requires`: primaries joined by `&&` and `||`.
    bool constraint()
    {
        // In pass 2 the constraint is read as the expression it is: `||` and what binds tighter.
        if (bodies)
            return keep(binaryExpression(3)) != nullptr;
        for (;;) {
            if (is(Punctuator::leftParen)) {
                skipBalanced();
            } else if (isWord(Word::requires_)) {
                ++at;
                if (is(Punctuator::leftParen))
                    skipBalanced();
                if (!is(Punctuator::leftBrace))
                    return false;
                skipBalanced();
            } else if (isWord(Word::true_) || isWord(Word::false_) || peek().kind == TokenKind::literal) {
                ++at;
            } else {
                NameRead read;
                if (!qualifiedName(read, true))
                    return false;
                if (is(Punctuator::less)) {
                    std::span<const TemplateArgument> arguments;
                    if (!templateArguments(arguments))
                        return false;
                }
                if (is(Punctuator::colonColon)) {
                    ++at;
                    if (!isIdentifier())
                        return false;
                    ++at;
                }
            }
            if (!accept(Punctuator::ampAmp) && !accept(Punctuator::pipePipe))
                return true;
        }
    }

    void setAccess(Decl* decl)
    {
        if (const Scope* scope = classScope(); scope != nullptr && context() == scope->decl)
            decl->access = scope->access;
    }

    // Whether a call of a macro no file of the repository defines stands here, at a declaration's
    // start: a name lookup does not find, its parentheses, and after them a new line that does not
    // go on with a declarator (in C, nor declares the parameters of a K&R definition).
    bool unknownMacroCall() const
    {
        if (!isIdentifier() || !is(Punctuator::leftParen, 1) || lookup(peek().spelling).decl != nullptr)
            return false;
        const std::size_t close = closing(at + 1);
        const Tok& next = t[std::min(close + 1, t.size() - 1)];
        if (close + 1 >= t.size() - 1 || !(next.flags & tokenLineStart))
            return false;
        switch (next.punctuator) {
        case Punctuator::semicolon:
        case Punctuator::comma:
        case Punctuator::leftBrace:
        case Punctuator::equal:
        case Punctuator::colon:
        case Punctuator::leftBracket:
        case Punctuator::leftParen:
        case Punctuator::arrow:       return false;
        default:                      break;
        }
        return !(isC && knrDefinitionAhead(at + 1, close));
    }

    // Whether the parentheses from open to close hold an identifier list and the declarations after
    // them, up to a `{`, declare only names of that list.
    bool knrDefinitionAhead(std::size_t open, std::size_t close) const
    {
        Stretch<std::uint32_t> list(spellingStack);
        for (std::size_t i = open + 1; i < close; i += 2) {
            if (!identifier(t[i]) || (i + 1 < close && t[i + 1].punctuator != Punctuator::comma))
                return false;
            list.push_back(t[i].spelling);
        }
        int depth = 0;
        bool any = false;
        for (std::size_t i = close + 1; i + 1 < t.size(); ++i) {
            const Punctuator p = t[i].punctuator;
            if (p == Punctuator::leftParen || p == Punctuator::leftBracket)
                ++depth;
            else if (p == Punctuator::rightParen || p == Punctuator::rightBracket)
                --depth;
            else if (depth == 0 && p == Punctuator::leftBrace)
                return any;
            else if (depth == 0 && (p == Punctuator::semicolon || p == Punctuator::comma)) {
                // The declarator's name stands before its array bounds.
                std::size_t name = i - 1;
                while (name > close && t[name].punctuator == Punctuator::rightBracket) {
                    int brackets = 0;
                    for (; name > close; --name) {
                        if (t[name].punctuator == Punctuator::rightBracket)
                            ++brackets;
                        else if (t[name].punctuator == Punctuator::leftBracket && --brackets == 0)
                            break;
                    }
                    --name;
                }
                if (!identifier(t[name]) || std::ranges::find(list.items(), t[name].spelling) == list.items().end())
                    return false;
                any = true;
            } else if (p == Punctuator::rightBrace) {
                return false;
            }
        }
        return false;
    }

    // Whether the declaration at the parser's place is `NAME(args) { body }` with NAME a name the
    // index does not have: a macro of a header forge does not read whose expansion ends in a
    // function's head (`TEST_F(Fixture, name)` of `gtest`). C++ reads it no other way, but where
    // these do: a `;` after the braces ends a variable with an initializer list (`T(x) {1};`, T a
    // type of an unread header) or a struct a macro names; a name the index has is no macro (a
    // constructor in its class); C reads it as a definition with an identifier list and the type
    // `int`. Without a `{` after the parentheses, `T(x);` declares x.
    bool macroHeadedBody() const
    {
        if (isC || !isIdentifier() || !is(Punctuator::leftParen, 1) || lookup(peek().spelling).decl != nullptr)
            return false;
        const std::size_t close = closing(at + 1);
        if (close + 1 >= t.size() - 1 || t[close + 1].punctuator != Punctuator::leftBrace)
            return false;
        const std::size_t end = closing(close + 1);
        return end + 1 < t.size() && t[end + 1].punctuator != Punctuator::semicolon;
    }

    // A declaration of specifiers and declarators, or a function definition.
    void simpleDeclaration(std::size_t from)
    {
        if (unknownMacroCall()) {
            unread(from, "call of a macro the repository does not define");
            return;
        }
        if (macroHeadedBody()) {
            // A function of the macro's name with no parameters, the arguments passed unread. The
            // name enters no scope: a macro is no function a call finds (entered, `TEST(1)` in a
            // later body named it). A `{` follows, so functionTail reads a definition.
            Decl* decl = declare(DeclKind::function, peek().spelling, context(), at, false);
            decl->type = makeType(TypeKind::function, &unknown);
            at = closing(at + 1) + 1;
            functionTail(decl, {});
            return;
        }
        Specifiers s;
        knr = false;
        if (!specifiers(s, false)) {
            unread(from, s.tag != nullptr ? "class or enum" : "declaration specifiers");
            return;
        }
        if (s.conflict) {
            unread(from, "declaration specifiers");
            return;
        }
        if (linkage > 0)
            s.flags |= declExternC;
        if (accept(Punctuator::semicolon)) {
            if (!s.any)
                unread(from, "declaration");
            if (s.tag != nullptr && !s.tagDefinition && (s.flags & declFriend))
                s.tag->flags |= declFriendOnly;
            return;
        }
        const Type* base = typeOf(s);
        if (base == nullptr) {
            if (!(isC && (s.any || isIdentifier())) && !constructorLike(s)) {
                unread(from, s.any ? "declaration specifiers" : "declaration");
                return;
            }
            if (isC)
                s.flags |= declImplicitInt;
            base = isC ? builtinType(Builtin::i32) : &unknown;
        }
        if (isC && s.named == nullptr && s.tag == nullptr && base == builtinType(Builtin::i32) && !s.any)
            s.flags |= declImplicitInt;
        for (;;) {
            if (is(Punctuator::leftBracket) || ((is(Punctuator::amp) || is(Punctuator::ampAmp)) && is(Punctuator::leftBracket, 1))) {
                if (!structuredBinding(base, from))
                    return;
            } else if (is(Punctuator::colon) && inClassScope()) {
                // An unnamed bit-field: `int : 0;`.
                ++at;
                if (!skipExpression(false)) {
                    unread(from, "bit-field");
                    return;
                }
            } else {
                DeclaratorName name;
                std::span<Decl* const> parameters;
                knr = false;
                const Type* type = declarator(base, Naming::named, name, &parameters);
                if (type == nullptr || name.kind == DeclaratorName::Kind::none) {
                    unread(from, is(Punctuator::leftParen) && parenthesisReading() < 0 ? "variable or function: a name the index does not have in parentheses" : "declarator");
                    return;
                }
                if (name.unknownScope && (type->kind != TypeKind::function || !(is(Punctuator::leftBrace) || isWord(Word::try_) || is(Punctuator::colon)))) {
                    // `A::f` with an A the index does not have: nothing to declare it in. A body
                    // after a function's declarator (`{`, `try`, a constructor's `:`) is read all
                    // the same (declareFrom), as a definition stands without its class: a unit
                    // whose class's header is not found keeps its functions.
                    unread(from, "qualified name the index does not have");
                    return;
                }
                if (isIdentifier() && s.named != nullptr && s.named->kind == TypeKind::unresolved) {
                    // `BOOL WINAPI f()`: a name right after the declarator of a type the index does
                    // not have says one of the two was a macro; nothing of it is declared. (With a
                    // known type, `int b c;`, the declarator stands, as a compiler keeps it.)
                    unread(from, "a name after the declarator");
                    return;
                }
                const bool function = type->kind == TypeKind::function;
                Decl* decl = declareFrom(s, name, type, function);
                if (decl == nullptr) {
                    unread(from, "declarator");
                    return;
                }
                for (Decl* parameter : parameters)
                    if (parameter->name != 0) {
                        parameter->parent = decl;
                    }
                if (function) {
                    const int body = functionTail(decl, parameters);
                    if (body < 0) {
                        unread(from, "function definition");
                        return;
                    }
                    if (body > 0)
                        return;
                } else if (!variableTail(decl)) {
                    unread(from, "initializer");
                    return;
                }
            }
            if (accept(Punctuator::comma))
                continue;
            if (accept(Punctuator::semicolon))
                return;
            unread(from, isIdentifier() ? "a name after the declarator" : "declaration end");
            return;
        }
    }

    // Whether the declaration is a constructor, destructor, conversion function or deduction guide,
    // which have no type.
    bool constructorLike(const Specifiers& s) const
    {
        (void)s;
        return isIdentifier() || is(Punctuator::colonColon) || is(Punctuator::tilde) || isWord(Word::operator_) || is(Punctuator::leftParen);
    }

    // `auto [a, b] = e;` at namespace scope, from the `[` (or the `&` before it).
    bool structuredBinding(const Type* base, std::size_t from)
    {
        (void)base;
        if (!is(Punctuator::leftBracket))
            ++at;
        ++at;
        while (isIdentifier()) {
            declare(DeclKind::binding, peek().spelling, context(), at);
            ++at;
            skipAttributes();
            if (!accept(Punctuator::comma))
                break;
        }
        if (!accept(Punctuator::rightBracket)) {
            unread(from, "structured binding");
            return false;
        }
        if (bodies) {
            Node* holder = keep(node(NodeKind::initializers, at, at));
            if (!initializer(holder)) {
                unread(from, "initializer");
                return false;
            }
        } else if (accept(Punctuator::equal)) {
            if (!skipExpression(false)) {
                unread(from, "initializer");
                return false;
            }
        } else if (is(Punctuator::leftBrace) || is(Punctuator::leftParen)) {
            skipBalanced();
        }
        return true;
    }

    // The declaration a declarator makes, of the kind its context and type give it.
    Decl* declareFrom(const Specifiers& s, const DeclaratorName& name, const Type* type, bool function)
    {
        if (name.unknownScope) {
            // A function defined after a qualifier the index does not have (simpleDeclaration):
            // made in the scope it stands in so that its body is read, and entered nowhere, as no
            // lookup can find it, nor can it declare again what the index has. Its specifiers and
            // template parameters, which only lookup of it would use, are not given it.
            Decl* decl = declare(name.kind == DeclaratorName::Kind::destructor   ? DeclKind::destructor
                                 : name.kind == DeclaratorName::Kind::conversion ? DeclKind::conversion
                                                                                 : DeclKind::function,
                                 name.name, context(), name.token, false);
            decl->flags |= declUnknownScope;
            decl->type = type;
            return decl;
        }
        Decl* scope = name.qualified ? name.scope : context();
        if (scope == nullptr)
            return nullptr;
        const bool inClass = isRecord(scope->kind);
        DeclKind kind = DeclKind::variable;
        if (s.typedefSpecifier) {
            kind = DeclKind::typedef_;
        } else if (function) {
            switch (name.kind) {
            case DeclaratorName::Kind::destructor: kind = DeclKind::destructor; break;
            case DeclaratorName::Kind::conversion: kind = DeclKind::conversion; break;
            case DeclaratorName::Kind::identifier:
                kind = inClass && !(s.flags & declFriend) ? DeclKind::method : DeclKind::function;
                if (inClass && entityOf(scope)->name == name.name && !s.hasType())
                    kind = DeclKind::constructor;
                if (!inClass && !s.hasType() && !isC && type->inner != nullptr && (type->flags & functionTrailing) && !name.qualified)
                    kind = DeclKind::deductionGuide;
                break;
            default: kind = inClass && !(s.flags & declFriend) ? DeclKind::method : DeclKind::function; break;
            }
        } else if (inClass && !(s.flags & declStatic) && !name.qualified) {
            kind = DeclKind::field;
        }
        if ((kind == DeclKind::variable || kind == DeclKind::field) && (s.flags & declConstexpr))
            type = qualified(type, qualifierConst); // a constexpr object is const
        Decl* parent = scope;
        if ((s.flags & declFriend) && !name.qualified)
            parent = enclosingNamespace();
        // A declaration of something declared before: a function with the same parameters, a
        // variable, a typedef; members defined out of their class.
        Decl* previous = nullptr;
        const Index::Space space = kind == DeclKind::constructor || kind == DeclKind::deductionGuide ? Index::Space::constructor : Index::Space::ordinary;
        eachVisible(entityOf(parent), name.name, space, [&](Decl* other) {
            if (sameDeclaration(other, kind, type)) {
                previous = entityOf(other);
                return false;
            }
            return true;
        });
        Decl* decl = declare(kind, name.name, previous != nullptr ? previous->parent : entityOf(parent), name.token, previous == nullptr);
        link(decl, previous, entityOf(parent));
        decl->flags |= s.flags & ~(declFriendOnly);
        if ((s.flags & declFriend) && !name.qualified && previous == nullptr) {
            decl->flags |= declFriendOnly;
            if (isRecord(scope->kind))
                decl->target = entityOf(scope); // argument-dependent lookup finds it through this class
        }
        decl->type = type;
        if (name.arguments)
            decl->flags |= declSpecialization;
        if (knr)
            decl->flags |= declKnR;
        setAccess(decl);
        attachTemplate(decl);
        if (s.typedefSpecifier && s.tag != nullptr && s.tag->name == 0 && (s.tag->flags & declTypedefName) == 0) {
            s.tag->flags |= declTypedefName;
            s.tag->target = decl;
        }
        return decl;
    }

    // Whether other declares the same entity as a declaration of kind and type would.
    bool sameDeclaration(const Decl* other, DeclKind kind, const Type* type) const
    {
        if (isFunctionDecl(kind) != isFunctionDecl(other->kind))
            return false;
        if (isFunctionDecl(kind))
            return other->type != nullptr && sameParameters(other->type, type);
        return other->kind == kind;
    }

    // Whether two function types have the same parameter types and qualifiers.
    static bool sameParameters(const Type* a, const Type* b)
    {
        if (a->kind != TypeKind::function || b->kind != TypeKind::function || a->parameters.size() != b->parameters.size() ||
            a->qualifiers != b->qualifiers || (a->flags & (functionVariadic | functionLvalueQualified | functionRvalueQualified)) != (b->flags & (functionVariadic | functionLvalueQualified | functionRvalueQualified)))
            return false;
        for (std::size_t i = 0; i < a->parameters.size(); ++i)
            if (!sameType(a->parameters[i]->type, b->parameters[i]->type))
                return false;
        return true;
    }

    // Whether two types are the same, by structure, with typedefs and aliases looked through and
    // top-level qualifiers on parameters ignored as the language ignores them.
    static bool sameType(const Type* a, const Type* b, bool top = true)
    {
        a = canonical(a);
        b = canonical(b);
        if (a == b)
            return true;
        if (a == nullptr || b == nullptr || a->kind != b->kind)
            return false;
        if (!top && a->qualifiers != b->qualifiers)
            return false;
        switch (a->kind) {
        case TypeKind::builtin: return a->builtin == b->builtin && (a->flags & typeComplex) == (b->flags & typeComplex);
        case TypeKind::declared:
            if (entityOf(a->decl) != entityOf(b->decl) || a->arguments.size() != b->arguments.size())
                return false;
            for (std::size_t i = 0; i < a->arguments.size(); ++i) {
                const TemplateArgument& x = a->arguments[i];
                const TemplateArgument& y = b->arguments[i];
                if ((x.type == nullptr) != (y.type == nullptr))
                    return false;
                if (x.type != nullptr ? !sameType(x.type, y.type, false) : !std::ranges::equal(x.spellings, y.spellings))
                    return false;
            }
            return true;
        case TypeKind::parameter:  return a->decl->depth == b->decl->depth && a->decl->index == b->decl->index;
        case TypeKind::unresolved:
        case TypeKind::dependent:  return std::ranges::equal(a->names, b->names);
        case TypeKind::deduced:    return a->flags == b->flags && a->flags == 0;
        case TypeKind::array:      return a->extent == b->extent && sameType(a->inner, b->inner, false);
        case TypeKind::function:   return sameParameters(a, b) && sameType(a->inner, b->inner, false);
        case TypeKind::memberPointer:
            return sameType(a->owner, b->owner, false) && sameType(a->inner, b->inner, false);
        default: return sameType(a->inner, b->inner, false);
        }
    }

    // The type with typedefs and aliases looked through; qualifiers of the alias are kept.
    static const Type* canonical(const Type* type)
    {
        for (int hops = 0; type != nullptr && type->kind == TypeKind::declared && type->decl != nullptr && hops < 64; ++hops) {
            const Decl* decl = type->decl;
            if ((decl->kind != DeclKind::typedef_ && decl->kind != DeclKind::alias) || decl->type == nullptr || !decl->templateParameters.empty())
                return type;
            type = decl->type;
        }
        return type;
    }

    // What follows a function's declarator: `override`, `final`, `requires`, `= 0`, `= default`, `=
    // delete`, a body. Returns 1 for a definition (the declaration ends there), 0 for a declaration
    // that goes on, -1 when it cannot be read.
    int functionTail(Decl* decl, std::span<Decl* const> parameters)
    {
        for (;;) {
            if (isWord(Word::override_)) {
                decl->flags |= declOverride;
                ++at;
            } else if (isWord(Word::final_)) {
                decl->flags |= declFinal;
                ++at;
            } else if (isWord(Word::requires_)) {
                ++at;
                if (!constraint())
                    return -1;
            } else if (!skipAttributes()) {
                break;
            }
        }
        // The parameters of a K&R definition, which its declarations replace: the arena's array.
        // One not replaced yet is the identifier list's, made outside the index, so its id is 0,
        // which in the index is the global namespace's.
        const std::span<Decl*> list(const_cast<Decl**>(parameters.data()), parameters.size());
        if (isC && (decl->flags & declKnR) && !is(Punctuator::leftBrace) && !is(Punctuator::semicolon) && !is(Punctuator::comma)) {
            // The declarations of a K&R definition's parameters, before its body.
            while (!atEnd() && !is(Punctuator::leftBrace)) {
                Specifiers s;
                if (!specifiers(s, false))
                    return -1;
                const Type* base = typeOf(s);
                if (base == nullptr)
                    return -1;
                for (;;) {
                    DeclaratorName name;
                    const Type* type = declarator(base, Naming::named, name);
                    if (type == nullptr || name.kind != DeclaratorName::Kind::identifier)
                        return -1;
                    for (Decl*& parameter : list)
                        if (parameter->name == name.name && parameter->id == 0) {
                            parameter = declare(DeclKind::parameter, name.name, decl, name.token, false);
                            parameter->type = type;
                        }
                    if (!accept(Punctuator::comma))
                        break;
                }
                if (!accept(Punctuator::semicolon))
                    return -1;
            }
        }
        if (isC && (decl->flags & declKnR)) {
            for (std::size_t i = 0; i < list.size() && i < knrNames.size(); ++i)
                if (list[i]->id == 0) {
                    list[i] = declare(DeclKind::parameter, list[i]->name, decl, knrNames[i], false);
                    list[i]->type = builtinType(Builtin::i32);
                }
        }
        if (accept(Punctuator::equal)) {
            if (peek().literal == LiteralClass::zero && peek().kind == TokenKind::literal) {
                decl->flags |= declPure;
                ++at;
            } else if (isWord(Word::default_)) {
                decl->flags |= declDefaulted | declDefinition;
                ++at;
            } else if (isWord(Word::delete_)) {
                decl->flags |= declDeleted | declDefinition;
                ++at;
                if (is(Punctuator::leftParen))
                    skipBalanced();
            } else {
                return -1;
            }
            return 0;
        }
        if (bodies && (isWord(Word::try_) || is(Punctuator::colon) || is(Punctuator::leftBrace))) {
            if (skipsBody(decl)) {
                if (!skipFunctionBody())
                    return -1;
            } else if (inClassScope()) {
                deferred.push_back(Deferred{ Deferred::What::body, decl, parameters, at, index.arena.copy<Scope>(scopes) });
                if (!skipFunctionBody())
                    return -1;
            } else {
                body(decl, parameters);
            }
            decl->flags |= declDefinition;
            return 1;
        }
        if (isWord(Word::try_)) {
            ++at;
            if (is(Punctuator::colon) && !constructorInitializers())
                return -1;
            if (!is(Punctuator::leftBrace))
                return -1;
            skipBalanced();
            while (isWord(Word::catch_)) {
                ++at;
                skipBalanced();
                if (!is(Punctuator::leftBrace))
                    return -1;
                skipBalanced();
            }
            decl->flags |= declDefinition;
            return 1;
        }
        if (is(Punctuator::colon) && !constructorInitializers())
            return -1;
        if (is(Punctuator::leftBrace)) {
            skipBalanced();
            decl->flags |= declDefinition;
            return 1;
        }
        return 0;
    }

    // Whether the body of decl at the parser's place is passed over unread (`bodiesOutside`): its
    // file is outside the repository and not the unit's own, and decl's return type has no
    // placeholder (`auto`, `decltype(auto)`) that the body's returns decide.
    bool skipsBody(const Decl* decl)
    {
        if (outsideSession == nullptr)
            return false;
        for (const Type* type = decl->type; type != nullptr; type = type->inner)
            if (type->kind == TypeKind::deduced && type->flags != deducedDecltype)
                return false;
        const std::uint32_t file = sourceUnit->place(source[t[at].index]).file;
        if (file == sourceUnit->readings[0].file)
            return false;
        if (file >= outsideFiles.size())
            outsideFiles.resize(file + 1, 0);
        std::uint8_t& known = outsideFiles[file]; // 0 not yet asked, 1 inside, 2 outside
        if (known == 0) {
            // Its path alone: `SourceSession::text` built the file's table of lines for it, 3,678
            // allocations in 43 of `Ipopt`'s 390 units after the first 20 (2026-12-19).
            const std::string_view path = outsideSession->path(file);
            known = outsideSession->shown(path).size() != path.size() ? 1 : 2;
        }
        return known == 2;
    }

    // Passes a function's body at the parser's place: `try`, a constructor's initializers, braces.
    bool skipFunctionBody()
    {
        const bool tryBlock = isWord(Word::try_);
        if (tryBlock)
            ++at;
        if (is(Punctuator::colon) && !constructorInitializers())
            return false;
        if (!is(Punctuator::leftBrace))
            return false;
        skipBalanced();
        while (tryBlock && isWord(Word::catch_)) {
            ++at;
            skipBalanced();
            if (!is(Punctuator::leftBrace))
                return false;
            skipBalanced();
        }
        return true;
    }

    // Reads what was deferred to the end of the outermost class: member bodies and initializers, in
    // the scopes they stand in, the class now complete.
    void readDeferred()
    {
        if (readingDeferred)
            return;
        readingDeferred = true;
        const Mark resume = mark();
        const std::span<const Scope> saved = index.arena.copy<Scope>(scopes);
        for (std::size_t i = 0; i < deferred.size(); ++i) {
            Deferred item = deferred[i];
            at = item.from;
            scopes.assign(item.scopes.begin(), item.scopes.end());
            if (item.what == Deferred::What::body) {
                body(item.decl, item.parameters);
            } else {
                Node* holder = keep(node(NodeKind::initializers, at, at));
                initializer(holder, item.decl->type);
            }
        }
        deferred.clear();
        scopes.assign(saved.begin(), saved.end());
        // Back to the class's end; what the bodies wrote of their tokens stays.
        rewind(Mark{ resume.at, resume.splits, noteJournal.size() });
        readingDeferred = false;
    }

    // Passes `: member(args), base{args}...` up to the body's `{`.
    bool constructorInitializers()
    {
        ++at;
        while (!atEnd()) {
            if (is(Punctuator::leftBrace)) {
                const Tok& before = t[at - 1];
                if (identifier(before) || before.punctuator == Punctuator::greater || before.punctuator == Punctuator::greaterGreater) {
                    skipBalanced();
                    continue;
                }
                return true;
            }
            if (is(Punctuator::leftParen)) {
                skipBalanced();
                continue;
            }
            if (is(Punctuator::semicolon) || is(Punctuator::rightBrace))
                return false;
            ++at;
        }
        return false;
    }

    // What follows a variable's declarator: a bit-field's width, an initializer.
    bool variableTail(Decl* decl)
    {
        if (is(Punctuator::colon) && !is(Punctuator::colonColon)) {
            ++at;
            decl->flags |= declBitField;
            if (bodies ? keep(conditionalExpression()) == nullptr : !skipExpression(false))
                return false;
        }
        if (bodies && (is(Punctuator::equal) || is(Punctuator::leftBrace) || is(Punctuator::leftParen))) {
            decl->flags |= declHasDefault;
            if (inClassScope()) {
                // A default member initializer: read with the class complete.
                deferred.push_back(Deferred{ Deferred::What::initializer, decl, {}, at, index.arena.copy<Scope>(scopes) });
                if (accept(Punctuator::equal))
                    return skipExpression(false);
                skipBalanced();
                return true;
            }
            Node* holder = keep(node(NodeKind::initializers, at, at));
            return initializer(holder, decl->type) && (holder->child != nullptr || !is(Punctuator::equal));
        }
        if (accept(Punctuator::equal)) {
            decl->flags |= declHasDefault;
            return skipExpression(false);
        }
        if (is(Punctuator::leftBrace) || is(Punctuator::leftParen)) {
            decl->flags |= declHasDefault;
            skipBalanced();
        }
        return true;
    }

    // Calls each(decl) for the declarations of name in scope the unit sees, newest first, until it
    // returns false.
    template <class Each>
    void eachVisible(const Decl* scope, std::uint32_t name, Index::Space space, Each each) const
    {
        index.each(scope, name, space, [&](Decl* decl) {
            ++work; // each entry walked: a walk that grows with the unit reaches the limit
            return !visible(decl) || each(decl);
        });
    }

    // --- Pass 2: function bodies as statements and expressions ---

    // A body or an initializer of a class member, read when the outermost class around it is
    // complete (a member is visible in it however late it is declared). parameters: the function's.
    // from: its first token (`{`, `:`, `try`, or the initializer's first). scopes: the parser's
    // scopes where it stands.
    struct Deferred {
        enum class What : std::uint8_t { body,
                                         initializer } what;
        Decl* decl;
        std::span<Decl* const> parameters;
        std::size_t from;
        std::span<const Scope> scopes; // in the arena: a vector each was an allocation for each member
    };

    // A node of the tree: kind, the operator of an operator node, the unit's tokens it spans
    // (first..last), its main token (an operator, a name, a literal, a statement's keyword), its
    // children (child, then each one's next), and for a declaration the declaration.
    Node* node(NodeKind kind, std::size_t first, std::size_t token)
    {
        Node* made = index.arena.make<Node>();
        made->kind = kind;
        made->first = t[std::min(first, t.size() - 1)].index;
        made->token = t[std::min(token, t.size() - 1)].index;
        made->last = made->first;
        ++totals.nodes;
        return made;
    }

    // Ends node at the token before the parser's place.
    Node* finish(Node* made)
    {
        if (at > 0)
            made->last = t[at - 1].index;
        return made;
    }

    // The parser's index of the unit's token index (a node's first, last or token), which the
    // parser reads: t is in the unit's order, without the tokens of inactive arms.
    std::size_t place(std::uint32_t index) const
    {
        return static_cast<std::size_t>(std::ranges::lower_bound(t, index, {}, &Tok::index) - t.begin());
    }

    // The place after a list's last child, for a loop that adds one child after another: each in
    // constant time, where append walks the children before it.
    struct Tail {
        Node** link;
        explicit Tail(Node* parent)
            : link(&parent->child)
        {
            while (*link != nullptr)
                link = &(*link)->next;
        }
        void add(Node* child)
        {
            if (child == nullptr)
                return;
            *link = child;
            while (*link != nullptr)
                link = &(*link)->next;
        }
    };

    // Adds child after parent's children. Each child passed on the way is work, so that a loop
    // appending to a long list (which walks it each time) reaches the work limit; such a loop keeps
    // a Tail instead.
    void append(Node* parent, Node* child)
    {
        if (child == nullptr)
            return;
        Node** link = &parent->child;
        while (*link != nullptr) {
            link = &(*link)->next;
            ++work;
        }
        *link = child;
    }

    // Keeps a tree read outside a function's body (an initializer, an enumerator's value, a
    // bit-field's width, an array bound, a constraint), so that it is not lost, with the function
    // whose body it stands in, if any (a local enum's enumerator, a lambda's too): its calls'
    // caller.
    Node* keep(Node* made)
    {
        if (made != nullptr && bodies) {
            looseTrees.push_back(made);
            looseCallers.push_back(function);
        }
        return made;
    }

    // The note of the token at the parser's index i, to be written: its value before is kept, so
    // that a rewind undoes the write.
    Note& noteOf(std::size_t i)
    {
        const std::uint32_t token = t[std::min(i, t.size() - 1)].index;
        noteJournal.emplace_back(token, (*notes)[token]);
        return (*notes)[token];
    }

    void role(std::size_t i, Role made)
    {
        if (notes != nullptr && i + 1 < t.size())
            noteOf(i).role = made;
    }

    // Marks the tokens from..to (the parser's indices, to exclusive) with status.
    void mark(std::size_t from, std::size_t to, Status status)
    {
        for (std::size_t i = from; notes != nullptr && i < to && i + 1 < t.size(); ++i)
            noteOf(i).status = status;
    }

    // The name at the parser's index i is what lookup found: one entity, several, or none.
    void refer(std::size_t i, const Found& found)
    {
        if (notes == nullptr || i + 1 >= t.size())
            return;
        Note& note = noteOf(i);
        // The entity: a using-declaration's target, by its first declaration.
        note.decl = found.decl == nullptr ? nullptr : entityOf(found.decl->kind == DeclKind::using_ && found.decl->target != nullptr ? found.decl->target : found.decl);
        if (found.entities > 1) {
            note.ref = Ref::overloads;
            note.status = Status::ambiguous;
        } else if (found.decl != nullptr) {
            note.ref = Ref::declaration;
            if (note.status != Status::ambiguous && note.status != Status::fallback)
                note.status = Status::resolved;
        } else {
            note.ref = Ref::unknown;
            if (note.status != Status::ambiguous && note.status != Status::fallback)
                note.status = Status::unresolved;
        }
    }

    // The type of the value an entity is: a variable's, a parameter's, a field's, a function's.
    static const Type* entityType(const Decl* decl)
    {
        switch (decl->kind) {
        case DeclKind::variable:
        case DeclKind::local:
        case DeclKind::parameter:
        case DeclKind::field:
        case DeclKind::binding:
        case DeclKind::function:
        case DeclKind::method:    return decl->type;
        default:                  return nullptr;
        }
    }

    // The type with typedefs and references looked through.
    static const Type* withoutReference(const Type* type)
    {
        type = canonical(type);
        while (type != nullptr && (type->kind == TypeKind::lvalueReference || type->kind == TypeKind::rvalueReference))
            type = canonical(type->inner);
        return type;
    }

    // The type of `this` where the parser is: a pointer to the class of the function at hand (or of
    // the one a lambda stands in); null outside a member.
    const Type* thisType()
    {
        const Decl* owner = function;
        while (owner != nullptr && !isRecord(owner->kind))
            owner = owner->parent;
        if (owner == nullptr)
            return nullptr;
        Type* pointer = index.arena.make<Type>();
        pointer->kind = TypeKind::pointer;
        pointer->inner = typeOf(owner, {});
        return pointer;
    }

    // The type of an expression as far as the tables give it: a name's entity, `this`, a member, a
    // call of one function, a dereference or subscript of a pointer or array, a cast. Null where
    // they do not.
    const Type* expressionType(const Node* node)
    {
        if (node == nullptr || notes == nullptr)
            return nullptr;
        switch (node->kind) {
        case NodeKind::name: {
            const Note& note = (*notes)[node->token]; // a node's token is the unit's index, not the parser's
            return note.ref == Ref::declaration && note.decl != nullptr ? entityType(note.decl) : nullptr;
        }
        case NodeKind::parenthesised:  return expressionType(node->child);
        case NodeKind::thisExpression: return thisType();
        case NodeKind::member:
        case NodeKind::arrow:          return node->child != nullptr ? expressionType(node->child->next) : nullptr;
        case NodeKind::call:           {
            const Type* callee = withoutReference(expressionType(node->child));
            if (callee != nullptr && callee->kind == TypeKind::pointer)
                callee = canonical(callee->inner);
            return callee != nullptr && callee->kind == TypeKind::function ? callee->inner : nullptr;
        }
        case NodeKind::unary:
            if (node->role != Role::deref)
                return nullptr;
            [[fallthrough]];
        case NodeKind::subscript: {
            const Type* operand = withoutReference(expressionType(node->child));
            return operand != nullptr && (operand->kind == TypeKind::pointer || operand->kind == TypeKind::array) ? operand->inner : nullptr;
        }
        case NodeKind::cast:
        case NodeKind::functionalCast:
        case NodeKind::namedCast:      return node->type;
        default:                       return nullptr;
        }
    }

    // node through the parentheses around it.
    static const Node* unparenthesised(const Node* node)
    {
        while (node != nullptr && node->kind == NodeKind::parenthesised)
            node = node->child;
        return node;
    }

    // The unit's token of the name an expression is: an id-expression's, or the member's after `.`
    // or `->`; none32 for any other expression.
    static std::uint32_t nameOf(const Node* node)
    {
        if (node == nullptr)
            return none32;
        if (node->kind == NodeKind::name)
            return node->token;
        if ((node->kind == NodeKind::member || node->kind == NodeKind::arrow) && node->child != nullptr && node->child->next != nullptr)
            return node->child->next->token;
        return none32;
    }

    // Adds the Call of a call node of callsFile to calls, unless it is none, and the node and what
    // it goes through to callNodes, for its resolution (readCalls). caller: the function or lambda
    // whose body holds it, null for none.
    void addCall(const Node* call, const Decl* caller, std::vector<Call>& calls)
    {
        const Node* callee = call->child;
        if (callee == nullptr)
            return;
        const Node* named = unparenthesised(callee);
        if (named == nullptr || named->kind == NodeKind::lambda)
            return; // `[] { ... }()`: the closure's `operator()`
        Call made;
        made.token = nameOf(named) != none32 ? nameOf(named) : callee->first;
        const SourceToken& token = source[made.token];
        const std::uint32_t outer = outerInvocation(*sourceUnit, token);
        std::tie(made.file, made.offset) = programPlace(*sourceUnit, token, outer);
        if (made.file != callsFile)
            return;
        if (outer != 0)
            made.macro = sourceUnit->invocations[outer].macro;
        // What the call goes through, where clang's `Expr::getReferencedDeclOfCallee` looks:
        // through `*`, `&` and unary `+`, and to the right of `.*` and `->*`.
        const Node* through = named;
        while (through != nullptr) {
            if (through->kind == NodeKind::unary && (through->role == Role::deref || through->role == Role::addrof || through->role == Role::plus))
                through = unparenthesised(through->child);
            else if (through->kind == NodeKind::binary && (through->role == Role::memberPointer || through->role == Role::arrowPointer) && through->child != nullptr)
                through = unparenthesised(through->child->next);
            else
                break;
        }
        made.caller = caller;
        made.kind = CallKind::pointer;
        if (const std::uint32_t name = nameOf(through); name < notes->size()) {
            const Note& note = (*notes)[name];
            made.ref = note.ref;
            made.callee = note.decl;
            if (note.decl == nullptr || (note.ref != Ref::declaration && note.ref != Ref::overloads)) {
                // Not found: a member's name says a member function, as `implicit` does.
                made.kind = through->kind == NodeKind::member || through->kind == NodeKind::arrow || note.ref == Ref::implicit ? CallKind::member : CallKind::direct;
            } else {
                switch (note.decl->kind) {
                case DeclKind::function: made.kind = CallKind::direct; break;
                case DeclKind::method:   made.kind = (note.decl->flags & declStatic) ? CallKind::direct : CallKind::member; break;
                case DeclKind::templateParameter:
                    if (note.decl->flags & (declTypeParameter | declTemplateParameter))
                        return; // `T(x)`: a type's value
                    break;
                case DeclKind::variable:
                case DeclKind::local:
                case DeclKind::parameter:
                case DeclKind::field:
                case DeclKind::binding:
                    if (classOf(withoutReference(entityType(note.decl))) != nullptr)
                        return; // the object's `operator()`
                    break;
                default: return; // a type, a constructor, destructor or conversion
                }
            }
        }
        calls.push_back(made);
        callNodes.emplace_back(call, through);
    }

    // Whether a token of the unit's from first to last names a template parameter, or a variable,
    // parameter, field or binding whose type depends on one: what makes an expression dependent, as
    // far as the notes say. A function's type is left out: a function template's names its own
    // parameters, and calling one is not dependent for that.
    // Each call's tokens were scanned for it, and a call's tokens hold those of the calls inside it
    // and before it in a chain: `x.f().f()...` with x of a type the index does not have scanned
    // n(n+1)/2 tokens for n calls (`--all --facts` of 40,000 calls 1.8 s, of 80,000 5.8 s, the work
    // counted 0.5 a token; 80,000 in 0.85 s with the counts). The tokens' counts are made once a
    // unit, when a call first asks, as dependentBefore: the dependent tokens before each token from
    // the first token of the unit's calls to their last (readCalls), so that a range's is a
    // difference. A range outside them, which no call's is, is scanned.
    bool mentionsDependent(std::uint32_t first, std::uint32_t last) const
    {
        const auto dependent = [this](std::size_t i) {
            const Decl* decl = (*notes)[i].decl;
            return decl != nullptr && (decl->kind == DeclKind::templateParameter ||
                                       (decl->kind != DeclKind::function && decl->kind != DeclKind::method && dependsOnParameter(entityType(decl))));
        };
        const std::size_t end = std::min<std::size_t>(last + std::size_t{ 1 }, notes->size());
        if (first < dependentFrom || end > std::size_t{ dependentTo } + 1) {
            work += end > first ? end - first : 0;
            for (std::size_t i = first; i < end; ++i)
                if (dependent(i))
                    return true;
            return false;
        }
        if (dependentBefore.empty()) {
            const std::size_t to = std::min<std::size_t>(std::size_t{ dependentTo } + 1, notes->size());
            dependentBefore.resize(to - dependentFrom + 1);
            std::uint32_t count = 0;
            for (std::size_t i = dependentFrom; i < to; ++i) {
                dependentBefore[i - dependentFrom] = count;
                count += dependent(i) ? 1 : 0;
            }
            dependentBefore[to - dependentFrom] = count;
            work += to - dependentFrom;
        }
        return first < end && dependentBefore[end - dependentFrom] != dependentBefore[first - dependentFrom];
    }

    // Why lookup of a member in cls (a class the tables give) and its bases found nothing:
    // dependent when a base depends on a template parameter (the member may be one of its
    // specialization's), memberOfUnknownClass when the class was only declared in the unit or a
    // base is one the tables do not give, unknownName when the class and its bases are all known. A
    // base the tables do not give set one of the class's flags when it was read; past inClass's
    // depth the bases are not known.
    CallResolution memberNotFound(const Decl* cls) const
    {
        classesSeen.clear();
        classesSeen.push_back(cls);
        return memberNotFoundIn(cls, 0);
    }

    // memberNotFound's walk, each class once (classesSeen): a class seen before gave unknownName,
    // or the walk would have ended. Each class was walked again for each path to it, 2^d times for
    // inClass's lattice of d diamonds, uncounted as work (reasoned: its cost was not measured apart
    // from the lookup's, which walks the same classes first).
    CallResolution memberNotFoundIn(const Decl* cls, int depth) const
    {
        ++work;
        if (depth > 64 || !(cls->flags & declComplete) || (cls->flags & declUnreadBase))
            return CallResolution::memberOfUnknownClass;
        if (cls->flags & declDependentBase)
            return CallResolution::dependent;
        for (const Base& base : cls->bases) {
            const Decl* baseClass = classOf(base.type);
            if (baseClass != nullptr && !seenBefore(baseClass))
                if (const CallResolution why = memberNotFoundIn(baseClass, depth + 1); why != CallResolution::unknownName)
                    return why;
        }
        return CallResolution::unknownName;
    }

    // What the parser makes of a call (CallResolution), from made's kind and ref (addCall) and, for
    // one the parser did not resolve, the tokens and the member access through is. Each rule, in
    // order:
    // - pointer: through a variable, parameter or field whose type is `auto` or the like
    //   (`TypeKind::deduced`) is deducedType (a closure's `operator()`, perhaps, and no call of a
    //   pointer); one whose type depends on a template parameter is dependent; any other is
    //   pointer, its targets pointer flow's.
    // - `overloads:` is overloadSet: several functions, which overload resolution chooses among.
    // - one function, or a special member the language declares (`implicit`), is resolved; one
    //   with no body in the repository too, a leaf.
    // - a name lookup did not find: a direct call is dependent when a token of the call (callee or
    //   arguments: argument-dependent lookup waits for the arguments' types) mentions a template
    //   parameter (mentionsDependent), unknownName otherwise. A member is dependent when a token
    //   of the member access (object or qualifier) does; when the object's class is known, as
    //   memberNotFound says; when it is not, deducedType for an object whose type is `auto` or the
    //   like (through a pointer after `->`), memberOfUnknownClass for any other.
    CallResolution resolutionOf(const Node* call, const Node* through, const Call& made) const
    {
        if (made.kind == CallKind::pointer) {
            if (made.ref == Ref::declaration && made.callee != nullptr) {
                const Type* type = withoutReference(entityType(made.callee));
                if (type != nullptr && type->kind == TypeKind::deduced)
                    return CallResolution::deducedType;
                if (dependsOnParameter(type))
                    return CallResolution::dependent;
            }
            return CallResolution::pointer;
        }
        if (made.ref == Ref::overloads)
            return CallResolution::overloadSet;
        if (made.ref == Ref::declaration || made.ref == Ref::implicit)
            return CallResolution::resolved;
        if (through == nullptr || (through->kind != NodeKind::member && through->kind != NodeKind::arrow))
            return mentionsDependent(call->first, call->last) ? CallResolution::dependent : CallResolution::unknownName;
        if (mentionsDependent(through->first, through->last))
            return CallResolution::dependent;
        if (through->decl != nullptr)
            return memberNotFound(through->decl);
        const Type* type = through->type;
        if (through->kind == NodeKind::arrow && type != nullptr && type->kind == TypeKind::pointer)
            type = withoutReference(type->inner);
        return type != nullptr && type->kind == TypeKind::deduced ? CallResolution::deducedType : CallResolution::memberOfUnknownClass;
    }

    // The class whose member `object.` (arrow: `object->`) names, through a pointer or a class's
    // one `operator->`; null where the tables do not give it. type: the object's, references looked
    // through (expressionType), null for unknown.
    const Decl* memberClass(const Type* type, bool arrow)
    {
        if (type == nullptr)
            return nullptr;
        if (arrow) {
            if (type->kind == TypeKind::pointer || type->kind == TypeKind::array) {
                type = withoutReference(type->inner);
            } else if (const Decl* cls = classOf(type)) {
                Found found;
                inClass(cls, names.id("operator->"), false, found);
                if (found.entities != 1 || found.uncertain || entityType(found.decl) == nullptr || canonical(entityType(found.decl))->kind != TypeKind::function)
                    return nullptr;
                type = withoutReference(canonical(entityType(found.decl))->inner);
                if (type == nullptr || type->kind != TypeKind::pointer)
                    return nullptr;
                type = withoutReference(type->inner);
            } else {
                return nullptr;
            }
        }
        return classOf(type);
    }

    // The namespace a declaration stands in, through the classes around it, as its entity.
    static const Decl* namespaceAround(const Decl* decl)
    {
        for (decl = decl->parent; decl != nullptr; decl = decl->parent)
            if (decl->kind == DeclKind::namespace_)
                return entityOf(decl);
        return nullptr;
    }

    // Adds the classes and namespaces a value of type brings to argument-dependent lookup: a class,
    // its namespace, its bases' and its template arguments'; an enumeration's namespace; through
    // pointers, references and arrays ([basic.lookup.argdep]/3, the parts the tables give).
    void associate(const Type* type, Stretch<const Decl*>& out, int depth = 0) const
    {
        type = withoutReference(type);
        while (type != nullptr && (type->kind == TypeKind::pointer || type->kind == TypeKind::array))
            type = withoutReference(type->inner);
        if (type == nullptr || depth > 16 || type->kind != TypeKind::declared || type->decl == nullptr)
            return;
        const auto add = [&](const Decl* decl) {
            if (decl != nullptr && std::ranges::find(out.items(), decl) == out.items().end())
                out.push_back(decl);
        };
        if (type->decl->kind == DeclKind::enum_) {
            add(namespaceAround(entityOf(type->decl)));
            return;
        }
        const Decl* cls = classOf(type);
        if (cls == nullptr || std::ranges::find(out.items(), cls) != out.items().end())
            return;
        add(cls);
        add(namespaceAround(cls));
        for (const Base& base : cls->bases)
            associate(base.type, out, depth + 1);
        for (const TemplateArgument& argument : type->arguments)
            associate(argument.type, out, depth + 1);
    }

    // Whether argument-dependent lookup goes on from what ordinary lookup found for a call's name:
    // not when it found a class member, a function declared in a block, or no function.
    static bool argumentDependent(const Found& ordinary)
    {
        if (ordinary.decl == nullptr)
            return true;
        const Decl* decl = ordinary.decl->kind == DeclKind::using_ && ordinary.decl->target != nullptr ? ordinary.decl->target : ordinary.decl;
        return decl->kind == DeclKind::function && (decl->parent == nullptr || decl->parent->kind == DeclKind::namespace_);
    }

    // The functions named name a call finds: ordinary's, and those of the namespaces its arguments'
    // types are associated with, a friend declared only in its class when that class is associated.
    Found withArgumentDependent(std::uint32_t name, const Found& ordinary, std::span<const Type* const> types) const
    {
        Stretch<const Decl*> associated(associatedStack);
        for (const Type* type : types)
            associate(type, associated);
        const Stretch<Decl*> candidates(declStack);
        const auto add = [&](Decl* decl) {
            const Decl* entity = entityOf(decl->kind == DeclKind::using_ && decl->target != nullptr ? decl->target : decl);
            if (std::ranges::none_of(candidates.items(),
                                     [&](const Decl* other) { return entityOf(other->kind == DeclKind::using_ && other->target != nullptr ? other->target : other) == entity; }))
                declStack.push_back(decl);
        };
        if (ordinary.decl != nullptr)
            add(ordinary.decl);
        for (const Decl* scope : associated.items()) {
            if (scope->kind != DeclKind::namespace_)
                continue;
            eachVisible(scope, name, Index::Space::ordinary, [&](Decl* decl) {
                if (decl->kind != DeclKind::function || (decl->flags & declSpecialization))
                    return true;
                if ((decl->flags & declFriendOnly) && std::ranges::find(associated.items(), decl->target) == associated.items().end())
                    return true;
                add(decl);
                return true;
            });
        }
        if (ordinary.entities > 1)
            return ordinary; // several already: more cannot make one
        Found all;
        for (Decl* decl : candidates.items())
            note(all, decl);
        all.uncertain = ordinary.uncertain;
        return all;
    }

    // The member named at the parser's index nameAt of cls (null: a class the tables do not give):
    // what lookup in the class and its bases finds, nothing when one of them cannot be searched.
    void referToMember(std::size_t nameAt, const Decl* cls, std::uint32_t name)
    {
        Found found;
        if (cls != nullptr && (cls->flags & declComplete))
            inClass(cls, name, false, found);
        if (found.uncertain)
            found = Found{};
        if (cls != nullptr && found.decl == nullptr && !found.uncertain && names.text(name) == "operator=" && notes != nullptr) {
            Note& note = noteOf(nameAt);
            note.ref = Ref::implicit;
            note.decl = nullptr;
            note.status = Status::resolved;
            return;
        }
        refer(nameAt, found);
    }

    // The statement or expression from `from` could not be read: its tokens are kept flat, marked
    // fallback, counted by construct; the parser goes on after it (its `;`, or past its block).
    Node* fallback(std::size_t from, std::string_view construct)
    {
        at = std::max(at, from);
        const std::size_t failedAt = at;
        at = from;
        int depth = 0;
        while (!atEnd()) {
            const Punctuator p = t[at].punctuator;
            if (p == Punctuator::leftParen || p == Punctuator::leftBracket || p == Punctuator::leftBrace) {
                ++depth;
            } else if (p == Punctuator::rightParen || p == Punctuator::rightBracket || p == Punctuator::rightBrace) {
                if (depth == 0)
                    break;
                --depth;
                if (depth == 0 && p == Punctuator::rightBrace && at >= failedAt) {
                    ++at;
                    break;
                }
            } else if (p == Punctuator::semicolon && depth == 0) {
                ++at;
                break;
            }
            ++at;
        }
        if (at == from && !atEnd())
            ++at;
        mark(from, at, Status::fallback);
        const SourceToken& place = sourceOf(from);
        totals.fallbacks.push_back(Unread{ construct, place.file, place.offset });
        Node* made = node(NodeKind::fallback, from, from);
        return finish(made);
    }

    // --- Locals ---

    void openScope() { localScopes.push_back(locals.size()); }
    void closeScope()
    {
        locals.resize(localScopes.back());
        localScopes.pop_back();
    }

    // A local declaration of the body at hand: a local, a parameter, a binding, a label.
    Decl* local(DeclKind kind, std::uint32_t name, std::size_t token)
    {
        Decl* decl = declare(kind, name, function, token, false);
        decl->parent = function;
        if (kind != DeclKind::label)
            locals.push_back(decl);
        else
            labels.push_back(decl);
        return decl;
    }

    // The names of labels in `goto`s of owner (a function, a lambda's closure) refer to its labels,
    // which may stand after them: they are resolved when its body ends.
    void resolveLabels(const Decl* owner)
    {
        std::erase_if(labelUses, [&](const std::pair<std::size_t, const Decl*>& use) {
            if (use.second != owner)
                return false;
            Found found;
            for (Decl* label : labels)
                if (label->parent == owner && label->name == t[use.first].spelling)
                    note(found, label);
            refer(use.first, found);
            return true;
        });
        std::erase_if(labels, [&](const Decl* label) { return label->parent == owner; });
    }

    // Lookup from inside a body: the locals in scope, innermost first, then what `lookup` finds.
    Found lookupName(std::uint32_t name) const
    {
        for (std::size_t i = locals.size(); i-- > localsFloor;)
            if (locals[i]->name == name) {
                Found found;
                note(found, locals[i]);
                return found;
            }
        return lookup(name);
    }

    // --- Bodies ---

    // Reads a function's body at the parser's place (`{`, `try`, or `:` of a constructor's
    // initializers): its parameters are in scope, and in a member's, the class and the namespaces
    // around it.
    void body(Decl* decl, std::span<Decl* const> parameters)
    {
        Decl* outerFunction = function;
        // The locals of a body around this one (a local class's member's) are not this body's: they
        // stay below the floor, out of its lookups, until it ends.
        const std::size_t outerFloor = std::exchange(localsFloor, locals.size());
        const std::size_t scopeCount = scopes.size();
        // A member defined out of its class: the class and the namespaces around it are searched
        // before the scopes the definition stands in, outermost first.
        if (Decl* owner = decl->parent; owner != nullptr && isRecord(owner->kind) && context() != owner) {
            std::size_t around = 0;
            for (const Decl* at = owner->parent; at != nullptr; at = at->parent)
                ++around;
            scopes.resize(scopes.size() + around);
            std::size_t i = scopes.size();
            for (Decl* at = owner->parent; at != nullptr; at = at->parent)
                scopes[--i] = Scope{ isRecord(at->kind) ? ScopeKind::class_ : ScopeKind::namespace_, entityOf(at), {}, 0 };
            scopes.push_back(Scope{ ScopeKind::class_, entityOf(owner), {}, 0 });
        }
        // The body's block: what is declared in it is the function's (localDeclaration).
        scopes.push_back(Scope{ ScopeKind::block, decl, {}, 0 });
        function = decl;
        openScope();
        for (Decl* parameter : parameters)
            if (parameter->name != 0)
                locals.push_back(parameter);
        Function made{ decl, t[at].index, 0, nullptr };
        Node* root = node(NodeKind::function, at, at);
        if (isWord(Word::try_)) {
            const std::size_t tryAt = at;
            ++at;
            Node* tryNode = node(NodeKind::tryStatement, tryAt, tryAt);
            if (is(Punctuator::colon))
                append(tryNode, constructorInitializerList());
            append(tryNode, compound());
            while (isWord(Word::catch_))
                append(tryNode, handler());
            append(root, finish(tryNode));
        } else {
            if (is(Punctuator::colon))
                append(root, constructorInitializerList());
            append(root, compound());
        }
        made.body = finish(root);
        made.last = root->last;
        resolveLabels(decl);
        functions->push_back(made);
        ++totals.functions;
        closeScope();
        function = outerFunction;
        localsFloor = outerFloor;
        scopes.resize(scopeCount);
    }

    // `: member(arguments), Base{arguments}, ...` before a constructor's body.
    Node* constructorInitializerList()
    {
        Node* list = node(NodeKind::initializers, at, at);
        Tail items(list);
        role(at, Role::constructorInitializer);
        ++at;
        for (;;) {
            const std::size_t from = at;
            NameRead read;
            if (!qualifiedName(read, true)) {
                items.add(fallback(from, "constructor initializer"));
                return finish(list);
            }
            Node* member = node(NodeKind::memberInitializer, from, read.last);
            if (is(Punctuator::leftParen))
                append(member, arguments(NodeKind::arguments));
            else if (is(Punctuator::leftBrace))
                append(member, bracedList());
            else {
                items.add(fallback(from, "constructor initializer"));
                return finish(list);
            }
            accept(Punctuator::ellipsis);
            items.add(finish(member));
            if (!accept(Punctuator::comma))
                break;
        }
        return finish(list);
    }

    // `catch (declaration) { ... }`.
    Node* handler()
    {
        const std::size_t from = at;
        ++at;
        Node* made = node(NodeKind::catchClause, from, from);
        if (!accept(Punctuator::leftParen))
            return fallback(from, "catch");
        openScope();
        if (accept(Punctuator::ellipsis)) {
        } else {
            Specifiers s;
            if (!specifiers(s, false) || s.conflict || typeOf(s) == nullptr) {
                closeScope();
                return fallback(from, "catch");
            }
            DeclaratorName name;
            const Type* type = declarator(typeOf(s), Naming::either, name);
            if (type == nullptr) {
                closeScope();
                return fallback(from, "catch");
            }
            if (name.kind == DeclaratorName::Kind::identifier) {
                Decl* decl = local(DeclKind::local, name.name, name.token);
                decl->type = type;
                made->decl = decl;
            }
        }
        if (!accept(Punctuator::rightParen)) {
            closeScope();
            return fallback(from, "catch");
        }
        append(made, compound());
        closeScope();
        return finish(made);
    }

    // `{ statements }`.
    Node* compound()
    {
        const std::size_t from = at;
        if (!is(Punctuator::leftBrace))
            return fallback(from, "compound statement");
        ++at;
        Node* made = node(NodeKind::compound, from, from);
        Tail statements(made);
        openScope();
        while (!atEnd() && !is(Punctuator::rightBrace))
            statements.add(statement());
        closeScope();
        accept(Punctuator::rightBrace);
        return finish(made);
    }

    // A statement whose own scope ends with it (the body of an `if`, a loop).
    Node* scopedStatement()
    {
        openScope();
        Node* made = statement();
        closeScope();
        return made;
    }

    Node* statement()
    {
        if (overLimit())
            return finish(node(NodeKind::fallback, at, at));
        const Nest nest(*this);
        if (nest.over)
            return fallback(at, "nesting deeper than the parser's limit");
        // A statement's `[[...]]` attributes are no part of it, as clang's ranges have it; what
        // skipAttributes passes after them (`alignas`, `__declspec`) is a declaration's own.
        while (is(Punctuator::leftBracket) && is(Punctuator::leftBracket, 1))
            skipBalanced();
        const std::size_t from = at;
        const bool attributes = skipAttributes();
        ++totals.statements;
        if (is(Punctuator::leftBrace))
            return compound();
        if (accept(Punctuator::semicolon))
            return finish(node(NodeKind::nullStatement, from, from));
        switch (peek().word) {
        case Word::if_:      return ifStatement(from);
        case Word::switch_:  return switchStatement(from);
        case Word::while_:   return whileStatement(from);
        case Word::do_:      return doStatement(from);
        case Word::for_:     return forStatement(from);
        case Word::return_:
        case Word::coReturn: {
            const std::size_t keyword = at;
            ++at;
            Node* made = node(NodeKind::returnStatement, from, keyword);
            if (!is(Punctuator::semicolon)) {
                Node* value = is(Punctuator::leftBrace) ? bracedList() : expression();
                if (value == nullptr)
                    return fallback(from, "return");
                append(made, value);
            }
            if (!accept(Punctuator::semicolon))
                return fallback(from, "return");
            return finish(made);
        }
        case Word::break_:
        case Word::continue_: {
            Node* made = node(isWord(Word::break_) ? NodeKind::breakStatement : NodeKind::continueStatement, from, at);
            ++at;
            if (!accept(Punctuator::semicolon))
                return fallback(from, "break or continue");
            return finish(made);
        }
        case Word::goto_: {
            Node* made = node(NodeKind::gotoStatement, from, at);
            ++at;
            if (!isIdentifier())
                return fallback(from, "goto");
            labelUses.emplace_back(at, function);
            ++at;
            if (!accept(Punctuator::semicolon))
                return fallback(from, "goto");
            return finish(made);
        }
        case Word::try_: {
            Node* made = node(NodeKind::tryStatement, from, at);
            ++at;
            append(made, compound());
            if (!isWord(Word::catch_))
                return fallback(from, "try");
            while (isWord(Word::catch_))
                append(made, handler());
            return finish(made);
        }
        case Word::case_: {
            Node* made = node(NodeKind::caseLabel, from, at);
            ++at;
            Node* value = conditionalExpression();
            if (value == nullptr)
                return fallback(from, "case");
            append(made, value);
            if (accept(Punctuator::ellipsis)) { // a GNU case range
                append(made, conditionalExpression());
            }
            if (!is(Punctuator::colon))
                return fallback(from, "case");
            role(at, Role::labelColon);
            ++at;
            if (!is(Punctuator::rightBrace))
                append(made, statement());
            return finish(made);
        }
        case Word::default_:
            if (is(Punctuator::colon, 1)) {
                Node* made = node(NodeKind::defaultLabel, from, at);
                role(at + 1, Role::labelColon);
                at += 2;
                if (!is(Punctuator::rightBrace))
                    append(made, statement());
                return finish(made);
            }
            break;
        case Word::staticAssert: {
            Node* made = node(NodeKind::staticAssert, from, at);
            ++at;
            if (!accept(Punctuator::leftParen))
                return fallback(from, "static_assert");
            append(made, assignmentExpression());
            if (accept(Punctuator::comma)) {
                if (peek().kind == TokenKind::literal)
                    ++at;
                else
                    append(made, assignmentExpression());
            }
            if (!accept(Punctuator::rightParen) || !accept(Punctuator::semicolon))
                return fallback(from, "static_assert");
            if (function != nullptr)
                made->kind = NodeKind::declarationStatement; // a declaration in a block
            return finish(made);
        }
        case Word::asm_:
        case Word::gnuAsm:
        case Word::gnuAsmUnderscore: {
            Node* made = node(NodeKind::asmStatement, from, at);
            ++at;
            while (isWord(Word::volatile_) || isWord(Word::gnuVolatile) || isWord(Word::inline_) || isWord(Word::goto_))
                ++at;
            if (!is(Punctuator::leftParen))
                return fallback(from, "asm");
            skipBalanced();
            if (!accept(Punctuator::semicolon))
                return fallback(from, "asm");
            return finish(made);
        }
        default: break;
        }
        // A label: `name:`.
        if (isIdentifier() && is(Punctuator::colon, 1)) {
            Node* made = node(NodeKind::label, from, at);
            local(DeclKind::label, peek().spelling, at);
            role(at + 1, Role::labelColon);
            at += 2;
            if (!is(Punctuator::rightBrace))
                append(made, statement());
            return finish(made);
        }
        (void)attributes;
        return declarationOrExpression(from);
    }

    // A statement that may be a declaration or an expression: a declaration when it can only be
    // one, an expression when it can only be one; when the index cannot tell (a name it does not
    // have first: `T * x;`, `T(x);`), neither reading is taken, and the tokens are marked
    // ambiguous.
    Node* declarationOrExpression(std::size_t from)
    {
        switch (statementReading()) {
        case Reading::declaration: return localDeclaration(from, true);
        case Reading::expression:  {
            Node* made = node(NodeKind::expressionStatement, from, from);
            Node* value = expression();
            if (value == nullptr || !accept(Punctuator::semicolon))
                return fallback(from, "expression");
            append(made, value);
            return finish(made);
        }
        case Reading::ambiguous: break;
        }
        Node* made = fallback(from, "declaration or expression: a name the index does not have");
        made->kind = NodeKind::ambiguous;
        mark(from, at, Status::ambiguous);
        totals.fallbacks.pop_back();
        ++totals.ambiguousStatements;
        return made;
    }

    enum class Reading : std::uint8_t { declaration,
                                        expression,
                                        ambiguous };

    // How the statement at the parser's place reads ([stmt.ambig]: what can be a declaration is
    // one).
    Reading statementReading()
    {
        switch (peek().word) {
        case Word::none:
        case Word::final_:
        case Word::override_:
        case Word::module_:
        case Word::import_:         break;
        case Word::this_:
        case Word::sizeof_:
        case Word::alignof_:
        case Word::new_:
        case Word::delete_:
        case Word::throw_:
        case Word::true_:
        case Word::false_:
        case Word::nullptr_:
        case Word::staticCast:
        case Word::dynamicCast:
        case Word::constCast:
        case Word::reinterpretCast:
        case Word::typeid_:
        case Word::coAwait:
        case Word::coYield:
        case Word::requires_:
        case Word::operator_:
        case Word::generic:         return Reading::expression;
        case Word::using_:
        case Word::typedef_:
        case Word::static_:
        case Word::extern_:
        case Word::register_:
        case Word::threadLocal:
        case Word::thread:
        case Word::constexpr_:
        case Word::consteval_:
        case Word::constinit_:
        case Word::inline_:
        case Word::class_:
        case Word::struct_:
        case Word::union_:
        case Word::enum_:
        case Word::const_:
        case Word::volatile_:
        case Word::auto_:
        case Word::friend_:
        case Word::alignas_:
        case Word::template_:
        case Word::namespace_:      return Reading::declaration;
        default:
            if (startsType())
                return functionalCastAhead() ? Reading::expression : Reading::declaration;
            return Reading::expression;
        }
        if (!isIdentifier() && !is(Punctuator::colonColon))
            return Reading::expression;
        // A name, maybe qualified: what lookup finds decides.
        const Mark start = mark();
        NameRead read;
        const bool named = qualifiedNameIn(read);
        const std::size_t after = at;
        rewind(start);
        if (!named || t[after].word == Word::operator_ || t[after].punctuator == Punctuator::tilde)
            return Reading::expression;
        const Found& found = read.found;
        if (found.decl != nullptr && !read.dependent && !read.unknown) {
            if (!found.types)
                return Reading::expression;
            if (found.values)
                return declarationShapeAhead(after) == Reading::declaration ? Reading::declaration : Reading::ambiguous;
            // A type: a declaration unless it cannot be one (`T(a)->m = 7;`, `T(x).f();`).
            return declarationShapeAhead(after) == Reading::expression ? Reading::expression : Reading::declaration;
        }
        // A name ordinary lookup does not find, before arguments whose types (names alone, here)
        // make argument-dependent lookup find a function of that name: a call.
        if (found.decl == nullptr && read.first == read.last && !read.dependent && t[after].punctuator == Punctuator::leftParen) {
            Stretch<const Type*> types(typeStack);
            const std::size_t close = closing(after);
            for (std::size_t i = after + 1; i < close; ++i) {
                const bool alone = identifier(t[i]) && (t[i - 1].punctuator == Punctuator::leftParen || t[i - 1].punctuator == Punctuator::comma) &&
                                   (t[i + 1].punctuator == Punctuator::rightParen || t[i + 1].punctuator == Punctuator::comma);
                if (alone && i > after) {
                    const Found argument = lookupName(t[i].spelling);
                    if (argument.decl != nullptr && argument.entities == 1)
                        types.push_back(entityType(argument.decl));
                }
            }
            if (!types.empty() && withArgumentDependent(t[read.last].spelling, found, types.items()).decl != nullptr)
                return Reading::expression;
        }
        // A name the index does not have, or one in a dependent or unknown scope.
        return declarationShapeAhead(after);
    }

    // qualifiedName, with a body's locals first for an unqualified name.
    bool qualifiedNameIn(NameRead& read)
    {
        if (isIdentifier() && !is(Punctuator::colonColon, 1) && !is(Punctuator::less, 1)) {
            read = NameRead();
            read.first = read.last = at;
            read.found = lookupName(peek().spelling);
            ++at;
            return true;
        }
        if (isIdentifier() && !is(Punctuator::colonColon, 1)) {
            for (std::size_t i = locals.size(); i-- > localsFloor;)
                if (locals[i]->name == peek().spelling) {
                    read = NameRead();
                    read.first = read.last = at;
                    note(read.found, locals[i]);
                    ++at;
                    return true;
                }
        }
        return qualifiedName(read, false);
    }

    // After a name that may be a type, at `after`: declaration when only a declarator can follow
    // (another name, `const`), expression when only an expression can (`(`...`)` then `.`, `->`,
    // `=`, an operator; `=`, `.`, `->`, `++` right after the name), ambiguous when both can (`T *
    // x;`, `T & x;`, `T(x);`).
    Reading declarationShapeAhead(std::size_t after) const
    {
        const Tok& next = t[std::min(after, t.size() - 1)];
        if (identifier(next))
            return Reading::declaration;
        switch (next.word) {
        case Word::const_:
        case Word::volatile_:
        case Word::restrict:
        case Word::gnuRestrict:
        case Word::msRestrict:
        case Word::cdecl:
        case Word::stdcall:
        case Word::fastcall:
        case Word::vectorcall:
        case Word::thiscall:
        case Word::attribute:
        case Word::declspec:
        case Word::operator_:   return Reading::declaration;
        default:                break;
        }
        switch (next.punctuator) {
        case Punctuator::star:
        case Punctuator::amp:
        case Punctuator::ampAmp: {
            // `T * x;`: a declaration of x or a product; `T * x =`, `T * x[`, `T * const` only a
            // declaration; `T * 2`, `T * (` only an expression.
            std::size_t i = after;
            while (t[i].punctuator == Punctuator::star || t[i].punctuator == Punctuator::amp || t[i].punctuator == Punctuator::ampAmp ||
                   t[i].word == Word::const_ || t[i].word == Word::volatile_)
                ++i;
            if (t[i - 1].word == Word::const_ || t[i - 1].word == Word::volatile_)
                return Reading::declaration;
            if (!identifier(t[i]))
                return Reading::expression;
            const Punctuator end = t[i + 1].punctuator;
            if (end == Punctuator::leftBracket || end == Punctuator::leftBrace || end == Punctuator::colon)
                return Reading::declaration;
            if (end == Punctuator::semicolon || end == Punctuator::equal || end == Punctuator::comma || end == Punctuator::leftParen)
                return Reading::ambiguous;
            return Reading::expression;
        }
        case Punctuator::leftParen: {
            // `T(x);`, `T(*p)[2];`: a declarator in parentheses or a call.
            const std::size_t close = closing(after);
            const Punctuator end = t[close + 1].punctuator;
            if (end == Punctuator::semicolon || end == Punctuator::leftBracket || end == Punctuator::equal || end == Punctuator::comma ||
                end == Punctuator::leftParen || end == Punctuator::leftBrace) {
                // The inside: a declarator (`x`, `*p`, `&r`) or not.
                std::size_t i = after + 1;
                while (t[i].punctuator == Punctuator::star || t[i].punctuator == Punctuator::amp || t[i].punctuator == Punctuator::ampAmp)
                    ++i;
                if (identifier(t[i]) && (i + 1 == close || t[i + 1].punctuator == Punctuator::leftBracket || t[i + 1].punctuator == Punctuator::leftParen))
                    return Reading::ambiguous;
            }
            return Reading::expression;
        }
        case Punctuator::less:
            // `T<...> x`: a template-id the index does not know of, or a comparison.
            return Reading::ambiguous;
        case Punctuator::leftBracket:
            // `T [` cannot start a declaration; `T[...]` is a subscript.
            return Reading::expression;
        default: return Reading::expression;
        }
    }

    // Whether the type at the parser's place is the start of a functional cast or a temporary
    // (`int(x)`, `T{1}.f()`, `T(a)->m`): a type keyword or name, then parentheses or braces that
    // something only an expression has follows.
    bool functionalCastAhead() const
    {
        std::size_t i = at;
        while (i + 1 < t.size() && (t[i].kind == TokenKind::keyword || identifier(t[i]) || t[i].punctuator == Punctuator::colonColon) &&
               t[i].punctuator != Punctuator::leftParen)
            ++i;
        if (t[i].punctuator == Punctuator::less) {
            const std::size_t end = angleEnd(i);
            if (end == none32)
                return false;
            i = end;
        }
        if (t[i].punctuator != Punctuator::leftParen && t[i].punctuator != Punctuator::leftBrace)
            return false;
        const std::size_t close = closing(i);
        switch (t[close + 1].punctuator) {
        case Punctuator::dot:
        case Punctuator::arrow:
        case Punctuator::leftBracket:
        case Punctuator::plusPlus:
        case Punctuator::minusMinus:
        case Punctuator::plus:
        case Punctuator::minus:
        case Punctuator::slash:
        case Punctuator::percent:
        case Punctuator::equalEqual:
        case Punctuator::exclaimEqual:
        case Punctuator::question:
        case Punctuator::ampAmp:
        case Punctuator::pipePipe:     return true;
        case Punctuator::semicolon:
            // `int(x);` declares x; `T{1};` is a temporary.
            return t[i].punctuator == Punctuator::leftBrace;
        default: return false;
        }
    }

    // A declaration in a body: specifiers and declarators, each declared as a local, with its
    // initializer read. statement: it ends with `;` (else a condition's or a range-for's).
    Node* localDeclaration(std::size_t from, bool statement, NodeKind kind = NodeKind::declarationStatement)
    {
        if (isWord(Word::using_) || isWord(Word::typedef_) || isWord(Word::namespace_) || isWord(Word::template_) || isWord(Word::staticAssert) ||
            ((isWord(Word::class_) || isWord(Word::struct_) || isWord(Word::union_) || isWord(Word::enum_)) && !typeUseAhead())) {
            // A using-directive or -declaration, an alias, a local class or enum: read as a
            // declaration in the body's block (see body), the function its parent, and its names,
            // a plain enum's enumerators too (not an `enum class`'s), entered as locals where they
            // are found. Read as one of the class or namespace around, it was entered there:
            // MSVC's `queue::swap() {
            // using _STD swap; ... }` made std::swap a member of queue, so `q.swap(r)` found it. A
            // statement outside any function (a GNU statement expression at namespace scope) has
            // no block: its declarations are the scope's around.
            Node* made = node(NodeKind::declarationStatement, from, from);
            const std::size_t count = declared->size();
            const Decl* owner = context();
            if (isWord(Word::using_) && isWord(Word::namespace_, 1)) {
                usingDeclaration(from);
            } else {
                declaration();
            }
            for (std::size_t i = count; i < declared->size(); ++i) {
                Decl* decl = (*declared)[i];
                const bool enumerator = decl->kind == DeclKind::enumerator && !(decl->parent->flags & declScoped) && decl->parent->parent == owner;
                if (decl->name != 0 && (decl->parent == owner || enumerator))
                    locals.push_back(decl);
            }
            return finish(made);
        }
        Specifiers s;
        if (!specifiers(s, false) || s.conflict)
            return fallback(from, "local declaration");
        const Type* base = typeOf(s);
        if (base == nullptr)
            return fallback(from, "local declaration");
        Node* made = node(kind, from, from);
        for (;;) {
            if (is(Punctuator::leftBracket) || ((is(Punctuator::amp) || is(Punctuator::ampAmp)) && is(Punctuator::leftBracket, 1))) {
                // `auto [a, b] = e;`
                if (!is(Punctuator::leftBracket))
                    ++at;
                role(at, Role::structuredBinding);
                ++at;
                while (isIdentifier()) {
                    local(DeclKind::binding, peek().spelling, at);
                    ++at;
                    skipAttributes();
                    if (!accept(Punctuator::comma))
                        break;
                }
                if (!accept(Punctuator::rightBracket))
                    return fallback(from, "structured binding");
                if (!initializer(made))
                    return fallback(from, "initializer");
            } else {
                DeclaratorName name;
                std::span<Decl* const> parameters;
                const Type* type = declarator(base, Naming::named, name, &parameters);
                if (type == nullptr || name.kind != DeclaratorName::Kind::identifier)
                    return fallback(from, "local declaration");
                if (type->kind == TypeKind::function && !s.typedefSpecifier) {
                    // A function declared in a block: a declaration of the namespace around.
                    Decl* decl = declare(DeclKind::function, name.name, enclosingNamespace(), name.token, false);
                    decl->type = type;
                    locals.push_back(decl);
                } else {
                    Decl* decl = local(s.typedefSpecifier ? DeclKind::typedef_ : DeclKind::local, name.name, name.token);
                    decl->flags |= s.flags;
                    decl->type = (s.flags & declConstexpr) ? qualified(type, qualifierConst) : type;
                    if (made->decl == nullptr)
                        made->decl = decl;
                    if (!statement && is(Punctuator::colon))
                        return finish(made); // a range-for's declaration
                    if (!initializer(made, decl->type))
                        return fallback(from, "initializer");
                }
            }
            if (accept(Punctuator::comma))
                continue;
            if (!statement)
                return finish(made);
            if (accept(Punctuator::semicolon))
                return finish(made);
            return fallback(from, "local declaration");
        }
    }

    // Whether `class S x;`-like: a class key naming a type that a declarator follows, not a class
    // definition or a forward declaration.
    bool typeUseAhead() const
    {
        std::size_t i = at + 1;
        while (t[i].kind == TokenKind::keyword && t[i].word != Word::none && i < at + 3)
            ++i;
        if (!identifier(t[i]) && t[i].punctuator != Punctuator::colonColon)
            return false;
        while (identifier(t[i]) || t[i].punctuator == Punctuator::colonColon)
            ++i;
        return t[i].punctuator != Punctuator::leftBrace && t[i].punctuator != Punctuator::colon && t[i].punctuator != Punctuator::semicolon;
    }

    // An initializer after a local's declarator, if any: `= e`, `= {...}`, `{...}`, `(...)`. type:
    // the type of what is initialized, null where it is not known.
    bool initializer(Node* parent, const Type* type = nullptr)
    {
        if (is(Punctuator::equal)) {
            role(at, Role::initializer);
            ++at;
            Node* value = is(Punctuator::leftBrace) ? bracedList(type) : assignmentExpression();
            if (value == nullptr)
                return false;
            append(parent, value);
            return true;
        }
        if (is(Punctuator::leftBrace)) {
            append(parent, bracedList(type));
            return true;
        }
        if (is(Punctuator::leftParen)) {
            append(parent, arguments(NodeKind::arguments));
            return true;
        }
        return true;
    }

    // `if [constexpr|consteval|!consteval] (init; condition) statement [else statement]`.
    Node* ifStatement(std::size_t from)
    {
        Node* made = node(NodeKind::ifStatement, from, at);
        ++at;
        if (isWord(Word::constexpr_))
            ++at;
        if (is(Punctuator::exclaim) && isWord(Word::consteval_, 1))
            ++at;
        openScope();
        if (isWord(Word::consteval_)) {
            ++at;
            append(made, compound());
        } else {
            if (!accept(Punctuator::leftParen)) {
                closeScope();
                return fallback(from, "if");
            }
            if (!condition(made, true)) {
                closeScope();
                return fallback(from, "if");
            }
            append(made, scopedStatement());
        }
        if (isWord(Word::else_)) {
            ++at;
            append(made, scopedStatement());
        }
        closeScope();
        return finish(made);
    }

    // `init-statement; condition )` or `condition )` of an if or switch, the `(` read. Appends the
    // init statement and the condition (an expression or a declaration with its initializer).
    bool condition(Node* parent, bool allowInit)
    {
        // An init-statement ends at a `;` before the closing `)`.
        const std::size_t close = closing(at - 1);
        bool init = false;
        int depth = 0;
        for (std::size_t i = at; allowInit && i < close; ++i) {
            const Punctuator p = t[i].punctuator;
            if (p == Punctuator::leftParen || p == Punctuator::leftBracket || p == Punctuator::leftBrace)
                ++depth;
            else if (p == Punctuator::rightParen || p == Punctuator::rightBracket || p == Punctuator::rightBrace)
                --depth;
            else if (p == Punctuator::semicolon && depth == 0)
                init = true;
        }
        if (init) {
            const std::size_t from = at;
            Node* first = statement();
            if (first == nullptr || first->kind == NodeKind::fallback || at > close)
                return (void)from, false;
            append(parent, first);
        }
        Node* value = conditionExpression();
        if (value == nullptr || !accept(Punctuator::rightParen))
            return false;
        append(parent, value);
        return true;
    }

    // A condition: a declaration with its initializer (`auto x = f()`), or an expression.
    Node* conditionExpression()
    {
        const std::size_t from = at;
        const Reading reading = statementReading();
        if (reading == Reading::declaration) {
            Node* made = localDeclaration(from, false, NodeKind::conditionDeclaration);
            return made->kind == NodeKind::fallback ? nullptr : made;
        }
        if (reading == Reading::ambiguous) {
            // `if (T * x = f())`: only a declaration has `=` after a declarator here.
            return localDeclarationOrNull(from);
        }
        return expression();
    }

    Node* localDeclarationOrNull(std::size_t from)
    {
        const Mark start = mark();
        Node* made = expression();
        if (made != nullptr && is(Punctuator::rightParen))
            return made;
        rewind(start);
        Node* declaration = localDeclaration(from, false, NodeKind::conditionDeclaration);
        return declaration->kind == NodeKind::fallback ? nullptr : declaration;
    }

    Node* switchStatement(std::size_t from)
    {
        Node* made = node(NodeKind::switchStatement, from, at);
        ++at;
        openScope();
        if (!accept(Punctuator::leftParen) || !condition(made, true)) {
            closeScope();
            return fallback(from, "switch");
        }
        append(made, scopedStatement());
        closeScope();
        return finish(made);
    }

    Node* whileStatement(std::size_t from)
    {
        Node* made = node(NodeKind::whileStatement, from, at);
        ++at;
        openScope();
        if (!accept(Punctuator::leftParen) || !condition(made, false)) {
            closeScope();
            return fallback(from, "while");
        }
        append(made, scopedStatement());
        closeScope();
        return finish(made);
    }

    Node* doStatement(std::size_t from)
    {
        Node* made = node(NodeKind::doStatement, from, at);
        ++at;
        append(made, scopedStatement());
        if (!isWord(Word::while_))
            return fallback(from, "do");
        ++at;
        if (!accept(Punctuator::leftParen))
            return fallback(from, "do");
        Node* value = expression();
        if (value == nullptr || !accept(Punctuator::rightParen) || !accept(Punctuator::semicolon))
            return fallback(from, "do");
        append(made, value);
        return finish(made);
    }

    // `for (init; condition; increment) statement` and `for (init; declaration : range) statement`.
    Node* forStatement(std::size_t from)
    {
        Node* made = node(NodeKind::forStatement, from, at);
        ++at;
        if (!accept(Punctuator::leftParen))
            return fallback(from, "for");
        openScope();
        const std::size_t close = closing(at - 1);
        // A range-for: a `:` outside brackets before the `)`, after the last `;` if any.
        std::size_t colon = none32;
        std::size_t semicolon = none32;
        int conditionals = 0;
        int depth = 0;
        for (std::size_t i = at; i < close; ++i) {
            const Punctuator p = t[i].punctuator;
            if (p == Punctuator::leftParen || p == Punctuator::leftBracket || p == Punctuator::leftBrace)
                ++depth;
            else if (p == Punctuator::rightParen || p == Punctuator::rightBracket || p == Punctuator::rightBrace)
                --depth;
            else if (depth == 0 && p == Punctuator::semicolon)
                semicolon = i, colon = none32, conditionals = 0;
            else if (depth == 0 && p == Punctuator::question && colon == none32)
                ++conditionals; // its `:` follows
            else if (depth == 0 && p == Punctuator::colon && colon == none32 && conditionals > 0)
                --conditionals;
            else if (depth == 0 && p == Punctuator::colon && colon == none32)
                colon = i;
        }
        if (colon != none32) {
            made->kind = NodeKind::rangeForStatement;
            if (semicolon != none32) {
                Node* init = statement();
                if (init == nullptr || init->kind == NodeKind::fallback) {
                    closeScope();
                    return fallback(from, "range-for");
                }
                append(made, init);
            }
            Node* declaration = localDeclaration(at, false, NodeKind::conditionDeclaration);
            if (declaration->kind == NodeKind::fallback || !is(Punctuator::colon)) {
                closeScope();
                return fallback(from, "range-for");
            }
            for (Decl* decl : std::span(locals).subspan(localsFloor))
                if (decl->kind == DeclKind::local && decl->token >= t[declaration->first == 0 ? 0 : 0].index && !(decl->flags & declLoopVariable) &&
                    decl->token >= declaration->first)
                    decl->flags |= declLoopVariable;
            append(made, declaration);
            role(at, Role::rangeForColon);
            ++at;
            Node* range = is(Punctuator::leftBrace) ? bracedList() : expression();
            if (range == nullptr || !accept(Punctuator::rightParen)) {
                closeScope();
                return fallback(from, "range-for");
            }
            append(made, range);
        } else {
            if (!accept(Punctuator::semicolon)) {
                Node* init = statement();
                if (init == nullptr || init->kind == NodeKind::fallback) {
                    closeScope();
                    return fallback(from, "for");
                }
                append(made, init);
            }
            if (!is(Punctuator::semicolon)) {
                Node* test = conditionExpression();
                if (test == nullptr) {
                    closeScope();
                    return fallback(from, "for");
                }
                append(made, test);
            }
            if (!accept(Punctuator::semicolon)) {
                closeScope();
                return fallback(from, "for");
            }
            if (!is(Punctuator::rightParen)) {
                Node* step = expression();
                if (step == nullptr) {
                    closeScope();
                    return fallback(from, "for");
                }
                append(made, step);
            }
            if (!accept(Punctuator::rightParen)) {
                closeScope();
                return fallback(from, "for");
            }
        }
        append(made, scopedStatement());
        closeScope();
        return finish(made);
    }

    // --- Expressions ---

    // The operators between operands, by their precedence (higher binds tighter) and the role a
    // binary use of the token has.
    struct BinaryOperator {
        int precedence;
        Role role;
    };

    BinaryOperator binaryOperator(const Tok& token) const
    {
        switch (token.punctuator) {
        case Punctuator::dotStar:        return { 14, Role::memberPointer };
        case Punctuator::arrowStar:      return { 14, Role::arrowPointer };
        case Punctuator::star:           return { 13, Role::mul };
        case Punctuator::slash:          return { 13, Role::div };
        case Punctuator::percent:        return { 13, Role::rem };
        case Punctuator::plus:           return { 12, Role::add };
        case Punctuator::minus:          return { 12, Role::sub };
        case Punctuator::lessLess:       return { 11, Role::shl };
        case Punctuator::greaterGreater: return { greaterStops > 0 ? 0 : 11, Role::shr };
        case Punctuator::spaceship:      return { 10, Role::cmp };
        case Punctuator::less:           return { 9, Role::lt };
        case Punctuator::greater:        return { greaterStops > 0 ? 0 : 9, Role::gt };
        case Punctuator::lessEqual:      return { 9, Role::le };
        case Punctuator::greaterEqual:   return { greaterStops > 0 ? 0 : 9, Role::ge };
        case Punctuator::equalEqual:     return { 8, Role::eq };
        case Punctuator::exclaimEqual:   return { 8, Role::ne };
        case Punctuator::amp:            return { 7, Role::bitand_ };
        case Punctuator::caret:          return { 6, Role::bitxor };
        case Punctuator::pipe:           return { 5, Role::bitor_ };
        case Punctuator::ampAmp:         return { 4, Role::and_ };
        case Punctuator::pipePipe:       return { 3, Role::or_ };
        default:                         return { 0, Role::none };
        }
    }

    static Role assignmentRole(Punctuator p)
    {
        switch (p) {
        case Punctuator::equal:               return Role::assign;
        case Punctuator::starEqual:           return Role::mulAssign;
        case Punctuator::slashEqual:          return Role::divAssign;
        case Punctuator::percentEqual:        return Role::remAssign;
        case Punctuator::plusEqual:           return Role::addAssign;
        case Punctuator::minusEqual:          return Role::subAssign;
        case Punctuator::lessLessEqual:       return Role::shlAssign;
        case Punctuator::greaterGreaterEqual: return Role::shrAssign;
        case Punctuator::ampEqual:            return Role::andAssign;
        case Punctuator::caretEqual:          return Role::xorAssign;
        case Punctuator::pipeEqual:           return Role::orAssign;
        default:                              return Role::none;
        }
    }

    // expression: assignment-expressions joined by the comma operator.
    Node* expression()
    {
        const std::size_t from = at;
        Node* left = assignmentExpression();
        while (left != nullptr && is(Punctuator::comma)) {
            Node* made = node(NodeKind::binary, from, at);
            made->role = Role::comma;
            role(at, Role::comma);
            ++at;
            append(made, left);
            Node* right = assignmentExpression();
            if (right == nullptr)
                return nullptr;
            append(made, right);
            left = finish(made);
        }
        return left;
    }

    // assignment-expression: a conditional expression, an assignment, `throw`, `co_yield`.
    Node* assignmentExpression()
    {
        const Nest nest(*this);
        if (nest.over)
            return nullptr;
        const std::size_t from = at;
        if (isWord(Word::throw_)) {
            Node* made = node(NodeKind::throwExpression, from, at);
            ++at;
            if (!is(Punctuator::semicolon) && !is(Punctuator::rightParen) && !is(Punctuator::comma) && !is(Punctuator::colon) && !is(Punctuator::rightBrace)) {
                Node* value = assignmentExpression();
                if (value == nullptr)
                    return nullptr;
                append(made, value);
            }
            return finish(made);
        }
        if (isWord(Word::coYield)) {
            Node* made = node(NodeKind::coYield, from, at);
            ++at;
            Node* value = is(Punctuator::leftBrace) ? bracedList() : assignmentExpression();
            if (value == nullptr)
                return nullptr;
            append(made, value);
            return finish(made);
        }
        Node* left = conditionalExpression();
        if (left == nullptr)
            return nullptr;
        const Role assignment = assignmentRole(peek().punctuator);
        if (assignment != Role::none && !(greaterStops > 0 && peek().punctuator == Punctuator::greaterGreaterEqual)) {
            Node* made = node(NodeKind::assignment, from, at);
            made->role = assignment;
            role(at, assignment);
            ++at;
            append(made, left);
            Node* right = is(Punctuator::leftBrace) ? bracedList() : assignmentExpression();
            if (right == nullptr)
                return nullptr;
            append(made, right);
            return finish(made);
        }
        return left;
    }

    Node* conditionalExpression()
    {
        const std::size_t from = at;
        Node* test = binaryExpression(3);
        if (test == nullptr || !is(Punctuator::question))
            return test;
        Node* made = node(NodeKind::conditional, from, at);
        made->role = Role::conditional;
        role(at, Role::conditional);
        ++at;
        append(made, test);
        const int stops = std::exchange(greaterStops, 0);
        Node* yes = expression();
        greaterStops = stops;
        if (yes == nullptr || !is(Punctuator::colon))
            return nullptr;
        role(at, Role::conditional);
        ++at;
        Node* no = assignmentExpression();
        if (no == nullptr)
            return nullptr;
        append(made, yes);
        append(made, no);
        return finish(made);
    }

    // Binary operators of at least minimum's precedence, left to right.
    Node* binaryExpression(int minimum)
    {
        const std::size_t from = at;
        Node* left = castExpression();
        while (left != nullptr) {
            const BinaryOperator op = binaryOperator(peek());
            if (op.precedence < minimum || op.precedence == 0)
                return left;
            Node* made = node(NodeKind::binary, from, at);
            made->role = op.role;
            role(at, op.role);
            ++at;
            Node* right = binaryExpression(op.precedence + 1);
            if (right == nullptr)
                return nullptr;
            append(made, left);
            append(made, right);
            left = finish(made);
        }
        return left;
    }

    // A cast `(T) e`, or a unary expression. `(x) - y` with x a name the index does not have could
    // be a cast of -y or a difference: the parentheses and the operator after them are marked
    // ambiguous and read as a parenthesized operand.
    Node* castExpression()
    {
        const Nest nest(*this);
        if (nest.over)
            return nullptr;
        const std::size_t from = at;
        if (is(Punctuator::leftParen) && !is(Punctuator::leftBrace, 1)) {
            const std::size_t close = closing(at);
            const Tok& after = t[close + 1];
            const bool parenthesisedType = typeIdAhead(at + 1, close);
            if (parenthesisedType) {
                if (after.punctuator == Punctuator::leftBrace) {
                    // A compound literal (C) `(T){...}`.
                    Node* made = node(NodeKind::compoundLiteral, from, from);
                    role(at, Role::cast);
                    ++at;
                    made->type = typeId();
                    if (made->type == nullptr || !accept(Punctuator::rightParen))
                        return nullptr;
                    append(made, bracedList());
                    return postfix(finish(made), from);
                }
                if (startsOperand(after)) {
                    Node* made = node(NodeKind::cast, from, from);
                    role(at, Role::cast);
                    ++at;
                    made->type = typeId();
                    if (made->type == nullptr || !accept(Punctuator::rightParen))
                        return nullptr;
                    Node* operand = castExpression();
                    if (operand == nullptr)
                        return nullptr;
                    append(made, operand);
                    return finish(made);
                }
            } else if (unknownParenthesisedName(at + 1, close) && startsOperand(after) &&
                       (pointerTypeInside(at + 1, close) || (!ambiguousAfterParenthesis(after) && !binaryOrAssignment(after)))) {
                // `(T) x`, `(T) 1`: a name or a literal after the parentheses, which only a cast
                // has.
                Node* made = node(NodeKind::cast, from, from);
                role(at, Role::cast);
                made->type = unresolvedType(at + 1, close, false);
                at = close + 1;
                Node* operand = castExpression();
                if (operand == nullptr)
                    return nullptr;
                append(made, operand);
                return finish(made);
            } else if (unknownParenthesisedName(at + 1, close) && ambiguousAfterParenthesis(after)) {
                // `(T) - x`, `(T) * p`, `(T) & r`, `(T)(y)`: cast or not, the index cannot tell.
                mark(at, close + 2, Status::ambiguous);
                ++totals.ambiguousCasts;
            }
        }
        return unaryExpression();
    }

    // Whether the token can start an operand (so `(T)` before it is a cast).
    bool startsOperand(const Tok& token) const
    {
        if (token.kind == TokenKind::literal || identifier(token))
            return true;
        switch (token.punctuator) {
        case Punctuator::leftParen:
        case Punctuator::colonColon:
        case Punctuator::tilde:
        case Punctuator::exclaim:
        case Punctuator::plus:
        case Punctuator::minus:
        case Punctuator::star:
        case Punctuator::amp:
        case Punctuator::plusPlus:
        case Punctuator::minusMinus:
        case Punctuator::leftBracket: return true;
        default:                      break;
        }
        return token.word != Word::none && token.kind == TokenKind::keyword && token.word != Word::const_ && token.word != Word::volatile_;
    }

    bool ambiguousAfterParenthesis(const Tok& token) const
    {
        switch (token.punctuator) {
        case Punctuator::plus:
        case Punctuator::minus:
        case Punctuator::star:
        case Punctuator::amp:
        case Punctuator::ampAmp:
        case Punctuator::plusPlus:
        case Punctuator::minusMinus:
        case Punctuator::leftParen:  return true;
        default:                     return false;
        }
    }

    // Whether the tokens from..close (exclusive) are a type-id: a type keyword or a name the index
    // has as a type, with a declarator that names nothing.
    bool typeIdAhead(std::size_t from, std::size_t close)
    {
        const Mark start = mark();
        at = from;
        bool type = false;
        if (startsType()) {
            bool known = true;
            if (isIdentifier() || is(Punctuator::colonColon)) {
                NameRead read;
                known = qualifiedNameIn(read) && read.found.types && !read.found.values;
                at = from;
            }
            if (known) {
                ++noDeclarations;
                const Type* parsed = typeId();
                --noDeclarations;
                type = parsed != nullptr && at == close;
            }
        }
        rewind(start);
        return type;
    }

    // Whether from..close (exclusive) is one name the index does not have, maybe with `*`, `&` and
    // qualifiers after it (`(T)`, `(T*)`, `(T const*)`).
    bool unknownParenthesisedName(std::size_t from, std::size_t close) const
    {
        if (close <= from || !identifier(t[from]))
            return false;
        for (std::size_t i = from + 1; i < close; ++i)
            if (t[i].punctuator != Punctuator::star && t[i].punctuator != Punctuator::amp && t[i].word != Word::const_ && t[i].word != Word::volatile_)
                return false;
        return lookupName(t[from].spelling).decl == nullptr;
    }

    // Whether from..close (exclusive) is a name with a pointer or reference after it: a type-id,
    // which no expression is (`(T*)` cannot be multiplied by nothing).
    bool pointerTypeInside(std::size_t from, std::size_t close) const { return close > from + 1 && unknownParenthesisedName(from, close); }

    Node* unaryExpression()
    {
        const std::size_t from = at;
        const Tok& token = peek();
        Role unary = Role::none;
        switch (token.punctuator) {
        case Punctuator::star:       unary = Role::deref; break;
        case Punctuator::amp:        unary = Role::addrof; break;
        case Punctuator::plus:       unary = Role::plus; break;
        case Punctuator::minus:      unary = Role::minus; break;
        case Punctuator::exclaim:    unary = Role::not_; break;
        case Punctuator::tilde:      unary = Role::compl_; break;
        case Punctuator::plusPlus:   unary = Role::preinc; break;
        case Punctuator::minusMinus: unary = Role::predec; break;
        case Punctuator::ampAmp:     unary = Role::labelAddress; break; // GNU `&&label`
        default:                     break;
        }
        if (unary != Role::none) {
            Node* made = node(NodeKind::unary, from, at);
            made->role = unary;
            role(at, unary);
            ++at;
            Node* operand = castExpression();
            if (operand == nullptr)
                return nullptr;
            append(made, operand);
            return finish(made);
        }
        switch (token.word) {
        case Word::sizeof_:
        case Word::alignof_:
        case Word::gnuAlignof:
        case Word::msAlignof:  {
            Node* made = node(token.word == Word::sizeof_ ? NodeKind::sizeofExpression : NodeKind::alignofExpression, from, at);
            ++at;
            if (accept(Punctuator::ellipsis)) {
                // `sizeof...(Ts)`.
                if (!is(Punctuator::leftParen))
                    return nullptr;
                if (isIdentifier(1) && is(Punctuator::rightParen, 2))
                    refer(at + 1, lookupName(peek(1).spelling));
                skipBalanced();
                return finish(made);
            }
            if (is(Punctuator::leftParen)) {
                const std::size_t close = closing(at);
                if (typeIdAhead(at + 1, close)) {
                    ++at;
                    made->type = typeId();
                    if (made->type == nullptr || !accept(Punctuator::rightParen))
                        return nullptr;
                    return finish(made);
                }
                if (unknownParenthesisedName(at + 1, close)) {
                    // `sizeof(x)`: x a type or a value, the index cannot tell; size_t either way.
                    mark(at + 1, close, Status::ambiguous);
                    at = close + 1;
                    return finish(made);
                }
            }
            Node* operand = unaryExpression();
            if (operand == nullptr)
                return nullptr;
            append(made, operand);
            return finish(made);
        }
        case Word::coAwait: {
            Node* made = node(NodeKind::coAwait, from, at);
            ++at;
            Node* operand = castExpression();
            if (operand == nullptr)
                return nullptr;
            append(made, operand);
            return finish(made);
        }
        case Word::noexcept_: {
            Node* made = node(NodeKind::noexceptExpression, from, at);
            ++at;
            if (!accept(Punctuator::leftParen))
                return nullptr;
            Node* operand = expression();
            if (operand == nullptr || !accept(Punctuator::rightParen))
                return nullptr;
            append(made, operand);
            return finish(made);
        }
        case Word::new_:    return newExpression(from);
        case Word::delete_: return deleteExpression(from);
        default:            break;
        }
        if (is(Punctuator::colonColon) && (isWord(Word::new_, 1) || isWord(Word::delete_, 1))) {
            ++at;
            return isWord(Word::new_) ? newExpression(from) : deleteExpression(from);
        }
        Node* primary = primaryExpression();
        if (primary == nullptr)
            return nullptr;
        return postfix(primary, from);
    }

    // `new (placement) T(...)`, `new T[n]{...}`, `new (T)`.
    Node* newExpression(std::size_t from)
    {
        Node* made = node(NodeKind::newExpression, from, at);
        ++at;
        if (is(Punctuator::leftParen)) {
            const std::size_t close = closing(at);
            if (typeIdAhead(at + 1, close)) {
                ++at;
                made->type = typeId();
                if (made->type == nullptr || !accept(Punctuator::rightParen))
                    return nullptr;
            } else {
                append(made, arguments(NodeKind::placement));
            }
        }
        if (made->type == nullptr) {
            if (is(Punctuator::leftParen)) {
                ++at;
                made->type = typeId();
                if (made->type == nullptr || !accept(Punctuator::rightParen))
                    return nullptr;
            } else {
                // A new-type-id: specifiers, pointer operators and array bounds whose first may be
                // any expression.
                Specifiers s;
                if (!specifiers(s, true) || s.conflict || typeOf(s) == nullptr)
                    return nullptr;
                Stretch<PointerOperator> operators(operatorStack);
                if (!pointerOperators(operators))
                    return nullptr;
                made->type = applyPointers(typeOf(s), operators.items());
                while (is(Punctuator::leftBracket) && !is(Punctuator::leftBracket, 1)) {
                    role(at, Role::arrayDeclarator);
                    ++at;
                    Node* bound = expression();
                    if (bound == nullptr || !accept(Punctuator::rightBracket))
                        return nullptr;
                    append(made, bound);
                    Type* array = index.arena.make<Type>();
                    array->kind = TypeKind::array;
                    array->inner = made->type;
                    array->extent = unknownExtent;
                    made->type = array;
                }
            }
        }
        if (is(Punctuator::leftParen))
            append(made, arguments(NodeKind::arguments));
        else if (is(Punctuator::leftBrace))
            append(made, bracedList());
        return finish(made);
    }

    Node* deleteExpression(std::size_t from)
    {
        Node* made = node(NodeKind::deleteExpression, from, at);
        ++at;
        if (is(Punctuator::leftBracket) && is(Punctuator::rightBracket, 1))
            at += 2;
        Node* operand = castExpression();
        if (operand == nullptr)
            return nullptr;
        append(made, operand);
        return finish(made);
    }

    // The postfix forms after a primary expression: calls, subscripts, member access, `++`, `--`.
    Node* postfix(Node* left, std::size_t from)
    {
        for (;;) {
            if (is(Punctuator::leftParen)) {
                Node* made = node(NodeKind::call, from, at);
                role(at, Role::call);
                append(made, left);
                Node* list = arguments(NodeKind::arguments);
                append(made, list);
                if (notes != nullptr && left != nullptr && left->kind == NodeKind::name && left->first == left->token && identifier(t[place(left->token)])) {
                    const std::size_t callee = place(left->token);
                    const std::uint32_t name = t[callee].spelling;
                    const Found ordinary = lookupName(name);
                    if (argumentDependent(ordinary)) {
                        Stretch<const Type*> types(typeStack);
                        for (const Node* argument = list != nullptr ? list->child : nullptr; argument != nullptr; argument = argument->next)
                            types.push_back(expressionType(argument));
                        refer(callee, withArgumentDependent(name, ordinary, types.items()));
                    }
                }
                left = finish(made);
                continue;
            }
            if (is(Punctuator::leftBracket) && !is(Punctuator::leftBracket, 1)) {
                Node* made = node(NodeKind::subscript, from, at);
                role(at, Role::subscript);
                ++at;
                append(made, left);
                // C++23: several arguments; a braced list is one.
                while (!is(Punctuator::rightBracket)) {
                    Node* argument = is(Punctuator::leftBrace) ? bracedList() : assignmentExpression();
                    if (argument == nullptr)
                        return nullptr;
                    append(made, argument);
                    if (!accept(Punctuator::comma))
                        break;
                }
                if (!accept(Punctuator::rightBracket))
                    return nullptr;
                left = finish(made);
                continue;
            }
            if (is(Punctuator::dot) || is(Punctuator::arrow)) {
                Node* made = node(is(Punctuator::dot) ? NodeKind::member : NodeKind::arrow, from, at);
                role(at, is(Punctuator::dot) ? Role::member : Role::arrow);
                ++at;
                if (isWord(Word::template_))
                    ++at;
                append(made, left);
                // The object's type and class, kept on the node for the call accounting
                // (Reader::resolutionOf).
                made->type = withoutReference(expressionType(left));
                const Decl* cls = memberClass(made->type, made->kind == NodeKind::arrow);
                made->decl = const_cast<Decl*>(cls);
                // The member's name: `x`, `~T`, `operator+`, `A::x`, `f<T>`; its node's token is
                // the name's own (`f` of `f<T>`, `operator`), as an id-expression's.
                const std::size_t nameAt = at;
                std::size_t nameToken = at;
                const bool destructor = is(Punctuator::tilde);
                if (destructor) {
                    role(at, Role::destructor);
                    ++at;
                }
                if (isWord(Word::operator_)) {
                    DeclaratorName name;
                    if (!unqualifiedId(name))
                        return nullptr;
                    referToMember(name.token, cls, name.name);
                    nameToken = name.token;
                } else if (!destructor && isIdentifier() && is(Punctuator::colonColon, 1)) {
                    // `p->B::f`: the qualifier's first name in the object's class, then around;
                    // the member in the class it names. A call so is direct dispatch, a virtual
                    // member's too.
                    NameRead read;
                    if (!qualifiedName(read, false, false, cls) || is(Punctuator::tilde) || isWord(Word::operator_))
                        return nullptr; // `p->B::~B()`, `p->B::operator=(x)`: not read
                    nameToken = read.last;
                    if (is(Punctuator::less) && memberTemplateAhead()) {
                        std::span<const TemplateArgument> ignored;
                        templateArguments(ignored);
                    }
                } else {
                    if (!isIdentifier())
                        return nullptr;
                    if (destructor) {
                        // `~T`: the class, as it names itself.
                        if (cls != nullptr && cls->name == peek().spelling) {
                            Found found;
                            note(found, const_cast<Decl*>(cls));
                            refer(at, found);
                        } else {
                            refer(at, lookupName(peek().spelling));
                        }
                    } else {
                        referToMember(at, cls, peek().spelling);
                    }
                    nameToken = at;
                    ++at;
                    if (is(Punctuator::less) && memberTemplateAhead()) {
                        std::span<const TemplateArgument> ignored;
                        templateArguments(ignored);
                    }
                }
                Node* name = node(NodeKind::name, nameAt, nameToken);
                append(made, finish(name));
                left = finish(made);
                continue;
            }
            if (is(Punctuator::leftBrace) && left->kind == NodeKind::name) {
                // `T{...}`: a temporary of the type the name is, known or not.
                Node* made = node(NodeKind::functionalCast, from, at);
                role(at, Role::functionalCast);
                append(made, left);
                append(made, bracedList());
                left = finish(made);
                continue;
            }
            if (is(Punctuator::plusPlus) || is(Punctuator::minusMinus)) {
                Node* made = node(NodeKind::unary, from, at);
                made->role = is(Punctuator::plusPlus) ? Role::postinc : Role::postdec;
                role(at, made->role);
                ++at;
                append(made, left);
                left = finish(made);
                continue;
            }
            return left;
        }
    }

    // After `.name` or `->name`, at `<`: template arguments only when `template` was written before
    // the name or the closing `>` is followed by `(`; a member of a type the parser has not typed
    // is otherwise compared.
    bool memberTemplateAhead() const
    {
        if (at >= 2 && t[at - 2].word == Word::template_)
            return true;
        const std::size_t end = angleEnd(at);
        return end != none32 && t[end].punctuator == Punctuator::leftParen && unknownLess() == 1;
    }

    // `( arguments )` of a call or a constructor.
    Node* arguments(NodeKind kind)
    {
        Node* made = node(kind, at, at);
        Tail items(made);
        ++at;
        const int stops = std::exchange(greaterStops, 0);
        while (!is(Punctuator::rightParen) && !atEnd()) {
            Node* argument = is(Punctuator::leftBrace) ? bracedList() : assignmentExpression();
            if (argument == nullptr) {
                greaterStops = stops;
                skipTo(Punctuator::rightParen);
                accept(Punctuator::rightParen);
                return finish(made);
            }
            accept(Punctuator::ellipsis);
            items.add(argument);
            if (!accept(Punctuator::comma))
                break;
        }
        greaterStops = stops;
        if (!accept(Punctuator::rightParen))
            skipTo(Punctuator::rightParen), accept(Punctuator::rightParen);
        return finish(made);
    }

    // To the closing bracket of the brackets the parser is in.
    void skipTo(Punctuator closer)
    {
        int depth = 0;
        while (!atEnd()) {
            const Punctuator p = t[at].punctuator;
            if (p == Punctuator::leftParen || p == Punctuator::leftBracket || p == Punctuator::leftBrace)
                ++depth;
            else if (p == Punctuator::rightParen || p == Punctuator::rightBracket || p == Punctuator::rightBrace) {
                if (depth == 0 && p == closer)
                    return;
                if (depth == 0)
                    return;
                --depth;
            }
            ++at;
        }
    }

    // `{ initializer-clauses }`, with C's and C++20's designators.
    // type: the type of what the list initializes, for its designators to name members of; null
    // where it is not known.
    Node* bracedList(const Type* type = nullptr)
    {
        const Nest nest(*this);
        if (nest.over)
            return nullptr;
        Node* made = node(NodeKind::initializerList, at, at);
        Tail items(made);
        if (!accept(Punctuator::leftBrace))
            return nullptr;
        const int stops = std::exchange(greaterStops, 0);
        while (!is(Punctuator::rightBrace) && !atEnd()) {
            const std::size_t from = at;
            Node* clause = nullptr;
            const auto designatorAfter = [&] {
                const Punctuator p = t[closing(at) + 1].punctuator;
                return p == Punctuator::equal || p == Punctuator::dot || p == Punctuator::leftBracket;
            };
            if ((is(Punctuator::dot) && isIdentifier(1)) || (is(Punctuator::leftBracket) && !is(Punctuator::leftBracket, 1) && designatorAfter())) {
                // A designator: `.x = 1`, `[2] = 3` (C), chained `.a.b[1] = 4`.
                Node* designated = node(NodeKind::designated, from, at);
                const Type* designatedType = type;
                while (is(Punctuator::dot) || is(Punctuator::leftBracket)) {
                    if (accept(Punctuator::dot)) {
                        if (!isIdentifier())
                            break;
                        const Decl* cls = classOf(withoutReference(designatedType));
                        referToMember(at, cls, peek().spelling);
                        const Note* named = notes != nullptr ? &(*notes)[t[at].index] : nullptr;
                        designatedType = named != nullptr && named->ref == Ref::declaration && named->decl != nullptr ? entityType(named->decl) : nullptr;
                        ++at;
                    } else {
                        ++at;
                        append(designated, conditionalExpression());
                        if (!accept(Punctuator::rightBracket))
                            break;
                        const Type* array = withoutReference(designatedType);
                        designatedType = array != nullptr && array->kind == TypeKind::array ? array->inner : nullptr;
                    }
                }
                accept(Punctuator::equal);
                append(designated, is(Punctuator::leftBrace) ? bracedList(designatedType) : assignmentExpression());
                clause = finish(designated);
            } else {
                clause = is(Punctuator::leftBrace) ? bracedList() : assignmentExpression();
            }
            if (clause == nullptr) {
                greaterStops = stops;
                skipTo(Punctuator::rightBrace);
                accept(Punctuator::rightBrace);
                return finish(made);
            }
            accept(Punctuator::ellipsis);
            items.add(clause);
            if (!accept(Punctuator::comma))
                break;
        }
        greaterStops = stops;
        if (!accept(Punctuator::rightBrace))
            skipTo(Punctuator::rightBrace), accept(Punctuator::rightBrace);
        return finish(made);
    }

    Node* primaryExpression()
    {
        const std::size_t from = at;
        const Tok& token = peek();
        if (token.kind == TokenKind::literal) {
            ++at;
            return finish(node(NodeKind::literal, from, from));
        }
        switch (token.word) {
        case Word::this_:
            ++at;
            return finish(node(NodeKind::thisExpression, from, from));
        case Word::staticCast:
        case Word::dynamicCast:
        case Word::constCast:
        case Word::reinterpretCast: {
            Node* made = node(NodeKind::namedCast, from, at);
            ++at;
            if (!is(Punctuator::less))
                return nullptr;
            role(at, Role::templateOpen);
            ++at;
            ++greaterStops;
            made->type = typeId();
            --greaterStops;
            if (made->type == nullptr)
                return nullptr;
            role(at, Role::templateClose);
            if (!acceptGreater() || !is(Punctuator::leftParen))
                return nullptr;
            ++at;
            Node* operand = expression();
            if (operand == nullptr || !accept(Punctuator::rightParen))
                return nullptr;
            append(made, operand);
            return finish(made);
        }
        case Word::typeid_: {
            Node* made = node(NodeKind::typeidExpression, from, at);
            ++at;
            if (!is(Punctuator::leftParen))
                return nullptr;
            const std::size_t close = closing(at);
            if (typeIdAhead(at + 1, close)) {
                ++at;
                made->type = typeId();
                if (made->type == nullptr || !accept(Punctuator::rightParen))
                    return nullptr;
                return finish(made);
            }
            ++at;
            Node* operand = expression();
            if (operand == nullptr || !accept(Punctuator::rightParen))
                return nullptr;
            append(made, operand);
            return finish(made);
        }
        case Word::requires_: return requiresExpression(from);
        case Word::generic:   {
            // C's `_Generic(e, T: e, default: e)`: its associations' types and values.
            Node* made = node(NodeKind::genericSelection, from, at);
            ++at;
            if (!is(Punctuator::leftParen))
                return nullptr;
            skipBalanced();
            return finish(made);
        }
        default: break;
        }
        if (is(Punctuator::leftParen))
            return parenthesised(from);
        if (is(Punctuator::leftBracket) && !is(Punctuator::leftBracket, 1))
            return lambda(from);
        if (is(Punctuator::leftBrace))
            return bracedList();
        // A type keyword or a type's name before `(` or `{`: a functional cast or a temporary.
        if (startsType() && !(isIdentifier() && !lookupName(peek().spelling).types)) {
            const Mark start = mark();
            Specifiers s;
            if (specifiers(s, true) && !s.conflict && typeOf(s) != nullptr && (is(Punctuator::leftParen) || is(Punctuator::leftBrace))) {
                Node* made = node(NodeKind::functionalCast, from, at);
                made->type = typeOf(s);
                role(at, Role::functionalCast);
                append(made, is(Punctuator::leftParen) ? arguments(NodeKind::arguments) : bracedList());
                return finish(made);
            }
            rewind(start);
        }
        // A name: an id-expression.
        return idExpression(from);
    }

    // A name in an expression: `x`, `ns::x`, `T::x`, `f<int>`, `operator+`, `~T`, `::x`.
    Node* idExpression(std::size_t from)
    {
        if (isWord(Word::operator_)) {
            DeclaratorName name;
            if (!unqualifiedId(name))
                return nullptr;
            return finish(node(NodeKind::name, from, name.token));
        }
        if (is(Punctuator::tilde) && isIdentifier(1)) {
            role(at, Role::destructor);
            at += 2;
            return finish(node(NodeKind::name, from, at - 1));
        }
        if (!isIdentifier() && !is(Punctuator::colonColon) && !isWord(Word::decltype_))
            return nullptr;
        // An unqualified name the index does not have, before `<`: template arguments when only
        // they can stand there (a type keyword first), read as them and marked ambiguous when a
        // comparison could too (`f<a>(b)`), a comparison when only it can.
        if (isIdentifier() && is(Punctuator::less, 1) && !is(Punctuator::colonColon, 1)) {
            const Found found = lookupName(peek().spelling);
            refer(at, found);
            if (found.decl == nullptr) {
                const int reading = unknownLess_(at + 1);
                const std::size_t nameAt = at;
                ++at;
                if (reading != 0) {
                    if (reading < 0) {
                        mark(nameAt, nameAt + 2, Status::ambiguous);
                        ++totals.ambiguousLess;
                    }
                    std::span<const TemplateArgument> ignored;
                    if (!templateArguments(ignored))
                        at = nameAt + 1;
                }
                return finish(node(NodeKind::name, from, nameAt));
            }
            if (!found.templates) {
                ++at;
                return finish(node(NodeKind::name, from, from));
            }
        }
        if (isIdentifier() && !is(Punctuator::colonColon, 1) && !is(Punctuator::less, 1)) {
            refer(at, lookupName(peek().spelling));
            ++at;
            return finish(node(NodeKind::name, from, from));
        }
        NameRead read;
        if (isWord(Word::decltype_)) {
            if (!qualifiedName(read, false))
                return nullptr;
        } else if (!qualifiedNameIn(read)) {
            return nullptr;
        }
        if (is(Punctuator::less) && !read.hasArguments && (read.found.decl == nullptr || read.found.templates)) {
            // `ns::f<int>(x)` with an f the index does not have: template arguments when only they
            // can stand there, both readings marked ambiguous when either can.
            const int reading = read.found.templates ? 1 : unknownLess_(at);
            if (reading != 0) {
                if (reading < 0) {
                    mark(read.last, at + 1, Status::ambiguous);
                    ++totals.ambiguousLess;
                }
                std::span<const TemplateArgument> ignored;
                templateArguments(ignored);
            }
        }
        if (is(Punctuator::tilde) || isWord(Word::operator_)) {
            DeclaratorName name;
            if (!unqualifiedId(name))
                return nullptr;
            return finish(node(NodeKind::name, from, name.token));
        }
        return finish(node(NodeKind::name, from, read.last));
    }

    // unknownLess at the `<` at less: 1 when a template's arguments by their shape and `(` after
    // them, 0 when only a comparison, -1 when both.
    int unknownLess_(std::size_t less) const
    {
        const std::size_t end = angleEnd(less);
        if (end == none32)
            return 0;
        // A type keyword in them, outside parentheses, cannot be compared: template arguments.
        int depth = 0;
        for (std::size_t i = less + 1; i + 1 < end; ++i) {
            const Punctuator p = t[i].punctuator;
            depth += p == Punctuator::leftParen || p == Punctuator::leftBracket || p == Punctuator::leftBrace;
            depth -= p == Punctuator::rightParen || p == Punctuator::rightBracket || p == Punctuator::rightBrace;
            if (depth == 0 && typeKeyword(t[i].word))
                return 1;
            // A name of a type, alone between `<`/`,` and `,`/`>`: no comparison has one there.
            if (depth == 0 && identifier(t[i]) && (t[i + 1].punctuator == Punctuator::comma || i + 2 == end) &&
                (t[i - 1].punctuator == Punctuator::comma || i == less + 1)) {
                const Found found = lookupName(t[i].spelling);
                if (found.types && !found.values)
                    return 1;
            }
        }
        return unknownLessAfter(end);
    }

    static bool typeKeyword(Word word)
    {
        switch (word) {
        case Word::void_:
        case Word::bool_:
        case Word::char_:
        case Word::char8:
        case Word::char16:
        case Word::char32:
        case Word::wcharT:
        case Word::short_:
        case Word::int_:
        case Word::long_:
        case Word::signed_:
        case Word::unsigned_:
        case Word::float_:
        case Word::double_:
        case Word::const_:
        case Word::volatile_:
        case Word::class_:
        case Word::struct_:
        case Word::typename_:
        case Word::decltype_:
        case Word::auto_:     return true;
        default:              return false;
        }
    }

    // What follows the `>` before end decides when nothing in the brackets did: `(`, `::` or `{`
    // follows template arguments and could follow a comparison's operand; anything else only the
    // comparison.
    int unknownLessAfter(std::size_t end) const
    {
        const Punctuator after = t[end].punctuator;
        return after == Punctuator::leftParen || after == Punctuator::colonColon || after == Punctuator::leftBrace ? -1 : 0;
    }

    // `( expression )`, a fold expression, or GNU's `({ statements })`.
    Node* parenthesised(std::size_t from)
    {
        if (is(Punctuator::leftBrace, 1)) {
            Node* made = node(NodeKind::statementExpression, from, from);
            ++at;
            append(made, compound());
            if (!accept(Punctuator::rightParen))
                return nullptr;
            return finish(made);
        }
        const std::size_t close = closing(at);
        // A fold: `( ... op e )`, `( e op ... )`, `( e op ... op e )`.
        for (std::size_t i = at + 1; i < close; ++i) {
            if (t[i].punctuator == Punctuator::ellipsis && depthBetween(at, i) == 1 &&
                (t[i - 1].punctuator != Punctuator::none || i == at + 1) && binaryOrAssignment(t[i == at + 1 ? i + 1 : i - 1])) {
                Node* made = node(NodeKind::fold, from, i);
                ++at;
                const int stops = std::exchange(greaterStops, 0);
                while (at < close) {
                    if (accept(Punctuator::ellipsis))
                        continue;
                    if (binaryOrAssignment(peek())) {
                        role(at, foldRole(peek()));
                        ++at;
                        continue;
                    }
                    Node* operand = castExpression();
                    if (operand == nullptr) {
                        greaterStops = stops;
                        return nullptr;
                    }
                    append(made, operand);
                }
                greaterStops = stops;
                if (!accept(Punctuator::rightParen))
                    return nullptr;
                return finish(made);
            }
        }
        Node* made = node(NodeKind::parenthesised, from, from);
        role(at, Role::grouping);
        ++at;
        const int stops = std::exchange(greaterStops, 0);
        Node* inner = expression();
        greaterStops = stops;
        if (inner == nullptr || !accept(Punctuator::rightParen))
            return nullptr;
        append(made, inner);
        return finish(made);
    }

    // The bracket depth of position i counted from from (1 directly inside from's bracket).
    std::size_t depthBetween(std::size_t from, std::size_t i) const
    {
        int depth = 0;
        for (std::size_t k = from; k < i; ++k) {
            const Punctuator p = t[k].punctuator;
            if (p == Punctuator::leftParen || p == Punctuator::leftBracket || p == Punctuator::leftBrace)
                ++depth;
            else if (p == Punctuator::rightParen || p == Punctuator::rightBracket || p == Punctuator::rightBrace)
                --depth;
        }
        return static_cast<std::size_t>(std::max(depth, 0));
    }

    bool binaryOrAssignment(const Tok& token) const
    {
        return binaryOperator(token).role != Role::none || assignmentRole(token.punctuator) != Role::none || token.punctuator == Punctuator::comma;
    }

    Role foldRole(const Tok& token) const
    {
        if (token.punctuator == Punctuator::comma)
            return Role::comma;
        const Role assignment = assignmentRole(token.punctuator);
        if (assignment != Role::none)
            return assignment;
        switch (token.punctuator) {
        case Punctuator::greaterGreater: return Role::shr;
        case Punctuator::greater:        return Role::gt;
        case Punctuator::greaterEqual:   return Role::ge;
        default:                         return binaryOperator(token).role;
        }
    }

    // `requires (parameters) { requirements }`: its parameters are locals of the expression.
    Node* requiresExpression(std::size_t from)
    {
        Node* made = node(NodeKind::requiresExpression, from, at);
        ++at;
        openScope();
        if (is(Punctuator::leftParen)) {
            Suffix suffix;
            if (!parameterClause(suffix)) {
                closeScope();
                return nullptr;
            }
            for (Decl* parameter : suffix.parameters)
                if (parameter->name != 0)
                    locals.push_back(parameter);
        }
        if (!is(Punctuator::leftBrace)) {
            closeScope();
            return nullptr;
        }
        // The requirements: `e;`, `typename T::x;`, `{ e } noexcept -> C<T>;`, `requires c;`.
        ++at;
        while (!is(Punctuator::rightBrace) && !atEnd()) {
            const std::size_t requirement = at;
            if (isWord(Word::typename_)) {
                while (!atEnd() && !is(Punctuator::semicolon))
                    ++at;
            } else if (isWord(Word::requires_)) {
                ++at;
                append(made, expression());
            } else if (is(Punctuator::leftBrace)) {
                ++at;
                append(made, expression());
                accept(Punctuator::rightBrace);
                while (!atEnd() && !is(Punctuator::semicolon))
                    ++at;
            } else {
                Node* value = expression();
                if (value == nullptr) {
                    at = requirement;
                    while (!atEnd() && !is(Punctuator::semicolon) && !is(Punctuator::rightBrace))
                        ++at;
                } else {
                    append(made, value);
                }
            }
            if (!accept(Punctuator::semicolon))
                break;
        }
        closeScope();
        if (!accept(Punctuator::rightBrace))
            return nullptr;
        return finish(made);
    }

    // A lambda: captures, template parameters, parameters, specifiers, a body read as a function's.
    Node* lambda(std::size_t from)
    {
        Node* made = node(NodeKind::lambda, from, at);
        role(at, Role::lambdaIntroducer);
        ++at;
        // Captures: `=`, `&`, `this`, `*this`, `x`, `&x`, `x = e`, `&x = e`, `...xs`.
        Stretch<std::pair<std::size_t, Node*>> initCaptures(captureStack);
        while (!is(Punctuator::rightBracket) && !atEnd()) {
            const bool reference = accept(Punctuator::amp);
            accept(Punctuator::star);
            accept(Punctuator::ellipsis);
            if (reference && (is(Punctuator::comma) || is(Punctuator::rightBracket))) {
                // `[&]`: by reference, whatever is named.
            } else if (isWord(Word::this_) || accept(Punctuator::equal)) {
                if (isWord(Word::this_))
                    ++at;
            } else if (isIdentifier()) {
                const std::size_t nameAt = at;
                ++at;
                accept(Punctuator::ellipsis);
                if (is(Punctuator::equal) || is(Punctuator::leftBrace) || is(Punctuator::leftParen)) {
                    Node* holder = node(NodeKind::capture, nameAt, nameAt);
                    if (!initializer(holder))
                        return nullptr;
                    initCaptures.push_back({ nameAt, finish(holder) });
                    append(made, holder);
                } else {
                    refer(nameAt, lookupName(t[nameAt].spelling)); // the variable captured
                }
            } else {
                return nullptr;
            }
            if (!accept(Punctuator::comma))
                break;
        }
        if (!accept(Punctuator::rightBracket))
            return nullptr;
        // The lambda's function: a declaration of its own, with no name, and an id of its own, the
        // scope what its body declares is entered in (without one, its id was the global
        // namespace's, and a lambda's `using V = int;` was found outside it).
        const SourceToken& place = sourceOf(from);
        Decl* closure = index.make(DeclKind::function, 0, function != nullptr ? function : context(), place.file, place.offset);
        closure->flags |= declClosure;
        const std::size_t scopeCount = scopes.size();
        if (is(Punctuator::less)) {
            // Template parameters.
            ++at;
            Stretch<Decl*> parameters(declStack);
            const std::uint16_t depth = templateDepth();
            scopes.push_back(Scope{ ScopeKind::templateParameters, nullptr, {}, 0 });
            while (!acceptGreater()) {
                Decl* parameter = templateParameter(depth, static_cast<std::uint16_t>(parameters.size()));
                if (parameter == nullptr) {
                    scopes.resize(scopeCount);
                    return nullptr;
                }
                parameters.push_back(parameter);
                scopes.back().parameters = index.arena.copy<Decl*>(parameters.items());
                if (!accept(Punctuator::comma) && !isClosingAngle()) {
                    scopes.resize(scopeCount);
                    return nullptr;
                }
            }
            if (isWord(Word::requires_)) {
                ++at;
                constraint();
            }
        }
        Suffix suffix;
        suffix.function = true;
        if (is(Punctuator::leftParen)) {
            Decl* outer = function;
            function = closure;
            const bool ok = parameterClause(suffix);
            function = outer;
            if (!ok) {
                scopes.resize(scopeCount);
                return nullptr;
            }
            for (Decl* parameter : suffix.parameters)
                parameter->parent = closure;
        }
        // Specifiers: mutable, constexpr, consteval, static, noexcept, attributes, `-> T`,
        // `requires`.
        for (;;) {
            if (isWord(Word::mutable_) || isWord(Word::constexpr_) || isWord(Word::consteval_) || isWord(Word::static_)) {
                ++at;
            } else if (isWord(Word::noexcept_) || isWord(Word::throw_)) {
                ++at;
                if (is(Punctuator::leftParen))
                    skipBalanced();
            } else if (accept(Punctuator::arrow)) {
                suffix.trailing = typeId();
            } else if (isWord(Word::requires_)) {
                ++at;
                constraint();
            } else if (!skipAttributes()) {
                break;
            }
        }
        if (!is(Punctuator::leftBrace)) {
            scopes.resize(scopeCount);
            return nullptr;
        }
        // The body sees the locals around the lambda (captured or not, they are named there); its
        // own are taken off after it (closeScope).
        Decl* outer = function;
        function = closure;
        openScope();
        for (const auto& [nameAt, holder] : initCaptures.items()) {
            Decl* captured = local(DeclKind::local, t[nameAt].spelling, nameAt);
            captured->flags |= declCapture;
            (void)holder;
        }
        for (Decl* parameter : suffix.parameters)
            if (parameter->name != 0)
                locals.push_back(parameter);
        scopes.push_back(Scope{ ScopeKind::block, closure, {}, 0 }); // as body's
        Node* body = compound();
        scopes.pop_back();
        resolveLabels(closure);
        closeScope();
        function = outer;
        scopes.resize(scopeCount);
        append(made, body);
        made->decl = closure;
        ++totals.lambdas;
        return finish(made);
    }

    Index& index;
    SourceNames& names;
    const Words& words;
    Totals& totals;
    std::vector<Type> builtins;
    Type unknown; // the type of a declaration whose type the parser does not have

    std::span<const SourceToken> source;
    const SourceUnit* sourceUnit = nullptr;
    std::vector<Tok> t;
    std::size_t at = 0;
    std::vector<std::pair<std::size_t, Tok>> splits;
    std::vector<Scope> scopes;
    std::vector<Directive> directives;
    SourceSession* outsideSession = nullptr; // see bodiesOutside
    std::vector<std::uint8_t> outsideFiles;  // by file: see skipsBody
    mutable std::uint64_t work = 0; // the unit's: scopes searched by lookup and tokens read again after a rewind
    std::uint64_t workLimit = 0;    // see workPerToken
    int depth = 0;                  // the parser's recursion, see Nest
    bool cutShort = false;          // the unit reached workLimit: the parser is at its end
    KeyTable directivesByScope; // a scope's id to its latest directive in directives
    // nominated's: (in, from) to its range in nominationRanges, a range of nominatedDecls.
    mutable KeyTable nominations;
    mutable std::vector<std::pair<std::uint32_t, std::uint32_t>> nominationRanges;
    mutable std::vector<Decl*> nominatedDecls;
    mutable Marks nominatedMarks; // nominated's: the namespaces it gave
    mutable Marks directiveMarks; // nominated's: those one directive's walk met
    mutable Marks lookupMarks;    // lookupIn's: the namespaces it searched
    // The scratch lists of calls that nest, each a Stretch: a list of declarations (parameters,
    // lookups' walks, call candidates), pointer operators, declarator suffixes, template arguments,
    // init-captures, base classes, K&R names, the classes and namespaces argument-dependent lookup
    // searches and the types of a call's arguments.
    mutable std::vector<Decl*> declStack;
    std::vector<PointerOperator> operatorStack;
    std::vector<Suffix> suffixStack;
    std::vector<TemplateArgument> argumentStack;
    std::vector<std::pair<std::size_t, Node*>> captureStack;
    std::vector<Base> baseStack;
    mutable std::vector<std::uint32_t> spellingStack;
    mutable std::vector<const Decl*> associatedStack;
    std::vector<const Type*> typeStack;
    std::vector<Decl*>* declared = nullptr;
    std::uint32_t unitNumber = 0;
    bool isC = false;
    std::uint32_t cStandard = 0;
    bool knr = false;
    // Pass 2.
    bool bodies = false;
    std::vector<Note>* notes = nullptr;
    std::vector<std::pair<std::uint32_t, Note>> noteJournal; // (unit token, its note before a write), for rewind
    std::vector<Function>* functions = nullptr;
    std::vector<Deferred> deferred;
    bool readingDeferred = false;
    std::vector<Node*> looseTrees;          // see keep
    std::vector<const Decl*> looseCallers; // by looseTrees' index: the function each stands in, or null
    std::vector<std::pair<const Node*, const Decl*>> callStack; // readCalls's: the nodes to visit, each with its caller
    std::vector<std::pair<const Node*, const Node*>> callNodes;   // readCalls's: by calls' index, each call node and what it goes through
    std::uint32_t callsFile = 0;                                  // readCalls's file
    mutable std::vector<std::uint32_t> dependentBefore;          // readCalls's, see mentionsDependent
    std::uint32_t dependentFrom = 0;                              // likewise: the first and last token the counts cover
    std::uint32_t dependentTo = 0;
    mutable std::vector<const Decl*> classesSeen;                // inClass's and memberNotFound's: the classes walked
    Decl* function = nullptr;             // the function whose body is read
    std::vector<Decl*> locals;             // the locals in scope, innermost last
    std::size_t localsFloor = 0;           // the body's locals start here: those below are a body's around it
    std::vector<std::size_t> localScopes;  // where each open scope's locals start
    std::vector<std::pair<std::size_t, const Decl*>> labelUses; // the token naming a label in a `goto`, and the function it is in
    std::vector<Decl*> labels;                                  // the labels of the functions being read
    int greaterStops = 0;                  // inside template arguments: `>` ends an argument
    std::vector<std::size_t> knrNames; // the tokens of a K&R identifier list
    int linkage = 0;
    int noDeclarations = 0;
    std::vector<std::uint32_t> spellings; // scratch
    std::string text;                 // scratch
    // What prints a conversion function's type into its name (unqualifiedId), and its scratch, kept
    // from name to name: a Printer made for each name allocated its list of alias templates, so
    // reading a unit allocated in 366 of `Ipopt`'s 390 units after the first 20, and with it kept
    // in 54, each time for a file the session had not read before or a list of the run growing
    // (2026-12-19).
    Printer conversionPrinter;
    std::string conversionInside;
};

// What reads a session's units one after another, kept from one unit to the next: the index and the
// parser (renewed for each unit, it holds what the largest needed). declared, notes, functions: the
// last unit's, as Reader::read gives them; calls, unread, ambiguous: its calls and statements not
// read and left ambiguous, as Reader::readCalls gives them.
struct Reading {
    Index index;
    Words words;
    Totals totals;
    Reader parser;
    std::vector<Decl*> declared;
    std::vector<Note> notes;
    std::vector<Function> functions;
    std::vector<Call> calls;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> unread;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ambiguous;

    // session: the units' (Reader::bodiesOutside skips its bodies outside the repository unless
    // FORGE_ALL_BODIES is set, for comparison).
    explicit Reading(SourceSession& session)
        : words(session.names()), parser(index, session.names(), words, totals)
    {
        if (environmentValue("FORGE_ALL_BODIES").empty())
            parser.bodiesOutside(&session);
    }

    // Returns a reading to the state a new one is in, keeping its memory: the totals zeroed, and
    // renewKeepingTotals.
    void renew()
    {
        renewKeepingTotals();
        totals.clear();
    }

    // Returns a reading to the state a new one is in but for the totals, which go on counting,
    // keeping its memory: the index emptied, the parser renewed (Reader::renew); read empties
    // declared, notes and functions. Kept: words (the session's ids of fixed spellings, which do
    // not change).
    void renewKeepingTotals()
    {
        index.clear();
        parser.renew();
    }

    // Reads a unit, bodies included. number: from 1, a new one for each unit. Its calls are read
    // apart (Reader::readCalls), only where they are used: the call rows of `--facts`, and the
    // calls' accounting and merge of `--all --facts` and of `--all --resolved` without `--files`;
    // `forge similar` reads units through FunctionReader without them.
    void read(const SourceUnit& unit, std::uint32_t number)
    {
        declared.clear();
        functions.clear();
        parser.read(unit, number, unit.mode, declared, Reader::Pass::both, &notes, &functions);
    }
};

// The rows of a unit, `--facts`'s or `--resolved`'s, and what they are found and printed with, kept
// from one unit to the next: a unit read again once warm allocates nothing. A row is where, what
// kind of fact (its rank orders the facts of one place), and its text after the place, a stretch of
// `text`. Made for each unit, with a string for each row, they allocated 17,575,664 times in
// `Ipopt`'s 390 units after the first 20 (17,298,524 of them the map of each entity's first
// declaration); kept, 4,590 times, each a file's line table built the first time a place in it is
// printed or a kept list growing (`--all --facts`, 2026-12-19). A kind of fact is a function that
// adds its rows (add) with the printer.
struct UnitRows {
    struct Row {
        int line = 0;
        int column = 0;
        int rank = 0;
        std::size_t order = 0;
        std::size_t begin = 0; // its text in `text`: to end, set once the rows are all added
        std::size_t end = 0;
    };
    Printer printer;
    std::string text;
    std::vector<Row> rows;
    std::vector<bool> declaring;      // referenceFacts: by token, whether it declares
    KeyTable firstRead;               // referenceFacts: an entity to the first of its declarations read (its place in declared)
    std::vector<const Node*> pending; // spanFacts: the nodes not yet visited
    std::vector<const Decl*> at;      // tokenRows: by token, the declaration it names

    // Rows of session's units, printed with names.
    UnitRows(const SourceNames& names, SourceSession* session)
        : printer(names, session, 0, false)
    {
    }

    // Starts a row: its text is what is appended to the string returned until the next row starts.
    std::string& add(int line, int column, int rank, std::size_t order)
    {
        rows.push_back(Row{ line, column, rank, order, text.size(), 0 });
        return text;
    }

    std::string_view textOf(const Row& row) const { return std::string_view(text).substr(row.begin, row.end - row.begin); }
};

// The facts of the declarations a unit read in its own file.
void declarationFacts(UnitRows& rows, std::span<Decl* const> declared)
{
    const Printer& printer = rows.printer;
    for (const Decl* decl : declared) {
        if (decl->file != printer.mainFile || decl->name == 0)
            continue;
        const auto [line, column] = printer.position(decl->file, decl->offset);
        std::string& text = rows.add(line, column, 0, decl->token);
        text += "decl\t";
        text += declKindNames[static_cast<std::size_t>(decl->kind)];
        text += '\t';
        printer.appendName(text, decl);
        switch (decl->kind) {
        case DeclKind::variable:
        case DeclKind::local:
        case DeclKind::parameter:
        case DeclKind::field:
        case DeclKind::binding:   {
            std::string& type = rows.add(line, column, 2, decl->token);
            type += "type\t";
            if (decl->type == nullptr)
                type += '?';
            else
                printer.appendType(type, decl->type);
            break;
        }
        default: break;
        }
    }
}

// Fills rows.firstRead with the first declaration a unit read of each entity, by the entity: the
// one a ref row names, as clang's canonical declaration is per translation unit. declared is in the
// order the unit read its declarations; the table gives a declaration's place in it.
void firstReadOf(UnitRows& rows, std::span<Decl* const> declared)
{
    KeyTable& firstRead = rows.firstRead;
    firstRead.clear();
    for (std::size_t d = 0; d < declared.size(); ++d)
        firstRead.add(reinterpret_cast<std::uintptr_t>(entityOf(declared[d])), static_cast<std::uint32_t>(d));
}

// Appends what a name refers to, as a ref row gives it: the place of the declaration it names (the
// entity's first declaration the unit read, rows.firstRead over declared), `implicit` for a special
// member the language declares, `overloads:` and a qualified name for several functions, `?` when
// lookup found none. ref, decl: the name's note's.
void appendReference(const UnitRows& rows, std::span<Decl* const> declared, Ref ref, const Decl* decl, std::string& text)
{
    const Printer& printer = rows.printer;
    if (decl != nullptr)
        if (const std::uint32_t first = rows.firstRead.find(reinterpret_cast<std::uintptr_t>(entityOf(decl))); first != KeyTable::none)
            decl = declared[first];
    if (ref == Ref::implicit) {
        text += "implicit";
    } else if (ref == Ref::overloads) {
        // The set by its qualified name: that of the first candidate lookup found, which is in the
        // first scope it searched that has one.
        text += "overloads:";
        if (decl != nullptr)
            printer.appendName(text, decl);
    } else if (ref != Ref::declaration || decl == nullptr) {
        text += '?';
    } else if (decl->file == printer.mainFile) {
        const auto [declLine, declColumn] = printer.position(decl->file, decl->offset);
        Printer::appendInteger(text, static_cast<std::uint64_t>(declLine));
        text += ':';
        Printer::appendInteger(text, static_cast<std::uint64_t>(declColumn));
    } else {
        printer.appendPlace(text, decl->file, decl->offset);
    }
}

// The facts of the names of the unit's own file that refer: each name the parser looked up and that
// declares nothing, with what it refers to (appendReference).
void referenceFacts(UnitRows& rows, const SourceUnit& unit, std::span<Decl* const> declared, std::span<const Note> notes)
{
    const Printer& printer = rows.printer;
    std::vector<bool>& declaring = rows.declaring;
    declaring.assign(unit.tokens.size(), false);
    for (const Decl* decl : declared)
        if (decl->name != 0 && decl->token < declaring.size())
            declaring[decl->token] = true;
    for (std::size_t i = 0; i < unit.tokens.size() && i < notes.size(); ++i) {
        if (notes[i].ref == Ref::none || declaring[i])
            continue;
        const auto [file, offset] = programPlace(unit, unit.tokens[i]);
        if (file != printer.mainFile)
            continue;
        const auto [line, column] = printer.position(file, offset);
        std::string& text = rows.add(line, column, 1, i);
        text += "ref\t";
        appendReference(rows, declared, notes[i].ref, notes[i].decl, text);
    }
}

// The facts of the calls of the unit's own file (README "forge tokens --resolved"): `call`, kind,
// callee, caller and macro, a tab apart, at each Call's place. callee: as appendReference gives the
// name called through, `?` for none. caller: by its decl row's name; a lambda's call operator as
// `lambda@<place>::operator()`, its closure's type row and the operator's name, as decl rows have
// no row for either; `-` for none. macro: the outermost macro the callee's name came from, `-` for
// none, so that every call row has the same fields. declared: as referenceFacts's, which fills
// rows.firstRead first.
void callFacts(UnitRows& rows, std::span<Decl* const> declared, std::span<const Call> calls)
{
    const Printer& printer = rows.printer;
    for (const Call& call : calls) {
        const auto [line, column] = printer.position(call.file, call.offset);
        std::string& text = rows.add(line, column, 7, call.token);
        text += "call\t";
        text += callKindNames[static_cast<std::size_t>(call.kind)];
        text += '\t';
        appendReference(rows, declared, call.ref, call.callee, text);
        text += '\t';
        if (call.caller == nullptr) {
            text += '-';
        } else if (call.caller->flags & declClosure) {
            text += "lambda@";
            printer.appendPlace(text, call.caller->file, call.caller->offset);
            text += "::operator()";
        } else {
            printer.appendName(text, call.caller);
        }
        text += '\t';
        if (call.macro != 0)
            text += printer.names.text(call.macro);
        else
            text += '-';
    }
}

// The call accounting of a run (README "forge tokens --resolved"): the calls of the units' own
// files (those the call rows of `--all --facts` give) by what the parser makes of them
// (CallResolution), and the statements and expressions not read there and the statements left
// ambiguous between a declaration and an expression, which may hide calls. A header is counted as a
// unit of its own, not in each unit that includes it. Counts only, in fixed arrays: nothing is made
// per call.
struct CallAccounting {
    std::size_t calls[static_cast<std::size_t>(CallResolution::count)] = {};
    std::size_t unreadStatements = 0;
    std::size_t ambiguousStatements = 0;
    std::size_t multipleDefinitions = 0; // resolved calls the merge found several definitions for (FunctionMerge)

    // Adds a unit's calls and the places of its statements not read and left ambiguous, those of
    // its own file (Reader::readCalls).
    void add(std::span<const Call> unitCalls, std::span<const std::pair<std::uint32_t, std::uint32_t>> unread,
             std::span<const std::pair<std::uint32_t, std::uint32_t>> ambiguous)
    {
        for (const Call& call : unitCalls)
            ++calls[static_cast<std::size_t>(call.resolution)];
        unreadStatements += unread.size();
        ambiguousStatements += ambiguous.size();
    }

    // Appends its two lines: the calls, resolved, through a pointer and unresolved by kind (the
    // merge's multipleDefinitions last), which sum to the calls; then the statements not read and
    // those left ambiguous, and the kinds the design names that the parser does not give yet, as
    // not counted (a 0 would read as checked).
    void append(std::string& text) const
    {
        const auto count = [&](CallResolution resolution) { return calls[static_cast<std::size_t>(resolution)]; };
        std::size_t total = 0;
        for (const std::size_t n : calls)
            total += n;
        const std::size_t resolved = count(CallResolution::resolved) - multipleDefinitions;
        const std::size_t unresolved = total - resolved - count(CallResolution::pointer);
        text += "calls ";
        Printer::appendInteger(text, total);
        text += " in the units' own files: resolved ";
        Printer::appendInteger(text, resolved);
        text += ", pointer ";
        Printer::appendInteger(text, count(CallResolution::pointer));
        text += " (awaiting pointer flow), unresolved ";
        Printer::appendInteger(text, unresolved);
        for (std::size_t kind = static_cast<std::size_t>(CallResolution::unknownName); kind < std::size(calls); ++kind) {
            text += kind == static_cast<std::size_t>(CallResolution::unknownName) ? " (" : ", ";
            text += callResolutionNames[kind];
            text += ' ';
            Printer::appendInteger(text, calls[kind]);
        }
        text += ", multipleDefinitions ";
        Printer::appendInteger(text, multipleDefinitions);
        text += ")\nunreadStatement ";
        Printer::appendInteger(text, unreadStatements);
        text += ", ambiguousStatement ";
        Printer::appendInteger(text, ambiguousStatements);
        text += "; not counted yet: castPointer and emptyPointerSet (need pointer flow), calls in default and template arguments (not read)\n";
    }
};

// The merge of a run's units (README "forge tokens --resolved"): the functions the units' own files
// define and the calls there that resolved to one function, by the function's key (keyOf), kept
// from unit to unit and matched after the last one (finish). A header's functions are recorded
// once, from the header's own unit. What it keeps grows with the run, and nothing else: a key
// already in the pool allocates nothing, nor does a function or a call once the lists have grown.
struct FunctionMerge {
    // keys: by key id, each key's text in chars, the next key of the same hash (byHash finds the
    // newest) and, for a key a call has, the id in qualifiedNames of its function's qualified name
    // (nameOf); key: the one being built.
    struct Key {
        std::uint32_t from = 0;
        std::uint32_t size = 0;
        std::uint32_t next = none32;
        std::uint32_t name = none32;
    };
    std::string chars;
    std::vector<Key> keys;
    KeyTable byHash;
    std::string key;
    // The qualified names of the functions of the calls' keys and of the definitions without a key
    // (unkeyedNames, by their ids, sorted by finish); name: the one being built.
    SourceNames qualifiedNames;
    std::vector<std::uint32_t> unkeyedNames;
    std::string name;

    // A function a unit's own file defines: its key, its name's place, the hash of its body's
    // tokens (bodyHash) and whether one definition may stand in each unit (an inline function, a
    // template or a member of one: sharable).
    struct Definition {
        std::uint32_t key = 0;
        std::uint32_t file = 0;
        std::uint32_t offset = 0;
        std::uint32_t hash : 31 = 0;
        std::uint32_t sharable : 1 = 0;
    };
    // A call of a unit's own file, at its callee's name, to one function.
    struct CallSite {
        std::uint32_t key = 0;
        std::uint32_t file = 0;
        std::uint32_t offset = 0;
    };
    std::vector<Definition> definitions;
    std::vector<CallSite> calls;
    // The unit's explicit specializations of functions, by scope and name, sorted: a call the
    // parser resolved to a template of one of them may call the specialization (the parser does not
    // choose among them), so it is unlinkable.
    std::vector<std::pair<const Decl*, std::uint32_t>> specialized;

    // What finish counts (the merge line, append). links across units: calls whose function has its
    // definition in another unit's own file; within the unit: in the calling unit's own file (one
    // of them, for a sharable function defined in several); to no repository definition: none
    // defined in a unit's own file; multipleDefinitions: a function that is not sharable defined in
    // several; unlinkable: a call whose callee has no key (keyOf), counted as the units are read,
    // or whose key two places of one file define (finish). unkeyed: the definitions of the units'
    // own files whose function has no key, counted as the units are read (a header that is not
    // self-contained, read alone, gives `?` for the types its including file declares); toUnkeyed:
    // the calls to no repository definition whose function's qualified name is a definition's
    // without a key, which are not counted in nowhere (the call may be that definition's, which a
    // key does not say).
    std::size_t entities = 0;
    std::size_t unkeyed = 0;
    std::size_t across = 0;
    std::size_t within = 0;
    std::size_t nowhere = 0;
    std::size_t toUnkeyed = 0;
    std::size_t multipleDefinitions = 0;
    std::size_t unlinkable = 0;
    std::size_t odr = 0;
    double addSeconds = 0;    // adding the units, part of the parse's seconds
    double finishSeconds = 0;
    // finish's orders, which no order of the units changes: the key ids by their text in byte order;
    // each file's rank by its path in byte order (none32 for a file with no definition or call), and
    // those files.
    std::vector<std::uint32_t> keyOrder;
    std::vector<std::uint32_t> fileRank;
    std::vector<std::uint32_t> ranked;

    Printer printer; // the keys' types and names, every place with its path (mainFile none)

    FunctionMerge(const SourceNames& names, SourceSession& session)
        : printer(names, &session, none32, false)
    {
    }

    // Adds the functions that unit's own file (file) defines and the calls there that resolved to
    // one function, as reading read them.
    void add(const Reading& reading, const SourceUnit& unit, std::uint32_t file)
    {
        const auto from = std::chrono::steady_clock::now();
        const bool c = unit.mode.c;
        specialized.clear();
        for (const Decl* decl : reading.index.decls)
            if (isFunctionDecl(decl->kind) && (decl->flags & declSpecialization))
                specialized.emplace_back(entityOf(decl)->parent, decl->name);
        std::ranges::sort(specialized);
        for (const Function& function : reading.functions) {
            const Decl* decl = function.decl;
            if (decl == nullptr || decl->file != file || !isFunctionDecl(decl->kind))
                continue;
            if (!keyOf(decl, c)) {
                ++unkeyed;
                unkeyedNames.push_back(nameOf(decl, c));
                continue;
            }
            Definition made;
            made.key = intern();
            made.file = decl->file;
            made.offset = decl->offset;
            made.hash = bodyHash(unit, function);
            made.sharable = sharable(decl) ? 1 : 0;
            definitions.push_back(made);
        }
        for (const Call& call : reading.calls) {
            if (call.resolution != CallResolution::resolved || call.ref != Ref::declaration || call.callee == nullptr ||
                !isFunctionDecl(call.callee->kind))
                continue;
            const Decl* callee = entityOf(call.callee);
            if (!keyOf(call.callee, c) || ((callee->flags & declTemplate) && std::ranges::binary_search(specialized, std::pair(callee->parent, callee->name)))) {
                ++unlinkable;
                continue;
            }
            const std::uint32_t k = intern();
            if (keys[k].name == none32)
                keys[k].name = nameOf(call.callee, c);
            calls.push_back({ k, call.file, call.offset });
        }
        addSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
    }

    // Matches the calls to the definitions by key, after the last unit: both sorted, then one pass.
    // A key two places of one file define is two functions' (a file's definitions come from one
    // unit, where one function is defined once): overloads that differ in what the key leaves out,
    // a template's constraints or the kinds of its parameters (`fmt`: before this rule and keyOf's
    // for members of class specializations, the first 12 of its 107 odr keys were such pairs, all
    // in `base.h`). Its calls are unlinkable, and it is neither an entity nor odr. The two are not
    // one function's alternatives under configuration, as `forge tokens` reads only the arm of each
    // `#if` its configuration takes (FunctionReader alone reads the others): every such pair was
    // under one arm, none under two arms of one conditional, in Forge (0 pairs), `fmt` (64), `re2`
    // (150, GoogleTest's `TEST` read as a function) and `Ipopt` (0). When tokens reads the arms not
    // taken (parse.md "Inactive arms"), a pair under two arms of one conditional is one function
    // with a definition for each arm, not this.
    // section: when given, the buffer the `== merged` section is written from (README "forge tokens
    // --resolved"): by key in byte order, then by place, path in byte order then offset, so that it
    // is the same in any order of the units, which give the keys' and the files' ids in the order
    // they read them; a key's entity row, then its odr row, then its link rows. write: given the
    // buffer whenever it holds half its capacity or more after a row, and at the end; the buffer is
    // emptied after each. The section grows with the repository's functions and calls, a buffer of
    // a unit's rows does not: so it keeps its capacity (at least `mergedPart`) and grows only for a
    // row longer than half of it.
    template <class Write>
    void finish(std::string* section, Write&& write)
    {
        const auto from = std::chrono::steady_clock::now();
        std::size_t part = 0; // write the buffer when it holds this much
        if (section != nullptr) {
            section->reserve(mergedPart);
            part = section->capacity() / 2;
        }
        const auto rowEnd = [&] {
            if (section->size() >= part) {
                write(*section);
                section->clear();
            }
        };
        keyOrder.resize(keys.size());
        for (std::uint32_t k = 0; k < keyOrder.size(); ++k)
            keyOrder[k] = k;
        std::ranges::sort(keyOrder, {}, [this](std::uint32_t k) { return textOf(k); });
        std::vector<std::uint32_t> rank(keys.size());
        for (std::uint32_t r = 0; r < keyOrder.size(); ++r)
            rank[keyOrder[r]] = r;
        std::uint32_t files = 0;
        for (Definition& made : definitions) {
            made.key = rank[made.key];
            files = std::max(files, made.file + 1);
        }
        for (CallSite& call : calls) {
            call.key = rank[call.key];
            files = std::max(files, call.file + 1);
        }
        std::ranges::sort(unkeyedNames);
        fileRank.assign(files, none32);
        ranked.clear();
        const auto see = [&](std::uint32_t file) {
            if (fileRank[file] == none32) {
                fileRank[file] = 0;
                ranked.push_back(file);
            }
        };
        for (const Definition& made : definitions)
            see(made.file);
        for (const CallSite& call : calls)
            see(call.file);
        std::ranges::sort(ranked, {}, [this](std::uint32_t file) { return printer.session->shown(printer.session->path(file)); });
        for (std::uint32_t r = 0; r < ranked.size(); ++r)
            fileRank[ranked[r]] = r;
        std::ranges::sort(definitions, {}, [this](const Definition& a) { return std::tuple(a.key, fileRank[a.file], a.offset); });
        std::ranges::sort(calls, {}, [this](const CallSite& a) { return std::tuple(a.key, fileRank[a.file], a.offset); });
        if (section != nullptr)
            *section += "==\tmerged\n";
        std::size_t d = 0;
        std::size_t c = 0;
        while (d < definitions.size() || c < calls.size()) {
            const std::uint32_t at = std::min(d < definitions.size() ? definitions[d].key : none32, c < calls.size() ? calls[c].key : none32);
            std::size_t dEnd = d;
            bool shared = false;
            bool differ = false;
            bool collides = false;
            for (; dEnd < definitions.size() && definitions[dEnd].key == at; ++dEnd) {
                shared = shared || definitions[dEnd].sharable;
                differ = differ || definitions[dEnd].hash != definitions[d].hash;
                collides = collides || (dEnd > d && definitions[dEnd].file == definitions[dEnd - 1].file && definitions[dEnd].offset != definitions[dEnd - 1].offset);
            }
            if (dEnd > d && !collides) {
                ++entities;
                if (section != nullptr) {
                    *section += "entity\t";
                    *section += textOf(keyOrder[at]);
                    for (std::size_t i = d; i < dEnd; ++i) {
                        *section += '\t';
                        printer.appendPlace(*section, definitions[i].file, definitions[i].offset);
                    }
                    *section += '\n';
                    rowEnd();
                }
            }
            if (shared && differ && !collides) {
                ++odr;
                if (section != nullptr) {
                    // The first definition and the first whose body differs from it.
                    std::size_t other = d + 1;
                    while (definitions[other].hash == definitions[d].hash)
                        ++other;
                    *section += "odr\t";
                    *section += textOf(keyOrder[at]);
                    *section += '\t';
                    printer.appendPlace(*section, definitions[d].file, definitions[d].offset);
                    *section += '\t';
                    printer.appendPlace(*section, definitions[other].file, definitions[other].offset);
                    *section += '\n';
                    rowEnd();
                }
            }
            const bool several = !shared && dEnd - d > 1;
            for (; c < calls.size() && calls[c].key == at; ++c) {
                if (collides) {
                    ++unlinkable;
                } else if (dEnd == d) {
                    ++(std::ranges::binary_search(unkeyedNames, keys[keyOrder[at]].name) ? toUnkeyed : nowhere);
                } else if (several) {
                    ++multipleDefinitions;
                } else {
                    bool same = false;
                    for (std::size_t i = d; i < dEnd; ++i)
                        same = same || definitions[i].file == calls[c].file;
                    ++(same ? within : across);
                    if (!same && section != nullptr) {
                        // To the first definition, by place, of a function several units define.
                        *section += "link\t";
                        printer.appendPlace(*section, calls[c].file, calls[c].offset);
                        *section += '\t';
                        *section += textOf(keyOrder[at]);
                        *section += '\t';
                        printer.appendPlace(*section, definitions[d].file, definitions[d].offset);
                        *section += '\n';
                        rowEnd();
                    }
                }
            }
            d = dEnd;
        }
        if (section != nullptr && !section->empty()) {
            write(*section);
            section->clear();
        }
        finishSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
    }

    // Appends the merge line.
    void append(std::string& text) const
    {
        const std::pair<std::string_view, std::size_t> counts[] = { { "merge: keys ", keys.size() },
                                                                    { ", entities ", entities },
                                                                    { ", definitions without a key ", unkeyed },
                                                                    { ", links across units ", across },
                                                                    { ", within the unit ", within },
                                                                    { ", to no repository definition ", nowhere },
                                                                    { ", to a definition without a key ", toUnkeyed },
                                                                    { ", unlinkable ", unlinkable },
                                                                    { ", odr ", odr } };
        for (const auto& [label, value] : counts) {
            text += label;
            Printer::appendInteger(text, value);
        }
        text += '\n';
    }

    // Writes decl's key into key and returns whether it may be linked (parse.md "Identity across
    // runs"): the qualified name; a template's parameters `<$depth.index, ...>`; the parameters'
    // types in the facts spelling with their top-level `const` and `volatile` left out and an array
    // or a function as the pointer it adjusts to (the same function either way); the function's
    // `const`, `volatile`, `&` or `&&`. A function of a C unit or one declared `extern "C"`: its
    // name alone, as C links by name. Internal linkage (`static` at namespace scope, an unnamed
    // namespace): `@` and the repository-relative path of its first declaration's file. Not
    // linkable: an explicit specialization or instantiation, a lambda's function, a local class's
    // member, a member of a class's explicit or partial specialization (its key would be the
    // template's members'; the index design's C3 closes this by keying specializations by their
    // arguments), and a key with an unknown part (`?`, `?::`), as two unknowns would otherwise
    // meet. The entity's first declaration is keyed, so that a definition and the declarations a
    // call names give one key. c: the unit is C.
    bool keyOf(const Decl* decl, bool c)
    {
        key.clear();
        const Decl* entity = entityOf(decl);
        std::uint64_t flags = 0;
        for (const Decl* at = decl; at != nullptr; at = at->previous)
            flags |= at->flags;
        if (flags & (declSpecialization | declInstantiation | declClosure | declUnknownScope))
            return false;
        bool internal = (flags & declStatic) && entity->parent != nullptr && entity->parent->kind == DeclKind::namespace_;
        for (const Decl* at = entity->parent; at != nullptr; at = at->parent) {
            if (isFunctionDecl(at->kind) || (at->flags & declSpecialization))
                return false;
            if (at->kind == DeclKind::namespace_ && at->name == 0 && at->parent != nullptr)
                internal = true; // an unnamed namespace: the global one has no parent
        }
        if (c || (flags & declExternC)) {
            key += printer.names.text(entity->name);
        } else {
            const Type* type = entity->type;
            if (type == nullptr || type->kind != TypeKind::function)
                return false;
            printer.appendName(key, entity);
            for (std::size_t i = 0; i < entity->templateParameters.size(); ++i) {
                key += i == 0 ? "<$" : ", $";
                Printer::appendInteger(key, entity->templateParameters[i]->depth);
                key += '.';
                Printer::appendInteger(key, entity->templateParameters[i]->index);
                if (i + 1 == entity->templateParameters.size())
                    key += '>';
            }
            key += '(';
            for (std::size_t i = 0; i < type->parameters.size(); ++i) {
                if (i > 0)
                    key += ", ";
                appendParameter(type->parameters[i]->type);
            }
            if (type->flags & functionVariadic)
                key += type->parameters.empty() ? "..." : ", ...";
            key += ')';
            Printer::appendQualifiers(key, type->qualifiers, false);
            if (type->flags & functionLvalueQualified)
                key += " &";
            if (type->flags & functionRvalueQualified)
                key += " &&";
        }
        if (internal) {
            key += '@';
            key += printer.session->shown(printer.session->path(entity->file)); // '/' separated
        }
        return key.find('?') == std::string::npos;
    }

    // The id in qualifiedNames of decl's qualified name, as its key would begin (keyOf): the name
    // alone for C or `extern "C"`, else qualified from the global namespace. c: the unit is C.
    std::uint32_t nameOf(const Decl* decl, bool c)
    {
        name.clear();
        const Decl* entity = entityOf(decl);
        std::uint64_t flags = 0;
        for (const Decl* at = decl; at != nullptr; at = at->previous)
            flags |= at->flags;
        if (c || (flags & declExternC))
            name += printer.names.text(entity->name);
        else
            printer.appendName(name, entity);
        return qualifiedNames.id(name);
    }

    // Appends a parameter's type as the key gives it: the type a typedef names (whose qualifiers
    // are top-level too) without its top-level qualifiers, an array or a function as a pointer.
    void appendParameter(const Type* type)
    {
        while (type != nullptr && type->kind == TypeKind::declared && type->decl != nullptr &&
               (type->decl->kind == DeclKind::typedef_ || type->decl->kind == DeclKind::alias) && type->decl->type != nullptr &&
               type->decl->templateParameters.empty())
            type = type->decl->type;
        if (type == nullptr) {
            key += '?';
            return;
        }
        Type adjusted;
        if (type->kind == TypeKind::array || type->kind == TypeKind::function) {
            adjusted.kind = TypeKind::pointer;
            adjusted.inner = type->kind == TypeKind::array ? type->inner : type;
        } else {
            adjusted = *type;
            adjusted.qualifiers = 0;
        }
        printer.appendType(key, &adjusted);
    }

    // The text of the key whose id is k.
    std::string_view textOf(std::uint32_t k) const { return std::string_view(chars).substr(keys[k].from, keys[k].size); }

    // The key's id: an equal key's, or a new one.
    std::uint32_t intern()
    {
        std::uint64_t hash = 0xcbf29ce484222325ull; // FNV-1a, 64 bits
        for (const char ch : key)
            hash = (hash ^ static_cast<unsigned char>(ch)) * 0x100000001b3ull;
        if (hash == ~std::uint64_t{ 0 })
            hash = 0; // KeyTable's empty slot
        const std::uint32_t newest = byHash.find(hash);
        for (std::uint32_t k = newest; k != none32; k = keys[k].next)
            if (textOf(k) == key)
                return k;
        const auto made = static_cast<std::uint32_t>(keys.size());
        keys.push_back({ static_cast<std::uint32_t>(chars.size()), static_cast<std::uint32_t>(key.size()), newest });
        chars += key;
        byHash.put(hash, made);
        return made;
    }

    // FNV-1a over the spellings of a function's tokens, from its body's first to its last, those of
    // inactive branches and pragmas left out: two definitions under one key whose hashes differ
    // read differently (odr).
    static std::uint32_t bodyHash(const SourceUnit& unit, const Function& function)
    {
        std::uint64_t hash = 0xcbf29ce484222325ull;
        for (std::size_t i = function.first; i <= function.last && i < unit.tokens.size(); ++i) {
            const SourceToken& token = unit.tokens[i];
            if ((token.flags & tokenInactive) || token.kind == TokenKind::pragma)
                continue;
            hash = (hash ^ token.spelling) * 0x100000001b3ull;
        }
        return static_cast<std::uint32_t>((hash ^ (hash >> 32)) & 0x7fffffffu);
    }

    // Whether a definition of decl may stand in each unit that uses it: an inline function
    // (written, `constexpr`, a member or friend defined in its class), a template or a member of a
    // class template.
    static bool sharable(const Decl* decl)
    {
        std::uint64_t flags = 0;
        for (const Decl* at = decl; at != nullptr; at = at->previous)
            flags |= at->flags;
        if ((flags & (declInline | declConstexpr | declConsteval | declTemplate)) || (decl->flags & declFriend))
            return true;
        if (decl->previous == nullptr && decl->parent != nullptr && isRecord(decl->parent->kind))
            return true; // defined in its class
        for (const Decl* at = decl->parent; at != nullptr; at = at->parent)
            if (at->flags & declTemplate)
                return true;
        return false;
    }
};

// The facts of the operators of the unit's own file: each token the parser read as an operator of
// an expression, with its role.
void operatorFacts(UnitRows& rows, const SourceUnit& unit, std::span<const Note> notes)
{
    const Printer& printer = rows.printer;
    for (std::size_t i = 0; i < unit.tokens.size() && i < notes.size(); ++i) {
        if (!isOperatorRole(notes[i].role) || notes[i].status == Status::ambiguous || notes[i].status == Status::fallback)
            continue;
        const auto [file, offset] = programPlace(unit, unit.tokens[i]);
        if (file != printer.mainFile)
            continue;
        const auto [line, column] = printer.position(file, offset);
        std::string& text = rows.add(line, column, 4, i);
        text += "op\t";
        text += roleNames[static_cast<std::size_t>(notes[i].role)];
    }
}

// The name a span row gives a node, empty for a node that has no span row: the statements and the
// expressions clang's syntax tree has a node of its own for, with an operator's by its role.
std::string_view spanName(const Node* node)
{
    switch (node->kind) {
    case NodeKind::compound:             return "compound";
    case NodeKind::nullStatement:        return "null";
    case NodeKind::declarationStatement: return "declaration";
    case NodeKind::ifStatement:          return "if";
    case NodeKind::switchStatement:      return "switch";
    case NodeKind::caseLabel:            return "case";
    case NodeKind::defaultLabel:         return "default";
    case NodeKind::whileStatement:       return "while";
    case NodeKind::doStatement:          return "do";
    case NodeKind::forStatement:         return "for";
    case NodeKind::rangeForStatement:    return "range-for";
    case NodeKind::returnStatement:      return "return";
    case NodeKind::breakStatement:       return "break";
    case NodeKind::continueStatement:    return "continue";
    case NodeKind::gotoStatement:        return "goto";
    case NodeKind::label:                return "label";
    case NodeKind::tryStatement:         return "try";
    case NodeKind::catchClause:          return "catch";
    case NodeKind::unary:
    case NodeKind::binary:
    case NodeKind::assignment:           return isOperatorRole(node->role) ? roleNames[static_cast<std::size_t>(node->role)] : std::string_view();
    case NodeKind::conditional:          return "conditional";
    case NodeKind::call:                 return "call";
    case NodeKind::subscript:            return "subscript";
    case NodeKind::member:               return "member";
    case NodeKind::arrow:                return "arrow";
    case NodeKind::cast:                 return "cast";
    case NodeKind::functionalCast:       return "functionalCast";
    case NodeKind::namedCast:            return "namedCast";
    case NodeKind::sizeofExpression:     return "sizeof";
    case NodeKind::alignofExpression:    return "alignof";
    case NodeKind::typeidExpression:     return "typeid";
    case NodeKind::noexceptExpression:   return "noexcept";
    case NodeKind::newExpression:        return "new";
    case NodeKind::deleteExpression:     return "delete";
    case NodeKind::throwExpression:      return "throw";
    case NodeKind::lambda:               return "lambda";
    case NodeKind::parenthesised:        return "parenthesised";
    default:                             return {};
    }
}

// The last token of a node's span, as clang's ranges end: a declaration's and a null statement's
// `;` is theirs, as a compound statement's `}`; a statement that holds another (a label, `case`,
// `if`, a loop) ends where the last it holds ends; any other statement ends before its `;`.
std::uint32_t spanEnd(const SourceUnit& unit, const Node* node)
{
    switch (node->kind) {
    case NodeKind::caseLabel:
    case NodeKind::defaultLabel:
    case NodeKind::label:
    case NodeKind::ifStatement:
    case NodeKind::whileStatement:
    case NodeKind::forStatement:
    case NodeKind::rangeForStatement:
    case NodeKind::switchStatement:   {
        const Node* last = node->child;
        while (last != nullptr && last->next != nullptr)
            last = last->next;
        if (last != nullptr && last->kind != NodeKind::name && !spanName(last).empty())
            return spanEnd(unit, last);
        break;
    }
    default: break;
    }
    std::uint32_t last = node->last;
    const bool own = node->kind == NodeKind::declarationStatement || node->kind == NodeKind::nullStatement || node->kind == NodeKind::compound;
    if (!own && last > node->first && unit.tokens[last].kind == TokenKind::punctuator && unit.tokens[last].punctuator == Punctuator::semicolon) {
        do
            --last;
        while (last > node->first && ((unit.tokens[last].flags & tokenInactive) || unit.tokens[last].kind == TokenKind::pragma));
    }
    return last;
}

// The span facts of the trees of a unit: each node that has a span row (spanName), at its first
// token, with its last. A statement that ends in `;` ends before it, as clang's ranges do, but for
// a declaration and a null statement, whose `;` is theirs.
void spanFacts(UnitRows& rows, const SourceUnit& unit, std::span<const Function> functions, std::span<Node* const> loose)
{
    const Printer& printer = rows.printer;
    std::vector<const Node*>& pending = rows.pending;
    pending.clear();
    for (const Function& function : functions)
        pending.push_back(function.body);
    for (const Node* node : loose)
        pending.push_back(node);
    while (!pending.empty()) {
        const Node* node = pending.back();
        pending.pop_back();
        if (node == nullptr)
            continue;
        for (const Node* child = node->child; child != nullptr; child = child->next)
            pending.push_back(child);
        const std::string_view name = spanName(node);
        if (name.empty() || node->first >= unit.tokens.size() || node->last >= unit.tokens.size())
            continue;
        const std::uint32_t last = spanEnd(unit, node);
        const auto [file, offset] = programPlace(unit, unit.tokens[node->first]);
        if (file != printer.mainFile)
            continue;
        const auto [line, column] = printer.position(file, offset);
        const auto [lastFile, lastOffset] = programPlace(unit, unit.tokens[last]);
        const auto [lastLine, lastColumn] = printer.position(lastFile, lastOffset);
        std::string& text = rows.add(line, column, 6, (std::size_t{ node->first } << 32) | (0xFFFFFFFFu - last));
        text += "span\t";
        text += name;
        text += '\t';
        Printer::appendInteger(text, static_cast<std::uint64_t>(lastLine));
        text += ':';
        Printer::appendInteger(text, static_cast<std::uint64_t>(lastColumn));
    }
}

// The rows of `--resolved`: each token that stands in the unit's own file with what it is, at its
// place in the program (a macro's token at the call it came from). A token that declares says so
// with the declaration's kind, name and type; a token of an inactive branch says `inactive`; any
// other `-` until the function bodies are read.
void tokenRows(UnitRows& rows, const SourceUnit& unit, std::span<Decl* const> declared, std::span<const Note> notes)
{
    const Printer& printer = rows.printer;
    std::vector<const Decl*>& at = rows.at;
    at.assign(unit.tokens.size(), nullptr);
    for (const Decl* decl : declared)
        if (decl->name != 0 && decl->token < at.size())
            at[decl->token] = decl;
    for (std::size_t i = 0; i < unit.tokens.size(); ++i) {
        const SourceToken& token = unit.tokens[i];
        const auto [file, offset] = programPlace(unit, token);
        if (file != printer.mainFile || token.kind == TokenKind::pragma)
            continue;
        const auto [line, column] = printer.position(file, offset);
        std::string& text = rows.add(line, column, 0, rows.rows.size());
        std::string_view spelling = printer.names.text(token.spelling);
        for (char c : spelling)
            text += c == '\n' ? std::string_view("\\n") : c == '\t' ? std::string_view("\\t")
                                                                    : std::string_view(&c, 1);
        text += '\t';
        if (token.flags & tokenInactive) {
            text += "inactive";
        } else if (const Decl* decl = at[i]) {
            text += "decl\t";
            text += declKindNames[static_cast<std::size_t>(decl->kind)];
            text += '\t';
            printer.appendName(text, decl);
            // Its type, or `-` for none, so that the only field a row may leave out is the last.
            text += '\t';
            if (decl->type != nullptr && !isTypeDecl(decl->kind) && decl->kind != DeclKind::namespaceAlias)
                printer.appendType(text, decl->type);
            else
                text += '-';
        } else if (i < notes.size() && notes[i].role != Role::none) {
            text += roleNames[static_cast<std::size_t>(notes[i].role)];
        } else {
            text += '-';
        }
        if (i < notes.size() && notes[i].status == Status::ambiguous)
            text += "\tambiguous";
        else if (i < notes.size() && notes[i].status == Status::fallback)
            text += "\tfallback";
    }
}

// --- forge tokens --resolved ---

constexpr std::string_view resolvedHelp =
    "usage: forge tokens <file>[:<first>-<last>] (--resolved | --facts)\n"
    "       forge tokens --all --resolved [--top N] [--files]\n"
    "       forge tokens --all --facts\n"
    "\n"
    "Read C or C++ as a compiler's front end would, without one: each unit\n"
    "preprocessed as forge tokens --expanded does, then its declarations read\n"
    "into an index of the repository. Nothing is compiled.\n"
    "\n"
    "  --resolved   each token of the file with what it is (README \"forge tokens\n"
    "               --resolved\"); with --all, the summary of the repository\n"
    "  --facts      the facts of the file a compiler also knows, one a row, as\n"
    "               the tests compare them with clang's: decl and type rows\n"
    "  --all        every C and C++ file of the repository, each as its own unit,\n"
    "               read as it reads alone, its memory freed for the next\n"
    "  --top N      how many unread declarations and examples the summary names\n"
    "               (default 10)\n"
    "  --files      with --all --resolved: each unit's rows, not the summary;\n"
    "               --all --facts: each unit's facts, `== <file>` before them\n"
    "\n"
    "Every row is fields a tab apart; a field may hold spaces. A fact row is\n"
    "<line>:<column> then one of\n"
    "  decl <kind> <name>  a declaration's name: kind namespace, class, struct,\n"
    "                      union, enum, enumerator, typedef, alias, function,\n"
    "                      method, constructor, destructor, conversion, field,\n"
    "                      variable, parameter, templateParameter, concept, using\n"
    "                      and more; name qualified from the global namespace\n"
    "  type <type>         the type of a variable, field or parameter declared\n"
    "                      there: canonical, i8 to i64, u8 to u64, long, ulong,\n"
    "                      f32, f64, char, bool, classes by qualified name, $D.I\n"
    "                      for a template's type parameter, ? for unknown\n"
    "  ref <place>         a name that declares nothing: where the entity lookup\n"
    "                      finds is first declared, <line>:<column>, or\n"
    "                      <file>:<line>:<column> in another file; implicit for a\n"
    "                      special member the class does not declare; ? when\n"
    "                      lookup finds none or several\n"
    "  op <role>           an operator and what it does there: add, deref, ...\n"
    "  span <kind> <place> a node of the tree, at its first token, to its last\n"
    "  call <kind> <callee> <caller> <macro>\n"
    "                      a call, at the callee's name: kind direct, member or\n"
    "                      pointer; callee as a ref row names it; caller the\n"
    "                      function whose body holds it, - for none; macro the\n"
    "                      outermost macro the name came from, - for none\n"
    "and with --all, == <file> before each unit's. --all --facts ends with\n"
    "== merged, then the merge's rows, by key and then by place, a place\n"
    "<path>:<line>:<column>:\n"
    "  entity <key> <place>...\n"
    "                      a key a unit's own file defines, at each definition\n"
    "  odr <key> <place> <place>\n"
    "                      its first definition and the first whose body differs\n"
    "  link <place> <key> <place>\n"
    "                      a call that links across units, to the key's first\n"
    "                      definition\n"
    "A --resolved row is\n"
    "<line>:<column>, the spelling, then decl <kind> <name> <type> (- for none),\n"
    "the role, inactive or -, then ambiguous or fallback when the token is.\n"
    "\n"
    "The summary counts files, tokens, declarations by kind, the declarations\n"
    "forge could not read (by construct, with the first --top places), the headers\n"
    "that read differently under two units, the seconds of each phase, and the\n"
    "calls of the units' own files: resolved, through a pointer, or unresolved\n"
    "by kind, the statements not read or left ambiguous there, and the merge of\n"
    "the calls with the definitions across the units, by each function's key\n"
    "(--all --facts prints these three lines on stderr; README \"forge tokens\n"
    "--resolved\").\n"
    "\n"
    "Exit 0 when the files were read; 1 when a unit reached a limit of the\n"
    "preprocessor (it is named); 2 for an argument or a file that cannot be read.\n";

// Whether a file's tokens read differently in two units: a hash of each file's tokens per unit.
struct HeaderReadings {
    std::vector<std::uint64_t> first;     // by file id: the hash of its first reading, 0 for none
    std::vector<std::uint32_t> firstUnit; // by file id: the unit (index of files) of that reading
    std::vector<std::uint32_t> otherUnit; // by file id: a unit that read it differently, none32 for none
    std::size_t differing = 0;
    // By file id: the hash of its tokens in the unit being added, kept from unit to unit. Made anew
    // for each, `add` allocated 3,150 times in 385 of `Ipopt`'s 390 units after the first 20; kept,
    // 8 times in 4 units, the lists by file growing for files no unit had read (2026-12-19).
    std::vector<std::uint64_t> hash;

    void add(const SourceUnit& unit, std::uint32_t number)
    {
        hash.clear();
        for (const SourceToken& token : unit.tokens) {
            const std::uint32_t file = programPlace(unit, token).first;
            if (file >= hash.size())
                hash.resize(file + 1, 0);
            // FNV-1a over the spelling ids and whether the token is in the program.
            std::uint64_t& h = hash[file];
            h = (h ^ (std::uint64_t{ token.spelling } << 1 | ((token.flags & tokenInactive) ? 1 : 0))) * 0x100000001b3ull;
            h = h == 0 ? 1 : h;
        }
        if (hash.size() > first.size()) {
            first.resize(hash.size(), 0);
            firstUnit.resize(hash.size(), none32);
            otherUnit.resize(hash.size(), none32);
        }
        for (std::size_t file = 0; file < hash.size(); ++file) {
            if (hash[file] == 0)
                continue;
            if (first[file] == 0) {
                first[file] = hash[file];
                firstUnit[file] = number;
            } else if (first[file] != hash[file] && otherUnit[file] == none32) {
                otherUnit[file] = number;
                ++differing;
            }
        }
    }
};

// The declarations of `--all`, whose units are each read with the index emptied, each once, as an
// index kept for every unit had them (Reader::declare): a record for each place, kind, name and
// what the declaration belongs to (`owner`; a parameter and a template parameter by place, kind and
// name alone), as many at one place as one unit reads there. What a namespace's members belong to
// is its first declaration of the run, as namespaceDefinition linked it in one index kept: by the
// first that unit read, `fmt` counted 209,775 declarations against that index's 154,254. That index
// counted 2 more on `fmt` and on `re2` (154,252 and 59,140 here): a namespace's first declaration
// made visible in a unit that read another declaration of it first was not found at its own place
// there, and was declared again (`std` at `vcruntime_new.h:25:11`, `re2` at
// `re2/pod_array.h:11:11`). A record is 20 bytes where the index kept each declaration (136) and
// all a unit made with it to the end.
struct DeclarationRecords {
    struct Record {
        std::uint32_t name = 0;
        std::uint32_t owner = 0;            // the record of what it belongs to: none32 for nothing
        std::uint32_t samePlace = none32;   // the next record at its place
        std::uint32_t unit = 0;             // the last unit that read it
        DeclKind kind = DeclKind::namespace_;
    };
    static_assert(sizeof(Record) == 20);
    // An owner no record stands for (a declaration not of the index): its declaration is new in
    // each unit, as one index kept makes it.
    static constexpr std::uint32_t ownerAnew = none32 - 1;

    std::vector<Record> records{ Record{} }; // record 0: the global namespace
    KeyTable byPlace;                        // (file, offset) to the first record there
    KeyTable namespaces;                     // (owner, name) to the first namespace record of the name there
    std::vector<std::uint32_t> recordOf;     // by the unit's Decl::id: its record, none32 before it has one

    // Gives a record to each declaration index holds, which unit (from 1, each once) read.
    void add(const Index& index, std::uint32_t unit)
    {
        recordOf.assign(index.decls.size(), none32);
        recordOf[0] = 0;
        for (const Decl* decl : index.decls)
            if (!(decl->flags & declClosure))
                recordFor(index, decl, unit);
    }

    // The record of decl, a declaration of index, which unit read: found, or made, its owner's
    // record first.
    std::uint32_t recordFor(const Index& index, const Decl* decl, std::uint32_t unit)
    {
        if (recordOf[decl->id] != none32)
            return recordOf[decl->id];
        const Decl* up = owner(decl->parent);
        std::uint32_t ownerRecord = up == nullptr                                              ? none32
                                    : up->id < index.decls.size() && index.decls[up->id] == up ? recordFor(index, up, unit)
                                                                                               : ownerAnew;
        if (ownerRecord != 0 && ownerRecord < records.size() && records[ownerRecord].kind == DeclKind::namespace_)
            ownerRecord = namespaces.find(namespaceKey(records[ownerRecord]));
        const bool parentKnownLater = decl->kind == DeclKind::parameter || decl->kind == DeclKind::templateParameter;
        const std::uint64_t key = (std::uint64_t{ decl->file } << 32) | decl->offset;
        std::uint32_t last = none32;
        for (std::uint32_t r = byPlace.find(key); r != none32; r = records[r].samePlace) {
            last = r;
            Record& record = records[r];
            if (record.kind == decl->kind && record.name == decl->name && (parentKnownLater || (record.owner == ownerRecord && ownerRecord != ownerAnew)) &&
                record.unit != unit) {
                record.unit = unit;
                return recordOf[decl->id] = r;
            }
        }
        const auto made = static_cast<std::uint32_t>(records.size());
        records.push_back(Record{ decl->name, ownerRecord, none32, unit, decl->kind });
        if (last == none32)
            byPlace.add(key, made);
        else
            records[last].samePlace = made;
        if (decl->kind == DeclKind::namespace_)
            namespaces.add(namespaceKey(records[made]), made);
        return recordOf[decl->id] = made;
    }

    // The key of namespaces for a namespace's record: its owner and name.
    static std::uint64_t namespaceKey(const Record& record) { return (std::uint64_t{ record.owner } << 32) | record.name; }
};

struct Arguments {
    bool all = false;
    bool facts = false;
    bool resolved = false;
    bool files = false; // with --all --resolved: each unit's rows, not the summary
    std::size_t top = 10;
    std::string_view target;
};

std::expected<Arguments, std::string> readArguments(std::span<const std::string_view> args)
{
    Arguments parsed;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view argument = args[i];
        if (argument == "--resolved") {
            parsed.resolved = true;
        } else if (argument == "--facts") {
            parsed.facts = true;
        } else if (argument == "--all") {
            parsed.all = true;
        } else if (argument == "--files") {
            parsed.files = true;
        } else if (argument == "--top" || argument.starts_with("--top=")) {
            const std::string_view value = argument.size() > 5 ? argument.substr(6) : i + 1 < args.size() ? args[++i]
                                                                                                          : std::string_view();
            std::size_t top = 0;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), top);
            if (value.empty() || error != std::errc() || end != value.data() + value.size())
                return std::unexpected("--top expects a nonnegative integer");
            parsed.top = top;
        } else if (argument.starts_with('-')) {
            return std::unexpected("unknown option " + std::string(argument) + " (see forge tokens --resolved --help)");
        } else if (!parsed.target.empty()) {
            return std::unexpected("one file at a time: " + std::string(parsed.target) + " and " + std::string(argument));
        } else {
            parsed.target = argument;
        }
    }
    if (parsed.resolved == parsed.facts)
        return std::unexpected("one of --resolved and --facts");
    if (parsed.all && !parsed.target.empty())
        return std::unexpected("--all takes no file: " + std::string(parsed.target));
    if (!parsed.all && parsed.target.empty())
        return std::unexpected("no file given (see forge tokens --resolved --help)");
    if (parsed.files && !(parsed.all && parsed.resolved))
        return std::unexpected("--files goes with --all --resolved");
    return parsed;
}

void appendSeconds(std::string& text, double seconds)
{
    char digits[32];
    text.append(digits, std::to_chars(digits, digits + sizeof digits, seconds, std::chars_format::fixed, 3).ptr);
}

// Appends label, how many places list holds (each once), then a line for each construct, most
// first, with its count and its first top places.
void appendByConstruct(std::string& text, std::string_view label, std::span<const Unread> list, const Printer& printer, std::size_t top)
{
    std::vector<std::pair<std::string_view, std::vector<const Unread*>>> constructs;
    std::unordered_set<std::uint64_t> seen;
    for (const Unread& unread : list) {
        if (!seen.insert((std::uint64_t{ unread.file } << 32) | unread.offset).second)
            continue;
        auto found = std::find_if(constructs.begin(), constructs.end(), [&](const auto& entry) { return entry.first == unread.construct; });
        if (found == constructs.end())
            found = constructs.insert(constructs.end(), { unread.construct, {} });
        found->second.push_back(&unread);
    }
    std::ranges::stable_sort(constructs, std::greater<>(), [](const auto& entry) { return entry.second.size(); });
    text += label;
    Printer::appendInteger(text, seen.size());
    text += '\n';
    for (const auto& [construct, places] : constructs) {
        text += "  ";
        text += construct;
        text += ' ';
        Printer::appendInteger(text, places.size());
        text += ':';
        for (std::size_t i = 0; i < places.size() && i < top; ++i) {
            text += ' ';
            printer.appendPlace(text, places[i]->file, places[i]->offset);
        }
        text += '\n';
    }
}

// Appends the rows of a unit's own file, rows.printer's main file: `--resolved`'s (resolved), or
// `--facts`'s. lines: only those that start on them, when given.
void appendUnitRows(std::string& out, bool resolved, UnitRows& rows, const SourceUnit& unit, std::span<Decl* const> declared, std::span<const Note> notes,
                    std::span<const Function> functions, std::span<Node* const> loose, std::span<const Call> calls, const std::optional<LineRange>& lines)
{
    rows.text.clear();
    rows.rows.clear();
    if (resolved) {
        tokenRows(rows, unit, declared, notes);
    } else {
        firstReadOf(rows, declared);
        declarationFacts(rows, declared);
        referenceFacts(rows, unit, declared, notes);
        operatorFacts(rows, unit, notes);
        spanFacts(rows, unit, functions, loose);
        callFacts(rows, declared, calls);
    }
    for (std::size_t i = 0; i < rows.rows.size(); ++i)
        rows.rows[i].end = i + 1 < rows.rows.size() ? rows.rows[i + 1].begin : rows.text.size();
    const auto key = [&](const UnitRows::Row& row) { return std::tuple(row.line, row.column, row.rank, row.order, rows.textOf(row)); };
    std::ranges::sort(rows.rows, [&](const UnitRows::Row& a, const UnitRows::Row& b) { return key(a) < key(b); });
    for (const UnitRows::Row& row : rows.rows) {
        if (lines && (row.line < lines->first || row.line > lines->last))
            continue;
        Printer::appendInteger(out, static_cast<std::uint64_t>(row.line));
        out += ':';
        Printer::appendInteger(out, static_cast<std::uint64_t>(row.column));
        out += '\t';
        out += rows.textOf(row);
        out += '\n';
    }
}

int resolvedOfAll(const Arguments& arguments, Units& units, Sink out, Sink err)
{
    const auto start = std::chrono::steady_clock::now();
    SourceNames& names = units.session.names();
    const auto reading = std::make_unique<Reading>(units.session);
    Reading& state = *reading;
    const Index& index = state.index;
    Totals& totals = state.totals;
    const Reader& parser = state.parser;
    const bool rowsOfEach = arguments.facts || arguments.files;
    // The rows of the unit being read, written and emptied when it ends, its capacity kept; then
    // the summary. Holding the whole run's rows to the end, it grew with the output: `fmt`'s `--all
    // --facts` held 13.3 MB of capacity for its 10.5 MB of rows (2026-12-19).
    std::string rows;
    UnitRows unitRows(names, &units.session);
    HeaderReadings headers;
    DeclarationRecords records; // the summary's declarations
    std::size_t indexBytes = 0; // the most a unit's index and trees took
    CallAccounting accounting; // printed with the summary, and on stderr with --facts
    const bool accounted = arguments.facts || !arguments.files;
    FunctionMerge merge(names, units.session); // likewise
    std::string problems;
    const auto sources = units.session.sources();
    if (!sources) {
        say(err, "forge tokens: " + sources.error() + "\n");
        return 2;
    }
    const std::span<const std::string> files = *sources;
    for (std::uint32_t number = 0; number < files.size(); ++number) {
        const std::string& path = files[number];
        const auto from = std::chrono::steady_clock::now();
        const auto read = units.session.preprocess(path, units.unit);
        totals.readSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
        if (!read) {
            ++totals.unreadable;
            problems += "forge tokens: " + read.error() + "\n";
            continue;
        }
        ++totals.units;
        if (!units.unit.truncated.empty()) {
            ++totals.truncated;
            problems += "forge tokens: " + std::string(units.shown(path)) + ": truncated at the limit of " + std::string(units.unit.truncated) + "\n";
        }
        const auto parsing = std::chrono::steady_clock::now();
        headers.add(units.unit, number);
        // Each unit is read as alone, as `FunctionReader` reads it, the memory of the index and the
        // parser kept for the next unit. One reading kept for every unit held each unit's types,
        // trees and declarations to the end, and replaying headers, its stored readings too:
        // `--all --resolved` peak commit, `Ipopt` (410 units) 5,298 MiB (the index 5,048) and 4,514
        // replaying, against 245 renewed; `fmt` 1,463 and 2,821 against 482 (a run each,
        // 2026-12-19). And a unit read after another that read the same declarations could read
        // otherwise: `src/os.cc` after `src/fmt.cc` (`fmt`), which includes it, found nothing for a
        // class local to a lambda (196 rows). README "Each unit read alone".
        state.renewKeepingTotals();
        state.read(units.unit, number + 1);
        indexBytes = std::max(indexBytes, index.arena.bytes());
        if (!rowsOfEach)
            records.add(index, number + 1);
        if (accounted) {
            state.parser.readCalls(state.calls, state.unread, state.ambiguous, *read);
            accounting.add(state.calls, state.unread, state.ambiguous);
            merge.add(state, units.unit, *read);
        }
        if (parser.workLimited()) {
            ++totals.truncated;
            problems += "forge tokens: " + std::string(units.shown(path)) + ": truncated at the parser's work limit\n";
        }
        if (rowsOfEach) {
            rows += "==\t";
            rows += units.shown(path);
            rows += '\n';
            unitRows.printer.mainFile = *read;
            unitRows.printer.c = units.unit.mode.c;
            appendUnitRows(rows, arguments.resolved, unitRows, units.unit, state.declared, state.notes, state.functions, parser.loose(), state.calls, std::nullopt);
        }
        totals.parseSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - parsing).count();
        if (rowsOfEach) {
            say(out, rows);
            flushSink(out);
            rows.clear();
        }
    }
    if (accounted) {
        // The section goes into the buffer the last unit's rows left empty, its capacity that of
        // the largest unit's rows, and is written a part at a time as the units' rows are.
        merge.finish(arguments.facts ? &rows : nullptr, [&](std::string_view part) {
            say(out, part);
            flushSink(out);
        });
        accounting.multipleDefinitions = merge.multipleDefinitions;
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (rowsOfEach) {
        if (accounted) {
            std::string counts;
            accounting.append(counts);
            merge.append(counts);
            problems.insert(0, counts);
        }
        if (!problems.empty())
            say(err, problems);
        return totals.unreadable != 0 ? 2 : totals.truncated != 0 ? 1
                                                                  : 0;
    }

    std::string& text = rows;
    auto row = [&](std::string_view label, std::size_t value) {
        text += label;
        Printer::appendInteger(text, value);
    };
    row("units ", totals.units);
    row(" (", totals.unreadable);
    row(" unreadable, ", totals.truncated);
    row(" truncated)\ntokens ", totals.tokens);
    row(" (", totals.inactiveTokens);
    text += " in inactive branches, not read)\n";
    std::size_t byKind[static_cast<std::size_t>(DeclKind::count)] = {};
    for (std::size_t r = 1; r < records.records.size(); ++r)
        ++byKind[static_cast<std::size_t>(records.records[r].kind)];
    row("declarations ", records.records.size() - 1);
    row(" (read ", totals.readings);
    text += " times):";
    for (std::size_t kind = 0; kind < std::size(byKind); ++kind) {
        if (byKind[kind] == 0)
            continue;
        text += ' ';
        text += declKindNames[kind];
        row(" ", byKind[kind]);
        text += ',';
    }
    if (text.back() == ',')
        text.pop_back();
    text += '\n';
    const Printer printer(names, &units.session, none32, false);
    appendByConstruct(text, "unread declarations ", totals.unread, printer, arguments.top);
    row("functions ", totals.functions);
    row(" (with ", totals.lambdas);
    row(" lambdas), statements ", totals.statements);
    row(", tree nodes ", totals.nodes);
    text += '\n';
    row("names the index does not have where none can stand, taken as macros of unread headers ", totals.macroNames);
    text += '\n';
    row("ambiguous: declaration or expression ", totals.ambiguousStatements);
    row(", cast or parentheses ", totals.ambiguousCasts);
    row(", template or comparison ", totals.ambiguousLess);
    text += '\n';
    appendByConstruct(text, "statements and expressions not read (fallback) ", totals.fallbacks, printer, arguments.top);
    accounting.append(text);
    merge.append(text);
    row("deepest nesting ", static_cast<std::size_t>(totals.deepest));
    row(", constructs read flat for nesting deeper than the limit ", totals.tooDeep);
    text += '\n';
    text += "parse work: at most ";
    appendSeconds(text, totals.workPerToken);
    text += " per token";
    if (totals.workUnit != 0) {
        text += " (";
        text += units.shown(files[totals.workUnit - 1]);
        text += ')';
    }
    text += '\n';
    row("headers read differently by two units ", headers.differing);
    text += '\n';
    std::size_t shown = 0;
    for (std::size_t file = 0; file < headers.otherUnit.size() && shown < arguments.top; ++file) {
        if (headers.otherUnit[file] == none32)
            continue;
        ++shown;
        text += "  ";
        text += units.shown(units.session.path(static_cast<std::uint32_t>(file)));
        text += ": ";
        text += units.shown(files[headers.firstUnit[file]]);
        text += " and ";
        text += units.shown(files[headers.otherUnit[file]]);
        text += '\n';
    }
    text += "seconds ";
    appendSeconds(text, seconds);
    text += " (preprocess ";
    appendSeconds(text, totals.readSeconds);
    text += ", parse ";
    appendSeconds(text, totals.parseSeconds - merge.addSeconds);
    text += ", merge ";
    appendSeconds(text, merge.addSeconds + merge.finishSeconds);
    text += ")\nindex ";
    Printer::appendInteger(text, indexBytes >> 20);
    text += " MiB\n";
    say(out, text);
    if (!problems.empty())
        say(err, problems);
    return totals.unreadable != 0 ? 2 : totals.truncated != 0 ? 1
                                                              : 0;
}

int resolvedOfFile(const Arguments& arguments, Units& units, Sink out, Sink err)
{
    const auto target = splitTarget(arguments.target);
    if (!target) {
        say(err, "forge tokens: " + target.error() + "\n");
        return 2;
    }
    const auto& [given, lines] = *target;
    const auto read = units.session.preprocess(given, units.unit);
    if (!read) {
        say(err, "forge tokens: " + read.error() + "\n");
        return 2;
    }
    SourceNames& names = units.session.names();
    const auto reading = std::make_unique<Reading>(units.session);
    Reading& state = *reading;
    const Totals& totals = state.totals;
    const Reader& parser = state.parser;
    state.read(units.unit, 1);
    if (arguments.facts)
        state.parser.readCalls(state.calls, state.unread, state.ambiguous, *read);
    UnitRows rows(names, &units.session);
    Printer& printer = rows.printer;
    printer.mainFile = *read;
    printer.c = units.unit.mode.c;
    std::string text;
    appendUnitRows(text, arguments.resolved, rows, units.unit, state.declared, state.notes, state.functions, parser.loose(), state.calls, lines);
    say(out, text);
    std::string problems;
    for (const Unread& unread : totals.unread) {
        problems += "forge tokens: ";
        printer.appendPlace(problems, unread.file, unread.offset);
        problems += ": declaration not read (";
        problems += unread.construct;
        problems += ")\n";
    }
    for (const Unread& unread : totals.fallbacks) {
        problems += "forge tokens: ";
        printer.appendPlace(problems, unread.file, unread.offset);
        problems += ": statement not read (";
        problems += unread.construct;
        problems += ")\n";
    }
    if (!units.unit.truncated.empty())
        problems += "forge tokens: " + std::string(units.shown(units.session.text(*read).path)) + ": truncated at the limit of " + std::string(units.unit.truncated) + "\n";
    if (parser.workLimited())
        problems += "forge tokens: " + std::string(units.shown(units.session.text(*read).path)) + ": truncated at the parser's work limit\n";
    if (!problems.empty())
        say(err, problems);
    return units.unit.truncated.empty() && !parser.workLimited() ? 0 : 1;
}

} // namespace

bool wantsResolvedTokens(std::span<const std::string_view> args)
{
    return std::ranges::any_of(args, [](std::string_view argument) { return argument == "--resolved" || argument == "--facts"; });
}

int resolvedCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    if (std::ranges::any_of(args, [](std::string_view argument) { return argument == "--help" || argument == "-h"; })) {
        sayHelp(out, resolvedHelp);
        return 0;
    }
    auto arguments = readArguments(args);
    if (!arguments) {
        say(err, "forge tokens: " + arguments.error() + "\n");
        return 2;
    }
    Units units;
    if (auto started = units.session.start(); !started) {
        say(err, "forge tokens: " + started.error() + "\n");
        return 2;
    }
    return arguments->all ? resolvedOfAll(*arguments, units, out, err) : resolvedOfFile(*arguments, units, out, err);
}

struct FunctionReader::State {
    SourceSession& session;
    bool configuredOnly = false;        // FORGE_CONFIGURED_ARMS set: no pass reads other arms
    std::unique_ptr<Reading> reading;   // renewed for each unit and pass (give)
    std::vector<std::uint8_t> roles;
    std::vector<ParsedBlock> blocks;
    std::vector<ParsedBlock> statements;
    // Per statement: for an `if`, how many statement children it has so far; notIf otherwise.
    static constexpr std::uint8_t notIf = 255;
    std::vector<std::uint8_t> ifChildren;
    // The passes of a unit (read): its reading with its own file's conditionals in one arm; the arms
    // of the configuration's reading, (file << 32 | where its directive is, taken), sorted; the
    // places (file << 32 | offset) of the functions the passes gave, sorted. Kept from unit to unit,
    // so that their memory is reused.
    SourceUnit passUnit;
    std::vector<std::pair<std::uint64_t, bool>> taken;
    std::vector<std::uint64_t> given;

    // Whether a function can stand in an arm of the unit's own file (main) that its configuration
    // does not take: a `{` or an `#include` in such an arm, in an arm nested in it too, found in
    // the file's written tokens (a directive line in an arm not taken is not among the unit's). A
    // unit without either is read once. Missed: a function made only by a macro called there.
    bool untakenCode(const SourceUnit& unit, std::uint32_t main)
    {
        for (std::size_t b = 1; b < unit.branches.size(); ++b) // branch 0 is no arm
            if (!unit.branches[b].active && unit.branches[b].file == main && armHolds(main, unit.branches[b].begin))
                return true;
        return false;
    }

    // Whether the arm whose directive's `#` is at offset begin of file holds a `{` or an
    // `#include`, up to the directive that ends it.
    bool armHolds(std::uint32_t file, std::uint32_t begin)
    {
        const std::span<const SourceToken> tokens = session.text(file).tokens;
        auto at = std::ranges::lower_bound(tokens, begin, {}, &SourceToken::offset);
        if (at != tokens.end())
            ++at;
        while (at != tokens.end() && !(at->flags & tokenLineStart))
            ++at;
        std::uint32_t depth = 0; // the conditionals open inside the arm
        for (; at != tokens.end(); ++at) {
            if (at->kind != TokenKind::punctuator)
                continue;
            if (at->punctuator == Punctuator::leftBrace)
                return true;
            if (at->punctuator != Punctuator::hash || !(at->flags & tokenLineStart) || at + 1 == tokens.end())
                continue;
            const std::string_view word = session.names().text(at[1].spelling);
            if (word == "include")
                return true;
            if (word == "if" || word == "ifdef" || word == "ifndef") {
                ++depth;
            } else if (word == "endif") {
                if (depth == 0)
                    return false;
                --depth;
            } else if (depth == 0 && (word == "elif" || word == "else" || word == "elifdef" || word == "elifndef")) {
                return false;
            }
        }
        return false;
    }

    // The passes worth reading (run, by arm number, below passes): in pass k a conditional of the
    // unit's own file (main) takes arm min(k, its last), so an arm is open in pass k when it and
    // every arm around it are each k or their conditional's last arm no greater than k. A pass is
    // read when it is the first an arm opens in that the configuration does not take (its branch
    // not active: the unit's own file is read textually, so every arm of it is a branch) and that
    // holds code itself, outside the conditionals nested in it: a token outside a directive, an
    // `#include` or a `#define`. Counting only an arm with a `{` or an `#include` in it left
    // functions out on 5 of 20 trees (2026-12-18): a body a macro writes, a function whose `{`
    // follows the arm, and one a `#define` in another conditional's arm completes (the test's
    // z.cpp). With this rule `forge similar --source --all` gave the output of reading every arm
    // number up to the most arms on those 20 trees. The arms are found in the file's written
    // tokens, as armHolds finds them.
    struct Arm {
        std::uint32_t begin = 0;       // where its directive's `#` is
        std::uint32_t number = 0;      // 0 for the `#if`, one more for each `#elif` and `#else`
        std::uint32_t parent = none32; // the arm it is inside
        std::uint32_t conditional = 0; // its conditional, in lastArm
        bool holds = false;
    };
    std::vector<Arm> arms;
    std::vector<std::uint32_t> lastArm;
    std::vector<std::uint32_t> inside; // the arms open where the scan is, innermost last
    std::vector<std::uint8_t> run;

    void choosePasses(std::uint32_t main, std::uint32_t passes)
    {
        run.assign(passes, 0);
        arms.clear();
        lastArm.clear();
        inside.clear();
        const std::span<const SourceToken> tokens = session.text(main).tokens;
        bool directive = false; // the token is on a directive's line
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const SourceToken& token = tokens[i];
            if (token.flags & tokenLineStart)
                directive = false;
            if (token.kind != TokenKind::punctuator || token.punctuator != Punctuator::hash || !(token.flags & tokenLineStart) || i + 1 == tokens.size()) {
                if (!directive && !inside.empty())
                    arms[inside.back()].holds = true;
                continue;
            }
            directive = true;
            const std::string_view word = session.names().text(tokens[i + 1].spelling);
            if (word == "if" || word == "ifdef" || word == "ifndef") {
                lastArm.push_back(0);
                arms.push_back({ token.offset, 0, inside.empty() ? none32 : inside.back(), static_cast<std::uint32_t>(lastArm.size() - 1), false });
                inside.push_back(static_cast<std::uint32_t>(arms.size() - 1));
            } else if (inside.empty()) {
                continue;
            } else if (word == "elif" || word == "else" || word == "elifdef" || word == "elifndef") {
                const Arm before = arms[inside.back()];
                lastArm[before.conditional] = before.number + 1;
                arms.push_back({ token.offset, before.number + 1, before.parent, before.conditional, false });
                inside.back() = static_cast<std::uint32_t>(arms.size() - 1);
            } else if (word == "endif") {
                inside.pop_back();
            } else if (word == "include" || word == "define") {
                arms[inside.back()].holds = true;
            }
        }
        for (const Arm& arm : arms) {
            const auto found = std::ranges::lower_bound(taken, std::uint64_t{ main } << 32 | arm.begin, {}, &std::pair<std::uint64_t, bool>::first);
            if (!arm.holds || found == taken.end() || found->first != (std::uint64_t{ main } << 32 | arm.begin) || found->second)
                continue;
            std::uint32_t exact = none32, least = 0; // the pass a non-last arm asks; the least a last arm asks
            bool never = false;
            for (const Arm* a = &arm;; a = &arms[a->parent]) {
                if (a->number < lastArm[a->conditional]) {
                    never = never || (exact != none32 && exact != a->number);
                    exact = a->number;
                } else {
                    least = std::max(least, a->number);
                }
                if (a->parent == none32)
                    break;
            }
            const std::uint32_t first = exact != none32 ? exact : least;
            if (!never && first >= least && first < passes)
                run[first] = 1;
        }
    }

    // The most arms a conditional of the unit's own file (main) has.
    static std::uint32_t armsOf(const SourceUnit& unit, std::uint32_t main)
    {
        std::uint32_t arms = 0;
        for (std::size_t b = 1; b < unit.branches.size(); ++b) // branch 0 is no arm
            if (unit.branches[b].file == main && unit.branches[b].arm + 1 > arms)
                arms = unit.branches[b].arm + 1;
        return arms;
    }

    // Whether an arm around a pass's token, its branch or one that branch stands in, is one the
    // configuration's reading did not take (`taken`, found by where the arm's directive is).
    bool untaken(const SourceUnit& pass, std::uint32_t branch) const
    {
        for (std::size_t steps = 0; branch != 0 && branch < pass.branches.size() && steps < pass.branches.size(); ++steps) {
            const SourceBranch& arm = pass.branches[branch];
            const std::uint64_t key = std::uint64_t{ arm.file } << 32 | arm.begin;
            const auto found = std::ranges::lower_bound(taken, key, {}, &std::pair<std::uint64_t, bool>::first);
            if (found != taken.end() && found->first == key && !found->second)
                return true;
            branch = arm.parent;
        }
        return false;
    }

    // Reads unit with the reading renewed (Reading::renew: as a new one, so that what a unit gives
    // cannot depend on the units read before it, its memory kept) and calls visit for each function
    // definition, as FunctionReader::read says. pass: as ParsedFunction::pass; a pass gives only a
    // function an arm the configuration did not take stands around (untaken), and not twice
    // (given). Returns whether the parser's work limit cut the reading short.
    bool give(const SourceUnit& unit, std::uint32_t number, std::uint32_t worker, std::uint32_t pass, const std::function<void(const ParsedFunction&)>& visit)
    {
        Reading& read = *reading;
        read.renew();
        read.read(unit, number + 1);
        roles.assign(unit.tokens.size(), 0);
        for (std::size_t i = 0; i < std::min(read.notes.size(), roles.size()); ++i)
            roles[i] = static_cast<std::uint8_t>(read.notes[i].role);
        for (const Function& function : read.functions) {
            if (function.body == nullptr)
                continue;
            // The declaration's first token: back from its name to the token after the `;`, brace
            // or `:` (an access specifier, a label) before it, or to the first one in the name's
            // file: an included header can end in another token (MSVC's <vector> ends in a pragma).
            // A token a macro made counts in the file of its call (SourceUnit::place), so `API int
            // f()` with API defined in another header starts at API.
            std::uint32_t declared = function.first;
            if (function.decl != nullptr && function.decl->token < function.first && function.decl->token < unit.tokens.size()) {
                declared = function.decl->token;
                const std::uint32_t file = unit.place(unit.tokens[declared]).file;
                while (declared > 0) {
                    const SourceToken& before = unit.tokens[declared - 1];
                    if (before.kind == TokenKind::punctuator && (before.punctuator == Punctuator::semicolon || before.punctuator == Punctuator::leftBrace ||
                                                                 before.punctuator == Punctuator::rightBrace || before.punctuator == Punctuator::colon))
                        break;
                    if (unit.place(before).file != file)
                        break;
                    --declared;
                }
            }
            if (pass != 0) {
                if (!untaken(unit, unit.tokens[declared].branch))
                    continue;
                const SourcePlace place = unit.place(unit.tokens[declared]);
                const std::uint64_t at = std::uint64_t{ place.file } << 32 | place.begin;
                const auto slot = std::ranges::lower_bound(given, at);
                if (slot != given.end() && *slot == at)
                    continue;
                given.insert(slot, at);
            }
            blocks.clear();
            blocks.push_back({ function.first, function.last, 0, true });
            collectBlocks(function.body->child, 0);
            statements.clear();
            statements.push_back({ function.first, function.last, 0, true, true });
            ifChildren.assign(1, notIf);
            collectStatements(function.body->child, 0);
            visit({ &unit, &session, roles, blocks, statements, number, worker, declared, pass });
        }
        return read.parser.workLimited();
    }

    // Every statement of a tree, nested ones and those of lambdas included, under its parent.
    void collectStatements(const Node* node, std::uint32_t parent)
    {
        for (; node != nullptr; node = node->next) {
            std::uint32_t here = parent;
            switch (node->kind) {
            case NodeKind::compound:
            case NodeKind::nullStatement:
            case NodeKind::expressionStatement:
            case NodeKind::declarationStatement:
            case NodeKind::ifStatement:
            case NodeKind::switchStatement:
            case NodeKind::caseLabel:
            case NodeKind::defaultLabel:
            case NodeKind::whileStatement:
            case NodeKind::doStatement:
            case NodeKind::forStatement:
            case NodeKind::rangeForStatement:
            case NodeKind::returnStatement:
            case NodeKind::breakStatement:
            case NodeKind::continueStatement:
            case NodeKind::gotoStatement:
            case NodeKind::label:
            case NodeKind::tryStatement:
            case NodeKind::staticAssert:
            case NodeKind::asmStatement:
            case NodeKind::ambiguous:
            case NodeKind::fallback:
                here = static_cast<std::uint32_t>(statements.size());
                // An `if` statement's second statement child is its `else`.
                statements.push_back({ node->first, node->last, parent, false, node->kind == NodeKind::compound,
                                       node->kind == NodeKind::caseLabel || node->kind == NodeKind::defaultLabel,
                                       node->kind == NodeKind::ifStatement && ifChildren[parent] == 1 });
                if (ifChildren[parent] != notIf)
                    ++ifChildren[parent];
                ifChildren.push_back(node->kind == NodeKind::ifStatement ? 0 : notIf);
                break;
            default: break;
            }
            collectStatements(node->child, here);
        }
    }

    // The blocks of a tree: the function or lambda, and every statement that is a unit of its own.
    void collectBlocks(const Node* node, std::uint32_t parent)
    {
        for (; node != nullptr; node = node->next) {
            std::uint32_t here = parent;
            switch (node->kind) {
            case NodeKind::function:
            case NodeKind::lambda:
            case NodeKind::compound:
            case NodeKind::ifStatement:
            case NodeKind::switchStatement:
            case NodeKind::whileStatement:
            case NodeKind::doStatement:
            case NodeKind::forStatement:
            case NodeKind::rangeForStatement:
                here = static_cast<std::uint32_t>(blocks.size());
                blocks.push_back({ node->first, node->last, parent, node->kind == NodeKind::function || node->kind == NodeKind::lambda });
                break;
            default: break;
            }
            collectBlocks(node->child, here);
        }
    }
};

FunctionReader::FunctionReader(std::unique_ptr<State> made)
    : state(std::move(made))
{
}

FunctionReader::FunctionReader(FunctionReader&&) noexcept = default;
FunctionReader& FunctionReader::operator=(FunctionReader&&) noexcept = default;
FunctionReader::~FunctionReader() = default;

FunctionReader FunctionReader::open(SourceSession& session)
{
    const bool configuredOnly = !environmentValue("FORGE_CONFIGURED_ARMS").empty();
    return FunctionReader(std::make_unique<State>(State{ session, configuredOnly, std::make_unique<Reading>(session), {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {} }));
}

bool FunctionReader::read(const SourceUnit& unit, std::uint32_t number, std::uint32_t worker, const std::function<void(const ParsedFunction&)>& visit)
{
    State& s = *state;
    const bool limited = s.give(unit, number, worker, 0, visit);
    // The arms the configuration does not take in the unit's own file: a pass for each arm number,
    // the functions only of those arms. The unit is preprocessed again from its path in the
    // session's listing. A header's own arms are read when it is the unit: the listing holds the
    // repository's headers too. Forcing every file of the repository read folly's headers again in
    // nearly every unit: 2,198 of 2,408 units gave functions from a pass, 1.98 M in all, and parse
    // took 974.9 s against 210.2 (`similar --source --all --jobs 8`, one run each, 2026-12-17).
    const auto sources = s.session.sources();
    if (s.configuredOnly || !sources || number >= sources->size() || unit.readings.empty())
        return limited;
    const std::uint32_t main = unit.readings[0].file;
    if (!s.untakenCode(unit, main))
        return limited;
    const std::uint32_t passes = State::armsOf(unit, main);
    // Branch 0 is no arm (`SourceBranch::parent`); its place would be that of an `#if` at the start
    // of file 0.
    s.taken.clear();
    for (std::size_t b = 1; b < unit.branches.size(); ++b)
        s.taken.emplace_back(std::uint64_t{ unit.branches[b].file } << 32 | unit.branches[b].begin, unit.branches[b].active);
    std::ranges::sort(s.taken);
    s.given.clear();
    s.choosePasses(main, passes);
    for (std::uint32_t arm = 0; arm < passes; ++arm)
        if (s.run[arm] != 0 && s.session.preprocess((*sources)[number], s.passUnit, arm))
            s.give(s.passUnit, number, worker, arm + 1, visit);
    return limited;
}

std::size_t FunctionReader::heldBytes() const
{
    const Reading& read = *state->reading;
    return read.index.arena.bytes() + read.index.decls.capacity() * sizeof(Decl*) + read.index.entries.capacity() * sizeof(Index::Entry) +
           (read.totals.unread.capacity() + read.totals.fallbacks.capacity()) * sizeof(Unread);
}

struct FactReader::State {
    Reading reading;
    UnitRows rows;
    FunctionMerge merge;

    explicit State(SourceSession& session)
        : reading(session), rows(session.names(), &session), merge(session.names(), session)
    {
    }
};

FactReader::FactReader(std::unique_ptr<State> made)
    : state(std::move(made))
{
}

FactReader::FactReader(FactReader&&) noexcept = default;
FactReader& FactReader::operator=(FactReader&&) noexcept = default;
FactReader::~FactReader() = default;

FactReader FactReader::open(SourceSession& session)
{
    return FactReader(std::make_unique<State>(session));
}

bool FactReader::read(const SourceUnit& unit, std::uint32_t file, std::uint32_t number, std::string& out)
{
    Reading& reading = state->reading;
    reading.renewKeepingTotals();
    reading.read(unit, number);
    reading.parser.readCalls(reading.calls, reading.unread, reading.ambiguous, file);
    UnitRows& rows = state->rows;
    rows.printer.mainFile = file;
    rows.printer.c = unit.mode.c;
    appendUnitRows(out, false, rows, unit, reading.declared, reading.notes, reading.functions, reading.parser.loose(), reading.calls, std::nullopt);
    return reading.parser.workLimited();
}

void FactReader::merge(const SourceUnit& unit, std::uint32_t file, std::uint32_t number)
{
    Reading& reading = state->reading;
    reading.renewKeepingTotals();
    reading.read(unit, number);
    reading.parser.readCalls(reading.calls, reading.unread, reading.ambiguous, file);
    state->merge.add(reading, unit, file);
}

void FactReader::appendMerged(std::string& out)
{
    std::string section;
    state->merge.finish(&section, [&](std::string_view part) { out += part; });
}

std::expected<ParsedRepository, std::string> parseRepository(unsigned jobs, const std::function<void(const ParsedFunction&)>& visit)
{
    // Each worker has a session of its own (a session is not shared between threads) and a
    // FunctionReader of it, reused from one unit to the next with its memory kept, and what a unit
    // gives never depends on which units its worker read before it (FunctionReader), so neither
    // does what visit is given.
    // The first session is started here and gives the listing; the others are started by their own
    // workers, in parallel (a session's start took 85 ms on a 2-file tree, measured 2026-12-13, 2.7
    // s for 32 sessions started one after another), and no more workers than units.
    auto first = std::make_unique<Units>();
    if (auto started = first->session.start(); !started)
        return std::unexpected(started.error());
    const auto listing = first->session.sources();
    if (!listing)
        return std::unexpected(listing.error());
    std::vector<std::unique_ptr<Units>> sessions(std::max<std::size_t>(1, std::min<std::size_t>(jobs, listing->size())));
    sessions[0] = std::move(first);
    for (std::size_t w = 1; w < sessions.size(); ++w)
        sessions[w] = std::make_unique<Units>();
    std::vector<std::span<const std::string>> listings(sessions.size());
    listings[0] = *listing;
    std::vector<std::string> failures(sessions.size());
    std::vector<ParsedRepository> counts(sessions.size());
    std::atomic<std::uint32_t> next{ 0 };
    auto work = [&](std::uint32_t worker) {
        Units& units = *sessions[worker];
        if (worker != 0) {
            if (auto started = units.session.start(); !started) {
                failures[worker] = started.error();
                return;
            }
            const auto sources = units.session.sources();
            if (!sources) {
                failures[worker] = sources.error();
                return;
            }
            listings[worker] = *sources;
            if (listings[worker].size() != listings[0].size()) {
                failures[worker] = "the file listing changed while it was read";
                return;
            }
        }
        auto reader = FunctionReader::open(units.session);
        ParsedRepository& result = counts[worker];
        const std::span<const std::string> files = listings[worker];
        for (std::uint32_t number = next++; number < files.size(); number = next++) {
            if (!units.session.preprocess(files[number], units.unit)) {
                ++result.unreadable;
                continue;
            }
            ++result.units;
            result.unresolvedUnits += !units.unit.unresolved.empty();
            result.truncatedUnits += !units.unit.truncated.empty();
            const bool limited = reader.read(units.unit, number, worker, [&](const ParsedFunction& function) {
                ++result.functions;
                visit(function);
            });
            result.truncatedUnits += units.unit.truncated.empty() && limited;
        }
    };
    forEachIndex(sessions.size(), static_cast<unsigned>(sessions.size()), [&](std::size_t w) { work(static_cast<std::uint32_t>(w)); });
    for (const std::string& failure : failures)
        if (!failure.empty())
            return std::unexpected(failure);
    ParsedRepository result;
    for (const ParsedRepository& part : counts) {
        result.units += part.units;
        result.unreadable += part.unreadable;
        result.functions += part.functions;
        result.unresolvedUnits += part.unresolvedUnits;
        result.truncatedUnits += part.truncatedUnits;
    }
    return result;
}
