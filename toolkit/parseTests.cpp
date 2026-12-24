// Tests of parse.cpp, run by tests.cpp.
#include "tests.h"

#include <cstdlib>
#include <new>

// The heap allocations made on each thread, counted by the global operator new below, which
// replaces the library's in the tests' program, so that a test can see that code allocates nothing.
static thread_local std::size_t heapAllocations = 0;
// The largest of those, in bytes, since a test last set it to 0.
static thread_local std::size_t largestAllocation = 0;

void* operator new(std::size_t size)
{
    ++heapAllocations;
    largestAllocation = size > largestAllocation ? size : largestAllocation;
    if (void* made = std::malloc(size == 0 ? 1 : size))
        return made;
    throw std::bad_alloc();
}

void operator delete(void* made) noexcept
{
    std::free(made);
}

void operator delete(void* made, std::size_t) noexcept
{
    std::free(made);
}

namespace {

// The rows and the stderr of `forge tokens <name> --facts` on a tree that holds the file alone,
// with a compile command of the newest standard of its language and one target, so that every
// machine reads it in one dialect.
Result factsOfText(std::string_view name, std::string_view text, std::string_view standard = {})
{
    const std::string tree = makeSourceTree({ { name, text } }, true);
    const std::string file(name);
    const std::string option(!standard.empty() ? standard : isCSource(name) ? "-std=c23"
                                                                            : "-std=c++23");
    writeFixture(tree + "compile_commands.json",
                 "[{\"directory\":\".\",\"file\":\"" + file + "\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"" + option + "\",\"-c\",\"" + file + "\"]}]");
    Result result;
    withCurrentDirectory(tree, [&] { result = runForge({ "tokens", name, "--facts" }); });
    removeAll(tree);
    return result;
}

// Whether the rows printed are the expected ones; prints both when not. A test that expects no span
// row (the shape of the trees, which the clang cases check) is not given them.
bool sameFacts(const Result& run, const Strings& expected)
{
    // Span and ref rows are compared only by a test that expects some, and the units' rows only:
    // the merged rows after them have tests of their own.
    const bool spans = std::ranges::any_of(expected, [](const std::string& row) { return row.find("\tspan\t") != std::string::npos; });
    const bool refs = std::ranges::any_of(expected, [](const std::string& row) { return row.find("\tref\t") != std::string::npos; });
    Strings rows;
    for (std::string_view row : splitLines(run.out.substr(0, run.out.find("==\tmerged\n"))))
        if ((spans || row.find("\tspan\t") == std::string_view::npos) && (refs || row.find("\tref\t") == std::string_view::npos))
            rows.emplace_back(row);
    if (rows == expected)
        return true;
    const Strings& printed = rows;
    for (const auto& [title, list] : { std::pair{ "expected", &expected }, std::pair{ "printed", &printed } }) {
        std::fprintf(stderr, "%s:\n", title);
        for (const std::string& row : *list)
            std::fprintf(stderr, "  %s\n", row.c_str());
    }
    if (!run.err.empty())
        std::fprintf(stderr, "stderr:\n%s", run.err.c_str());
    return false;
}

// Namespaces (nested, inline, anonymous, the `a::b` form, an alias), classes with members of each
// kind, enums and their enumerators: each declares its name, qualified as clang qualifies it (an
// inline namespace left out), with the kind it is; a reopened namespace declares again.
void declarationsHaveTheirKindAndQualifiedName()
{
    const Result run = factsOfText("decls.cpp",
                                   "namespace a { namespace b { struct S { int x; static int y; void f() const; S(); ~S(); operator bool() const; }; } }\n"
                                   "namespace a::c { inline namespace v1 { enum class E : unsigned char { one, two }; } }\n"
                                   "namespace { union U { float f; int i; }; }\n"
                                   "namespace a { typedef int I; using J = I*; namespace d = a::b; }\n");
    CHECK(run.code == 0 && run.err.empty());
    CHECK(sameFacts(run, { "1:11\tdecl\tnamespace\ta", "1:25\tdecl\tnamespace\ta::b", "1:36\tdecl\tstruct\ta::b::S", "1:44\tdecl\tfield\ta::b::S::x", "1:44\ttype\ti32",
                           "1:58\tdecl\tvariable\ta::b::S::y", "1:58\ttype\ti32", "1:66\tdecl\tmethod\ta::b::S::f", "1:77\tdecl\tconstructor\ta::b::S::S",
                           "1:82\tdecl\tdestructor\ta::b::S::~S", "1:88\tdecl\tconversion\ta::b::S::operator bool", "2:11\tdecl\tnamespace\ta",
                           "2:14\tdecl\tnamespace\ta::c", "2:35\tdecl\tnamespace\ta::c::v1", "2:51\tdecl\tenum\ta::c::E", "2:71\tdecl\tenumerator\ta::c::E::one",
                           "2:76\tdecl\tenumerator\ta::c::E::two", "3:19\tdecl\tunion\t(anonymous namespace)::U", "3:29\tdecl\tfield\t(anonymous namespace)::U::f",
                           "3:29\ttype\tf32", "3:36\tdecl\tfield\t(anonymous namespace)::U::i", "3:36\ttype\ti32", "4:11\tdecl\tnamespace\ta", "4:27\tdecl\ttypedef\ta::I",
                           "4:36\tdecl\talias\ta::J", "4:54\tdecl\tnamespaceAlias\ta::d" }));
}

// A declaration forge cannot read is named on stderr with its place and passed: the declarations
// after it are read, and those of it read before the fault stay, as a compiler keeps them. A call
// of a macro no file defines, on a line of its own, is passed alone.
void anUnreadDeclarationIsNamedAndTheFileGoesOn()
{
    const Result run = factsOfText("unread.cpp", "int a;\nint b c d;\nUNKNOWN_MACRO(x)\nint e;\n");
    CHECK(run.code == 0);
    CHECK(sameFacts(run, { "1:5\tdecl\tvariable\ta", "1:5\ttype\ti32", "2:5\tdecl\tvariable\tb", "2:5\ttype\ti32", "4:5\tdecl\tvariable\te", "4:5\ttype\ti32" }));
    CHECK(run.err.find("unread.cpp") == std::string::npos); // places in the file itself are line:column
    CHECK(run.err.find("2:1: declaration not read") != std::string::npos);
    CHECK(run.err.find("3:1: declaration not read") != std::string::npos);
    CHECK(run.err.find("4:") == std::string::npos);
}

// C: a tag and a typedef of one name are two declarations, a K&R definition's parameters are
// declared by the declarations after the identifier list (a parameter declared twice keeps the
// first, as clang does), a typedef of an unnamed struct names it.
void cTagsKnRDefinitionsAndTypedefStructs()
{
    const Result run = factsOfText("c.c",
                                   "struct S { long n; };\ntypedef struct S S;\ntypedef struct { char c; } T;\n"
                                   "int add(a, b) int a; char *b; { return a; }\nT t;\n",
                                   "-std=c17");
    CHECK(run.code == 0 && run.err.empty());
    CHECK(sameFacts(run, { "1:8\tdecl\tstruct\tS", "1:17\tdecl\tfield\tS::n", "1:17\ttype\tlong", "2:18\tdecl\ttypedef\tS", "3:23\tdecl\tfield\tT::c", "3:23\ttype\tchar",
                           "3:28\tdecl\ttypedef\tT", "4:5\tdecl\tfunction\tadd", "4:19\tdecl\tparameter\ta", "4:19\ttype\ti32", "4:28\tdecl\tparameter\tb", "4:28\ttype\tchar*",
                           "5:3\tdecl\tvariable\tt", "5:3\ttype\tT" }));
    const Result twice = factsOfText("twice.c", "int add(a) int a; long a; { return a; }\n", "-std=c17");
    CHECK(sameFacts(twice, { "1:5\tdecl\tfunction\tadd", "1:16\tdecl\tparameter\ta", "1:16\ttype\ti32", "1:24\tref\t?", "1:36\tref\t1:16" }));
}

// Declarators in full: pointers with qualifiers at each level, references, arrays, function
// pointers, member pointers, trailing return types, parameters with defaults.
void declaratorsGiveTheTypeInFull()
{
    const Result run = factsOfText("declarators.cpp",
                                   "struct S { int m; };\nconst char* const* p;\nint (*fp)(double, char);\nint S::*mp;\nint a[2][3];\n"
                                   "auto g(int x = 1) -> long;\nint (&r)[4] = a[0][0] ? *(int(*)[4])nullptr : *(int(*)[4])nullptr;\nvoid (S::*mf)(int) const;\n");
    CHECK(run.code == 0 && run.err.empty());
    CHECK(sameFacts(run, { "1:8\tdecl\tstruct\tS", "1:16\tdecl\tfield\tS::m", "1:16\ttype\ti32", "2:20\tdecl\tvariable\tp", "2:20\ttype\tconst char* const*",
                           "3:7\tdecl\tvariable\tfp", "3:7\ttype\ti32(*)(f64,char)", "4:9\tdecl\tvariable\tmp", "4:9\ttype\ti32 S::*", "5:5\tdecl\tvariable\ta",
                           "5:5\ttype\ti32[2][3]", "6:6\tdecl\tfunction\tg", "6:12\tdecl\tparameter\tx", "6:12\ttype\ti32", "7:7\tdecl\tvariable\tr", "7:7\ttype\ti32(&)[4]", "7:23\top\tconditional", "7:25\top\tderef", "7:45\top\tconditional", "7:47\top\tderef",
                           "8:11\tdecl\tvariable\tmf", "8:11\ttype\tvoid(S::*)(i32) const" }));
}

// The GNU spellings of a member function's qualifiers are its qualifiers. Clang gives p, q, r and s
// the types expected here, spelled `int (S::*)() const` and so on, with `__restrict` for restrict
// (cases.py cannot write a member pointer's facts).
void gnuSpellingsOfMemberFunctionQualifiers()
{
    const Result run = factsOfText("qualifiers.cpp",
                                   "struct S { int a() __const; int d() __volatile__; int e() __restrict; int f() __restrict__ __const__; };\n"
                                   "int (S::*p)() __const = &S::a;\nint (S::*q)() __volatile__ = &S::d;\nint (S::*r)() __restrict = &S::e;\n"
                                   "int (S::*s)() __restrict__ __const = &S::f;\n");
    CHECK(run.code == 0 && run.err.empty());
    CHECK(sameFacts(run, { "1:8\tdecl\tstruct\tS", "1:16\tdecl\tmethod\tS::a", "1:33\tdecl\tmethod\tS::d", "1:55\tdecl\tmethod\tS::e", "1:75\tdecl\tmethod\tS::f",
                           "2:10\tdecl\tvariable\tp", "2:10\ttype\ti32(S::*)() const", "2:25\top\taddrof", "3:10\tdecl\tvariable\tq", "3:10\ttype\ti32(S::*)() volatile",
                           "3:30\top\taddrof", "4:10\tdecl\tvariable\tr", "4:10\ttype\ti32(S::*)() restrict", "4:28\top\taddrof", "5:10\tdecl\tvariable\ts",
                           "5:10\ttype\ti32(S::*)() const restrict", "5:38\top\taddrof" }));
}

// A constructor is no name lookup finds: after it, the class's name still names the class. A
// return type with a qualifier the index does not have is a type, and the operator after it the
// declarator's name.
void aClassNameAfterItsConstructorIsTheClass()
{
    const Result run = factsOfText("operators.cpp", "struct J {\n    J() = default;\n    const J* operator->() const { return this; }\n    J operator*() const;\n};\n"
                                                    "struct H { std::size_t operator()(int text) const; };\n");
    CHECK(sameFacts(run, { "1:8\tdecl\tstruct\tJ", "2:5\tdecl\tconstructor\tJ::J", "3:14\tdecl\tmethod\tJ::operator->", "4:7\tdecl\tmethod\tJ::operator*", "6:8\tdecl\tstruct\tH",
                           "6:24\tdecl\tmethod\tH::operator()", "6:39\tdecl\tparameter\ttext", "6:39\ttype\ti32" }));
    CHECK(run.code == 0 && run.err.empty());
}

// The parentheses after a declarator's name are a function's parameters when a type or nothing
// stands first in them, an initializer when a value does; with a name the index does not have first
// they could be either, and the declaration is not read. A template parameter whose constraint the
// index does not have (`std::integral T`) is a type where it is used as one.
void parenthesesAfterANameAreParametersOrAnInitializer()
{
    const Result run = factsOfText("parentheses.cpp", "template <std::integral T> T twice(T value);\nconst std::string name(\"fast\");\nint count(4), f(int), g();\n"
                                                      "Widget w(unknownThing);\nint after;\n");
    CHECK(sameFacts(run, { "1:25\tdecl\ttemplateParameter\tT", "1:30\tdecl\tfunction\ttwice", "1:38\tdecl\tparameter\tvalue", "1:38\ttype\t$0.0", "2:19\tdecl\tvariable\tname",
                           "2:19\ttype\tconst ?", "3:5\tdecl\tvariable\tcount", "3:5\ttype\ti32", "3:15\tdecl\tfunction\tf", "3:23\tdecl\tfunction\tg", "5:5\tdecl\tvariable\tafter",
                           "5:5\ttype\ti32" }));
    CHECK(run.code == 0);
    CHECK(run.err == "forge tokens: 4:1: declaration not read (variable or function: a name the index does not have in parentheses)\n");
}

// `--resolved` prints each token of the file, two spaces between place, spelling and what it is:
// the declaration a token declares with its type, `inactive` in a branch that is not part of the
// program, `-` otherwise.
// `--all --facts` writes each unit's rows when the unit ends, from a buffer that holds one unit's
// rows at a time, and then the merged rows from that buffer too, a part at a time: no allocation of
// the run comes near the rows of all its units, and none as large as a unit's rows is made after
// the last unit's are written, though the merged rows outweigh a unit's. Eight units alike, each
// 1,000 variables and 1,000 functions with long qualified names, so that a unit's rows outweigh
// what else a unit allocates (its tokens, its index) and the merged rows (an entity row for each
// function of every unit) are more than 3 times a unit's. The merge keeps each key's text for the
// whole run, about the merged rows' bytes less their places, below all units' rows. The sink keeps
// the size of each write, whether it starts the merged rows, and the largest allocation since the
// write before it.
void factsOfAllAreWrittenUnitByUnit()
{
    const std::string_view scope = "a_namespace_whose_name_is_long_enough_to_make_rows_long::and_another_one_inside_it_to_make_them_longer_still";
    constexpr int variables = 1000;
    constexpr int functions = 1000;
    constexpr int units = 8;
    const auto bodyOf = [&](int unit) {
        std::string body = "namespace a_namespace_whose_name_is_long_enough_to_make_rows_long {\n"
                           "namespace and_another_one_inside_it_to_make_them_longer_still {\n";
        for (int i = 0; i < variables; ++i)
            body += "int variable" + std::to_string(i) + ";\n";
        for (int i = 0; i < functions; ++i)
            body += "int function" + std::to_string(i) + "_of_unit" + std::to_string(unit) + "() { return 0; }\n";
        return body + "}\n}\n";
    };
    // The merged rows' bytes, from the rows' format: the `==`, `merged` row, then an entity row for
    // each function (the key and the place of its name, at column 5 of its line).
    std::size_t merged = std::string_view("==\tmerged\n").size();
    for (int unit = 0; unit < units; ++unit)
        for (int i = 0; i < functions; ++i)
            merged += ("entity\t" + std::string(scope) + "::function" + std::to_string(i) + "_of_unit" + std::to_string(unit) + "()\tu" + std::to_string(unit) +
                       ".cpp:" + std::to_string(2 + variables + i + 1) + ":5\n")
                          .size();
    const std::string tree = makeSourceTree({}, true);
    for (int unit = 0; unit < units; ++unit)
        writeFixture(tree + "u" + std::to_string(unit) + ".cpp", bodyOf(unit));
    struct Write {
        std::size_t size = 0;
        bool merged = false;
        std::size_t largestBefore = 0; // the largest allocation since the write before
    };
    struct Writes {
        std::vector<Write> list;
        std::size_t largest = 0;
    } writes;
    writes.list.reserve(256);
    std::string err;
    int code = 0;
    std::size_t unit = 0; // the bytes of one unit's rows: of u0.cpp alone, with the line naming it
    withCurrentDirectory(tree, [&] {
        unit = runForge({ "tokens", "u0.cpp", "--facts" }).out.size() + std::string_view("==\tu0.cpp\n").size();
        const Sink out{ &writes, [](void* context, std::string_view text) {
                           auto& made = *static_cast<Writes*>(context);
                           made.list.push_back({ text.size(), text.starts_with("==\tmerged\n"), largestAllocation });
                           made.largest = std::max(made.largest, largestAllocation);
                           largestAllocation = 0;
                       } };
        const std::string_view args[] = { "tokens", "--all", "--facts" };
        largestAllocation = 0;
        code = run(args, out, Sink{ &err, writeString });
        writes.largest = std::max(writes.largest, largestAllocation);
    });
    removeAll(tree);
    // stderr is the call accounting's and the merge's lines, then the line that the files were
    // walked, the tree being no repository, and nothing else, line for line by their starts: the
    // units make no call, and no problem is named.
    constexpr std::string_view accountingLines[] = { "calls 0 in the units' own files: ", "unreadStatement 0", "merge: keys 8000, entities 8000,", "forge tokens: git did not list the files (" };
    std::size_t lines = 0;
    bool accountingOnly = true;
    for (std::string_view line : splitLines(err))
        accountingOnly = accountingOnly && lines < std::size(accountingLines) && line.starts_with(accountingLines[lines++]);
    accountingOnly = accountingOnly && lines == std::size(accountingLines);
    if (!accountingOnly)
        std::fprintf(stderr, "stderr:\n%s", err.c_str());
    // A write for each unit, then the merged rows in writes of their own, the first starting them.
    const std::vector<Write>& list = writes.list;
    bool eachUnit = list.size() > units + 1;
    std::size_t mergedWritten = 0;
    for (std::size_t i = 0; i < list.size(); ++i) {
        eachUnit = eachUnit && list[i].merged == (i == units) && (i >= units || list[i].size == unit);
        mergedWritten += i >= units ? list[i].size : 0;
    }
    eachUnit = eachUnit && mergedWritten == merged;
    // Nothing as large as a unit's rows is allocated for the merged rows: they fit the buffer.
    bool mergedInPlace = list.size() > units;
    for (std::size_t i = units; i < list.size(); ++i)
        mergedInPlace = mergedInPlace && list[i].largestBefore < unit;
    if (!eachUnit || !mergedInPlace || writes.largest >= units * unit) {
        std::fprintf(stderr, "a unit's rows %zu bytes, the merged rows %zu; the largest allocation %zu; writes (size, largest allocation before):", unit, merged,
                     writes.largest);
        for (const Write& written : list)
            std::fprintf(stderr, " %zu%s %zu", written.size, written.merged ? " merged" : "", written.largestBefore);
        std::fprintf(stderr, "\n");
    }
    CHECK(code == 0 && accountingOnly && unit > 100000 && merged > 3 * unit && eachUnit);
    CHECK(mergedInPlace);
    CHECK(writes.largest < units * unit);
}

// The fields of each row a text holds, split on tabs.
std::vector<Strings> tabFields(std::string_view text)
{
    std::vector<Strings> rows;
    for (std::string_view row : splitLines(text)) {
        Strings& fields = rows.emplace_back();
        for (std::size_t tab = row.find('\t'); tab != std::string_view::npos; tab = row.find('\t')) {
            fields.emplace_back(row.substr(0, tab));
            row.remove_prefix(tab + 1);
        }
        fields.emplace_back(row);
    }
    return rows;
}

// Every row `--facts` and `--resolved` print is fields a tab apart, and a field holds spaces as
// they come: a path (`my dir/`), a qualified name (`(anonymous namespace)::label`), a type (`const
// char* const`, a function's parameter list) and a token's spelling (`"a b"`). Each row split on
// tabs gives exactly its fields; a declaration without a type has `-` for it (`struct Shape`), so
// that the only field a row may leave out, `ambiguous` or `fallback`, is its last.
void rowFieldsAreATabApart()
{
    const std::string tree = makeSourceTree({ { "my dir/h.h", "struct Base {};\n" },
                                              { "my dir/a.cpp", "#include \"h.h\"\nnamespace { const char* const label = \"a b\"; int count(const char* text, long size); }\n"
                                                                "struct Shape : Base {};\n" } },
                                            true);
    Result facts;
    Result resolved;
    withCurrentDirectory(tree, [&] {
        facts = runForge({ "tokens", "--all", "--facts" });
        resolved = runForge({ "tokens", "my dir/a.cpp", "--resolved" });
    });
    removeAll(tree);
    const std::vector<Strings> factRows = tabFields(facts.out);
    const std::vector<Strings> expected = {
        { "==", "my dir/a.cpp" },
        { "2:31", "decl", "variable", "(anonymous namespace)::label" },
        { "2:31", "type", "const char* const" },
        { "2:50", "decl", "function", "(anonymous namespace)::count" },
        { "2:68", "decl", "parameter", "text" },
        { "2:68", "type", "const char*" },
        { "2:79", "decl", "parameter", "size" },
        { "2:79", "type", "long" },
        { "3:8", "decl", "struct", "Shape" },
        { "3:16", "ref", "my dir/h.h:1:8" },
        { "==", "my dir/h.h" },
        { "1:8", "decl", "struct", "Base" },
        { "==", "merged" },
    };
    CHECK(facts.code == 0 && factRows == expected);
    const std::vector<Strings> tokenRows = tabFields(resolved.out);
    // The row of the token at place.
    auto at = [&](std::string_view place) {
        for (const Strings& row : tokenRows)
            if (!row.empty() && row[0] == place)
                return row;
        return Strings();
    };
    CHECK(resolved.code == 0);
    CHECK(at("2:31") == Strings({ "2:31", "label", "decl", "variable", "(anonymous namespace)::label", "const char* const" }));
    CHECK(at("2:39") == Strings({ "2:39", "\"a b\"", "-" }));
    CHECK(at("3:16") == Strings({ "3:16", "Base", "-" }));
    CHECK(at("3:8") == Strings({ "3:8", "Shape", "decl", "struct", "Shape", "-" }));
    CHECK(at("2:50") == Strings({ "2:50", "count", "decl", "function", "(anonymous namespace)::count", "i32(const char*,long)" }));
    if (factRows != expected || at("2:31").size() != 6) {
        std::fprintf(stderr, "facts:\n%s\nresolved:\n%s\n", facts.out.c_str(), resolved.out.c_str());
    }
}

void resolvedRowsSayWhatEachTokenDeclares()
{
    const std::string tree = makeSourceTree({ { "rows.cpp", "int x;\n#if 0\nint y;\n#endif\nstruct S;\n" } }, true);
    Result run;
    withCurrentDirectory(tree, [&] { run = runForge({ "tokens", "rows.cpp", "--resolved" }); });
    removeAll(tree);
    CHECK(sameFacts(run, { "1:1\tint\t-", "1:5\tx\tdecl\tvariable\tx\ti32", "1:6\t;\t-", "3:1\tint\tinactive", "3:5\ty\tinactive", "3:6\t;\tinactive", "5:1\tstruct\t-",
                           "5:8\tS\tdecl\tstruct\tS\t-", "5:9\t;\t-" }));
    CHECK(run.code == 0 && run.err.empty());
}

// `...` before a declarator's name makes a pack of a parameter pack's type; after a type that names
// no pack it is C's `...` (`f(int...)` is `f(int, ...)`). clang's facts have no spelling for a
// pack's type: forge writes `...` after it.
void packsAndVariadicParameters()
{
    const Result run = factsOfText("packs.cpp", "template <class... Ts> void each(Ts&&... values);\nvoid old(int...);\n");
    CHECK(sameFacts(run, { "1:20\tdecl\ttemplateParameter\tTs", "1:29\tdecl\tfunction\teach", "1:42\tdecl\tparameter\tvalues", "1:42\ttype\t$0.0&&...",
                           "2:6\tdecl\tfunction\told" }));
    CHECK(run.code == 0 && run.err.empty());
}

// A member of an inline namespace is one record found by both spellings, `ns::Box` and
// `ns::v1::Box`, and named the shorter way, as clang names it; a member of a namespace that is not
// inline is found only through it.
void inlineNamespaceMembersHaveBothSpellings()
{
    const Result run = factsOfText("inline.cpp", "namespace ns { inline namespace v1 { struct Box {}; } namespace inner { struct Hidden {}; } }\n"
                                                 "ns::Box a;\nns::v1::Box b;\nns::Hidden c;\nns::inner::Hidden d;\n");
    CHECK(sameFacts(run, { "1:11\tdecl\tnamespace\tns", "1:33\tdecl\tnamespace\tns::v1", "1:45\tdecl\tstruct\tns::Box", "1:65\tdecl\tnamespace\tns::inner",
                           "1:80\tdecl\tstruct\tns::inner::Hidden", "2:9\tdecl\tvariable\ta", "2:9\ttype\tns::Box", "3:13\tdecl\tvariable\tb", "3:13\ttype\tns::Box",
                           "4:12\tdecl\tvariable\tc", "4:12\ttype\t?", "5:19\tdecl\tvariable\td", "5:19\ttype\tns::inner::Hidden" }));
    CHECK(run.code == 0 && run.err.empty());
}

// A member function's body is read with its class complete: members declared after it are values
// there, so the statement `later * factor;` is a product (an `op mul` fact), not a declaration of a
// pointer named factor; read where it stands, before them, it would be ambiguous.
void memberBodiesSeeMembersDeclaredLater()
{
    const Result run = factsOfText("complete.cpp", "struct S {\n    void use() { later * factor; }\n    int later = 1;\n    int factor = 2;\n};\n");
    CHECK(sameFacts(run, { "1:8\tdecl\tstruct\tS", "2:10\tdecl\tmethod\tS::use", "2:24\top\tmul", "3:9\tdecl\tfield\tS::later", "3:9\ttype\ti32",
                           "4:9\tdecl\tfield\tS::factor", "4:9\ttype\ti32" }));
    CHECK(run.code == 0 && run.err.empty());
}

// In a body, a statement that a name the index does not have makes a declaration or an expression
// (`T * x;`, `T(y);`) is neither: its tokens are marked ambiguous and nothing is declared; so is
// `(U) - 1`, a cast or a difference, whose `-` gets no operator fact. A statement that cannot be
// read is named on stderr, its tokens marked fallback, and the next statement is read.
void bodiesMarkAmbiguityAndFallback()
{
    const std::string text = "void f() {\n    T * x;\n    T(y);\n    int z = (U) - 1;\n    z = 1 +;\n    int after = z;\n}\n";
    const Result facts = factsOfText("ambiguous.cpp", text);
    CHECK(sameFacts(facts, { "1:6\tdecl\tfunction\tf", "4:9\tdecl\tlocal\tz", "4:9\ttype\ti32", "6:9\tdecl\tlocal\tafter", "6:9\ttype\ti32" }));
    CHECK(facts.err == "forge tokens: 5:5: statement not read (expression)\n");
    CHECK(facts.code == 0);
    const std::string tree = makeSourceTree({ { "ambiguous.cpp", text } }, true);
    Result rows;
    withCurrentDirectory(tree, [&] { rows = runForge({ "tokens", "ambiguous.cpp:2-5", "--resolved" }); });
    removeAll(tree);
    CHECK(sameFacts(rows, { "2:5\tT\t-\tambiguous", "2:7\t*\t-\tambiguous", "2:9\tx\t-\tambiguous", "2:10\t;\t-\tambiguous", "3:5\tT\t-\tambiguous",
                            "3:6\t(\t-\tambiguous", "3:7\ty\t-\tambiguous", "3:8\t)\t-\tambiguous", "3:9\t;\t-\tambiguous", "4:5\tint\t-",
                            "4:9\tz\tdecl\tlocal\tz\ti32", "4:11\t=\tinitializer", "4:13\t(\tgrouping\tambiguous", "4:14\tU\t-\tambiguous",
                            "4:15\t)\t-\tambiguous", "4:17\t-\tsub\tambiguous", "4:19\t1\t-", "4:20\t;\t-", "5:5\tz\t-\tfallback",
                            "5:7\t=\tassign\tfallback", "5:9\t1\t-\tfallback", "5:11\t+\tadd\tfallback", "5:12\t;\t-\tfallback" }));
}

// C's `f()` says nothing of the parameters before C23 and means `f(void)` from C23 on: the unit's
// standard decides.
void cEmptyParenthesesByTheStandard()
{
    const Result older = factsOfText("old.c", "int (*p)();\n", "-std=c17");
    CHECK(sameFacts(older, { "1:7\tdecl\tvariable\tp", "1:7\ttype\ti32(*)()" }));
    const Result newer = factsOfText("new.c", "int (*p)();\n", "-std=c23");
    CHECK(sameFacts(newer, { "1:7\tdecl\tvariable\tp", "1:7\ttype\ti32(*)(void)" }));
}

// A name the index does not have where the grammar leaves no place for it, before a class's name or
// before a type, is a macro of a header forge does not read (`class EXPORT C`, `EXPORT void f()`):
// the declaration is read without it, and the summary counts such names. `final` after a class's
// name is the `class-virt-specifier`, not its name: `class D final :` declares D, as `class EXPORT
// F final` declares F.
void anUnknownNameWhereNoneCanStandIsAMacro()
{
    const Result run = factsOfText("export.cpp", "struct B {};\nclass EXPORT C : public B {};\nEXPORT void f();\nEXPORT B g();\nclass D final : public B {};\nstruct E final {};\n"
                                                 "class EXPORT F final {};\n");
    CHECK(sameFacts(run, { "1:8\tdecl\tstruct\tB", "2:14\tdecl\tclass\tC", "3:13\tdecl\tfunction\tf", "4:10\tdecl\tfunction\tg", "5:7\tdecl\tclass\tD", "6:8\tdecl\tstruct\tE", "7:14\tdecl\tclass\tF" }));
    CHECK(run.code == 0 && run.err.empty());
    // Two names the index does not have before a declarator: either could be the macro.
    const Result both = factsOfText("both.cpp", "BOOL WINAPI h();\n");
    CHECK(sameFacts(both, {}));
    CHECK(both.err == "forge tokens: 1:1: declaration not read (a name after the declarator)\n");
}

// A call of a name the index does not have, right before a body, at the start of a declaration
// (`TEST_F(Fixture, name) {`, a test macro of a header forge does not read) is a function: its body
// is read, the brace on the head's line or the next. Its name is the macro's and enters no scope:
// a call of the name in a later body names nothing.
void aMacroCallBeforeABodyIsAFunction()
{
    const Result run = factsOfText("macro.cpp", "struct Fixture { int base; };\nTEST_F(Fixture, first) {\n    int a = base;\n}\n"
                                                "TEST_F(Fixture, second)\n{\n    int b = 2;\n}\n");
    CHECK(run.code == 0 && run.err.empty());
    CHECK(sameFacts(run, { "1:8\tdecl\tstruct\tFixture", "1:22\tdecl\tfield\tFixture::base", "1:22\ttype\ti32", "2:1\tdecl\tfunction\tTEST_F", "2:24\tspan\tcompound\t4:1",
                           "3:5\tspan\tdeclaration\t3:17", "3:9\tdecl\tlocal\ta", "3:9\ttype\ti32", "5:1\tdecl\tfunction\tTEST_F", "6:1\tspan\tcompound\t8:1",
                           "7:5\tspan\tdeclaration\t7:14", "7:9\tdecl\tlocal\tb", "7:9\ttype\ti32" }));
    const Result call = factsOfText("call.cpp", "TEST(Suite, first) {}\nint use() { return TEST(1); }\n");
    CHECK(sameFacts(call, { "1:1\tdecl\tfunction\tTEST", "1:20\tspan\tcompound\t1:21", "2:5\tdecl\tfunction\tuse", "2:11\tspan\tcompound\t2:29", "2:13\tspan\treturn\t2:26",
                            "2:20\tref\t?", "2:20\tspan\tcall\t2:26", "2:20\tcall\tdirect\t?\tuse\t-" }));
}

// Where another reading of `NAME(args) {` stands, it is kept: a `;` after the braces ends a
// variable with an initializer list (or a macro's struct), a name the index has is no macro (a
// constructor), a call inside a declaration is no head (an initializer), a macro the file defines
// is read through its expansion, `T(y);` with no body declares y, and C reads the head as a
// definition with an identifier list.
void aMacroCallBeforeABodyIsNoFunctionWhereAnotherReadingStands()
{
    const Result run = factsOfText("other.cpp", "UNKNOWN_TYPE(x) {1};\nPACKED(S) { int a; };\nstruct C {\n    C(int n) { int m = n; }\n};\n"
                                                "auto v = MAKE(a) {1};\n#define DEFINE(n) int n() { return 1; }\nDEFINE(g)\nUNKNOWN_TYPE(y);\nint after() { return 0; }\n");
    CHECK(sameFacts(run, { "1:14\tdecl\tvariable\tx", "1:14\ttype\t?", "2:8\tdecl\tvariable\tS", "2:8\ttype\t?", "3:8\tdecl\tstruct\tC", "4:5\tdecl\tconstructor\tC::C",
                           "4:11\tdecl\tparameter\tn", "4:11\ttype\ti32", "4:14\tspan\tcompound\t4:27", "4:16\tspan\tdeclaration\t4:25", "4:20\tdecl\tlocal\tm",
                           "4:20\ttype\ti32", "6:6\tdecl\tvariable\tv", "6:6\ttype\t?", "6:10\tspan\tcall\t6:16", "6:10\tcall\tdirect\t?\t-\t-", "8:1\tspan\tcompound\t8:1", "8:1\tspan\treturn\t8:1",
                           "8:8\tdecl\tfunction\tg", "9:14\tdecl\tvariable\ty", "9:14\ttype\t?", "10:5\tdecl\tfunction\tafter", "10:13\tspan\tcompound\t10:25",
                           "10:15\tspan\treturn\t10:22" }));
    CHECK(run.err == "forge tokens: 6:1: declaration not read (declaration end)\n");
    const Result c = factsOfText("knr.c", "TEST(a, b) { return a; }\n", "-std=c17");
    CHECK(sameFacts(c, { "1:1\tdecl\tfunction\tTEST", "1:6\tdecl\tparameter\ta", "1:6\ttype\ti32", "1:9\tdecl\tparameter\tb", "1:9\ttype\ti32", "1:12\tspan\tcompound\t1:24",
                         "1:14\tspan\treturn\t1:21" }));
    CHECK(c.code == 0 && c.err.empty());
}

// Parentheses after a declarator's name whose first name the index does not have (`f(Foo* x)`) open
// parameters where no variable can stand: before what may follow only a function's parameters (a
// body, `noexcept`, `= delete`: a variable's parenthesized initializer ends at `,` or `;`), and
// after the type `void`, which no variable has. Otherwise either reading stands, and the
// declaration is not read.
void parenthesesWhereOnlyAFunctionStands()
{
    const Result run = factsOfText("only.cpp", "void f(Foo& x) {}\nBar g(Foo* x) noexcept;\nvoid h(Foo* x);\nconst void k(Foo& x);\n"
                                               "Bar m(Foo* x) = delete;\nint y(Foo* x);\nvoid* p(Foo* x);\n");
    CHECK(sameFacts(run, { "1:6\tdecl\tfunction\tf", "1:13\tdecl\tparameter\tx", "1:13\ttype\t?&", "2:5\tdecl\tfunction\tg", "2:12\tdecl\tparameter\tx",
                           "2:12\ttype\t?*", "3:6\tdecl\tfunction\th", "3:13\tdecl\tparameter\tx", "3:13\ttype\t?*", "4:12\tdecl\tfunction\tk",
                           "4:19\tdecl\tparameter\tx", "4:19\ttype\t?&", "5:5\tdecl\tfunction\tm", "5:12\tdecl\tparameter\tx", "5:12\ttype\t?*" }));
    CHECK(run.err == "forge tokens: 6:1: declaration not read (variable or function: a name the index does not have in parentheses)\n"
                     "forge tokens: 7:1: declaration not read (variable or function: a name the index does not have in parentheses)\n");
    // Not even a value in the parentheses makes a variable of type `void`: no reading stands.
    const Result value = factsOfText("value.cpp", "int n;\nvoid q(n);\n");
    CHECK(sameFacts(value, { "1:5\tdecl\tvariable\tn", "1:5\ttype\ti32" }));
    CHECK(value.err == "forge tokens: 2:1: declaration not read (declarator)\n");
}

// A using-declaration of a name the index does not have (`using std::unique_ptr;` where `std` was
// not read) says nothing of what the name is: after it the name reads as one the index does not
// have, not as a value.
void aUsingOfAnUnknownNameNamesNothingKnown()
{
    const Result run = factsOfText("using.cpp", "using std::unique_ptr;\nstruct S;\nvoid a(unique_ptr<S>&& x) {}\nunique_ptr<S> p;\n");
    CHECK(sameFacts(run, { "1:12\tdecl\tusing\tunique_ptr", "2:8\tdecl\tstruct\tS", "3:6\tdecl\tfunction\ta", "3:24\tdecl\tparameter\tx", "3:24\ttype\t?&&",
                           "4:15\tdecl\tvariable\tp", "4:15\ttype\t?" }));
    CHECK(run.code == 0 && run.err.empty());
}

// A member's class comes from what the object's tokens refer to, and argument-dependent lookup from
// the arguments' types, both by the token's place in the unit: after an inactive arm, which the
// parser does not read, that place is not its place among the tokens the parser reads.
void membersAndCallsResolveAfterAnInactiveArm()
{
    const Result run = factsOfText("after.cpp", "#if 0\nint a b c d e f g h i j k l m;\n#endif\nstruct P { int x; };\nstruct Q { P* p; P get(); };\n"
                                                "namespace n { struct T {}; void touch(T); }\nvoid f(Q q, n::T t) {\n    q.p->x = 1;\n"
                                                "    q.get().x = 2;\n    touch(t);\n}\n");
    Strings refs;
    for (std::string_view row : splitLines(run.out))
        if (row.find("\tref\t") != std::string_view::npos && row.size() > 2 && (row.starts_with("8:") || row.starts_with("9:") || row.starts_with("10:")))
            refs.emplace_back(row);
    CHECK(refs == Strings({ "8:5\tref\t7:10", "8:7\tref\t5:15", "8:10\tref\t4:16", "9:5\tref\t7:10", "9:7\tref\t5:20", "9:13\tref\t4:16", "10:5\tref\t6:33", "10:11\tref\t7:18" }));
    CHECK(run.code == 0 && run.err.empty());
}

// A list of n items (a braced list, a call's arguments, a block's statements) is read in work
// proportional to n: appending each item to the list walked the items before it, so a generated
// table of a few hundred thousand values took minutes (Panda3DS, 146 s); with that walk counted as
// work, such a list reaches the work limit instead of running on unseen.
void aLongListIsReadInLinearWork()
{
    constexpr int items = 100000;
    std::string text = "int table[] = {";
    for (int i = 0; i < items; ++i)
        text += "0,";
    text += "};\nvoid f(...);\nvoid g(int x) {\n    f(";
    for (int i = 0; i < items; ++i)
        text += i == 0 ? "0" : ",0";
    text += ");\n";
    for (int i = 0; i < items; ++i)
        text += "x;";
    text += "\n}\n";
    const Result run = factsOfText("long.cpp", text);
    CHECK(run.code == 0);
    CHECK(run.err.empty());
    CHECK(run.out.find("3:6\tdecl\tfunction\tg") != std::string::npos);
}

// The most parse work per token of a tree of n units that each include one header (a namespace, a
// class with an anonymous union, a lambda with a local) and look its names up, as `--all
// --resolved` prints it.
std::string worstWorkOfUnits(int units)
{
    const std::string tree = makeSourceTree({ { "h.h", "#pragma once\nnamespace a { void f(); }\nstruct S { union { int u; }; };\n"
                                                       "inline int h() { return [] { int v = 1; return v; }(); }\n" } },
                                            true);
    std::string uses;
    for (int i = 0; i < 20; ++i)
        uses += "a::f(); k += s.u; ";
    for (int i = 0; i < units; ++i)
        writeSourceFile(tree, "u" + std::to_string(i) + ".cpp", "#include \"h.h\"\nvoid g" + std::to_string(i) + "(S s) {\n    int k = 0;\n    " + uses + "\n}\n");
    Result run;
    withCurrentDirectory(tree, [&] { run = runForge({ "tokens", "--all", "--resolved" }); });
    removeAll(tree);
    CHECK(run.code == 0);
    const std::size_t at = run.out.find("parse work: at most ");
    return at == std::string::npos ? std::string() : run.out.substr(at + 20, run.out.find(' ', at + 20) - at - 20);
}

// A unit's work does not depend on how many units read a header before it. With one index kept for
// every unit, a namespace or an anonymous union's member was entered under its name again in each
// unit: a lookup walked one entry per unit (folly: 937 entries for `folly`, 87% of all the entries
// lookups walked). A local of a lambda was made anew in each unit, its lambda being made anew:
// declaring it walked one declaration at its place per unit (folly: 1,233 at one place). Each entry
// a lookup walks and each declaration at a place that declare passes is work, so such a walk is
// seen.
void aUnitsWorkIsTheSameHoweverManyUnitsReadItsHeader()
{
    const std::string few = worstWorkOfUnits(10);
    CHECK(!few.empty());
    CHECK(few == worstWorkOfUnits(60));
}

// No input exhausts the stack or hangs: nesting deeper than the parser's limit is read as flat
// tokens and named, and a unit whose reading takes more work than its limit (here a chain of `<`
// after names the index does not have, each of which looks ahead to the statement's end) is cut
// short, named as truncated, and exits 1.
void deepOrCostlyInputEndsNamed()
{
    const std::string deep = "int f() { return " + std::string(1000, '(') + "1" + std::string(1000, ')') + "; }\nint after;\n";
    const Result nested = factsOfText("deep.cpp", deep);
    CHECK(nested.code == 0);
    CHECK(nested.err.find("statement not read") != std::string::npos);
    CHECK(nested.out.find("2:5\tdecl\tvariable\tafter") != std::string::npos);
    std::string chain = "int g() { return a";
    for (int i = 0; i < 6000; ++i)
        chain += " < a";
    chain += "; }\n";
    const Result costly = factsOfText("costly.cpp", chain);
    CHECK(costly.code == 1);
    CHECK(costly.err.find("costly.cpp: truncated at the parser's work limit") != std::string::npos);
}

// The rows of `forge tokens --all --facts` in a tree of files (`.inc` files are only included), and
// its stderr less the line that the files were walked, the tree being no repository (`unwalked`).
Result factsOfTree(std::initializer_list<std::pair<std::string_view, std::string_view>> files)
{
    const std::string tree = makeSourceTree(files, true);
    Result run;
    withCurrentDirectory(tree, [&] { run = runForge({ "tokens", "--all", "--facts" }); });
    removeAll(tree);
    run.err = unwalked(run.err);
    return run;
}

// The lines of text that are the call accounting `--all --facts` prints on stderr and `--all
// --resolved` in its summary (README "forge tokens --resolved"), its `calls` line and its
// `unreadStatement` and `ambiguousStatement` line, and the merge's line.
std::string callAccountingLines(std::string_view text)
{
    std::string lines;
    for (std::string_view line : splitLines(text))
        if (line.starts_with("calls ") || line.starts_with("unreadStatement ") || line.starts_with("merge: "))
            lines.append(line).append("\n");
    return lines;
}

// What a FunctionReader gives for the units of the working directory's repository, by the unit's
// path: each function's place, the roles of its tokens, its blocks and its statements. order: the
// listing's indices of the units, in the order one session and one reader read them; alone: a new
// session and reader for each unit instead.
std::map<std::string, std::string> functionsRead(std::span<const std::uint32_t> order, bool alone)
{
    std::map<std::string, std::string> read;
    std::unique_ptr<SourceSession> session;
    std::optional<FunctionReader> reader;
    SourceUnit unit;
    for (const std::uint32_t number : order) {
        if (session == nullptr || alone) {
            reader.reset();
            session = std::make_unique<SourceSession>();
            CHECK(session->start().has_value());
            reader.emplace(FunctionReader::open(*session));
        }
        const auto sources = session->sources();
        CHECK(sources.has_value() && number < sources->size());
        if (!sources || number >= sources->size())
            return read;
        const std::string path = (*sources)[number];
        CHECK(session->preprocess(path, unit).has_value());
        std::string& text = read[std::string(session->shown(path))];
        CHECK(!reader->read(unit, number, 0, [&](const ParsedFunction& function) {
            const auto blocks = [&](std::string_view label, std::span<const ParsedBlock> list) {
                text += label;
                for (const ParsedBlock& block : list)
                    text += " " + std::to_string(block.first) + "-" + std::to_string(block.last) + "^" + std::to_string(block.parent) + (block.function ? "f" : "") +
                            (block.compound ? "c" : "") + (block.label ? "l" : "") + (block.chained ? "e" : "");
                text += '\n';
            };
            text += "function " + std::to_string(function.declared) + " " + std::to_string(function.number) + "\nroles";
            for (std::uint32_t i = function.declared; i <= function.statements[0].last; ++i)
                text += " " + std::to_string(function.roles[i]);
            text += '\n';
            blocks("blocks", function.blocks);
            blocks("statements", function.statements);
        }));
    }
    return read;
}

// A unit reads the same in `--all` as alone. Under Microsoft's rule a quoted `#include "u.h"` in
// inc/s.h is searched in the directories of the files that include s.h: read for z/main.c, u.h is
// z/u.h and T int. Read first as its own unit, s.h searched no including file, and z/main.c, read
// after it, was given that search's answer: T unknown (a unit of a real tree read differently with
// one job and with eight). z/main.c has a command for Microsoft's target, so that the rule holds on
// every host (a unit without one is read for the host's).
// And what a FunctionReader gives a unit (the functions, a header's too, their roles, blocks and
// statements) is what a new reader gives it, whichever units it read before, in either order (a
// reader that replayed headers left out a replayed header's functions and roles). The C++ units
// have a compile command, so that a.cpp's stdio.h is not found (a unit without one also searches
// the installed headers of the machine the test runs on).
// A declaration another unit read is linked to the earlier declaration this unit reads: d.cpp
// linked def.h's N to fwd1.h's, and e.cpp, which reads fwd2.h instead, kept that link, found two
// entities named N, and read `N::make(2)` as a cast (a real tree: 6 of 175 units).
// And a class local to a lambda is found in the unit after one that read it too: x.cpp includes
// y.cpp, and with one index for both, y.cpp's `L()` found nothing (`ref ?`, a call), its L entered
// under x.cpp's lambda (`src/os.cc` after `src/fmt.cc` in `fmt`, which includes it: 196 rows).
void aUnitReadsTheSameInAllAsAlone()
{
    const std::string tree = makeSourceTree({ { "inc/s.h", "#include \"u.h\"\n" },
                                              { "z/u.h", "#define T int\n" },
                                              { "b/u.h", "#define T long\n" },
                                              { "z/main.c", "#include <s.h>\nT x;\n" },
                                              { "h.h", "#pragma once\ninline int twice(int x) {\n    if (x > 1) {\n        return x * 2;\n    } else if (x)\n        return 1;\n"
                                                       "    return [](int y) { return y; }(0);\n}\nstruct S {\n    int get() const { return v < 3 ? v : 0; }\n    int v;\n};\n"
                                                       "#include \"use.h\"\n" },
                                              { "use.h", "inline void use() { FILE* f = 0; }\n" },
                                              { "a.cpp", "#include <stdio.h>\n#include \"h.h\"\nint a() { return twice(1); }\n" },
                                              { "b.cpp", "#include \"h.h\"\nint b() {\n    S s;\n    return s.get();\n}\n" },
                                              { "c.cpp", "int before;\n#include \"h.h\"\nint c() { return twice(2); }\n" },
                                              { "fwd1.h", "namespace n { struct N; }\n" },
                                              { "fwd2.h", "namespace n { struct N; }\n" },
                                              { "def.h", "namespace n { struct N { static int make(int); }; }\n" },
                                              { "d.cpp", "#include \"fwd1.h\"\n#include \"def.h\"\nnamespace n { int d() { return N::make(1); } }\n" },
                                              { "e.cpp", "#include \"fwd2.h\"\n#include \"def.h\"\nnamespace n { int e() { return N::make(2); } }\n" },
                                              { "f.cpp", "#include \"def.h\"\nnamespace n { void f() { N* p = 0; } }\n" },
                                              { "x.cpp", "#include \"y.cpp\"\n" },
                                              { "y.cpp", "int g() {\n    return [] {\n        struct L {\n            int v;\n        };\n        return L();\n    }().v;\n}\n" } },
                                            true);
    std::string commands;
    for (const std::string_view unit : { "a.cpp", "b.cpp", "c.cpp", "d.cpp", "e.cpp", "f.cpp", "x.cpp", "y.cpp" })
        commands += std::string(commands.empty() ? "[" : ",") + "{\"directory\":\".\",\"file\":\"" + std::string(unit) +
                    "\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-pc-windows-msvc\",\"-nostdlibinc\",\"-std=c++23\",\"-c\",\"" + std::string(unit) + "\"]}";
    commands += ",{\"directory\":\".\",\"file\":\"z/main.c\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-pc-windows-msvc\",\"-nostdlibinc\",\"-c\",\"z/main.c\"]}";
    writeFixture(tree + "compile_commands.json", commands + "]");
    Result all;
    Result alone;
    std::map<std::string, std::string> factsAlone; // each unit's `forge tokens <unit> --facts`
    std::map<std::string, std::string> each;
    std::map<std::string, std::string> forward;
    std::map<std::string, std::string> backward;
    withCurrentDirectory(tree, [&] {
        all = runForge({ "tokens", "--all", "--facts" });
        alone = runForge({ "tokens", "z/main.c", "--facts" });
        SourceSession listing;
        CHECK(listing.start().has_value());
        std::vector<std::uint32_t> order;
        for (std::uint32_t i = 0; i < listing.sources().value_or(std::span<const std::string>()).size(); ++i) {
            order.push_back(i);
            const std::string shown((listing.shown((*listing.sources())[i])));
            factsAlone[shown] = runForge({ "tokens", shown, "--facts" }).out;
        }
        each = functionsRead(order, true);
        forward = functionsRead(order, false);
        std::ranges::reverse(order);
        backward = functionsRead(order, false);
    });
    removeAll(tree);
    // Each of the three units that include h.h has its three functions (twice, S::get, use.h's use)
    // and its own.
    for (const std::string_view path : { "a.cpp", "b.cpp", "c.cpp" }) {
        const std::string& text = each[std::string(path)];
        std::size_t functions = 0;
        for (std::size_t at = text.find("function "); at != std::string::npos; at = text.find("function ", at + 1))
            ++functions;
        CHECK(functions == 4);
    }
    CHECK(each == forward && each == backward);
    for (const auto& [path, text] : forward)
        if (text != each[path])
            std::fprintf(stderr, "%s alone:\n%s%s after others:\n%s", path.c_str(), each[path].c_str(), path.c_str(), text.c_str());
    CHECK(all.code == 0 && alone.code == 0);
    CHECK(alone.out == "2:3\tdecl\tvariable\tx\n2:3\ttype\ti32\n");
    // Every unit's facts in `--all` are its facts read alone (e.cpp's `N::make(2)` a call).
    CHECK(factsAlone.size() == 17);
    CHECK(factsAlone["y.cpp"].find("\n6:16\tref\t3:16\n6:16\tspan\tfunctionalCast\t6:18\n") != std::string::npos);
    for (const auto& [path, facts] : factsAlone) {
        const std::string head = "==\t" + path + "\n";
        const std::size_t from = all.out.find(head);
        const std::size_t begin = from == std::string::npos ? all.out.size() : from + head.size();
        const std::size_t end = std::min(all.out.size(), all.out.find("==\t", begin));
        if (all.out.substr(begin, end - begin) != facts) {
            std::fprintf(stderr, "%s alone:\n%s%s in --all:\n%s", path.c_str(), facts.c_str(), path.c_str(), all.out.substr(begin, end - begin).c_str());
            CHECK(false);
        }
    }
}

// `--all` reads each unit with an index emptied for it: the summary's index, the most one unit's
// index and trees took, is the same for three units as for one of them (each 20,000 declarations: 3
// MiB). One index kept for every unit held each unit's declarations and trees to the run's end, 8
// MiB here (folly passed 80 GB). The declarations are still the repository's, each counted once, as
// that index counted them: the headers' once for three units, A in namespace n's first declaration
// of the run also where u1.cpp reads n2.inc first.
void allReadsEachUnitWithAnIndexOfItsOwn()
{
    std::string large;
    char digits[16];
    for (int i = 0; i < 20000; ++i)
        large.append("int v").append(digits, std::to_chars(digits, digits + sizeof digits, i).ptr).append(";\n");
    // The summary's line that starts with label, of `--all --resolved` over two headers and units
    // that include them, in either order, before large.
    const auto summaryLine = [&](int units, std::string_view label) {
        const std::string tree = makeSourceTree({ { "n1.inc", "namespace n {\nstruct A {\n    int f(int x);\n};\n}\n" }, { "n2.inc", "namespace n {\nstruct B;\n}\n" } }, true);
        for (int i = 0; i < units; ++i)
            writeSourceFile(tree, "u" + std::to_string(i) + ".cpp", (i % 2 == 0 ? "#include \"n1.inc\"\n#include \"n2.inc\"\n" : "#include \"n2.inc\"\n#include \"n1.inc\"\n") + large);
        Result run;
        withCurrentDirectory(tree, [&] { run = runForge({ "tokens", "--all", "--resolved" }); });
        removeAll(tree);
        CHECK(run.code == 0);
        const std::size_t at = run.out.find("\n" + std::string(label));
        return at == std::string::npos ? std::string() : run.out.substr(at + 1, run.out.find('\n', at + 1) - at - 1);
    };
    const std::string one = summaryLine(1, "index ");
    CHECK(one == "index 3 MiB");
    CHECK(summaryLine(3, "index ") == one);
    CHECK(summaryLine(3, "declarations ") == "declarations 60006 (read 60018 times): namespace 2, struct 2, method 1, variable 60000, parameter 1");
}

// A FunctionReader keeps its reading's memory from one unit to the next instead of freeing it:
// after a.cpp (20,000 declarations, more than one block of its index's arena, a declaration and a
// statement not read), b.cpp's reading holds what a.cpp's held, and a.cpp read again fills it again
// with no byte more. The arena not rewound, or the lists of declarations, entries, or what was not
// read not emptied, held more for each unit.
void aFunctionReaderKeepsItsMemoryFromUnitToUnit()
{
    std::string large = "int b c d;\nvoid f() {\n    int z;\n    z = 1 +;\n}\n";
    char digits[16];
    for (int i = 0; i < 20000; ++i)
        large.append("int v").append(digits, std::to_chars(digits, digits + sizeof digits, i).ptr).append(";\n");
    const std::string tree = makeSourceTree({ { "a.cpp", large }, { "b.cpp", "int b;\n" } }, true);
    std::vector<std::size_t> held;
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        FunctionReader reader = FunctionReader::open(session);
        SourceUnit unit;
        const auto sources = session.sources();
        CHECK(sources.has_value() && sources->size() == 2);
        if (!sources || sources->size() != 2)
            return;
        for (const std::uint32_t number : { 0u, 1u, 0u }) {
            CHECK(session.preprocess((*sources)[number], unit).has_value());
            reader.read(unit, number, 0, [](const ParsedFunction&) {});
            held.push_back(reader.heldBytes());
        }
    });
    removeAll(tree);
    CHECK(held.size() == 3 && held[0] > (std::size_t{ 1 } << 20) && held[1] == held[0] && held[2] == held[0]);
}

// A FunctionReader reading a unit again, after a smaller one, allocates nothing: what its parser
// builds goes in the index's arena, and every list and table it fills, nested ones included, is one
// it keeps from unit to unit at its largest. b.cpp is the smaller unit: a table emptied to the size
// b.cpp needed grew again in a.cpp (11 allocations). a.cpp has what fills each: directives (n's
// nominating m, the global one nominating n) and the lookups through them, bases, parameters of a
// pointer to function among parameters, conversion operators (one to an alias template, whose
// printing allocated for each name until its printer was kept), member bodies and an initializer
// read after their class, template parameters and arguments, a concept's requires-expression, a
// call found by argument-dependent lookup, structured bindings, a lambda's init-capture, template
// parameters and parameters, a new-expression's pointer operators, and 1,000 declarations. The
// first reading allocates, which shows that the count sees the reader's allocations.
void aFunctionReaderReadsAUnitAgainWithNoAllocation()
{
    const std::string source = "namespace n {\nnamespace m {\nstruct S {\n    int v;\n};\nvoid g(S);\n}\nusing namespace m;\n}\nusing namespace n;\n"
                               "struct B {\n    virtual ~B();\n};\n"
                               "struct D : B, n::m::S {\n    int f(int (*p)(char, long), int q = 1);\n    operator const char*() const;\n"
                               "    int k() { return v + z; }\n    int z = 3;\n};\n"
                               "template <class T, int N>\nstruct A {\n    T t[N];\n};\nA<int, 3> a;\n"
                               "template <class T>\nconcept C = requires(T t) { t + 1; };\n"
                               "template <class T>\nusing Ptr = T*;\nstruct W {\n    operator Ptr<int>() const;\n};\n"
                               "int D::f(int (*p)(char, long), int q) {\n    n::m::S s{ 1 };\n    g(s);\n    auto [u] = s;\n"
                               "    auto l = [w = q]<class U>(U x) { return w + x; };\n    int** r = new int*[2];\n    return l(u) + (r != nullptr);\n}\n";
    std::string large = source;
    char digits[16];
    for (int i = 0; i < 1000; ++i)
        large.append("int v").append(digits, std::to_chars(digits, digits + sizeof digits, i).ptr).append(";\n");
    const std::string tree = makeSourceTree({ { "a.cpp", large }, { "b.cpp", "int b;\n" } }, true);
    std::size_t functions = 0;
    std::size_t first = 0;
    std::size_t again = 0;
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        FunctionReader reader = FunctionReader::open(session);
        SourceUnit a;
        SourceUnit b;
        const auto sources = session.sources();
        CHECK(sources.has_value() && sources->size() == 2);
        if (!sources || sources->size() != 2)
            return;
        CHECK(session.preprocess((*sources)[0], a).has_value() && session.preprocess((*sources)[1], b).has_value());
        const std::function<void(const ParsedFunction&)> visit = [&](const ParsedFunction&) { ++functions; };
        std::size_t before = heapAllocations;
        reader.read(a, 0, 0, visit);
        first = heapAllocations - before;
        reader.read(b, 1, 0, visit);
        before = heapAllocations;
        reader.read(a, 0, 0, visit);
        again = heapAllocations - before;
    });
    removeAll(tree);
    if (again != 0)
        std::fprintf(stderr, "a.cpp read again made %zu allocations\n", again);
    CHECK(functions == 4 && first > 0 && again == 0);
}

// A session preprocessing a unit again, after another, allocates nothing: what it reads a unit with
// is kept from unit to unit (each command's configuration, the unit's path, the strings it joins,
// the order of the unit's marks) and every file and include search it meets is known. a.cpp has
// what reaches each: a compile command with -I and -isystem directories (its configuration:
// `readCommand` normalizing each directory), an absolute path as `sources` gives it (`canonical`),
// strings joined in the program and in an inactive arm, longer than a string holds in place, and
// 2,000 macro calls, whose marks are more than `stable_sort` sorts in its buffer on the stack.
// b.cpp has a command of its own. The first preprocessing allocates, which shows that the count
// sees the session's allocations.
void aSessionPreprocessesAUnitAgainWithNoAllocation()
{
    std::string source = "#include \"h.h\"\n#define CALL(x) (x)\n"
                         "const char* joined = \"a joined string \" \"longer than a short string\";\n"
                         "#if 0\nconst char* inactive = \"an inactive joined string \" \"longer than a short one\";\n#endif\n"
                         "int line = __LINE__;\nint calls[] = {\n";
    char digits[16];
    for (int i = 0; i < 2000; ++i)
        source.append("    CALL(").append(digits, std::to_chars(digits, digits + sizeof digits, i).ptr).append("),\n");
    source += "};\n";
    const std::string tree = makeSourceTree({ { "a.cpp", source }, { "b.cpp", "int b = V;\n" }, { "inc/h.h", "int fromHeader = V;\n" }, { "sys/s.h", "\n" } }, true);
    auto entry = [](std::string_view file, std::string_view define) {
        return "{\"directory\":\".\",\"file\":\"" + std::string(file) +
               "\",\"arguments\":[\"clang\",\"--target=x86_64-unknown-linux-gnu\",\"-std=c++23\",\"-Iinc\",\"-isystem\",\"sys\",\"" + std::string(define) + "\",\"-c\",\"" +
               std::string(file) + "\"]}";
    };
    writeFixture(tree + "compile_commands.json", "[" + entry("a.cpp", "-DV=1") + "," + entry("b.cpp", "-DV=2") + "]");
    std::size_t first = 0;
    std::size_t again = 0;
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        SourceUnit unit;
        const auto sources = session.sources();
        CHECK(sources.has_value());
        if (!sources)
            return;
        std::string a;
        std::string b;
        for (const std::string& path : *sources) {
            if (path.ends_with("/a.cpp"))
                a = path;
            else if (path.ends_with("/b.cpp"))
                b = path;
        }
        CHECK(!a.empty() && !b.empty());
        std::size_t before = heapAllocations;
        CHECK(session.preprocess(a, unit).has_value());
        first = heapAllocations - before;
        CHECK(unit.unresolved.empty() && !unit.pieces.empty());
        CHECK(session.preprocess(b, unit).has_value());
        before = heapAllocations;
        CHECK(session.preprocess(a, unit).has_value());
        again = heapAllocations - before;
    });
    removeAll(tree);
    if (again != 0)
        std::fprintf(stderr, "a.cpp preprocessed again made %zu allocations\n", again);
    CHECK(first > 0 && again == 0);
}

// A command is configured by what `readCommand` reads of it and by its compiler as written
// (`Session::setConfigureKey`): commands that differ only in arguments it passes over share one
// configuration, and a compiler written another way is another. a.cpp's, b.cpp's and c.cpp's
// commands differ in their source file and -o, and c.cpp's in its compiler too, /usr/bin/clang for
// clang. a.cpp includes b.cpp and c.cpp, so each file is read before it is a unit: b.cpp's first
// preprocessing then allocates nothing, and c.cpp's allocates for its configuration.
void aCommandIsConfiguredByWhatIsReadOfIt()
{
    const std::string tree = makeSourceTree({ { "a.cpp", "#include \"h.h\"\n#include \"b.cpp\"\n#include \"c.cpp\"\nint a = V;\n" },
                                              { "b.cpp", "int b = V;\n" },
                                              { "c.cpp", "int c = V;\n" },
                                              { "inc/h.h", "int fromHeader = V;\n" } },
                                            true);
    auto entry = [](std::string_view compiler, std::string_view name) {
        return "{\"directory\":\".\",\"file\":\"" + std::string(name) + ".cpp\",\"arguments\":[\"" + std::string(compiler) +
               "\",\"--target=x86_64-unknown-linux-gnu\",\"-std=c++23\",\"-Iinc\",\"-DV=1\",\"-c\",\"" + std::string(name) + ".cpp\",\"-o\",\"" + std::string(name) +
               ".o\"]}";
    };
    writeFixture(tree + "compile_commands.json", "[" + entry("clang", "a") + "," + entry("clang", "b") + "," + entry("/usr/bin/clang", "c") + "]");
    std::size_t sameOptions = 0;
    std::size_t otherCompiler = 0;
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        SourceUnit unit;
        const auto sources = session.sources();
        CHECK(sources.has_value());
        if (!sources)
            return;
        std::string a;
        std::string b;
        std::string c;
        for (const std::string& path : *sources) {
            if (path.ends_with("/a.cpp"))
                a = path;
            else if (path.ends_with("/b.cpp"))
                b = path;
            else if (path.ends_with("/c.cpp"))
                c = path;
        }
        CHECK(!a.empty() && !b.empty() && !c.empty());
        CHECK(session.preprocess(a, unit).has_value() && unit.unresolved.empty());
        std::size_t before = heapAllocations;
        CHECK(session.preprocess(b, unit).has_value());
        sameOptions = heapAllocations - before;
        before = heapAllocations;
        CHECK(session.preprocess(c, unit).has_value());
        otherCompiler = heapAllocations - before;
    });
    removeAll(tree);
    if (sameOptions != 0 || otherCompiler == 0)
        std::fprintf(stderr, "b.cpp, of a.cpp's options, made %zu allocations; c.cpp, of another compiler, %zu\n", sameOptions, otherCompiler);
    CHECK(sameOptions == 0 && otherCompiler > 0);
}

// Whether a path is below a root is told without a copy of either, as the preprocessor asks it of
// each path it resolves: '\' as '/', a root's trailing separator left out, and on Windows case
// ignored, as normalizedPath's forms compare.
void aPathIsComparedWithItsRootWithoutCopies()
{
    const std::string root = "C:/A Long Enough Directory/For The Heap\\";
    const std::size_t before = heapAllocations;
    const bool below = isPathUnderRoot("C:\\A Long Enough Directory/For The Heap/sub/file.cpp", root);
    const bool otherCase = isPathUnderRoot("c:/a long enough directory/for the heap/sub/file.cpp", root);
    const bool beside = isPathUnderRoot("C:/A Long Enough Directory/For The Heapsake/file.cpp", root);
    const bool itself = isPathUnderRoot("C:/A Long Enough Directory/For The Heap", root);
    const std::size_t made = heapAllocations - before;
    CHECK(made == 0 && below && !beside && itself);
#ifdef _WIN32
    CHECK(otherCase);
#else
    CHECK(!otherCase);
#endif
}

// A reader asks a header outside the repository only its path, to skip the bodies it defines
// (Reader::skipsBody): a table of the header's lines, made for that alone, allocated. a.cpp and
// b.cpp are the same but for their header, h1.h and h2.h outside the repository, the same too, each
// defining a function with a body. Read after b.cpp, a.cpp's reading has nothing new to allocate
// for, h1.h's lines included.
void aReaderAsksAHeaderOutsideTheRepositoryOnlyItsPath()
{
    const std::string header = "inline int outsideBody(int a) {\n    int b = a * 2;\n    return b + 1;\n}\n";
    const std::string outside = makeSourceTree({ { "h1.h", header }, { "h2.h", header } }, true);
    auto unit = [&](std::string_view name) { return "#include \"" + slashes(outside) + std::string(name) + "\"\nint value = outsideBody(1);\n"; };
    const std::string tree = makeSourceTree({ { "a.cpp", unit("h1.h") }, { "b.cpp", unit("h2.h") } }, true);
    std::size_t again = 0;
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        FunctionReader reader = FunctionReader::open(session);
        SourceUnit a;
        SourceUnit b;
        const auto sources = session.sources();
        CHECK(sources.has_value() && sources->size() == 2);
        if (!sources || sources->size() != 2)
            return;
        CHECK(session.preprocess((*sources)[0], a).has_value() && session.preprocess((*sources)[1], b).has_value());
        CHECK(a.unresolved.empty() && b.unresolved.empty());
        const std::function<void(const ParsedFunction&)> visit = [](const ParsedFunction&) {};
        reader.read(b, 1, 0, visit);
        const std::size_t before = heapAllocations;
        reader.read(a, 0, 0, visit);
        again = heapAllocations - before;
    });
    removeAll(tree);
    removeAll(outside);
    if (again != 0)
        std::fprintf(stderr, "a.cpp read after b.cpp made %zu allocations\n", again);
    CHECK(again == 0);
}

// A FactReader reading a unit again, after a smaller one, allocates nothing: each row's text is a
// stretch of one buffer it keeps, and what the facts are found and printed with (the tokens that
// declare, each entity's first declaration, the trees' nodes, the printer's alias templates and
// declarator texts) is kept from unit to unit at its largest. a.cpp has rows of each kind, with
// names longer than a string holds without allocating: decl and type rows whose types print through
// each declarator (a pointer to member, a function pointer, an array, an alias template, a pack),
// ref rows to its own declarations and to a header's, op and span rows, and call rows: direct and
// member, through a macro (its macro field) and from a lambda's body (`lambda@`). The first reading
// allocates, which shows that the count sees the reader's allocations.
void aFactReaderReadsAUnitAgainWithNoAllocation()
{
    const std::string header = "struct ALongEnoughClassNameForTheHeap {\n    int member;\n    void method();\n};\n";
    const std::string source = "#include \"h.h\"\n"
                               "struct AnotherLongClassNameToo {\n    int field;\n};\n"
                               "template <class T>\nusing PointerOfAlias = T*;\n"
                               "int AnotherLongClassNameToo::*pointerToMember = &AnotherLongClassNameToo::field;\n"
                               "ALongEnoughClassNameForTheHeap* (*functionPointer)(AnotherLongClassNameToo&, int[4]);\n"
                               "PointerOfAlias<AnotherLongClassNameToo> aliased;\n"
                               "ALongEnoughClassNameForTheHeap arrayOfThem[3][5];\n"
                               "void overloaded(int);\nvoid overloaded(char);\n"
                               "int (AnotherLongClassNameToo::*memberOfArrays)[3];\n"
                               "template <class... Ts>\nvoid packed(Ts AnotherLongClassNameToo::*... members);\n"
                               "#define CALLED_THROUGH_A_LONG_ENOUGH_MACRO(x) overloaded(x)\n"
                               "int user(ALongEnoughClassNameForTheHeap& object) {\n"
                               "    AnotherLongClassNameToo copy{ 1 };\n    AnotherLongClassNameToo other = copy;\n"
                               "    object.method();\n    overloaded(unknownName);\n    CALLED_THROUGH_A_LONG_ENOUGH_MACRO(1);\n"
                               "    auto aLambdaWithALongEnoughName = [&] { object.method(); };\n    aLambdaWithALongEnoughName();\n"
                               "    for (int i = 0; i < 3; ++i)\n        if (object.member > i)\n            return object.member + copy.field * i + other.field;\n"
                               "    return -1;\n}\n";
    const std::string tree = makeSourceTree({ { "a.cpp", source }, { "b.cpp", "int b;\n" }, { "h.h", header } }, true);
    std::string rows;
    std::size_t first = 0;
    std::size_t again = 0;
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        FactReader reader = FactReader::open(session);
        SourceUnit a;
        SourceUnit b;
        const auto sources = session.sources();
        CHECK(sources.has_value() && sources->size() == 3);
        if (!sources || sources->size() != 3)
            return;
        const auto fileA = session.preprocess((*sources)[0], a);
        const auto fileB = session.preprocess((*sources)[1], b);
        CHECK(fileA.has_value() && fileB.has_value());
        if (!fileA || !fileB)
            return;
        std::size_t before = heapAllocations;
        reader.read(a, *fileA, 1, rows);
        first = heapAllocations - before;
        rows.clear();
        reader.read(b, *fileB, 2, rows);
        rows.clear();
        before = heapAllocations;
        reader.read(a, *fileA, 1, rows);
        again = heapAllocations - before;
    });
    removeAll(tree);
    if (again != 0)
        std::fprintf(stderr, "a.cpp's facts read again made %zu allocations\n", again);
    for (std::string_view kind : { "\tdecl\t", "\ttype\t", "\tref\t", "\tref\th.h:", "\top\t", "\tspan\t", "\tcall\tdirect\t", "\tcall\tmember\t",
                                   "\tCALLED_THROUGH_A_LONG_ENOUGH_MACRO\n", "\tlambda@" })
        CHECK(rows.find(kind) != std::string::npos);
    CHECK(first > 0 && again == 0);
}

// A member's body is read after its class, in the scopes it stood in (Reader::Deferred), not those
// of the class's end: a member template's body sees the template's parameters (U at 4:9).
void aMemberBodyReadAfterItsClassIsReadInItsScopes()
{
    const Result run = factsOfText("late.cpp", "struct S {\n    template <class U>\n    U f(U a) {\n        U b = a;\n        return b;\n    }\n};\n");
    CHECK(sameFacts(run, { "1:8\tdecl\tstruct\tS", "2:21\tdecl\ttemplateParameter\tU", "3:5\tref\t2:21", "3:7\tdecl\tmethod\tS::f", "3:9\tref\t2:21", "3:11\tdecl\tparameter\ta",
                           "3:11\ttype\t$0.0", "4:9\tref\t2:21", "4:11\tdecl\tlocal\tb", "4:11\ttype\t$0.0", "4:15\tref\t3:11", "5:16\tref\t4:11" }));
    CHECK(run.code == 0 && run.err.empty());
}

// A member defined out of a class the index does not have (`int A::f() {...}` where the class's
// header was not found) is a function definition all the same: its body is read, under the name
// `?::f`, and so are a constructor's with its initializers, a destructor's, an operator's, a
// conversion's, one after a nested qualifier, one of a class template, a function-try-block. It is
// entered nowhere: `f` after it names nothing. Without a body after a function's declarator (`int
// A::x = 3;`, `int A::y{3};`, a declaration, `= default`) nothing is read, as before.
void aMemberOfAClassTheIndexDoesNotHaveIsReadWithItsBody()
{
    const Result run = factsOfText("unknown.cpp", "int A::f(int n) { int a = n; return a; }\nA::A() : m(0) { int b = 0; }\nA::~A() { int c = 0; }\n"
                                                  "bool A::operator==(const A& o) const { int d = 0; return true; }\nA::operator bool() const { int e = 0; return true; }\n"
                                                  "namespace ns {}\nint ns::B::g() { int h = 0; return h; }\ntemplate <class T> void C<T>::t() { int i = 0; }\n"
                                                  "int A::z() try { int j = 0; } catch (...) {}\nint A::x = 3;\nint A::y{3};\nint A::k();\nA::A() = default;\n");
    CHECK(sameFacts(run, { "1:8\tdecl\tfunction\t?::f", "1:14\tdecl\tparameter\tn", "1:14\ttype\ti32", "1:23\tdecl\tlocal\ta", "1:23\ttype\ti32", "2:4\tdecl\tfunction\t?::A",
                           "2:21\tdecl\tlocal\tb", "2:21\ttype\ti32", "3:4\tdecl\tdestructor\t?::~A", "3:15\tdecl\tlocal\tc", "3:15\ttype\ti32", "4:9\tdecl\tfunction\t?::operator==",
                           "4:29\tdecl\tparameter\to", "4:29\ttype\tconst ?&", "4:44\tdecl\tlocal\td", "4:44\ttype\ti32", "5:4\tdecl\tconversion\t?::operator bool", "5:32\tdecl\tlocal\te",
                           "5:32\ttype\ti32", "6:11\tdecl\tnamespace\tns", "7:12\tdecl\tfunction\t?::g", "7:22\tdecl\tlocal\th", "7:22\ttype\ti32", "8:17\tdecl\ttemplateParameter\tT",
                           "8:31\tdecl\tfunction\t?::t", "8:41\tdecl\tlocal\ti", "8:41\ttype\ti32", "9:8\tdecl\tfunction\t?::z", "9:22\tdecl\tlocal\tj", "9:22\ttype\ti32" }));
    CHECK(run.err == "forge tokens: 10:1: declaration not read (qualified name the index does not have)\n"
                     "forge tokens: 11:1: declaration not read (qualified name the index does not have)\n"
                     "forge tokens: 12:1: declaration not read (qualified name the index does not have)\n"
                     "forge tokens: 13:1: declaration not read (qualified name the index does not have)\n");
    const Result after = factsOfText("after.cpp", "int A::f() { return 0; }\nint g() { return f(); }\n");
    CHECK(sameFacts(after, { "1:5\tref\t?", "1:8\tdecl\tfunction\t?::f", "2:5\tdecl\tfunction\tg", "2:18\tref\t?", "2:18\tcall\tdirect\t?\tg\t-" }));
}

// An ambiguous name's row names the declaration lookup met first, so that order is the parser's
// output: of the namespaces c's directives nominate, qualified lookup (`c::T`) searches a before b,
// the order they were read in, and unqualified lookup (`T`, through the global directive) walks
// them depth first, the last read first.
void anAmbiguousNameNamesWhatLookupMetFirst()
{
    const Result run = factsOfText("order.cpp", "namespace a {\nstruct T {};\n}\nnamespace b {\nint T;\n}\nnamespace c {\nusing namespace a;\nusing namespace b;\n}\n"
                                                "using namespace c;\nint f() { return sizeof(T); }\nint g() { return sizeof(c::T); }\n");
    CHECK(sameFacts(run, { "1:11\tdecl\tnamespace\ta", "2:8\tdecl\tstruct\ta::T", "4:11\tdecl\tnamespace\tb", "5:5\tdecl\tvariable\tb::T", "5:5\ttype\ti32", "7:11\tdecl\tnamespace\tc",
                           "8:17\tref\t1:11", "9:17\tref\t4:11", "11:17\tref\t7:11", "12:5\tdecl\tfunction\tf", "12:25\tref\toverloads:b::T", "13:5\tdecl\tfunction\tg", "13:25\tref\t7:11",
                           "13:28\tref\toverloads:a::T" }));
    CHECK(run.code == 0 && run.err.empty());
}

// A body read inside another, a local class's member's, does not see the locals of the body around
// it (Reader::localsFloor): k0 at 5:33 refers to nothing, where C++'s lookup finds the k0 at 3:9.
// The parser has read it so since bodies were read; seeing them is a change of output of its own.
// After it, the body around sees its own again (7:12).
void aBodyInsideABodyDoesNotSeeItsLocals()
{
    const Result run =
        factsOfText("inner.cpp", "int t() {\n    { int k0; }\n    int k0 = 1;\n    struct L {\n        int f() { return sizeof(k0); }\n    };\n    return k0;\n}\n");
    CHECK(sameFacts(run, { "1:5\tdecl\tfunction\tt", "2:11\tdecl\tlocal\tk0", "2:11\ttype\ti32", "3:9\tdecl\tlocal\tk0", "3:9\ttype\ti32", "4:12\tdecl\tstruct\tt::L",
                           "5:13\tdecl\tmethod\tt::L::f", "7:12\tref\t3:9" }));
    CHECK(run.code == 0 && run.err.empty());
}

// A FunctionReader gives also the functions in the arms of conditionals that the configuration does
// not take, from readings of the unit with every conditional of its own file in arm k
// (SourceSession::preprocess), k from 0 to the most arms one has: `#ifdef FOO`'s f1, `#if A`'s f2,
// the `#elif` chain's f4 and f5, the nested f7 and f8. Each comes once, in the first pass that has
// it, and a function the configuration reads (f3, f6, g1, f9) only from that reading: a pass keeps
// a function only where an arm around it is one the configuration does not take. g.h, included
// twice under its guard, gives g1 once. y.cpp's untaken arm holds only a conditional and an
// `#include`: h.h, which y.cpp does not otherwise read, gives r and h in pass 1, read with the arms
// its macros give; h.h's own q comes from h.h's unit. With FORGE_CONFIGURED_ARMS set, only the
// configuration's. A pass is read when an arm it first opens holds code with no `{` written in it:
// z.cpp's m1, a macro's body (pass 2); s with long, whose `{` is after the arm (pass 2); v, which a
// `#define` in the third arm of another conditional completes (pass 3). Each was left out when only
// an arm holding a `{` or an `#include` counted.
void aFunctionInAnArmTheConfigurationDoesNotTakeIsRead()
{
    const std::string tree = makeSourceTree({ { "x.cpp", "#ifdef FOO\nint f1() { return 1; }\n#endif\n#if A\nint f2() { return 2; }\n#else\nint f3() { return 3; }\n#endif\n"
                                                         "#if B == 1\nint f4() { return 4; }\n#elif B == 2\nint f5() { return 5; }\n#else\nint f6() { return 6; }\n#endif\n"
                                                         "#if C\n#if D\nint f7() { return 7; }\n#else\nint f8() { return 8; }\n#endif\n#endif\n"
                                                         "#include \"g.h\"\n#include \"g.h\"\nint f9() { return 9; }\n" },
                                              { "g.h", "#ifndef G_H\n#define G_H\nint g1() { return 0; }\n#endif\n" },
                                              { "y.cpp", "#ifdef H\n#ifdef I\n#endif\n#include \"h.h\"\n#endif\nint y() { return 13; }\n" },
                                              { "h.h", "#ifndef H_H\n#define H_H\n#ifdef Q\nint q() { return 11; }\n#else\nint r() { return 14; }\n#endif\nint h() { return 12; }\n#endif\n" },
                                              { "z.cpp", "#define MAKE(name) int name() { return 1; }\n#define FIVE { return 5; }\n#ifndef M\nint m0() { return 0; }\n#else\nMAKE(m1)\n#endif\nint one;\n"
                                                         "#ifdef T\n#ifndef S\nint s0;\nint s(int a,\n#else\nlong s1;\nint s(long a,\n#endif\n       int b) { return b; }\n#endif\nint two;\n"
                                                         "#if !defined(W)\n#define BODY\n#elif W == 2\n#else\n#define BODY FIVE\n#endif\n#ifdef V\nint v() BODY\n#endif\n" } },
                                            true);
    writeFixture(tree + "compile_commands.json",
                 "[{\"directory\":\".\",\"file\":\"x.cpp\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c++23\",\"-c\",\"x.cpp\"]},"
                                                                                                                                                                                  "{\"directory\":\".\",\"file\":\"y.cpp\",\"arguments\":[\"" +
                     testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c++23\",\"-c\",\"y.cpp\"]}]");
    // Each function the unit of file gives, `<file>:<line>/<pass>`, in the order given.
    const auto functions = [&](std::string_view file) {
        std::string given;
        SourceSession session;
        CHECK(session.start().has_value());
        FunctionReader reader = FunctionReader::open(session);
        SourceUnit unit;
        const auto sources = session.sources();
        CHECK(sources.has_value() && session.preprocess(file, unit).has_value());
        if (!sources)
            return given;
        const auto number = std::ranges::find_if(*sources, [&](const std::string& path) { return path.ends_with("/" + std::string(file)); }) - sources->begin();
        reader.read(unit, static_cast<std::uint32_t>(number), 0, [&](const ParsedFunction& function) {
            const SourcePlace place = function.unit->place(function.unit->tokens[function.declared]);
            const SourceText text = session.text(place.file);
            given += std::string(session.shown(text.path)) + ":" + std::to_string(text.lines->line(place.begin)) + "/" + std::to_string(function.pass) + " ";
        });
        return given;
    };
    std::string all;
    std::string fromInclude;
    std::string header;
    std::string configured;
    std::string unbraced;
    withCurrentDirectory(tree, [&] {
        all = functions("x.cpp");
        unbraced = functions("z.cpp");
        fromInclude = functions("y.cpp");
        header = functions("h.h");
        const ScopedVariable off("FORGE_CONFIGURED_ARMS", "1");
        configured = functions("x.cpp") + functions("y.cpp");
    });
    removeAll(tree);
    CHECK(all == "x.cpp:7/0 x.cpp:14/0 g.h:3/0 x.cpp:25/0 x.cpp:2/1 x.cpp:5/1 x.cpp:10/1 x.cpp:18/1 x.cpp:12/2 x.cpp:20/2 ");
    CHECK(fromInclude == "y.cpp:6/0 h.h:6/1 h.h:8/1 ");
    CHECK(header == "h.h:6/0 h.h:8/0 h.h:4/1 ");
    CHECK(configured == "x.cpp:7/0 x.cpp:14/0 g.h:3/0 x.cpp:25/0 y.cpp:6/0 ");
    CHECK(unbraced == "z.cpp:4/0 z.cpp:12/1 z.cpp:6/2 z.cpp:15/2 z.cpp:27/3 ");
}

// A function's declaration starts in the file of its name: h.h ends in a pragma, not a `;` or a
// brace, and f's declaration stopped inside h.h (the matcher then showed f from its `{`). A token a
// macro made counts where the macro is called: k's starts at API, defined in m.h.
void aDeclarationStartsInTheFileOfItsName()
{
    const std::string tree = makeSourceTree({ { "h.h", "int g();\n#pragma warning(pop)\n" },
                                              { "m.h", "#define API static\n" },
                                              { "x.cpp", "#include \"h.h\"\nint f() { return 1; }\n#include \"m.h\"\nAPI int k() { return 2; }\n" } },
                                            true);
    writeFixture(tree + "compile_commands.json",
                 "[{\"directory\":\".\",\"file\":\"x.cpp\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-pc-windows-msvc\",\"-nostdlibinc\",\"-std=c++23\",\"-c\",\"x.cpp\"]}]");
    std::string starts; // each function's first token, `<file>:<line> <spelling>`
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        FunctionReader reader = FunctionReader::open(session);
        SourceUnit unit;
        const auto sources = session.sources();
        CHECK(sources.has_value() && session.preprocess("x.cpp", unit).has_value());
        if (!sources)
            return;
        const auto number = std::ranges::find_if(*sources, [](const std::string& path) { return path.ends_with("/x.cpp"); }) - sources->begin();
        reader.read(unit, static_cast<std::uint32_t>(number), 0, [&](const ParsedFunction& function) {
            const SourceToken& first = function.unit->tokens[function.declared];
            const SourcePlace place = function.unit->place(first);
            const SourceText text = session.text(place.file);
            starts += std::string(session.shown(text.path)) + ":" + std::to_string(text.lines->line(place.begin)) + " " + std::string(session.names().text(first.spelling)) + "\n";
        });
    });
    removeAll(tree);
    CHECK(starts == "x.cpp:2 int\nx.cpp:4 static\n");
}

// A using-declaration, an alias, a class or an enum declared in a function's body is the
// function's, found in the body after it and not in the class or namespace around: Q::swap's `using
// n::swap;` made n::swap a member of Q, so `a.swap(b)` found both (MSVC's queue::swap does so); f's
// `using n::g;` made `g(1)` find n::g beside ::g; f's S, A and Q::m's U and L were found outside
// them. A plain enum's enumerators are found in the body, an `enum class`'s not. A lambda's body is
// a block too. A name declared in an inner block is not found after it (p's T, q's e). A local
// class's member body in an out-of-class member function is read (R::m's L2::f: read when its class
// ends, as the block is no class's member list). An enumerator is found in its own enum (s's s1).
// In R2's member's body, `R2 (r);` declares r, no constructor.
void aDeclarationInABodyIsTheFunctions()
{
    const Result run = factsOfText("x.cpp", "namespace n { void swap(int&, int&); int g(int); struct T {}; }\n"
                                            "struct Q {\n"
                                            "    void swap(Q&) { using n::swap; }\n"
                                            "    void m() { using U = int; struct L {}; enum { e0 }; int k = e0; L* q; U v; }\n"
                                            "};\n"
                                            "void f() { using n::g; using A = n::T; struct S { int s; }; enum E { e1 }; E x = e1; S y; A z; }\n"
                                            "int g(double);\n"
                                            "struct S { int t; };\n"
                                            "void use(Q& a, Q& b) { a.swap(b); g(1); S s; s.t = 0; A* p; Q::U* u; Q::L* l; }\n"
                                            "int k0 = 1;\n"
                                            "void h() { enum class K { k0 }; int r = k0; }\n"
                                            "int lam = [] { using V = int; V v = 0; return v; }();\n"
                                            "V* vv;\n"
                                            "void p() { using T = int; { using T = long; } T y; }\n"
                                            "void q() { enum { e = 1 }; { enum { e = 2 }; } int z = e; }\n"
                                            "struct R { void m(); };\n"
                                            "void R::m() { struct L2 { int f() { return k0; } }; }\n"
                                            "void s() { enum { s1 = 1, s2 = s1 }; }\n"
                                            "struct R2 { void m(); };\n"
                                            "void R2::m() { R2 (r); r.m(); }\n");
    CHECK(run.code == 0);
    // Names found nowhere have no row; the rows outside the bodies that named their declarations.
    for (const char* row : { "\n9:55\tref\t6:30\n", "\n9:64\tref\t4:22\n", "\n9:73\tref\t4:38\n", "\n13:1\tref\t12:22\n" }) {
        const bool absent = run.out.find(row) == std::string::npos;
        if (!absent)
            std::fprintf(stderr, "row printed:%s", row);
        CHECK(absent);
    }
    for (const char* row : { "\n9:26\tref\t3:10\n", "\n9:35\tref\t7:5\n", "\n9:41\tref\t8:8\n", "\n9:48\tref\t8:16\n", "\n4:65\tref\t4:51\n", "\n4:69\tref\t4:38\n", "\n4:75\tref\t4:22\n", "\n6:76\tref\t6:66\n", "\n6:82\tref\t6:70\n", "\n6:86\tref\t6:47\n",
                             "\n6:91\tref\t6:30\n", "\n11:41\tref\t10:5\n", "\n12:31\tref\t12:22\n", "\n14:47\tref\t14:18\n", "\n15:56\tref\t15:19\n", "\n17:44\tref\t10:5\n", "\n18:32\tref\t18:19\n", "\n20:24\tref\t20:20\n" }) {
        const bool found = run.out.find(row) != std::string::npos;
        if (!found)
            std::fprintf(stderr, "missing row:%s", row);
        CHECK(found);
    }
}

// A FunctionReader does not read the body of a function defined outside the repository: o.h, found
// through `-I`, gives no g, no S::m (a member's body, read once its class is complete) and no j
// (`decltype` of an expression is no placeholder). A body that decides its function's type is read:
// h's `auto`, k's `decltype(auto)`, p's `auto*`. A body a macro of o.h writes in x.cpp is x.cpp's.
// A unit's own file is read whole, o.h's too. With FORGE_ALL_BODIES set, every body is read.
void aBodyOutsideTheRepositoryIsNotRead()
{
    const std::string outside = makeSourceTree({ { "o.h", "int g() { return 1; }\nauto h() { return 2; }\ndecltype(auto) k() { return 4; }\n"
                                                          "struct S {\n    int m() { return 3; }\n};\n#define BODY { return 5; }\n"
                                                          "decltype(1) j() { return 6; }\nauto* p() { return (int*)0; }\n" } },
                                               true);
    std::string include = outside; // JSON takes no backslash
    std::ranges::replace(include, '\\', '/');
    const std::string tree = makeSourceTree({ { "x.cpp", "#include <o.h>\nint f() { return g(); }\nint n() BODY\n" } }, true);
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"x.cpp\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c++23\",\"-I" +
                                                     include + "\",\"-c\",\"x.cpp\"]}]");
    // Each function the unit of path gives, `<file name>:<line>`, in the order given.
    const auto functions = [&](const std::string& path) {
        std::string given;
        SourceSession session;
        CHECK(session.start().has_value());
        FunctionReader reader = FunctionReader::open(session);
        SourceUnit unit;
        CHECK(session.preprocess(path, unit).has_value());
        reader.read(unit, 0, 0, [&](const ParsedFunction& function) {
            const SourcePlace place = function.unit->place(function.unit->tokens[function.statements[0].first]);
            const SourceText text = session.text(place.file);
            given += text.path.substr(text.path.rfind('/') + 1);
            given += ":" + std::to_string(text.lines->line(place.begin)) + " ";
        });
        return given;
    };
    std::string skipped;
    std::string own;
    std::string all;
    withCurrentDirectory(tree, [&] {
        skipped = functions("x.cpp");
        own = functions(outside + "o.h");
        const ScopedVariable every("FORGE_ALL_BODIES", "1");
        all = functions("x.cpp");
    });
    removeAll(tree);
    removeAll(outside);
    CHECK(skipped == "o.h:2 o.h:3 o.h:9 x.cpp:2 x.cpp:3 ");
    CHECK(own == "o.h:1 o.h:2 o.h:3 o.h:5 o.h:8 o.h:9 ");
    CHECK(all == "o.h:1 o.h:2 o.h:3 o.h:5 o.h:8 o.h:9 x.cpp:2 x.cpp:3 ");
}

// The same file included inside two namespaces (the same depth) and at file scope is three
// readings: its declarations are each namespace's and the global namespace's.
void anInclusionIsReadInItsScope()
{
    const Result run = factsOfTree({ { "in.inc", "struct In {};\n" }, { "a.cpp", "#include \"in.inc\"\nIn x;\n" }, { "b.cpp", "namespace M {\n#include \"in.inc\"\n}\nM::In y;\n" }, { "c.cpp", "namespace N {\n#include \"in.inc\"\n}\nN::In z;\n" } });
    CHECK(sameFacts(run, { "==\ta.cpp", "2:4\tdecl\tvariable\tx", "2:4\ttype\tIn", "==\tb.cpp", "1:11\tdecl\tnamespace\tM", "4:7\tdecl\tvariable\ty", "4:7\ttype\tM::In",
                           "==\tc.cpp", "1:11\tdecl\tnamespace\tN", "4:7\tdecl\tvariable\tz", "4:7\ttype\tN::In" }));
}

// A header a C++ unit and a C unit include is read in each one's dialect: `typedef int new;`
// declares a type in C, and in C++, where `new` is a keyword, nothing.
void aHeaderIsReadInEachUnitsDialect()
{
    const Result run = factsOfTree({ { "n.inc", "typedef int new;\nstruct S { int x; };\n" }, { "a.cpp", "#include \"n.inc\"\nS w;\n" }, { "b.c", "#include \"n.inc\"\nnew v;\n" } });
    CHECK(sameFacts(run, { "==\ta.cpp", "2:3\tdecl\tvariable\tw", "2:3\ttype\tS", "==\tb.c", "2:5\tdecl\tvariable\tv", "2:5\ttype\ti32" }));
}

// One case of fixtures/parse/cases.txt: its name, its compile command's options (with the target
// and standard cases.py gives clang when the case names none), its files, the facts clang knows
// (its diagnostics, `! ` lines, left out) and what forge is to exit with and name.
struct FactsCase {
    std::string name;
    std::string options;
    std::vector<std::pair<std::string, std::string>> files;
    Strings clang;
    std::string exitCode;
    Strings problems;
};

std::vector<FactsCase> factsCases()
{
    const std::string text = readFile(fixturesDirectory() + "parse/cases.txt").value_or("");
    const std::vector<std::string_view> lines = splitLines(text);
    std::vector<FactsCase> cases;
    for (std::size_t at = 0; at < lines.size();) {
        if (!lines[at].starts_with("== ")) {
            ++at;
            continue;
        }
        FactsCase& made = cases.emplace_back();
        std::string_view head = lines[at++].substr(3);
        const std::size_t space = std::min(head.find(' '), head.size());
        made.name = head.substr(0, space);
        bool target = false;
        bool standard = false;
        for (std::string_view rest = head.substr(std::min(space + 1, head.size())); !rest.empty();) {
            const std::size_t end = std::min(rest.find(' '), rest.size());
            const std::string_view option = rest.substr(0, end);
            rest.remove_prefix(std::min(end + 1, rest.size()));
            if (option == "--expect-errors")
                continue;
            target = target || option.starts_with("--target=");
            standard = standard || option.starts_with("-std=");
            made.options += "\"" + std::string(option) + "\",";
        }
        if (!target)
            made.options += "\"--target=x86_64-unknown-linux-gnu\",";
        // A Linux target's system directories in a sysroot of nothing, another target's none, so
        // that no machine's own are read.
        made.options += made.options.find("linux") != std::string::npos ? "\"--sysroot=" + testSysroot() + "\"," : std::string("\"-nostdlibinc\",");
        while (at < lines.size() && !lines[at].starts_with("== ")) {
            const std::string_view section = lines[at++];
            const std::size_t first = at;
            while (at < lines.size() && !lines[at].starts_with("== ") && !lines[at].starts_with("-- "))
                ++at;
            if (section.starts_with("-- file ")) {
                const char* end = at < lines.size() ? lines[at].data() : text.data() + text.size();
                made.files.emplace_back(section.substr(8), first < at ? std::string(lines[first].data(), end) : std::string());
            } else if (section.starts_with("-- clang ")) {
                for (std::size_t i = first; i < at; ++i)
                    if (!lines[i].starts_with("! "))
                        made.clang.emplace_back(lines[i]);
            } else if (section.starts_with("-- forge ")) {
                made.exitCode = section.substr(9);
                made.problems.assign(lines.begin() + first, lines.begin() + at);
            }
        }
        if (!standard && !made.files.empty() && !isCSource(made.files.front().first))
            made.options += "\"-std=c++23\",";
    }
    return cases;
}

// The places of facts forge does not read yet, by case, each left out of both sides until the
// milestone that reads it (C: `auto`, structured bindings and array bounds from initializers).
constexpr std::pair<std::string_view, std::string_view> pendingPlaces[] = {
    // A type deduced from an initializer: `auto`, a structured binding, `int a[] = {...}`.
    { "autoFromInitialiser", "1:6" },
    { "autoFromInitialiser", "2:6" },
    { "autoFromInitialiser", "3:7" },
    { "autoFromInitialiser", "4:13" },
    { "autoFromInitialiser", "5:6" },
    { "autoFromInitialiser", "6:6" },
    { "memberPointers", "2:6" },
    { "memberPointers", "3:6" },
    { "trailingAndDeducedReturns", "4:6" },
    { "userDefinedLiterals", "2:6" },
    { "initialisers", "5:5" },
    { "structuredBindings", "3:7" },
    { "structuredBindings", "3:12" },
    { "lambdas", "3:10" },
    { "lambdas", "4:10" },
    { "lambdas", "5:14" },
    { "lambdas", "8:10" },
    { "nullPointers", "13:10" },
    // A generic lambda's `auto` parameter: a template parameter the lambda invents.
    { "lambdas", "8:28" },
    { "precedenceAndBinding", "18:10" },
    // An unqualified call that only argument-dependent lookup finds: the parser reads the statement
    // as a declaration or a call until the lookup is done (C).
    { "argumentDependentLookup", "4:5" },
    // An array bound that is a class's size: its layout.
    { "newAndDelete", "7:21" },
    // A structured binding in a function body: its type comes from its initializer.
    { "structuredBindings", "5:11" },
    { "structuredBindings", "5:14" },
    // A default argument of a function declared without a body: its expression is not read (index
    // design, call coverage row 18).
    { "calls", "20:23" },
};

// The places of call rows forge cannot give yet, by case, each left out of both sides (the call
// rows only) until the milestone that gives them.
constexpr std::pair<std::string_view, std::string_view> pendingCalls[] = {
    // A call of a local whose type `auto` takes from a lambda, the closure's `operator()` and no
    // call row once forge has the type (C: `auto` from initializers).
    { "lambdas", "6:16" },
    { "lambdas", "9:12" },
    { "lambdas", "9:21" },
    { "lambdas", "9:31" },
};

// The facts forge reads so far, each row's fields (tabFields): declarations, their types, the
// references, the operators, the spans and the calls; the places of pendingPlaces are left out, and
// the call rows of those of pendingCalls. A row of clang's not left out must be forge's, field for
// field, and only those. rows: the facts, one a row.
std::vector<Strings> factsReadSoFar(std::string_view rows, std::string_view name)
{
    Strings bodyPlaces;
    for (const auto& [pendingCase, place] : pendingPlaces)
        if (pendingCase == name)
            bodyPlaces.emplace_back(place);
    Strings callPlaces;
    for (const auto& [pendingCase, place] : pendingCalls)
        if (pendingCase == name)
            callPlaces.emplace_back(place);
    std::vector<Strings> kept;
    for (Strings& fields : tabFields(rows)) {
        static constexpr std::string_view read[] = { "decl", "ref", "type", "op", "span", "call" };
        if (fields.size() >= 3 && std::ranges::find(read, fields[1]) != std::end(read) && std::ranges::find(bodyPlaces, fields[0]) == bodyPlaces.end() &&
            (fields[1] != "call" || std::ranges::find(callPlaces, fields[0]) == callPlaces.end()))
            kept.push_back(std::move(fields));
    }
    return kept;
}

// rows, each its fields a tab apart, as sameFacts takes them.
Strings joinedRows(const std::vector<Strings>& rows)
{
    Strings joined;
    for (const Strings& fields : rows) {
        std::string& row = joined.emplace_back();
        for (std::size_t i = 0; i < fields.size(); ++i)
            row.append(i == 0 ? "" : "\t").append(fields[i]);
    }
    return joined;
}

std::string exitCodeText(int code)
{
    char digits[12];
    return std::string(digits, std::to_chars(digits, digits + sizeof digits, code).ptr);
}

// Each call of the units' own files is resolved, through a pointer (awaiting pointer flow), or
// unresolved of one kind, and the counts sum to the call rows printed. One site of each kind the
// parser computes gives each count 1: `missing(1)` names nothing (unknownName), `two(1)` two
// functions (overloadSet), `p->g()` a member of a class only declared (memberOfUnknownClass),
// `made.f()` a member of an `auto` local (deducedType), `t.run()` a member of a template's
// parameter (dependent); `z = 1 +;` is a statement not read (unreadStatement) and `mystery(fp);`
// one left ambiguous between a declaration and an expression (ambiguousStatement), each of which
// may hide calls. `k.f()`, `one(1)` and `make()` are resolved, `fp(1)` goes through a pointer, and
// the merge finds no definition of the three. The kinds later steps compute are named as not
// counted, never 0.
void eachCallIsResolvedOrOfOneUnresolvedKind()
{
    const Result run = factsOfTree({ { "a.cpp", "struct Known { void f(); };\nstruct Incomplete;\nvoid one(int v);\nvoid two(int v);\nvoid two(double v);\nKnown make();\n"
                                                "template <class T> void generic(T t) { t.run(); }\n"
                                                "void use(Known k, Incomplete* p, void (*fp)(int)) {\n    k.f();\n    one(1);\n    missing(1);\n    two(1);\n    p->g();\n"
                                                "    auto made = make();\n    made.f();\n    fp(1);\n    int z = 0;\n    z = 1 +;\n    mystery(fp);\n}\n" } });
    CHECK(run.code == 0);
    std::size_t rows = 0;
    for (std::string_view row : splitLines(run.out))
        rows += row.substr(row.find('\t') + 1).starts_with("call\t") ? 1 : 0; // a call row, not `span call`
    CHECK(rows == 9);
    CHECK(run.err ==
          "calls 9 in the units' own files: resolved 3, pointer 1 (awaiting pointer flow), unresolved 5 (unknownName 1, overloadSet 1, memberOfUnknownClass 1, "
          "deducedType 1, dependent 1, multipleDefinitions 0)\n"
          "unreadStatement 1, ambiguousStatement 1; not counted yet: castPointer and emptyPointerSet (need pointer flow), calls in default and template arguments (not read)\n"
          "merge: keys 5, entities 2, definitions without a key 0, links across units 0, within the unit 0, to no repository definition 3, to a definition without a key 0, unlinkable 0, odr 0\n");
}

// A lookup and the reading of the calls walk no class or token again for each path or call that
// reaches it: a lattice of 30 diamonds of bases (`struct L0 : A0, B0 {}`, A0 and B0 both of L1, and
// so on, 60 deep, within the 64 the walks go) with a member none of them has, whose classes the
// lookup (inClass) and memberNotFound walked once for each path, 2^30 times; and a chain of 100,000
// member calls of an object of a type the index does not have, each call's tokens scanned for a
// dependent one (mentionsDependent), n(n+1)/2 tokens in all. Each unit is read within the work
// limit, not truncated, its calls counted. Each walk again for each path is cut short at the work
// limit (it counts as work), and so is a scan for each call counted as work.
void theCallsAreReadInLinearWork()
{
    std::string lattice = "struct L30 {};\n";
    for (int k = 29; k >= 0; --k) {
        const std::string level = std::to_string(k);
        const std::string below = std::to_string(k + 1);
        lattice += "struct A" + level + " : L" + below + " {}; struct B" + level + " : L" + below + " {}; struct L" + level + " : A" + level + ", B" + level + " {};\n";
    }
    lattice += "void use(L0 x) { x.absent(); }\n";
    std::string chain = "void chain(Unknown x) { x";
    for (int i = 0; i < 100000; ++i)
        chain += ".f()";
    chain += "; }\n";
    const Result run = factsOfTree({ { "lattice.cpp", lattice }, { "chain.cpp", chain } });
    CHECK(run.code == 0);
    CHECK(run.err.starts_with("calls 100001 in the units' own files: resolved 0, pointer 0 (awaiting pointer flow), unresolved 100001 (unknownName 1, overloadSet 0, "
                              "memberOfUnknownClass 100000,"));
}

// A definition whose function has no key is counted, and a call to no keyed definition whose
// function's qualified name such a definition has is counted apart from those to no repository
// definition: h.h, not self-contained, reads alone with `?` for `Thing`, which a.cpp declares, so
// its `size` has no key, while a.cpp's call is keyed `size(const Thing&)`. Without the counts the
// definition went unseen and both calls read as to no repository definition, a library's or an
// undefined function's.
void aDefinitionWithoutAKeyIsCountedAndSoAreTheCallsOfItsName()
{
    const Result run = factsOfTree({ { "h.h", "inline int size(const Thing& t) { return 1; }\n" },
                                     { "a.cpp", "struct Thing {};\n#include \"h.h\"\nint other();\nint a() { return size(Thing{}) + other(); }\n" } });
    CHECK(run.code == 0);
    const std::size_t at = run.err.find("merge: ");
    CHECK(at != std::string::npos &&
          run.err.substr(at) == "merge: keys 3, entities 1, definitions without a key 1, links across units 0, within the unit 0, to no repository definition 1, "
                                "to a definition without a key 1, unlinkable 0, odr 0\n");
}

// Each rule of the call accounting (Reader::resolutionOf) the fixture of
// eachCallIsResolvedOrOfOneUnresolvedKind does not reach has a site here, so that a rule dropped
// moves a count: `f(1)` through an `auto` local (deducedType, not pointer), `p->f()` through an
// `auto*` local (deducedType, not memberOfUnknownClass), `t(1)` through a parameter of type `T`
// (dependent, not pointer), `helper(t)` with an argument of type `T` (dependent, not unknownName),
// `this->inherited()` in a class with a dependent base (dependent), `this->g()` in a class whose
// base the index does not have (memberOfUnknownClass), `k.absent()` of a class known with its bases
// (unknownName), `u.g()` of an object of a type the index does not have (memberOfUnknownClass),
// `a.operator=(b)` of the operator the language declares (resolved). h.h's two calls and its
// statement left ambiguous, `mystery(v);`, are counted once, in h.h's own unit, not again in
// a.cpp's, which reads them too. `viaUnknown`'s key has an unknown part: a definition without a
// key.
void eachRuleOfTheCallAccountingCountsItsSite()
{
    const Result run = factsOfTree({ { "h.h", "#pragma once\ninline int twice(int v) { return v + v; }\ninline int quad(int v) { return twice(twice(v)); }\ninline void hidden(int v) { mystery(v); }\n" },
                                     { "a.cpp", "#include \"h.h\"\nstruct Known { void f(); };\nKnown* makePointer();\n"
                                                "void closure() { auto f = [](int v) { return v; }; f(1); }\n"
                                                "void autoPointer() { auto* p = makePointer(); p->f(); }\n"
                                                "template <class T> void callT(T t) { t(1); }\n"
                                                "template <class T> int adl(T t) { return helper(t); }\n"
                                                "template <class T> struct Base { void inherited(); };\n"
                                                "template <class T> struct Derived : Base<T> { void use() { this->inherited(); } };\n"
                                                "struct FromUnread : Unread { void use() { this->g(); } };\n"
                                                "void viaKnown(Known k) { k.absent(); }\n"
                                                "void viaUnknown(Unknown& u) { u.g(); }\n"
                                                "struct Plain { int x; };\nvoid assign(Plain a, Plain b) { a.operator=(b); }\n" } });
    CHECK(run.code == 0);
    CHECK(run.err ==
          "calls 12 in the units' own files: resolved 4, pointer 0 (awaiting pointer flow), unresolved 8 (unknownName 1, overloadSet 0, memberOfUnknownClass 2, "
          "deducedType 2, dependent 3, multipleDefinitions 0)\n"
          "unreadStatement 0, ambiguousStatement 1; not counted yet: castPointer and emptyPointerSet (need pointer flow), calls in default and template arguments (not read)\n"
          "merge: keys 12, entities 11, definitions without a key 1, links across units 0, within the unit 2, to no repository definition 1, to a definition without a key 0, unlinkable 0, odr 0\n");
}

// The gate's passing case: a tree whose calls all resolve gives every unresolved count 0, in the
// summary of `--all --resolved`.
void resolvedCallsGiveNoUnresolvedCount()
{
    const std::string tree = makeSourceTree({ { "a.cpp", "struct Known { void f(); static int count(); };\nvoid one(int v);\nvoid use(Known k) {\n    k.f();\n    one(Known::count());\n}\n" } },
                                            true);
    Result run;
    withCurrentDirectory(tree, [&] { run = runForge({ "tokens", "--all", "--resolved" }); });
    removeAll(tree);
    CHECK(run.code == 0);
    CHECK(callAccountingLines(run.out) ==
          "calls 3 in the units' own files: resolved 3, pointer 0 (awaiting pointer flow), unresolved 0 (unknownName 0, overloadSet 0, memberOfUnknownClass 0, "
          "deducedType 0, dependent 0, multipleDefinitions 0)\n"
          "unreadStatement 0, ambiguousStatement 0; not counted yet: castPointer and emptyPointerSet (need pointer flow), calls in default and template arguments (not read)\n"
          "merge: keys 4, entities 1, definitions without a key 0, links across units 0, within the unit 0, to no repository definition 3, to a definition without a key 0, unlinkable 0, odr 0\n");
}

// The merge's line of `forge tokens --all --facts` on a tree of files (stderr), and the calls line
// when calls is set.
std::string mergeOfTree(std::initializer_list<std::pair<std::string_view, std::string_view>> files, bool calls = false)
{
    const Result run = factsOfTree(files);
    std::string lines;
    for (std::string_view line : splitLines(run.err))
        if (line.starts_with("merge: ") || (calls && line.starts_with("calls ")))
            lines.append(line).append("\n");
    return lines;
}

// The `== merged` section `forge tokens --all --facts` ends its output with, on a tree of files:
// what follows its line, or `(none)`.
std::string mergedOfTree(std::initializer_list<std::pair<std::string_view, std::string_view>> files)
{
    const Result run = factsOfTree(files);
    const std::size_t at = run.out.find("==\tmerged\n");
    return at == std::string::npos ? "(none)\n" : run.out.substr(at + std::string_view("==\tmerged\n").size());
}

// The merge links each call that resolved to one function to the definition of the function's key
// (FunctionMerge::keyOf), across the units: one site for each rule of the key and of the merge.
void theMergeLinksEachCallByItsFunctionsKey()
{
    // A declaration in a header, called in a.cpp and defined in b.cpp: a link across units.
    const std::string across = mergeOfTree({ { "h.h", "int twice(int v);\n" },
                                             { "a.cpp", "#include \"h.h\"\nint use() { return twice(2); }\n" },
                                             { "b.cpp", "#include \"h.h\"\nint twice(int v) { return v + v; }\n" } });
    CHECK(across == "merge: keys 2, entities 2, definitions without a key 0, links across units 1, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 0, odr 0\n");
    // The same with the units the other way round (b.cpp calls, a.cpp defines): the same line.
    CHECK(mergeOfTree({ { "h.h", "int twice(int v);\n" },
                        { "a.cpp", "#include \"h.h\"\nint twice(int v) { return v + v; }\n" },
                        { "b.cpp", "#include \"h.h\"\nint use() { return twice(2); }\n" } }) == across);
    // Two `static` functions of one name are two entities, each called in its unit.
    CHECK(mergeOfTree({ { "a.cpp", "static int helper() { return 1; }\nint a() { return helper(); }\n" },
                        { "b.cpp", "static int helper() { return 2; }\nint b() { return helper(); }\n" } }) ==
          "merge: keys 4, entities 4, definitions without a key 0, links across units 0, within the unit 2, to no repository definition 0, to a definition without a key 0, unlinkable 0, odr 0\n");
    // An inline function of a header two units read is defined once, in the header's own unit.
    CHECK(mergeOfTree({ { "h.h", "inline int one() { return 1; }\n" },
                        { "a.cpp", "#include \"h.h\"\nint a() { return one(); }\n" },
                        { "b.cpp", "#include \"h.h\"\nint b() { return one(); }\n" } }) ==
          "merge: keys 3, entities 3, definitions without a key 0, links across units 2, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 0, odr 0\n");
    // So is one that is not inline, which defined again in the unit that reads the header would be
    // two definitions.
    CHECK(mergeOfTree({ { "h.h", "int one() { return 1; }\n" }, { "a.cpp", "#include \"h.h\"\nint a() { return one(); }\n" } }, true) ==
          "calls 1 in the units' own files: resolved 1, pointer 0 (awaiting pointer flow), unresolved 0 (unknownName 0, overloadSet 0, memberOfUnknownClass 0, "
          "deducedType 0, dependent 0, multipleDefinitions 0)\n"
          "merge: keys 2, entities 2, definitions without a key 0, links across units 1, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 0, odr 0\n");
    // Inline bodies that differ under one key: one entity, odr 1.
    CHECK(mergeOfTree({ { "a.cpp", "inline int f() { return 1; }\nint a() { return f(); }\n" },
                        { "b.cpp", "inline int f() { return 2; }\nint b() { return f(); }\n" } }) ==
          "merge: keys 3, entities 3, definitions without a key 0, links across units 0, within the unit 2, to no repository definition 0, to a definition without a key 0, unlinkable 0, odr 1\n");
    // A function that is not inline defined in two units: its call moves from resolved to
    // multipleDefinitions.
    CHECK(mergeOfTree({ { "a.cpp", "int f() { return 1; }\nint a() { return f(); }\n" }, { "b.cpp", "int f() { return 2; }\n" } }, true) ==
          "calls 1 in the units' own files: resolved 0, pointer 0 (awaiting pointer flow), unresolved 1 (unknownName 0, overloadSet 0, memberOfUnknownClass 0, "
          "deducedType 0, dependent 0, multipleDefinitions 1)\n"
          "merge: keys 2, entities 2, definitions without a key 0, links across units 0, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 0, odr 0\n");
    // A C definition meets the C++ unit's `extern "C"` declaration by its name, as C links, though
    // their parameters' types differ: the C definition is K&R's, whose `float` is passed as the
    // `double` the prototype gives.
    CHECK(mergeOfTree({ { "c.c", "double half(x) float x; { return x / 2; }\n" },
                        { "a.cpp", "extern \"C\" double half(double x);\ndouble use() { return half(1.0); }\n" } }) ==
          "merge: keys 2, entities 2, definitions without a key 0, links across units 1, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 0, odr 0\n");
    // A parameter's top-level const is no part of the function, and an array parameter is a
    // pointer: `f(const int, const int[2])` defines `f(int, const int*)`.
    CHECK(mergeOfTree({ { "a.cpp", "int f(int v, const int* w);\nint use(const int* w) { return f(1, w); }\n" },
                        { "b.cpp", "int f(const int v, const int w[2]) { return v + w[0]; }\n" } }) ==
          "merge: keys 2, entities 2, definitions without a key 0, links across units 1, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 0, odr 0\n");
    // A type the index does not have makes the key unlinkable: counted, never linked, and `use` a
    // definition without a key.
    CHECK(mergeOfTree({ { "a.cpp", "int f(Unknown u);\nint use(Unknown u) { return f(u); }\n" } }) ==
          "merge: keys 0, entities 0, definitions without a key 1, links across units 0, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 1, odr 0\n");
    // A member of a class's explicit specialization is unlinkable, as its key would be the
    // template's member's: `b.get()` is unlinkable and the two bodies are no odr (the
    // specialization's a definition without a key); `c.get()` links.
    CHECK(mergeOfTree({ { "h.h", "template <class T> struct Box { int get() { return 1; } };\n" },
                        { "s.h", "#include \"h.h\"\ntemplate <> struct Box<int> { int get() { return 2; } };\n" },
                        { "a.cpp", "#include \"s.h\"\nint use(Box<int> b, Box<long> c) { return b.get() + c.get(); }\n" } }) ==
          "merge: keys 2, entities 2, definitions without a key 1, links across units 1, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 1, odr 0\n");
    // Overloads the key does not tell apart, defined in one file, are no entity: their calls are
    // unlinkable, and their bodies no odr.
    CHECK(mergeOfTree({ { "a.cpp", "template <class T, int N = 0> int fill(T t) { return 1; }\ntemplate <class T, long N = 0> int fill(T t) { return 2; }\n"
                                   "int use() { return fill(1); }\n" } }) ==
          "merge: keys 2, entities 1, definitions without a key 0, links across units 0, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 1, odr 0\n");
    // A call of an explicit specialization is unlinkable (the specialization has no key yet, and is
    // a definition without one), and so is a call the parser resolved to the template, `f(1)`,
    // which may call the specialization: the parser does not choose among them.
    CHECK(mergeOfTree({ { "a.cpp", "template <class T> int f(T t) { return 0; }\ntemplate <> int f<int>(int t) { return 1; }\nint use() { return f<int>(1) + f(1); }\n" } }) ==
          "merge: keys 2, entities 2, definitions without a key 1, links across units 0, within the unit 0, to no repository definition 0, to a definition without a key 0, unlinkable 2, odr 0\n");
    // A call through a class whose base's base was not read is memberOfUnknownClass, not
    // unknownName: the member may be that base's (Reader::memberNotFound looks through the bases).
    CHECK(mergeOfTree({ { "a.cpp", "struct M : Unknown {};\nstruct D : M {};\nint use(D d) { return d.g(); }\n" } }, true).starts_with("calls 1 in the units' own files: resolved 0, pointer 0 (awaiting pointer flow), unresolved 1 (unknownName 0, overloadSet 0, memberOfUnknownClass 1,"));
}

// A function's key holds each part of its type that tells overloads apart (FunctionMerge::keyOf): a
// member's cv and ref qualifiers, a C variadic `...`, a template's parameter list (`$0.0`: depth 0,
// index 0), and each parameter's type as the language adjusts it: a typedef's unwrapped to the
// type, whose top-level const is then dropped and whose array becomes a pointer, and a function
// becomes a pointer to it. An entity row for each.
void aFunctionsKeyHoldsEachPartOfItsType()
{
    CHECK(mergedOfTree({ { "a.cpp", "struct S {\n    int a() const;\n    int b() &;\n    int c() &&;\n};\nint S::a() const { return 1; }\nint S::b() & { return 2; }\n"
                                    "int S::c() && { return 3; }\ntypedef const int Int;\ntypedef int Pair[2];\nint f(Int v, Pair w, ...) { return v; }\n"
                                    "int g(...) { return 0; }\nint h(int k(int)) { return k(1); }\ntemplate <class T> int t(T v) { return 0; }\n" } }) ==
          "entity\tS::a() const\ta.cpp:6:8\n"
          "entity\tS::b() &\ta.cpp:7:8\n"
          "entity\tS::c() &&\ta.cpp:8:8\n"
          "entity\tf(i32, i32*, ...)\ta.cpp:11:5\n"
          "entity\tg(...)\ta.cpp:12:5\n"
          "entity\th(i32(*)(i32))\ta.cpp:13:5\n"
          "entity\tt<$0.0>($0.0)\ta.cpp:14:24\n");
}

// A function each unit may define (FunctionMerge::sharable) defined in two units with different
// bodies is one entity and an odr pair, not multipleDefinitions: a member defined in its class, a
// friend defined in its class, a `constexpr` function.
void theFunctionsEachUnitMayDefineAreOdrPairs()
{
    CHECK(mergedOfTree({ { "a.cpp", "struct S { int get() { return 1; } friend int peek(S) { return 1; } };\nconstexpr int c() { return 1; }\n" },
                         { "b.cpp", "struct S { int get() { return 2; } friend int peek(S) { return 2; } };\nconstexpr int c() { return 2; }\n" } }) ==
          "entity\tS::get()\ta.cpp:1:16\tb.cpp:1:16\n"
          "odr\tS::get()\ta.cpp:1:16\tb.cpp:1:16\n"
          "entity\tc()\ta.cpp:2:15\tb.cpp:2:15\n"
          "odr\tc()\ta.cpp:2:15\tb.cpp:2:15\n"
          "entity\tpeek(S)\ta.cpp:1:47\tb.cpp:1:47\n"
          "odr\tpeek(S)\ta.cpp:1:47\tb.cpp:1:47\n");
}

// The `== merged` section has a row for each entity, odr and link, one site for each: an entity row
// for each key a unit's own file defines with its definitions' places (several for
// multipleDefinitions, whose calls have no link row, c.cpp's from another unit too); an odr row
// with the first definition and the first whose body differs from it, not the second, which reads
// as the first; a link row for a call whose function another unit's own file defines, none for one
// its own file defines. Rows go by key in byte order, then by place, path in byte order then line
// and column (line 10 after line 2).
void theMergedSectionHasARowForEachEntityOdrAndLink()
{
    CHECK(mergedOfTree({ { "h.h", "int twice(int v);\n" },
                         { "a.cpp", "#include \"h.h\"\nint use() { return twice(2); }\n\n\n\n\n\n\n\nint later() { return twice(3); }\n" },
                         { "b.cpp", "#include \"h.h\"\nint twice(int v) { return v + v; }\nint again() { return twice(1); }\n" } }) ==
          "entity\tagain()\tb.cpp:3:5\n"
          "entity\tlater()\ta.cpp:10:5\n"
          "entity\ttwice(i32)\tb.cpp:2:5\n"
          "link\ta.cpp:2:20\ttwice(i32)\tb.cpp:2:5\n"
          "link\ta.cpp:10:22\ttwice(i32)\tb.cpp:2:5\n"
          "entity\tuse()\ta.cpp:2:5\n");
    CHECK(mergedOfTree({ { "a.cpp", "int f() { return 1; }\nint a() { return f(); }\n" }, { "b.cpp", "int f() { return 2; }\n" }, { "c.cpp", "int f();\nint c() { return f(); }\n" } }) ==
          "entity\ta()\ta.cpp:2:5\n"
          "entity\tc()\tc.cpp:2:5\n"
          "entity\tf()\ta.cpp:1:5\tb.cpp:1:5\n");
    CHECK(mergedOfTree({ { "a.cpp", "inline int f() { return 1; }\nint a() { return f(); }\n" },
                         { "b.cpp", "inline int f() { return 1; }\n" },
                         { "c.cpp", "inline int f() { return 2; }\n" } }) ==
          "entity\ta()\ta.cpp:2:5\n"
          "entity\tf()\ta.cpp:1:12\tb.cpp:1:12\tc.cpp:1:12\n"
          "odr\tf()\ta.cpp:1:12\tc.cpp:1:12\n");
}

// In a repository whose sources are C alone, a `.h` unit is read as C, as each unit that includes
// it is, so a function it defines has the key a C unit's call gives it: `one@h.h` (C links by name;
// `@` and the path for internal linkage). Read as C++, it was `one()@h.h`, and the call went to no
// repository definition. A `static inline` function of a header is each including unit's own
// (internal linkage), but every one of them is the header's one text: the call links to that
// definition, the place its body is read at, and it is no odr, being no one entity of the units.
void aCRepositorysHeaderIsReadAsC()
{
    CHECK(mergedOfTree({ { "h.h", "static inline int one(void) { return 1; }\n" }, { "a.c", "#include \"h.h\"\nint a(void) { return one(); }\n" } }) ==
          "entity\ta\ta.c:2:5\n"
          "entity\tone@h.h\th.h:1:19\n"
          "link\ta.c:2:22\tone@h.h\th.h:1:19\n");
}

// The `== merged` section does not depend on the order of the units: `--all --facts` reads them in
// their paths' order, so the texts of a.cpp and c.cpp change places in a second tree, whose keys
// and files get their ids in another order, and its section is the first's with those two paths
// changing places, its rows put in the section's order again (README "forge tokens": by key, an
// entity row, its odr row, its link rows by place, a place by path, line and column). Each section
// is in that order: in the first, h.h has its id before c.cpp, and the calls of `twice` in a.cpp,
// c.cpp and h.h go in that order of their paths. Rows of each kind.
void theMergedSectionIsTheSameInEitherOrderOfTheUnits()
{
    const std::string_view header = "int twice(int v);\ninline int shared() { return twice(1); }\n";
    const std::string_view first = "#include \"h.h\"\nint f() { return 1; }\nint useA() { return twice(shared()) + f(); }\n";
    const std::string_view middle = "#include \"h.h\"\nint twice(int v) { return v + v; }\ninline int g() { return 1; }\nint useB() { return g(); }\n";
    const std::string_view last = "int twice(int v);\nint f() { return 2; }\ninline int g() { return 2; }\nint useC() { return g() + twice(3); }\n";
    const std::string forward = mergedOfTree({ { "h.h", header }, { "a.cpp", first }, { "b.cpp", middle }, { "c.cpp", last } });
    const std::string backward = mergedOfTree({ { "h.h", header }, { "a.cpp", last }, { "b.cpp", middle }, { "c.cpp", first } });
    // A section's rows, a.cpp and c.cpp changing places when swap is set, in the section's order.
    const auto inOrder = [](std::string_view section, bool swap) {
        std::vector<Strings> rows = tabFields(section);
        for (Strings& fields : rows)
            for (std::string& field : fields)
                if (swap && (field.starts_with("a.cpp:") || field.starts_with("c.cpp:")))
                    field[0] = field[0] == 'a' ? 'c' : 'a';
        const auto place = [](const std::string& field) {
            const std::size_t colon = field.find(':');
            const std::size_t second = field.find(':', colon + 1);
            return std::tuple(field.substr(0, colon), std::stoi(field.substr(colon + 1)), std::stoi(field.substr(second + 1)));
        };
        for (Strings& fields : rows)
            if (fields[0] == "entity" || fields[0] == "odr")
                std::ranges::sort(fields.begin() + 2, fields.end(), {}, place);
        const auto order = [&](const Strings& row) {
            const bool link = row[0] == "link";
            return std::tuple(link ? row[2] : row[1], link ? 2 : row[0] == "odr" ? 1
                                                                                 : 0,
                              place(link ? row[1] : row[2]));
        };
        std::ranges::sort(rows, {}, order);
        std::string text;
        for (const Strings& fields : rows) {
            for (std::size_t i = 0; i < fields.size(); ++i)
                text.append(i == 0 ? "" : "\t").append(fields[i]);
            text += '\n';
        }
        return text;
    };
    if (inOrder(forward, false) != forward || inOrder(forward, true) != backward)
        std::fprintf(stderr, "the merged section:\n%sin order:\n%swith a.cpp and c.cpp changing places:\n%sand the other tree's:\n%s", forward.c_str(),
                     inOrder(forward, false).c_str(), inOrder(forward, true).c_str(), backward.c_str());
    CHECK(inOrder(forward, false) == forward);
    CHECK(inOrder(backward, false) == backward);
    CHECK(inOrder(forward, true) == backward);
    for (std::string_view kind : { "entity\t", "\nodr\t", "\nlink\t" })
        CHECK(forward.find(kind) != std::string::npos);
}

// An enumerator's value in a function's body is read outside the body's tree (Reader::keep), but
// its call is the function's: `two()` of `enum E { N = two() }` in `local` has `local` for its
// caller, and in a lambda's body the lambda's call operator, as clang gives it (the call's
// enclosing `FunctionDecl` or `LambdaExpr`, cases.py). cases.py's rows have no declaration of a
// local enum, so the case is here. Before, both callers were `-`.
void aCallInALocalEnumeratorIsTheFunctions()
{
    const Result run = factsOfText("local.cpp", "constexpr int two() { return 2; }\nint local() {\n    enum E { N = two() };\n"
                                                "    auto inner = [] { enum F { M = two() }; return M; };\n    return N;\n}\n");
    Strings calls;
    for (std::string_view row : splitLines(run.out))
        if (row.substr(row.find('\t') + 1).starts_with("call\t")) // a call row, not `span call`
            calls.emplace_back(row);
    CHECK(calls == Strings({ "3:18\tcall\tdirect\t1:15\tlocal\t-", "4:36\tcall\tdirect\t1:15\tlambda@4:18::operator()\t-" }));
    CHECK(run.code == 0 && run.err.empty());
}

// A call through a pointer to member, `(h.*m)()` and `(q->*m)()`, is a pointer call through the
// name right of `.*` and `->*`, as clang's `Expr::getReferencedDeclOfCallee` gives it: these are
// the rows cases.py made from clang for these lines, which the calls case cannot hold, as the
// parser gives `m` no type (`auto` of a pointer to member).
void aCallThroughAPointerToMemberIsThroughItsName()
{
    const Result run = factsOfText("through.cpp", "struct Holder { int get() const; };\nint through(const Holder& h, const Holder* q) {\n"
                                                  "    auto m = &Holder::get;\n    return (h.*m)() + (q->*m)();\n}\n");
    Strings calls;
    for (std::string_view row : splitLines(run.out))
        if (row.substr(row.find('\t') + 1).starts_with("call\t")) // a call row, not `span call`
            calls.emplace_back(row);
    CHECK(calls == Strings({ "4:12\tcall\tpointer\t3:10\tthrough\t-", "4:23\tcall\tpointer\t3:10\tthrough\t-" }));
    CHECK(run.code == 0 && run.err.empty());
}

// The call rows and the merged rows give their fields apart by tabs, as names, keys and paths hold
// spaces: a repository path with a space (`my dir/`), a caller in an unnamed namespace and a key
// with a parameter list, called across units. Split at spaces instead, the call row's callee and
// caller, the entity row's key and place and the link row's places and key would run together.
void callAndMergedRowsGiveTheirFieldsApartByTabs()
{
    const Result run = factsOfTree({ { "my dir/h.h", "int pair(int a, long b);\n" },
                                     { "my dir/a.cpp", "#include \"h.h\"\nnamespace {\nint use() { return pair(1, 2); }\n}\nint run() { return use(); }\n" },
                                     { "my dir/b.cpp", "#include \"h.h\"\nint pair(int a, long b) { return a + b; }\n" } });
    for (std::string_view row : { "3:20\tcall\tdirect\tmy dir/h.h:1:5\t(anonymous namespace)::use\t-", "entity\t(anonymous namespace)::use()@my dir/a.cpp\tmy dir/a.cpp:3:5",
                                  "link\tmy dir/a.cpp:3:20\tpair(i32, long)\tmy dir/b.cpp:2:5" }) {
        const bool found = ("\n" + run.out).find("\n" + std::string(row) + "\n") != std::string::npos;
        if (!found)
            std::fprintf(stderr, "no row %s in:\n%s", std::string(row).c_str(), run.out.c_str());
        CHECK(found);
    }
}

// A warm unit's merge allocates nothing for each function and call: a fourth copy of a unit costs
// the same allocations whether it defines and calls 50 functions or 100, so the keys (in a scratch
// string, by a printer that keeps its strings, and found in the pool) allocate nothing per function
// or call. The names are longer than a string holds without allocating, in a namespace and with an
// array parameter, which the key gives as a pointer. The fourth unit is the difference of two runs
// in one tree, 3 units then 4, after a run not counted: the first run in a directory asks git where
// the repository is and later ones find the answer kept (`repositoryPosition`), 3 allocations
// apart, so runs in two fresh trees, or in a tree whose directory an earlier test had, differ by
// that (seen as 3 and 28). The tree is a git repository, its units listed by `git ls-files`: a tree
// outside git is walked by walkPaths, whose calling thread lists the top directory only when it
// reaches it before the walker's other threads do, and only this thread's allocations are counted,
// so a run counted that listing's allocations (20 with 3 units, 25 with 4) or not as the threads
// were scheduled (the fourth unit's 25 seen as 5, 30 and 51 in runs of the parse tests; with the
// other threads held back 50 ms, every run counts it). The fourth unit's allocations with 100
// functions are those with 50, but for the run-wide vectors of definitions and calls: each grows by
// a third with the fourth unit (from 153 to 204 and 150 to 200 with 50, from 303 to 404 and 300 to
// 400 with 100), across at most one growth of its capacity with a library that grows it by half or
// more (MSVC's by half, libstdc++'s and libc++'s by double), so the two differ by at most 2 either
// way, whichever library; an allocation per function or call would be 50 more.
void aWarmUnitsMergeAllocatesNothingPerFunctionOrCall()
{
    const auto fourthUnit = [](int functions) {
        std::string text;
        std::string calls;
        char digits[16];
        for (int i = 0; i < functions; ++i) {
            const std::string_view number(digits, std::to_chars(digits, digits + sizeof digits, i).ptr);
            text.append("namespace aNamespaceNamedLongEnoughToNeedTheHeap { int aFunctionNamedLongEnoughToNeedTheHeap")
                .append(number)
                .append("(const int values[2]) { return values[0]; } }\n");
            calls.append(" + aNamespaceNamedLongEnoughToNeedTheHeap::aFunctionNamedLongEnoughToNeedTheHeap").append(number).append("(values)");
        }
        text.append("int use(const int* values) { return 0").append(calls).append("; }\n");
        const std::string tree = makeSourceTree({}, true);
        for (const char* name : { "ua.cpp", "ub.cpp", "uc.cpp" })
            writeFixture(tree + name, text);
        makeRepository(tree, { "-A" }, "units", __LINE__);
        std::size_t three = 0;
        std::size_t four = 0;
        withCurrentDirectory(tree, [&] {
            CHECK(runForge({ "tokens", "--all", "--resolved" }).code == 0);
            std::size_t before = heapAllocations;
            CHECK(runForge({ "tokens", "--all", "--resolved" }).code == 0);
            three = heapAllocations - before;
            writeFixture(tree + "ud.cpp", text);
            runGit(tree, { "add", "ud.cpp" }, __LINE__);
            before = heapAllocations;
            CHECK(runForge({ "tokens", "--all", "--resolved" }).code == 0);
            four = heapAllocations - before;
        });
        removeAll(tree);
        return four - three;
    };
    const std::size_t of50 = fourthUnit(50);
    const std::size_t of100 = fourthUnit(100);
    const bool same = of100 <= of50 + 2 && of50 <= of100 + 2;
    if (!same)
        std::fprintf(stderr, "a fourth unit: %zu allocations with 50 functions, %zu with 100\n", of50, of100);
    CHECK(same);
}

// Each case of fixtures/parse/cases.txt: the facts forge prints are clang's, as strings, and forge
// exits with the code and names the problems the case's forge section gives.
void factsAreClangsOnEachCase()
{
    const std::vector<FactsCase> cases = factsCases();
    CHECK(cases.size() >= 60); // the file was read, not found empty
    for (const FactsCase& made : cases) {
        const std::string tree = makeSourceTree({}, true);
        for (const auto& [path, text] : made.files) {
            if (const std::size_t slash = path.rfind('/'); slash != std::string::npos)
                makeDirectory(tree + path.substr(0, slash));
            writeFixture(tree + path, text);
        }
        const std::string& unit = made.files.front().first;
        writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"" + unit + "\",\"arguments\":[\"" + testCompiler("clang") + "\"," + made.options + "\"-c\",\"" + unit + "\"]}]");
        Result run;
        withCurrentDirectory(tree, [&] { run = runForge({ "tokens", unit, "--facts" }); });
        removeAll(tree);
        std::string clangRows;
        for (const std::string& row : made.clang)
            clangRows += row + "\n";
        const std::vector<Strings> printed = factsReadSoFar(run.out, made.name);
        const std::vector<Strings> clang = factsReadSoFar(clangRows, made.name);
        Strings named;
        for (std::string_view line : splitLines(run.err))
            named.emplace_back(line);
        const bool same = printed == clang && named == made.problems && exitCodeText(run.code) == made.exitCode;
        if (!same) {
            std::fprintf(stderr, "case %s:\n", made.name.c_str());
            std::string out;
            for (const std::string& row : joinedRows(printed))
                out += row + "\n";
            sameFacts(Result{ run.code, out, run.err }, joinedRows(clang));
        }
        CHECK(same);
    }
}

} // namespace

int runParseTests()
{
    const int before = failures;
    declarationsHaveTheirKindAndQualifiedName();
    anUnreadDeclarationIsNamedAndTheFileGoesOn();
    cTagsKnRDefinitionsAndTypedefStructs();
    declaratorsGiveTheTypeInFull();
    gnuSpellingsOfMemberFunctionQualifiers();
    aClassNameAfterItsConstructorIsTheClass();
    parenthesesAfterANameAreParametersOrAnInitializer();
    resolvedRowsSayWhatEachTokenDeclares();
    rowFieldsAreATabApart();
    factsOfAllAreWrittenUnitByUnit();
    packsAndVariadicParameters();
    inlineNamespaceMembersHaveBothSpellings();
    memberBodiesSeeMembersDeclaredLater();
    bodiesMarkAmbiguityAndFallback();
    cEmptyParenthesesByTheStandard();
    anUnknownNameWhereNoneCanStandIsAMacro();
    aMacroCallBeforeABodyIsAFunction();
    aMacroCallBeforeABodyIsNoFunctionWhereAnotherReadingStands();
    parenthesesWhereOnlyAFunctionStands();
    aUsingOfAnUnknownNameNamesNothingKnown();
    membersAndCallsResolveAfterAnInactiveArm();
    aLongListIsReadInLinearWork();
    theCallsAreReadInLinearWork();
    aUnitsWorkIsTheSameHoweverManyUnitsReadItsHeader();
    deepOrCostlyInputEndsNamed();
    eachCallIsResolvedOrOfOneUnresolvedKind();
    aDefinitionWithoutAKeyIsCountedAndSoAreTheCallsOfItsName();
    eachRuleOfTheCallAccountingCountsItsSite();
    resolvedCallsGiveNoUnresolvedCount();
    theMergeLinksEachCallByItsFunctionsKey();
    theMergedSectionHasARowForEachEntityOdrAndLink();
    aFunctionsKeyHoldsEachPartOfItsType();
    theFunctionsEachUnitMayDefineAreOdrPairs();
    aCRepositorysHeaderIsReadAsC();
    theMergedSectionIsTheSameInEitherOrderOfTheUnits();
    callAndMergedRowsGiveTheirFieldsApartByTabs();
    aCallInALocalEnumeratorIsTheFunctions();
    aCallThroughAPointerToMemberIsThroughItsName();
    aWarmUnitsMergeAllocatesNothingPerFunctionOrCall();
    aUnitReadsTheSameInAllAsAlone();
    allReadsEachUnitWithAnIndexOfItsOwn();
    aFunctionReaderKeepsItsMemoryFromUnitToUnit();
    aFunctionReaderReadsAUnitAgainWithNoAllocation();
    aSessionPreprocessesAUnitAgainWithNoAllocation();
    aCommandIsConfiguredByWhatIsReadOfIt();
    aPathIsComparedWithItsRootWithoutCopies();
    aReaderAsksAHeaderOutsideTheRepositoryOnlyItsPath();
    aFactReaderReadsAUnitAgainWithNoAllocation();
    aMemberBodyReadAfterItsClassIsReadInItsScopes();
    aMemberOfAClassTheIndexDoesNotHaveIsReadWithItsBody();
    anAmbiguousNameNamesWhatLookupMetFirst();
    aBodyInsideABodyDoesNotSeeItsLocals();
    anInclusionIsReadInItsScope();
    aHeaderIsReadInEachUnitsDialect();
    factsAreClangsOnEachCase();
    aDeclarationStartsInTheFileOfItsName();
    aFunctionInAnArmTheConfigurationDoesNotTakeIsRead();
    aBodyOutsideTheRepositoryIsNotRead();
    aDeclarationInABodyIsTheFunctions();
    return failures == before ? 0 : 1;
}
