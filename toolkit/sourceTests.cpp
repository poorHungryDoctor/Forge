// Tests of source.cpp, run by tests.cpp.
#include "tests.h"

namespace {

// `forge tokens` with args, run in the directory tree.
Result tokensIn(const std::string& tree, std::vector<std::string_view> args)
{
    args.insert(args.begin(), "tokens");
    Result result;
    withCurrentDirectory(tree, [&] { result = runForge(args); });
    return result;
}

// The rows a `forge tokens` run printed, each without its position unless positions.
Strings printedRows(const Result& run, bool positions = false)
{
    Strings rows;
    for (std::string_view row : splitLines(run.out))
        rows.emplace_back(positions ? row : row.substr(std::min(row.find("  "), row.size() - 2) + 2));
    return rows;
}

// The same of a run that is to exit with 0 and say nothing on stderr.
Strings tokenRows(const Result& run, bool positions = false)
{
    CHECK(run.code == 0 && run.err.empty());
    return printedRows(run, positions);
}

// Whether rows are the expected ones. Prints both when they are not: a failed check then shows the
// tokens, not only that they differ.
bool sameRows(const Strings& rows, const Strings& expected)
{
    if (rows == expected)
        return true;
    for (const auto& [title, list] : { std::pair{ "expected", &expected }, std::pair{ "printed", &rows } }) {
        std::fprintf(stderr, "%s:\n", title);
        for (const std::string& row : *list)
            std::fprintf(stderr, "  %s\n", row.c_str());
    }
    return false;
}

// value in decimal digits.
std::string decimal(std::int64_t value)
{
    char digits[24];
    return std::string(digits, std::to_chars(digits, digits + sizeof digits, value).ptr);
}

// The records of unit, which session read, as text: each file by its path and each name by its
// spelling, so that the units of two sessions compare.
std::string unitText(SourceSession& session, const SourceUnit& unit)
{
    std::string text;
    auto number = [&](std::uint64_t value) {
        char digits[24];
        text.append(digits, std::to_chars(digits, digits + sizeof digits, value).ptr).push_back(' ');
    };
    auto file = [&](std::uint32_t id) { text.append(id == 0xFFFFFFFFu ? std::string_view("-") : session.text(id).path).push_back(' '); };
    auto name = [&](std::uint32_t id) { text.append(session.names().text(id)).push_back(' '); };
    auto line = [&](std::string_view title) { text.append("\n").append(title).push_back(' '); };
    auto names = [&](std::string_view title, const std::vector<std::uint32_t>& ids) {
        line(title);
        for (const std::uint32_t id : ids)
            name(id);
    };
    for (const auto* tokens : { &unit.tokens, &unit.pieces })
        for (const SourceToken& token : *tokens) {
            line("token");
            name(token.spelling);
            file(token.file);
            name(token.suffix);
            for (const std::uint64_t value : { std::uint64_t{ token.offset }, std::uint64_t{ token.invocation }, std::uint64_t{ token.branch }, token.value,
                                               std::uint64_t{ static_cast<std::uint8_t>(token.kind) }, std::uint64_t{ static_cast<std::uint8_t>(token.literal) },
                                               std::uint64_t{ static_cast<std::uint8_t>(token.punctuator) }, std::uint64_t{ token.flags },
                                               std::uint64_t{ static_cast<std::uint8_t>(token.origin) } })
                number(value);
        }
    // The first call and the first branch stand for none.
    for (const SourceInvocation& call : std::span(unit.invocations).subspan(std::min<std::size_t>(1, unit.invocations.size()))) {
        line("call");
        name(call.macro);
        file(call.file);
        file(call.endFile);
        file(call.definitionFile);
        for (const std::uint32_t value : { call.begin, call.end, call.parent, call.written, call.outer, call.copyOf, call.definition, call.firstArgument, call.argumentCount,
                                           call.firstToken, call.endToken, std::uint32_t{ call.inDirective } })
            number(value);
    }
    for (const SourceArgument& argument : unit.arguments) {
        line("argument");
        file(argument.file);
        file(argument.endFile);
        for (const std::uint32_t value : { argument.begin, argument.end, argument.uses })
            number(value);
    }
    for (const SourceBranch& branch : std::span(unit.branches).subspan(std::min<std::size_t>(1, unit.branches.size()))) {
        line("branch");
        file(branch.file);
        for (const std::uint32_t value : { branch.parent, branch.arm, branch.group, branch.begin, std::uint32_t{ branch.active } })
            number(value);
    }
    for (const SourceReading& reading : unit.readings) {
        line("reading");
        file(reading.file);
        for (const std::uint32_t value : { reading.firstToken, reading.endToken, reading.parent, reading.at })
            number(value);
    }
    for (const SourceLineChange& change : unit.lineChanges) {
        line("line");
        file(change.file);
        name(change.name);
        for (const std::uint64_t value : { std::uint64_t{ change.begin }, static_cast<std::uint64_t>(change.delta), std::uint64_t{ change.firstToken }, std::uint64_t{ change.endToken } })
            number(value);
    }
    for (const SourceProblem& problem : unit.problems) {
        line("problem");
        file(problem.file);
        number(problem.offset);
        text.append(problem.what).push_back(' ');
        name(problem.name);
    }
    line("truncated");
    text.append(unit.truncated);
    for (const auto& [title, pairs] : { std::pair{ "guess", &unit.guesses }, std::pair{ "included", &unit.included } })
        for (const auto& [first, second] : *pairs) {
            line(title);
            name(first);
            if (std::string_view(title) == "guess")
                number(second);
            else
                file(second);
        }
    for (const SourceUndefinedTest& test : unit.undefinedTests) {
        line("undefined");
        name(test.name);
        file(test.file);
        number(test.directive);
    }
    names("unresolved", unit.unresolved);
    names("ambiguous", unit.ambiguous);
    names("queries", unit.queries);
    names("unanswered", unit.unanswered);
    names("assumed", unit.assumedHeaders);
    names("absent", unit.absentHeaders);
    line("counts");
    for (const std::size_t value : { unit.macrosDefined, unit.expansions, unit.includesResolved, unit.includesSkipped, unit.conditions, unit.definedFromExpansion, unit.includedTokens })
        number(value);
    return text;
}

// Over every C and C++ file of tree: read in one session after all the others, each unit is what it
// is read alone in a session of its own, with replay off and with it on (`SourceReplay`), which
// then replays what the others read. A search cached across units broke this once: a header read as
// a unit of its own cached a search that depends on the files that include it.
void eachUnitReadsAsAlone(const std::string& tree)
{
    withCurrentDirectory(tree, [&] {
        // A tree of one unit, read after nothing, is skipped, and the tree is walked rather than
        // listed by git, which a session runs once a process for each directory.
        std::vector<std::string> paths;
        std::error_code error;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(".", error))
            if (entry.is_regular_file(error) && hasSourceExtension(slashes(pathToUtf8(entry.path()))))
                paths.push_back(lexicallyNormal(slashes(pathToUtf8(entry.path()))));
        if (paths.size() < 2)
            return;
        std::ranges::sort(paths);
        std::vector<std::optional<std::string>> alone; // each unit read alone, none when it cannot be
        for (const std::string& path : paths) {
            SourceSession session;
            SourceUnit unit;
            CHECK(session.start().has_value());
            alone.push_back(session.preprocess(path, unit) ? std::optional(unitText(session, unit)) : std::nullopt);
        }
        for (const SourceReplay replay : { SourceReplay::off, SourceReplay::on }) {
            SourceSession shared;
            CHECK(shared.start().has_value());
            shared.replay(replay);
            SourceUnit unit;
            for (const std::string& path : paths)
                (void)shared.preprocess(path, unit);
            for (std::size_t i = 0; i < paths.size(); ++i) {
                const auto again = shared.preprocess(paths[i], unit);
                const bool same = again.has_value() == alone[i].has_value() && (!again || unitText(shared, unit) == *alone[i]);
                if (!same)
                    std::fprintf(stderr, "read after the others with replay %s, %s is not what it is alone\n", replay == SourceReplay::on ? "on" : "off",
                                 paths[i].c_str());
                CHECK(same);
            }
        }
    });
}

// Removes a tree a test made, once `eachUnitReadsAsAlone` holds over it. The trees made to pass the
// limits are removed with `removeAll`: their units are read to millions of tokens, and reading each
// three more times took the source tests from 21 s to 76 s and 0.9 to 4.8 GB (measured 2026-12-16,
// with git run once a directory).
void removeTree(const std::string& tree)
{
    eachUnitReadsAsAlone(tree);
    removeAll(tree);
}

// The rows of a file that holds text alone. name: the file's, whose extension gives the language.
// standard: the -std of its compile command, the newest of its language when empty; the command
// names a target too, so that every machine reads the file in one dialect.
Strings rowsOfText(std::string_view name, std::string_view text, bool positions = false, std::string_view standard = {})
{
    const std::string tree = makeSourceTree({ { name, text } }, true);
    const std::string file(name);
    const std::string option(!standard.empty() ? standard : isCSource(name) ? "-std=c23"
                                                                            : "-std=c++23");
    writeFixture(tree + "compile_commands.json",
                 "[{\"directory\":\".\",\"file\":\"" + file + "\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"" + option + "\",\"-c\",\"" + file + "\"]}]");
    Strings rows = tokenRows(tokensIn(tree, { name }), positions);
    removeTree(tree);
    return rows;
}

// Each literal has the class its text gives it without a type: every prefix and suffix, digit
// separators, each base, the escapes of a character with the delimited and the named ones, and the
// forms clang does not take (whether it takes one is fixtures/tokens' `numerals` and `characters`;
// here are the classes and the values).
void scannerGivesEachLiteralItsClass()
{
    const std::pair<std::string_view, std::string_view> cases[] = {
        { "u8R\"x(a\"b)x\"", "STR" }, { "R\"x(a)x b)x\"", "STR" }, { "LR\"(c)\"", "STR" }, { "u\"f\"", "STR" }, { "\"g\\\"h\"_id", "STR+_id" }, { "1'000ull", "INT=1000" }, { "0", "ZERO" }, { "0x0", "ZERO" }, { "00", "ZERO" }, { "1", "ONE" }, { "1u", "ONE" }, { "42", "INT=42" }, { "0b101", "INT=5" }, { "017", "INT=15" }, { "0xFFFFFFFFFFFFFFFF", "INT=18446744073709551615" }, { "12_km", "INT=12+_km" }, { "100ms", "INT=100+ms" }, { "1e-5f", "FLOAT" }, { "0x1p-3", "FLOAT" }, { "0.0", "FLOAT=0" }, { "1.0", "FLOAT=1" }, { "1.f", "FLOAT=1" }, { ".5e1", "FLOAT" }, { "0x0p0", "FLOAT=0" }, { "1.5_r", "FLOAT+_r" }, { "1em", "-" }, { "1_x", "ONE+_x" }, { "1__x", "-" }, { "0o17", "INT=15" }, { "1z", "ONE" }, { "1wb", "-" }, { "0x'1", "-" }, { "'a'", "CHAR=97" }, { "'\\0'", "NUL" }, { "L'\\n'", "CHAR=10" }, { "u8'\\x41'", "CHAR=65" }, { "'\\''", "CHAR=39" }, { "'ab'", "CHAR=24930" }, { "U'\\u00e9'", "CHAR=233" }, { "'\\101'", "CHAR=65" }, { "'\xC3\xA9'", "-" }, { "L'\xC3\xA9'", "CHAR=233" }, { "'\\x{41}'", "CHAR=65" }, { "'\\o{101}'", "CHAR=65" }, { "U'\\u{1F600}'", "CHAR=128512" }, { "U'\\N{LATIN SMALL LETTER E WITH ACUTE}'", "CHAR=233" }, { "U'\\N{HANGUL SYLLABLE GAG}'", "CHAR=44033" }, { "U'\\N{CJK UNIFIED IDEOGRAPH-4E2D}'", "CHAR=20013" }, { "U'\\N{latin small letter e}'", "-" }, { "'abcde'", "CHAR=1650680933" }, { "'\\x100'", "-" }, { "u'\\U0001F600'", "-" }, { "nullptr", "NULL" }, { "NULL", "NULL" }, { "true", "true" }, { "false", "false" }, { "0x", "-" }, { "08", "-" }, { "18446744073709551616", "-" }, { "1.2.3", "-" }, { "0x1.8", "-" }, { "L'ab'", "-" }, { "'\\q'", "CHAR=113" }
    };
    std::string text;
    Strings expected;
    for (const auto& [literal, kind] : cases) {
        text += std::string(literal) + "\n;\n";
        expected.push_back("literal  " + std::string(kind) + "  " + std::string(literal));
        expected.push_back("operator  -  ;");
    }
    CHECK(sameRows(rowsOfText("literals.cpp", text), expected));

    // Adjacent strings are one token, whatever stands between them but another token, with the
    // first user-defined suffix among them; two encoding prefixes among them make it no literal.
    CHECK(sameRows(rowsOfText("joined.cpp", "\"a\" /* b */ L\"c\"\n  \"d\"sv + \"e\" - u8\"f\" \"g\" L\"h\""),
                   { "literal  STR+sv  \"a\" L\"c\" \"d\"sv", "operator  -  +", "literal  STR  \"e\"", "operator  -  -", "literal  -  u8\"f\" \"g\" L\"h\"" }));
}

// The operators are the longest the text gives, `>>` among them; a digraph and an alternative token
// keep their spelling and say what they stand for.
void scannerReadsOperatorsDigraphsAndAlternativeTokens()
{
    CHECK(sameRows(rowsOfText("operators.cpp", "a and b not_eq c <: 1 :> <% %> %: %:%: x >> y >>= z <=> w ->* v ... :: .* <::q <:: > ## <<= -- ->"), { "name  -  a", "operator  &&  and", "name  -  b", "operator  !=  not_eq", "name  -  c", "operator  [  <:",
                                                                                                                                                       "literal  ONE  1", "operator  ]  :>", "operator  {  <%", "operator  }  %>", "operator  #  %:", "operator  ##  %:%:",
                                                                                                                                                       "name  -  x", "operator  -  >>", "name  -  y", "operator  -  >>=", "name  -  z",
                                                                                                                                                       "operator  -  <=>", "name  -  w", "operator  -  ->*", "name  -  v", "operator  -  ...", "operator  -  ::",
                                                                                                                                                       "operator  -  .*", "operator  -  <", "operator  -  ::", "name  -  q", "operator  -  <", "operator  -  ::",
                                                                                                                                                       "operator  -  >", "operator  -  ##", "operator  -  <<=", "operator  -  --", "operator  -  ->" }));
}

// A .c file is C: the keywords, alternative tokens and operators only C++ has are names and shorter
// operators there, and C's own keywords are keywords. Any other file is C++. A name after a string
// is its suffix only when it is a user's (`_x`) or the library's (`sv`), so that `"%"PRIu64` is a
// string and a macro in both.
void scannerTakesTheLanguageFromTheExtension()
{
    constexpr std::string_view text = "class restrict and _Bool new this template int x::y a<=>b \"%\"PRIu64 \"s\"sv";
    CHECK(sameRows(rowsOfText("unit.c", text), { "name  -  class", "keyword  -  restrict", "name  -  and", "keyword  -  _Bool", "name  -  new", "name  -  this",
                                                 "name  -  template", "keyword  -  int", "name  -  x", "operator  -  ::", "name  -  y", "name  -  a",
                                                 "operator  -  <=", "operator  -  >", "name  -  b", "literal  STR  \"%\"", "name  -  PRIu64", "literal  STR  \"s\"", "name  -  sv" }));
    const Strings cxx{ "keyword  -  class", "name  -  restrict", "operator  &&  and", "name  -  _Bool", "keyword  -  new",
                       "keyword  -  this", "keyword  -  template", "keyword  -  int", "name  -  x", "operator  -  ::", "name  -  y",
                       "name  -  a", "operator  -  <=>", "name  -  b", "literal  STR  \"%\"", "name  -  PRIu64", "literal  STR+sv  \"s\"sv" };
    CHECK(sameRows(rowsOfText("unit.cpp", text), cxx));
    CHECK(sameRows(rowsOfText("unit.h", text), cxx));
}

// What a word is follows the standard of the file's compile command, as clang has it: `inline` and
// `restrict` are no keywords of the C of 1990, `bool`, `constexpr`, `nullptr` and `typeof` none of
// C before 2023, `co_await` and `char8_t` none of C++ before 2020, and clang's own `__attribute__`
// is one everywhere. Where a token ends by the standard is fixtures/tokens' `lexedAs` cases.
void scannerFollowsTheUnitsStandard()
{
    // The first letter of each row's kind: name, keyword or literal.
    auto kinds = [](std::string_view name, std::string_view standard) {
        std::string letters;
        for (const std::string& row : rowsOfText(name, "inline restrict bool constexpr nullptr typeof __attribute__ co_await char8_t", false, standard))
            letters += row.front();
        return letters;
    };
    CHECK(kinds("k.c", "-std=c89") == "nnnnnnknn");
    CHECK(kinds("k.c", "-std=c17") == "kknnnnknn");
    CHECK(kinds("k.c", "-std=c23") == "kkkklkknn");
    CHECK(kinds("k.cpp", "-std=c++17") == "knkklnknn");
    CHECK(kinds("k.cpp", "-std=c++20") == "knkklnkkk");
    // A universal character name in an identifier is the character: the two spell one name.
    CHECK(sameRows(rowsOfText("ucn.cpp", "caf\\u00e9 caf\xC3\xA9 caf\\N{LATIN SMALL LETTER E WITH ACUTE} \\u00e9t\\u00E9"),
                   { "name  -  caf\xC3\xA9", "name  -  caf\xC3\xA9", "name  -  caf\xC3\xA9", "name  -  \xC3\xA9t\xC3\xA9" }));
}

// A line splice inside a token joins it, and the token stands where it starts; the tokens after a
// splice keep their own lines and columns. A raw string keeps its splice, a line comment runs on
// through one, and a column counts characters: the two bytes of `é` are one. A carriage return
// without a line feed after it ends a line, as in clang: it ends a line comment and a directive.
void scannerSplicesLinesAndKeepsEachTokensPlace()
{
    CHECK(sameRows(rowsOfText("cr.cpp", "int a; // c\rint b;\r#define Z 1\rZ\n", true),
                   { "1:1  keyword  -  int", "1:5  name  -  a", "1:6  operator  -  ;", "2:1  keyword  -  int", "2:5  name  -  b", "2:6  operator  -  ;",
                     "3:1  operator  -  #", "3:2  name  -  define", "3:9  name  -  Z", "3:11  literal  ONE  1", "4:1  name  -  Z" }));
    CHECK(sameRows(rowsOfText("splice.cpp", "in\\\nt x = 12\\\n34; // comment \\\ncontinued\nauto s = R\"(a\\\nb)\";\n\xC3\xA9 = 1;\n/* block\n*/ y\n", true), { "1:1  keyword  -  int", "2:3  name  -  x", "2:5  operator  -  =", "2:7  literal  INT=1234  1234", "3:3  operator  -  ;",
                                                                                                                                                                 "5:1  keyword  -  auto", "5:6  name  -  s", "5:8  operator  -  =", "5:10  literal  STR  R\"(a\\\\nb)\"", "6:4  operator  -  ;",
                                                                                                                                                                 "7:1  name  -  \xC3\xA9", "7:3  operator  -  =", "7:5  literal  ONE  1", "7:6  operator  -  ;", "9:4  name  -  y" }));
}

// The file of an `#include` is one header token in either form, and only there. Nothing fails the
// scan: a quote that does not close on its line is one token to the line's end, as in clang, and a
// block comment that never closes is the rest of the file.
void scannerReadsHeaderNamesAndNeverFails()
{
    CHECK(sameRows(rowsOfText("headers.cpp", "#include <a/b.h>\n# include \"c d.h\" // why\n#define X <e>\nint f = \"g\";\n", true), { "1:1  operator  -  #", "1:2  name  -  include", "1:10  header  -  <a/b.h>", "2:1  operator  -  #", "2:3  name  -  include",
                                                                                                                                       "2:11  header  -  \"c d.h\"", "3:1  operator  -  #", "3:2  name  -  define", "3:9  name  -  X", "3:11  operator  -  <",
                                                                                                                                       "3:12  name  -  e", "3:13  operator  -  >", "4:1  keyword  -  int", "4:5  name  -  f", "4:7  operator  -  =",
                                                                                                                                       "4:9  literal  STR  \"g\"", "4:12  operator  -  ;" }));
    CHECK(sameRows(rowsOfText("open.cpp", "don't \"stop\n/* here"), { "name  -  don", "other  -  't \"stop" }));
    CHECK(sameRows(rowsOfText("empty.cpp", "a '' b @ c"), { "name  -  a", "other  -  ''", "name  -  b", "other  -  @", "name  -  c" }));
}

// A range keeps the tokens that start on its lines; --json carries the same fields by name; each
// mistake is one named line and exit 2.
void tokensCommandTakesARangeAndJsonAndNamesItsErrors()
{
    const std::string tree = makeSourceTree({ { "a.cpp", "int a;\nauto b = 100ms and 'c';\nint d;\n" } }, true);
    CHECK(sameRows(tokenRows(tokensIn(tree, { "a.cpp:2-2" }), true), { "2:1  keyword  -  auto", "2:6  name  -  b", "2:8  operator  -  =", "2:10  literal  INT=100+ms  100ms",
                                                                       "2:16  operator  &&  and", "2:20  literal  CHAR=99  'c'", "2:23  operator  -  ;" }));
    Result json = tokensIn(tree, { "a.cpp:2-2", "--json" });
    CHECK(json.code == 0 && json.err.empty());
    CHECK(json.out == "{\"file\":\"a.cpp\",\"tokens\":["
                      "{\"line\":2,\"column\":1,\"kind\":\"keyword\",\"spelling\":\"auto\"},"
                      "{\"line\":2,\"column\":6,\"kind\":\"name\",\"spelling\":\"b\"},"
                      "{\"line\":2,\"column\":8,\"kind\":\"operator\",\"spelling\":\"=\",\"punctuator\":\"=\"},"
                      "{\"line\":2,\"column\":10,\"kind\":\"literal\",\"spelling\":\"100ms\",\"class\":\"INT\",\"value\":100,\"suffix\":\"ms\"},"
                      "{\"line\":2,\"column\":16,\"kind\":\"operator\",\"spelling\":\"and\",\"punctuator\":\"&&\"},"
                      "{\"line\":2,\"column\":20,\"kind\":\"literal\",\"spelling\":\"'c'\",\"class\":\"CHAR\",\"value\":99},"
                      "{\"line\":2,\"column\":23,\"kind\":\"operator\",\"spelling\":\";\",\"punctuator\":\";\"}]}\n");

    writeFixture(tree + "bad.cpp", "int \xFF;\n");
    const std::pair<std::vector<std::string_view>, std::string_view> mistakes[] = {
        { {}, "no file given" }, { { "--wide", "a.cpp" }, "unknown option --wide" }, { { "a.cpp", "b.cpp" }, "one file at a time" }, { { "missing.cpp" }, "missing.cpp" }, { { "a.cpp:3-2" }, "the first line is after the last" }, { { "a.cpp:0-2" }, "lines start at 1" }, { { "bad.cpp" }, "bad.cpp: " }
    };
    for (const auto& [args, message] : mistakes) {
        Result run = tokensIn(tree, args);
        CHECK(run.code == 2 && run.out.empty());
        CHECK(run.err.starts_with("forge tokens: ") && run.err.find(message) != std::string::npos);
        CHECK(std::count(run.err.begin(), run.err.end(), '\n') == 1);
    }
    removeTree(tree);
}

// A run's stdout less its `seconds` row, the time `forge tokens --all` took.
std::string untimed(std::string_view out)
{
    std::string kept;
    for (std::string_view row : splitLines(out))
        if (!row.starts_with("seconds "))
            kept.append(row).push_back('\n');
    return kept;
}

// The problems a run of `forge tokens --expanded` names: the lines of its stderr after the first
// two, which are the preprocessing's time and the run's summary.
Strings problemsNamed(const Result& run)
{
    Strings named;
    const std::string err = unwalked(run.err);
    for (std::string_view line : splitLines(err))
        named.emplace_back(line);
    named.erase(named.begin(), named.begin() + std::min<std::size_t>(named.size(), 2));
    return named;
}

// What a row of `forge tokens --expanded` holds after its place: kind, class, macro, branch and
// spelling. The spelling comes last since it alone may hold two spaces. problems: what the run is
// to name on stderr after its summary, each line; with none it is to exit with 0, else with 1.
Strings expandedRows(const std::string& tree, std::string_view file, bool positions = false, const Strings& problems = {})
{
    const Result run = tokensIn(tree, { file, "--expanded", "--top", "100" });
    CHECK(sameRows(problemsNamed(run), problems));
    CHECK(run.code == (problems.empty() ? 0 : 1));
    return printedRows(run, positions);
}

// The program among rows of `forge tokens --expanded` without their places: the spellings of the
// tokens that are not under an inactive branch. kinds: each after its kind and a space.
Strings programOf(const Strings& rows, bool kinds = false)
{
    Strings program;
    for (std::string_view row : rows) {
        std::size_t at = 0;
        for (int column = 0; column < 4; ++column)
            at = row.find("  ", at) + 2;
        const std::string_view branch = row.substr(row.rfind("  ", at - 3) + 2);
        if (!branch.starts_with('!'))
            program.emplace_back((kinds ? std::string(row.substr(0, row.find("  "))) + " " : std::string()).append(row.substr(at)));
    }
    return program;
}

// The program `forge tokens --expanded` reads in file, a space between its tokens. problems: as for
// `expandedRows`.
std::string expandedText(const std::string& tree, std::string_view file, const Strings& problems = {})
{
    std::string text;
    for (const std::string& spelling : programOf(expandedRows(tree, file, false, problems)))
        text += (text.empty() ? "" : " ") + spelling;
    return text;
}

// Checks forge against the pinned clang on the case of fixtures/tokens/cases.txt named name
// (cases.py beside it says how the file is laid out, and writes clang's side of it): the program
// `forge tokens --expanded` reads in the case's unit is clang's tokens, each of the kind clang's
// lexer has it as, and the run exits as the case says and names the problems the case lists and no
// other. The two sides are set against each other as lines of text: nothing of forge reads clang's.
void sameAsClang(std::string_view name)
{
    static const std::string text = readFile(fixturesDirectory() + "tokens/cases.txt").value_or("");
    const std::vector<std::string_view> lines = splitLines(text);
    std::size_t at = 0;
    while (at < lines.size() && !(lines[at].starts_with("== ") && (lines[at].substr(3) == name || lines[at].substr(3).starts_with(std::string(name) + " "))))
        ++at;
    CHECK(at < lines.size());
    if (at >= lines.size())
        return;
    // The options of the unit's command: the case's own, and the target cases.py gives clang.
    std::string options;
    for (std::string_view rest = lines[at].substr(std::min(lines[at].size(), 4 + name.size())); !rest.empty();) {
        const std::size_t space = std::min(rest.find(' '), rest.size());
        options += "\"" + std::string(rest.substr(0, space)) + "\",";
        rest.remove_prefix(std::min(space + 1, rest.size()));
    }
    if (options.find("--target=") == std::string::npos)
        options += "\"--target=x86_64-unknown-linux-gnu\",";
    // A Linux target's system directories in a sysroot of nothing, another target's none, so that
    // no machine's own are read.
    options += options.find("linux") != std::string::npos ? "\"--sysroot=" + testSysroot() + "\"," : std::string("\"-nostdlibinc\",");
    const std::string tree = makeSourceTree({}, true);
    std::string unit;
    Strings tokens;
    Strings problems;
    std::string_view exitCode;
    for (++at; at < lines.size() && !lines[at].starts_with("== ");) {
        const std::string_view section = lines[at++];
        const std::size_t first = at;
        while (at < lines.size() && !lines[at].starts_with("== ") && !lines[at].starts_with("-- "))
            ++at;
        if (section.starts_with("-- file ")) {
            const std::string path(section.substr(8));
            if (unit.empty())
                unit = path;
            const char* end = at < lines.size() ? lines[at].data() : text.data() + text.size();
            writeSourceFile(tree, path, first < at ? std::string_view(lines[first].data(), end) : std::string_view());
        } else if (section.starts_with("-- clang ")) {
            for (std::size_t i = first; i < at; ++i)
                if (!lines[i].starts_with("! "))
                    tokens.emplace_back(lines[i]);
        } else if (section.starts_with("-- forge ")) {
            exitCode = section.substr(9);
            problems.assign(lines.begin() + first, lines.begin() + at);
        }
    }
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"" + unit + "\",\"arguments\":[\"" + testCompiler("clang") + "\"," + options + "\"-c\",\"" + unit + "\"]}]");
    const Result run = tokensIn(tree, { unit, "--expanded", "--top", "100" });
    // A pragma is no token of clang's lexer, which hands the line to whatever obeys it.
    Strings rows;
    for (std::string_view row : splitLines(run.out))
        if (const std::string_view rest = row.substr(std::min(row.find("  "), row.size() - 2) + 2); !rest.starts_with("pragma  "))
            rows.emplace_back(rest);
    CHECK(sameRows(programOf(rows, true), tokens));
    CHECK(sameRows(problemsNamed(run), problems));
    CHECK(decimal(run.code) == exitCode);
    removeTree(tree);
}

// Each element of the array named name in document as a row of its members named keys, `-` for one
// it lacks.
Strings members(const JsonValue& document, std::string_view name, std::initializer_list<std::string_view> keys)
{
    Strings rows;
    const JsonValue* array = document.get(name);
    CHECK(array != nullptr && array->isArray());
    for (const JsonValue& element : array != nullptr ? array->arrVal : std::vector<JsonValue>()) {
        std::string row;
        for (std::string_view key : keys) {
            const JsonValue* value = element.get(key);
            row += row.empty() ? "" : " ";
            row += value == nullptr ? "-" : value->isString() ? value->strVal
                                        : value->isBool()     ? (value->boolVal ? "true" : "false")
                                                              : decimal(value->intOr(-1));
        }
        rows.push_back(row);
    }
    return rows;
}

std::int64_t member(const JsonValue& document, std::string_view key)
{
    const JsonValue* value = document.get(key);
    return value != nullptr ? value->intOr(-1) : -1;
}

// An argument is expanded before it replaces its parameter, but not under `#` or `##`; `##` makes
// one token and an argument without tokens leaves the other operand alone; a macro is not expanded
// inside its own expansion, the way the standard's own example needs, and its name met there stays
// a name when it is read again as an argument after that expansion ended; variable arguments come
// and go with their comma; a function-like macro's name without a parenthesis is a name; `#` spells
// the space of the place an argument or a body came to stand at, not of where it was written.
void macrosExpandAsTheStandardSays()
{
    const std::string tree = makeSourceTree({ { "m.cpp", "#define ADD(a, b) ((a) + (b))\n"
                                                         "#define TWICE(x) ADD(x, x)\n"
                                                         "#define STR(x) #x\n"
                                                         "#define CAT(a, b) a##b\n"
                                                         "#define XCAT(a, b) CAT(a, b)\n"
                                                         "#define LOOP LOOP + 1\n"
                                                         "#define LOG(fmt, ...) log(fmt, ##__VA_ARGS__)\n"
                                                         "#define OPT(a, ...) fn(a __VA_OPT__(, sizeof) __VA_ARGS__)\n"
                                                         "#define f(a) a*g\n"
                                                         "#define g(a) f(a)\n"
                                                         "#define XSTR(x) STR(x)\n"
                                                         "#define ONE 1\n"
                                                         "#define NS(k) XSTR(K::k = (ONE))\n"
                                                         "#define PASS(x) x\n"
                                                         "#define BLUE PASS(BLUE\n"
                                                         "TWICE(ADD(1, 2));\n"
                                                         "STR(a  +  \"b\\n\") STR(LOOP) CAT(x, 1) CAT(, y) CAT(LOOP, 2) XCAT(x, LOOP) LOOP;\n"
                                                         "LOG(\"m\") LOG(\"m\", 1, 2) OPT(1) OPT(1, int);\n"
                                                         "NS( v);\n"
                                                         "BLUE );\n"
                                                         "f(2)(9) ADD\n" } },
                                            true);
    CHECK(expandedText(tree, "m.cpp") == "( ( ( ( 1 ) + ( 2 ) ) ) + ( ( ( 1 ) + ( 2 ) ) ) ) ; "
                                         "\"a + \\\"b\\\\n\\\"\" \"LOOP\" x1 y LOOP2 xLOOP + 1 LOOP + 1 ; "
                                         "log ( \"m\" ) log ( \"m\" , 1 , 2 ) fn ( 1 ) fn ( 1 , sizeof int ) ; "
                                         "\"K::v = (1)\" ; "
                                         "BLUE ; "
                                         "2 * 9 * g ADD");
    removeTree(tree);
}

// The examples the standard gives of macro replacement (C17 6.10.3.5, examples 3 to 7, and the two
// of [cpp.concat] and [cpp.rescan] in C++) come out as clang has them, kinds and all: rescanning,
// `#` and `##` with and without arguments, a `##` that `##` makes, definitions given again,
// variable arguments, and the nested call the standard leaves open.
void theStandardsExamplesExpandAsInClang()
{
    for (std::string_view name : { "standardRescan", "standardStringizeAndConcatenate", "standardPlacemarkers", "standardRedefinitions", "standardVariableArguments",
                                   "standardHashHash", "standardNestedReplacement" })
        sameAsClang(name);
}

// A function-like macro's name is a call only when a parenthesis is the next token of its file: a
// directive after the name ends the search and is then obeyed, no token lost. Between a call's
// parentheses the conditionals are obeyed, as clang obeys them; any other directive there is a
// problem, and an #include or a #pragma among them is not obeyed.
void directivesAroundACallAreReadAsClangReadsThem()
{
    sameAsClang("nameThenDirective");
    sameAsClang("conditionalsInArguments");
    sameAsClang("otherDirectivesInArguments");
}

// `>>` is one token from the scanner on: through a call's arguments, as what `##` makes, in what
// `#` spells and in a condition, where two `>` side by side are no shift.
void shiftStaysOneTokenThroughExpansion()
{
    sameAsClang("shiftIsOneToken");
    // `__LINE__` is the line of the text of the program it stands for: of the `)` that ends a call,
    // also where a call a macro made took its arguments from the program.
    sameAsClang("lineOfCalls");
}

// `__VA_OPT__(tokens)` stands in a body as an argument would: its tokens replaced when the variable
// arguments expand to any token, else a placemarker, which `##` joins to its other operand by
// leaving that one alone and `#` spells as an empty string; its first token takes the blank before
// `__VA_OPT__`. What is not kept is not expanded, so a `__COUNTER__` in it counts nothing. Variable
// arguments left out with their comma take the comma of `, ## __VA_ARGS__` with them and those
// given as nothing after the comma do not; for a Microsoft target the comma goes without the `##`
// too.
void variableArgumentsComeAndGoAsInClang()
{
    sameAsClang("vaOpt");
    sameAsClang("vaOptPlacemarkers");
    sameAsClang("vaOptOfTheStandard");
    sameAsClang("optionalContentTakesTheBlankBefore");
    sameAsClang("commaBeforeOmittedArguments");
    sameAsClang("commaBeforeOmittedArgumentsElsewhere");
    sameAsClang("commaInStrictC");
}

// A unit without a compile command is read in the newest dialect forge's keywords know, with GNU's
// extensions as clang's own default has them: C++23 for C++ (`requires`, `concept` and `char8_t`
// keywords, `__cplusplus` 202302) and C23 for C (`bool` and `typeof`, `__STDC_VERSION__` 202311),
// as written and preprocessed alike.
void aUnitWithoutACommandIsReadInTheNewestDialect()
{
    const std::string tree = makeSourceTree({ { "k.cpp", "template <class T> concept C = true;\ntemplate <class T> requires C<T> void f(T);\nchar8_t c;\n"
                                                         "#if __cplusplus == 202302L\nnewest\n#endif\n" },
                                              { "k.c", "bool b = true;\ntypeof(b) c;\n#if __STDC_VERSION__ == 202311L\nnewest\n#endif\n" } },
                                            true);
    const Strings written = tokenRows(tokensIn(tree, { "k.cpp" }));
    for (std::string_view row : { "keyword  -  concept", "keyword  -  requires", "keyword  -  char8_t" })
        CHECK(std::ranges::count(written, row) == 1);
    const Strings cxx = programOf(expandedRows(tree, "k.cpp"), true);
    for (std::string_view word : { "keyword concept", "keyword requires", "keyword char8_t", "name newest" })
        CHECK(std::ranges::count(cxx, word) == 1);
    const Strings c = programOf(expandedRows(tree, "k.c"), true);
    for (std::string_view word : { "keyword bool", "literal true", "keyword typeof", "name newest" })
        CHECK(std::ranges::count(c, word) == 1);
    removeTree(tree);
}

// From C++20 the `import` or `module` that starts a directive is a keyword: first on its line or
// after a line's first `export`, with a word or a `:` after it on the line, for `import` also a
// header's name and for `module` a `;` (fixtures/tokens' `importedHeaders` has clang's kinds for
// those and for the names). A module's name is no token of clang's lexer, which puts an annotation
// for it, so the lines that have one are checked here against what clang 23.1.1 called their first
// words when asked (`-Xclang -dump-tokens`): keywords in all but the last, whose `export` a macro
// gave.
void importAndModuleAreKeywordsWhereTheyStartADirective()
{
    const std::string tree = makeSourceTree({ { "m.cpp", "import x;\nimport :p;\nmodule y;\nmodule :private;\nexport module z;\n#define E export\nE import k;\n" } }, true);
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"m.cpp\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c++20\",\"-c\",\"m.cpp\"]}]");
    CHECK(sameRows(expandedRows(tree, "m.cpp"),
                   { "keyword  -  -  -  import", "name  -  -  -  x", "operator  -  -  -  ;",
                     "keyword  -  -  -  import", "operator  -  -  -  :", "name  -  -  -  p", "operator  -  -  -  ;",
                     "keyword  -  -  -  module", "name  -  -  -  y", "operator  -  -  -  ;",
                     "keyword  -  -  -  module", "operator  -  -  -  :", "keyword  -  -  -  private", "operator  -  -  -  ;",
                     "keyword  -  -  -  export", "keyword  -  -  -  module", "name  -  -  -  z", "operator  -  -  -  ;",
                     "keyword  -  E  -  export", "name  -  -  -  import", "name  -  -  -  k", "operator  -  -  -  ;" }));
    removeTree(tree);
}

// A `#define` the language does not allow defines nothing, as in clang, and is a problem that says
// what is wrong with it: its parameters, a `##` at an end of its body or of what a `__VA_OPT__`
// holds, a `#` without a parameter, no name. One in an inactive branch is not looked at. A second
// definition of a name is the macro from there on, and a problem that names both places unless the
// two are the same definition; `#undef` of a built-in macro leaves its name a name. For a Windows
// target `#@x` makes a character of one character, as Microsoft's compiler does.
void definitionsAreCheckedAndTheLaterOneWins()
{
    sameAsClang("definitionsTheLanguageDoesNotAllow");
    sameAsClang("definitionsTheLanguageAllows");
    sameAsClang("definedAgain");
    sameAsClang("builtInUndefined");
    sameAsClang("charizeOfMicrosoft");
}

// A conditional that does not close, a second `#else`, an `#elif` after it, a conditional on a
// macro without the macro's name and a directive that is none are problems where they are obeyed
// and nothing in a branch that is not read. `#line` moves `__LINE__` and `__FILE__`, and a token's
// own place stays where it is written, with the presumed one beside it in `--json`. `#include_next`
// goes on after the directory its file was found in. `#error` and `#warning` are named with their
// message, over its spliced lines. `#pragma once`, `push_macro` and `pop_macro` are obeyed, as a
// line, in `_Pragma` and in Microsoft's `__pragma`; any other pragma is one token where it stands,
// its text. `pop_macro` brings back a built-in macro too, and a `push_macro` without `("NAME")`, or
// a `_Pragma` of a string with a user's suffix, is a problem. `#import` reads no file the unit read
// already, also by `#include`, and for a Windows target it is Microsoft's, which clang refuses. A
// string with a suffix names no header and no `#line` file, and the file of a `#line` takes only
// the simple escapes.
void directivesAreObeyedOrNamed()
{
    for (std::string_view name : { "conditionalsThatDoNotClose", "lineDirectives", "directivesOfAllKinds", "includeNext", "microsoftPragma",
                                   "pragmaMacroStackOfBuiltins", "importAfterInclude", "importOfMicrosoft", "namesWithASuffixOrAnEscape" })
        sameAsClang(name);
    const std::string tree = makeSourceTree({ { "m.cpp", "#pragma omp parallel   for\n"
                                                         "#define P _Pragma(\"omp \\\"critical\\\"\") x\n"
                                                         "P\n"
                                                         "#line 70 \"gen.y\"\n"
                                                         "a\n"
                                                         "#include \"h.h\"\n"
                                                         "b\n"
                                                         "#line 5\n"
                                                         "c\n"
                                                         "#if 0\n#pragma not read\n#endif\n" },
                                              { "h.h", "d\n#line 9\ne\n" } },
                                            true);
    CHECK(sameRows(expandedRows(tree, "m.cpp", true),
                   { "1:1  pragma  -  -  -  omp parallel for", "3:1  pragma  -  _Pragma<P  -  omp \"critical\"", "3:1  name  -  P  -  x", "5:1  name  -  -  -  a",
                     "h.h:1:1  name  -  -  -  d", "h.h:3:1  name  -  -  -  e", "7:1  name  -  -  -  b", "9:1  name  -  -  -  c" }));
    const JsonValue document = parseOutput(tokensIn(tree, { "m.cpp", "--expanded", "--json" }));
    CHECK(sameRows(members(document, "tokens", { "line", "spelling", "presumedLine", "presumedFile" }),
                   { "1 omp parallel for - -", "3 omp \"critical\" - -", "3 x - -", "5 a 70 gen.y", "1 d - -", "3 e 9 -", "7 b 72 gen.y", "9 c 5 gen.y" }));
    removeTree(tree);
}

// What the scanner cannot make a token or a literal of is named where the program holds it, and
// nowhere else: fixtures/tokens has clang's tokens for each. A macro named NULL is one null
// whatever its header spells it as, also through another macro; a NULL or a `true` of C that no
// macro defines is a literal only after an `#include` forge did not read, whose header may define
// it. The strings a joined string was made of keep their places and their calls, and a `#line`
// after one still counts from the right token.
void literalsAreNamedFoldedAndKeptInPieces()
{
    for (std::string_view name : { "splices", "spliceInARawDelimiter", "quotesWithoutEnd", "rawWithoutEnd", "commentWithoutEnd", "commentWithoutEndInAnInactiveBranch", "rawInAnInactiveBranch", "rawDelimiters",
                                   "lexedAsCxx03", "lexedAsCxx11", "lexedAsCxx14", "lexedAsCxx17", "lexedAsCxx20", "lexedAsCxx23", "lexedAsgnuxx03", "lexedAsC89", "lexedAsGnu89",
                                   "lexedAsC99", "lexedAsGnu99", "lexedAsC11", "lexedAsC17", "lexedAsGnu17", "lexedAsC23", "lexedAsCxxOfWindows", "lexedAsCOfWindows", "numerals",
                                   "numeralsOfC", "numeralsOfWindows", "characters", "charactersOfC", "strings", "identifiers", "identifiersOfC17", "identifiersOfC99",
                                   "importedHeaders", "importedHeaderInAnIncludedFile", "importedHeadersOfMacros", "scopeInC23" })
        sameAsClang(name);
    const std::string tree = makeSourceTree({ { "n.c", "#define NULL ((void*)0)\n#define F(x) x\nNULL F(NULL)\n#undef NULL\nNULL true\n#include <stddef.h>\nNULL true\n" },
                                              { "s.cpp", "#define S \"m\"\nauto a = \"x\" S\n  L\"y\";\n#line 100\nint b;\n" },
                                              { "mixed.cpp", "auto c = u8\"p\" L\"q\";\nauto d = \"r\"_a \"s\"_b;\n" },
                                              { "branches.cpp", "\"p\"\n#if 0\n\"q\"\n#elif 0\n\"r\"\n#else\n\"s\"\n#endif\n" },
                                              { "w.cpp", "auto s = \"a\"\n  L\"c\";\n" },
                                              { "undone.cpp", "#include \"missing.h\"\nNULL\n#undef NULL\nNULL\n#include \"other.h\"\nNULL\n" },
                                              { "interleaved.cpp", "auto s = \"a\" \"b\"\n#if 0\n\"x\" \"y\"\n#endif\n\"c\";\n" } },
                                            true);
    // A C before C23, where `true` is no keyword: without a command n.c would be C23.
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"n.c\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=gnu17\",\"-c\",\"n.c\"]}]");
    CHECK(sameRows(expandedRows(tree, "n.c"), { "literal  NULL  NULL  -  NULL", "literal  NULL  NULL<F  -  NULL", "name  -  -  -  NULL", "name  -  -  -  true",
                                                "literal  NULL  -  -  NULL", "literal  true  -  -  true" }));
    // A `NULL` undefined after the header that may have defined it is a name until another such
    // header.
    CHECK(sameRows(expandedRows(tree, "undone.cpp"), { "literal  NULL  -  -  NULL", "name  -  -  -  NULL", "literal  NULL  -  -  NULL" }));
    const JsonValue document = parseOutput(tokensIn(tree, { "s.cpp", "--expanded", "--json" }));
    CHECK(sameRows(members(document, "tokens", { "line", "spelling", "presumedLine" }),
                   { "2 auto -", "2 a -", "2 = -", "2 \"x\" \"m\" L\"y\" -", "3 ; -", "5 int 100", "5 b 100", "5 ; 100" }));
    const JsonValue* tokens = document.get("tokens");
    if (tokens != nullptr && tokens->isArray() && tokens->arrVal.size() == 8)
        CHECK(sameRows(members(tokens->arrVal[3], "pieces", { "line", "column", "spelling", "invocation" }), { "2 10 \"x\" -", "2 14 \"m\" 0", "3 3 L\"y\" -" }));
    // The file as written has them too.
    const JsonValue written = parseOutput(tokensIn(tree, { "w.cpp", "--json" }));
    const JsonValue* writtenTokens = written.get("tokens");
    CHECK(writtenTokens != nullptr && writtenTokens->isArray() && writtenTokens->arrVal.size() == 5);
    if (writtenTokens != nullptr && writtenTokens->isArray() && writtenTokens->arrVal.size() == 5)
        CHECK(sameRows(members(writtenTokens->arrVal[3], "pieces", { "line", "column", "spelling" }), { "1 10 \"a\"", "2 3 L\"c\"" }));
    const Result mixed = tokensIn(tree, { "mixed.cpp", "--expanded" });
    CHECK(mixed.code == 1 && mixed.err.find("mixed.cpp:1: strings joined across two prefixes or two suffixes: u8\"p\" L\"q\"\n") != std::string::npos);
    // Two user-defined suffixes that differ are as two prefixes (clang: "differing user-defined
    // suffixes").
    CHECK(mixed.err.find("mixed.cpp:2: strings joined across two prefixes or two suffixes: \"r\"_a \"s\"_b\n") != std::string::npos);
    // The program's strings join across an inactive branch; the strings of two inactive arms do not
    // join each other.
    CHECK(sameRows(expandedRows(tree, "branches.cpp"), { "literal  STR  -  -  \"p\" \"s\"", "literal  STR  -  !2  \"q\"", "literal  STR  -  !4  \"r\"" }));
    // Each joined string has its own pieces, also where an inactive branch's strings join between
    // them.
    const JsonValue interleaved = parseOutput(tokensIn(tree, { "interleaved.cpp", "--expanded", "--json" }));
    const JsonValue* joined = interleaved.get("tokens");
    CHECK(joined != nullptr && joined->isArray() && joined->arrVal.size() == 6);
    if (joined != nullptr && joined->isArray() && joined->arrVal.size() == 6) {
        CHECK(sameRows(members(joined->arrVal[3], "pieces", { "spelling" }), { "\"a\"", "\"b\"", "\"c\"" }));
        CHECK(sameRows(members(joined->arrVal[4], "pieces", { "spelling" }), { "\"x\"", "\"y\"" }));
    }
    removeTree(tree);
}

// A condition is computed as clang computes it. A call of a name that is no macro, a number or a
// character with a user's suffix and a question without its operand are problems and the condition
// is false; an overflow whose value is used and a decimal number too large for a signed type are
// problems and the value is clang's. A character has the sign its type has on the unit's target,
// `true` is a name in C before 2023, and a `defined` that a macro made is the operator.
// `__has_include` expands its operand and reads `<...>` as one name on the line of an `#if`, and
// outside a directive it is a problem; the other questions give clang's answers for the unit's
// target and standard, as numbers wherever they stand.
void conditionsAreComputedAsClangComputesThem()
{
    for (std::string_view name :
         { "conditionsClangRejects", "conditionArithmetic", "conditionCharacters", "conditionCharactersOfCxx20", "conditionCharactersOfArm",
           "conditionCharactersOfWindows", "trueIsANameInC17", "trueIsTrueInC23", "definedOutOfAMacro", "filesAsked", "compilerAnswers",
           "compilerAnswersOfWindows", "compilerAnswersOfC23", "conditionCharactersOfC23" })
        sameAsClang(name);
    // `__has_embed` asks of bytes: a file of a byte order mark alone has three, as clang has it.
    const std::string embed = makeSourceTree({ { "bom.bin", "\xEF\xBB\xBF" }, { "none.bin", "" }, { "m.cpp", "#if __has_embed(\"bom.bin\") == 1 && __has_embed(\"none.bin\") == 2\nyes\n#endif\n" } }, true);
    CHECK(expandedText(embed, "m.cpp") == "yes");
    removeTree(embed);
}

// What clang takes with an error and forge refuses: a user's suffix on a number or a character,
// more than a name in a question, and an operand nested deeper than the evaluator goes (201 arms of
// `?:`, also with 100,000 more `?`; 200 parentheses still evaluate), which is a problem and not a
// crash. A header in angle brackets that forge does not find is taken as there where clang, which
// has the system's headers, says it is not; `<NAME>` is one name, in which no macro is replaced.
void conditionsForgeRefusesAreNamed()
{
    std::string deep = "#if ";
    for (int i = 0; i < 201; ++i)
        deep += "1 ? ";
    deep += "1";
    for (int i = 0; i < 201; ++i)
        deep += " : 0";
    // Past the bound a `?` is read no further, however many follow.
    std::string questions = "#if ";
    for (int i = 0; i < 201; ++i)
        questions += "1 ? ";
    for (int i = 0; i < 100000; ++i)
        questions += "? ";
    const std::string tree = makeSourceTree({ { "m.cpp", "#if 'a'_x\nno1\n#endif\n"
                                                         "#if __has_feature(cxx_rtti extra)\nno2\n#endif\n" +
                                                             deep +
                                                             "\nno3\n#endif\n"
                                                             "#if 12_km\nno4\n#endif\n"
                                                             "#define NAME vector\n"
                                                             "#if __has_include(<NAME>)\nyes5\n#endif\n"
                                                             "#if " +
                                                             std::string(200, '(') + "1" + std::string(200, ')') + "\nyes6\n#endif\n" + questions + "\nno7\n#endif\n" } },
                                            true);
    CHECK(expandedText(tree, "m.cpp",
                       { "forge tokens: m.cpp:1: character in a condition with the suffix _x", "forge tokens: m.cpp:4: operand that cannot be read of __has_feature",
                         "forge tokens: m.cpp:7: condition that cannot be evaluated", "forge tokens: m.cpp:10: number in a condition with the suffix _km",
                         "forge tokens: m.cpp:20: condition that cannot be evaluated" }) == "yes5 yes6");
    const Result run = tokensIn(tree, { "m.cpp", "--expanded", "--json" });
    CHECK(run.code == 1 && unwalked(run.err).ends_with(" undefined macros in conditions, 1 headers taken as present, 0 compiler queries without an answer\n"
                                                       "forge tokens: m.cpp:1: character in a condition with the suffix _x\n"
                                                       "forge tokens: m.cpp:4: operand that cannot be read of __has_feature\n"
                                                       "forge tokens: m.cpp:7: condition that cannot be evaluated\n"
                                                       "forge tokens: m.cpp:10: number in a condition with the suffix _km\n"
                                                       "forge tokens: m.cpp:20: condition that cannot be evaluated\n"));
    CHECK(sameRows(members(parseOutput(run), "assumed", { "header", "count" }), { "<NAME> 1" }));
    removeTree(tree);
}

// The summary counts what a unit's conditions rested on: each macro they asked for that no file
// defines, every one of a condition and not its first; each question to the compiler, and each of
// them clang's answers do not hold, which is taken as 0; each header in angle brackets that a
// `__has_include` did not find and took as the system's; each `defined` out of a macro.
void whatConditionsRestOnIsCounted()
{
    const std::string tree = makeSourceTree({ { "h.h", "" },
                                              { "m.cpp", "#define A 3\n"
                                                         "#define B (A * 2)\n"
                                                         "#if B == 6 && defined(A) && !defined NOPE && (1 ? 2 : 0) == 2 && -1 < 0u == 0 && 'a' == 97 && 7 / 2 == 3 && (1 << 4 >> 2) == 4\n"
                                                         "yes1\n#else\nno1\n#endif\n"
                                                         "#if UNKNOWN\nno2\n#elif UNKNOWN == 0\nyes2\n#endif\n"
                                                         "#ifdef UNKNOWN\nno3\n#elifndef A\nno3b\n#else\nyes3\n#endif\n"
                                                         "#if 1 / 0\nno4\n#endif\n"
                                                         "#if 0 && 1 / 0\nno5\n#else\nyes5\n#endif\n"
                                                         "#if __cplusplus >= 201103L && defined(__cplusplus)\nyes6\n#endif\n"
                                                         "#if __has_include(\"h.h\") && !__has_include(\"nowhere.h\") && __has_include(<lib/vector>)\nyes7\n#endif\n"
                                                         "#ifndef LATER\n#define LATER\n#endif\n"
                                                         "#if defined(__clang__) && __clang_major__ > 3\nyes8\n#endif\n"
                                                         "#if defined(__has_feature) && __has_feature(cxx_rtti) && !__has_feature(no_such_feature)\nyes9\n#endif\n"
                                                         "#if FIRST || SECOND || FIRST\nno10\n#endif\n"
                                                         "#define DEFINED defined(A)\n"
                                                         "#if DEFINED && __has_include(<lib/vector>) && __has_include(<lib/map>)\nyes11\n#endif\n" } },
                                            true);
    CHECK(expandedText(tree, "m.cpp", { "forge tokens: m.cpp:20: condition that cannot be evaluated" }) == "yes1 yes2 yes3 yes5 yes6 yes7 yes8 yes9 yes11");
    const Result run = tokensIn(tree, { "m.cpp", "--expanded", "--json" });
    const JsonValue document = parseOutput(run);
    // LATER was asked for before its #define and is no macro nobody defines.
    CHECK(member(document, "conditions") == 14 && member(document, "undefinedInConditions") == 6);
    CHECK(sameRows(members(document, "undefined", { "macro", "count" }), { "UNKNOWN 3", "FIRST 1", "NOPE 1", "SECOND 1" }));
    CHECK(member(document, "queriesAsked") == 2 && sameRows(members(document, "queries", { "macro", "count" }), { "__has_feature 2" }));
    CHECK(member(document, "queriesUnanswered") == 1 && sameRows(members(document, "unanswered", { "query", "count" }), { "__has_feature(no_such_feature) 1" }));
    CHECK(member(document, "headersAssumed") == 3 && sameRows(members(document, "assumed", { "header", "count" }), { "<lib/vector> 2", "<lib/map> 1" }));
    CHECK(member(document, "definedFromExpansion") == 1);
    CHECK(run.code == 1 && run.err.find("forge tokens: m.cpp:20: condition that cannot be evaluated\n") != std::string::npos);
    CHECK(run.err.find(" 6 undefined macros in conditions, 3 headers taken as present, 1 compiler queries without an answer\n") != std::string::npos);
    // The preprocessing's own time is said apart from printing, for a comparison with a compiler.
    CHECK(run.err.starts_with("forge tokens: preprocessed in ") && run.err.find(" ms, of which reading files ") != std::string::npos);
    removeTree(tree);
}

// Branches nest and each arm is recorded with its parent; an inactive branch is only scanned, so an
// unbalanced quote or brace in it harms nothing, its tokens are kept and marked, and its #define
// defines nothing.
void inactiveBranchesAreMarkedAndTheirDirectivesIgnored()
{
    const std::string tree = makeSourceTree({ { "b.cpp", "#define ON 1\n#if ON\na\n#if 0\nit's \"unbalanced {\n#define HIDDEN 1\n#if ON\nnested\n#endif\n"
                                                         "#else\nb HIDDEN\n#endif\n#elif ON\nc\n#endif\nd\n" } },
                                            true);
    CHECK(sameRows(expandedRows(tree, "b.cpp"), { "name  -  -  2  a", "name  -  -  !4  it", "other  -  -  !4  's \"unbalanced {", "name  -  -  !7  nested", "name  -  -  10  b", "name  -  -  10  HIDDEN", "name  -  -  !13  c", "name  -  -  -  d" }));
    const JsonValue document = parseOutput(tokensIn(tree, { "b.cpp", "--expanded", "--json" }));
    CHECK(sameRows(members(document, "branches", { "line", "arm", "active", "parent", "condition" }),
                   { "2 0 true - #if ON", "4 0 false 0 #if 0", "7 0 false 1 #if ON", "10 1 true 0 #else", "13 1 false - #elif ON" }));
    // The arms of one conditional share its group, the branch of its `#if`, and each says where its
    // directive stands.
    CHECK(sameRows(members(document, "branches", { "group", "file", "line", "column" }), { "0 b.cpp 2 1", "1 b.cpp 4 1", "2 b.cpp 7 1", "1 b.cpp 10 1", "0 b.cpp 13 1" }));
    removeTree(tree);
}

// An include is read where it stands, tokens and macros: its macros are there after it and not
// before. A header with `#pragma once` or an include guard is read once a unit, and every unit of a
// run reads it. A header with neither is read every time, with the macros of that place. A header
// found nowhere is counted and skipped.
void includesAreReadInPlaceWithTheMacrosOfThePlace()
{
    const std::string tree = makeSourceTree({ { "main.cpp", "EARLY\n#include \"defs.h\"\n#include \"defs.h\"\n#include <absent/vector>\n#include \"sub/gone.h\"\nEARLY LATE\n"
                                                            "#define X(name) int name;\n#include \"list.def\"\n#undef X\n#define X(name) name = 0;\n#include \"list.def\"\n" },
                                              { "defs.h", "#pragma once\n#define EARLY 1\n#define LATE 2\nint fromHeader;\n" },
                                              { "list.def", "X(alpha) X(beta)\n" },
                                              { "guard.h", "#ifndef GUARD_H\n#define GUARD_H\n#define G 5\n#endif\n" },
                                              { "one.c", "#include \"guard.h\"\n#include \"guard.h\"\nG\n" },
                                              { "two.c", "#include \"guard.h\"\nG\n" } });
    CHECK(expandedText(tree, "main.cpp") == "EARLY int fromHeader ; 1 2 int alpha ; int beta ; alpha = 0 ; beta = 0 ;");
    const Strings rows = expandedRows(tree, "main.cpp", true);
    CHECK(rows.size() == 20 && rows[1] == "defs.h:4:1  keyword  -  -  -  int" && rows[6] == "list.def:1:1  keyword  -  X  -  int" &&
          rows[7] == "list.def:1:3  name  -  (X)  -  alpha");
    CHECK(expandedText(tree, "one.c") == "5" && expandedText(tree, "two.c") == "5");

    const Result all = tokensIn(tree, { "--all", "--expanded" });
    CHECK(all.code == 0 && all.err.empty());
    CHECK(all.out.starts_with("files 5 (0 unreadable)\nlines 24\ntokens 25\nmacros defined 12\nmacro expansions 8\n"
                              "includes resolved 7: 5 read in place, 2 skipped by a guard or #pragma once\ntokens from included files 17\n"
                              "includes unresolved 2: \"sub/gone.h\" 1, <absent/vector> 1\nconditions 3\nundefined macros in conditions 0\n"
                              "compiler queries 0\ncompiler queries without an answer 0\nheaders taken as present 0\n"
                              "defined from a macro's expansion 0\ntruncated 0\nproblems 0\nseconds "));
    const Result scanned = tokensIn(tree, { "--all", "--json" });
    const JsonValue document = parseOutput(scanned);
    CHECK(member(document, "files") == 5 && member(document, "lines") == 24 && member(document, "tokens") == 80 && document.get("macroExpansions") == nullptr);
    removeTree(tree);
}

// A file that cannot be read fails the run over the repository, as it fails a run on the file
// itself: it is named, counted, and the exit code is 2, with and without --expanded.
void anUnreadableFileFailsTheRunOverTheRepository()
{
    const std::string tree = makeSourceTree({ { "good.cpp", "int a;\n" }, { "bad.cpp", "int \xff;\n" } }, true);
    for (const bool expanded : { false, true }) {
        const Result run = expanded ? tokensIn(tree, { "--all", "--expanded" }) : tokensIn(tree, { "--all" });
        CHECK(run.code == 2 && run.out.starts_with("files 1 (1 unreadable)\nlines 1\ntokens 3\n"));
        CHECK(run.err.starts_with("forge tokens: ") && unwalked(run.err).ends_with("/bad.cpp: not valid UTF-8 at line 1, byte 5\n"));
    }
    removeTree(tree);
}

// An include is looked for beside the including file, then in the -I directories of the unit's
// entry in compile_commands.json, then, found nowhere, as the one file of the repository whose path
// ends with its name. Two such files are not chosen between: the include is not resolved, and
// named. The entry's -D and -std are the unit's too.
void includesResolveBesideThenRootsThenTheOnlyFile()
{
    const std::string tree = makeSourceTree(
        { { "src/main.cpp", "#include \"util.h\"\n#include \"only.h\"\n#include \"conf.h\"\n#include \"twin.h\"\nA B C FROM_DB __cplusplus\n" },
          { "inc/util.h", "#pragma once\n#define A root\n" },
          { "other/conf.h", "#pragma once\n#define C other\n" },
          { "deep/only.h", "#pragma once\n#define B only\n" },
          { "x/twin.h", "" },
          { "y/twin.h", "" },
          { "compile_commands.json", "[{\"directory\": \".\", \"file\": \"src/main.cpp\", \"arguments\": [\"" + testCompiler("clang++") + "\", \"--target=x86_64-unknown-linux-gnu\", \"--sysroot=" + testSysroot() + "\", \"-Iinc\", \"-DFROM_DB=7\", \"-std=c++20\", \"-c\", \"src/main.cpp\"]}]" } });
    // Found on disk, tracked or not.
    writeFixture(tree + "src/util.h", "#pragma once\n#define A beside\n");
    writeFixture(tree + "inc/conf.h", "#pragma once\n#define C root\n");
    Result run;
    withCurrentDirectory(tree + "src", [&] { run = runForge({ "tokens", "main.cpp", "--expanded", "--json" }); });
    const JsonValue document = parseOutput(run);
    CHECK(sameRows(members(document, "tokens", { "spelling" }), { "beside", "only", "root", "7", "202002L" }));
    CHECK(sameRows(members(document, "unresolved", { "header", "count" }), { "\"twin.h\" 1" }));
    CHECK(run.code == 0 && run.err.find("forge tokens: #include \"twin.h\": several files of the repository end with that name (1 include)\n") != std::string::npos);
    removeTree(tree);
}

// Makes link another name of the directory target: a junction on Windows, which needs no privilege,
// a symbolic link elsewhere. link, target: absolute, without a separator at the end.
bool linkDirectory(std::string link, std::string target)
{
#ifdef _WIN32
    std::replace(link.begin(), link.end(), '/', '\\');
    std::replace(target.begin(), target.end(), '/', '\\');
    const std::string arguments[] = { "/c", "mklink", "/J", link, target };
    return runProcessQuiet("C:\\Windows\\System32\\cmd.exe", arguments).value_or(1) == 0;
#else
    std::error_code error;
    std::filesystem::create_directory_symlink(target, link, error);
    return !error;
#endif
}

// For a Windows target a quoted header that is not beside the file including it is looked for
// beside the files that include that one, so what the search finds depends on them: inc/s.h read as
// a unit of its own finds no u.h, and z/main.c, which includes it, finds z/u.h after that as before
// it, as clang does.
void aSearchThatRestsOnTheIncludersIsMadeForEachOfThem()
{
    const std::string tree = makeSourceTree({ { "inc/s.h", "#include \"u.h\"\n" },
                                              { "z/u.h", "#define T int\n" },
                                              { "b/u.h", "#define T long\n" },
                                              { "z/main.c", "#include <s.h>\nT x;\n" } },
                                            true);
    writeFixture(tree + "compile_commands.json",
                 "[{\"directory\":\".\",\"file\":\"z/main.c\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-pc-windows-msvc\",\"-nostdlibinc\",\"-c\",\"z/main.c\"]},"
                                                                                                           "{\"directory\":\".\",\"file\":\"inc/s.h\",\"arguments\":[\"" +
                     testCompiler("clang++") + "\",\"--target=x86_64-pc-windows-msvc\",\"-nostdlibinc\",\"-c\",\"inc/s.h\"]}]");
    withCurrentDirectory(tree, [&] {
        SourceSession shared;
        SourceSession alone;
        SourceUnit header;
        SourceUnit after;
        SourceUnit own;
        CHECK(shared.start().has_value() && alone.start().has_value());
        CHECK(shared.preprocess("inc/s.h", header).has_value() && header.unresolved.size() == 1);
        CHECK(shared.preprocess("z/main.c", after).has_value() && alone.preprocess("z/main.c", own).has_value());
        CHECK(unitText(shared, after) == unitText(alone, own));
        std::string program;
        for (const SourceToken& token : after.tokens)
            program += std::string(shared.names().text(token.spelling)) + " ";
        CHECK(program == "int x ; ");
    });
    removeTree(tree);
}

// A search asks the file system about a path once a session: a directory that does not exist
// answers for every name under it, and a name no listing answers for (one with a `~`, which a file
// system may read as a short name) is asked about once, found or not. Two units in two directories
// search for two headers in directories that lack them: the one question is for `inc3/sub/h~.h`,
// where 14 were asked before (unit x: x/sub, inc1/sub and inc2/sub for each of the two names, and
// inc3/sub for the second; unit y the same again).
void aSearchAsksTheFileSystemOnceAPath()
{
    const std::string tree = makeSourceTree({ { "x/a.cpp", "#include \"sub/h.h\"\n#include \"sub/h~.h\"\n" },
                                              { "y/b.cpp", "#include \"sub/h.h\"\n#include \"sub/h~.h\"\n" },
                                              { "inc1/one.h", "" },
                                              { "inc2/two.h", "" },
                                              { "inc3/sub/h.h", "int h;\n" } },
                                            true);
    std::string entries;
    for (const std::string_view file : { "x/a.cpp", "y/b.cpp" })
        entries += std::string(entries.empty() ? "" : ",") + "{\"directory\":\".\",\"file\":\"" + std::string(file) +
                   "\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-Iinc1\",\"-Iinc2\",\"-Iinc3\",\"-c\",\"" + std::string(file) + "\"]}";
    writeFixture(tree + "compile_commands.json", "[" + entries + "]");
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        for (const std::string_view file : { "x/a.cpp", "y/b.cpp" }) {
            SourceUnit unit;
            CHECK(session.preprocess(file, unit).has_value() && unit.readings.size() == 2 && unit.unresolved.size() == 1);
        }
        CHECK(session.fileQueries() == 1);
    });
    removeTree(tree);
}

// A header is searched for where clang searches and in clang's order, and an `#include` line that
// names no header, or more than one, is a problem (the cases, with clang's tokens). `__FILE__` in a
// header is clang's spelling: the directory as it was named, this machine's separator, the name as
// the `#include` has it. The first file found ends the search: one that cannot be read, or that a
// link takes out of the repository, is a problem, and no later directory's file stands in for it.
// A file reached under two names, here through a link, is one file to `#pragma once`. Whether a
// name in another case, or with a dot at its end, is the file's is the file system's to say: it is
// on Windows and is not elsewhere, also beside a file with a name outside ASCII.
void includesSearchAsClangAndNameWhatTheyRefuse()
{
    for (std::string_view name : { "includeOrder", "includeOperands", "includeStackOfWindows", "includeStackSearchedAgain", "includeStackElsewhere", "fileNames" })
        sameAsClang(name);
    const std::string outside = makeSourceTree({ { "x.h", "secret\n" } }, true);
    const std::string tree = makeSourceTree(
        { { "src/main.c", "__FILE__\n#include \"h.h\"\n#include <i.h>\n#include \"lone.h\"\n" },
          { "src/h.h", "__FILE__\n#include \"sub/d.h\"\n" },
          { "src/sub/d.h", "__FILE__ __FILE_NAME__\n" },
          { "inc/i.h", "__FILE__\n" },
          { "deep/lone.h", "__FILE__\n" },
          { "q/bad.h", "\xff\n" },
          { "i/bad.h", "wrong\n" },
          { "bad.c", "#include \"bad.h\"\nafter\n" },
          { "real/o.h", "#pragma once\nonce\n" },
          { "real/t.h", "twice\n" },
          { "uni/u.h", "plain\n" },
          { "uni/\xc3\xa9.h", "accent\n" },
          { "cased.c", "#include \"real/t.h\"\n#include \"real/T.H\"\n#include \"real/t.h.\"\n#include \"real/O.H\"\n#include \"real/o.h\"\n"
                       "#include \"uni/u.h\"\n#include \"uni/U.h\"\n#include \"uni/\xc3\xa9.h\"\n#include \"uni/none.h\"\nend\n" },
          { "linked.c", "#include \"out/x.h\"\n#include \"alias/o.h\"\n#include \"real/o.h\"\n#include <o.h>\nend\n" },
          { "compile_commands.json", "[{\"directory\":\".\",\"file\":\"src/main.c\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-I./inc/\",\"-c\",\"src/main.c\"]},"
                                                                                                                                                                                                           "{\"directory\":\".\",\"file\":\"bad.c\",\"arguments\":[\"" +
                                         testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-iquote\",\"q\",\"-Ii\",\"-c\",\"bad.c\"]},"
                                                                                                                                           "{\"directory\":\".\",\"file\":\"linked.c\",\"arguments\":[\"" +
                                         testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-isystem\",\"alias\",\"-c\",\"linked.c\"]}]" } },
        true);
    const std::string separator = std::filesystem::path::preferred_separator == '/' ? "/" : "\\\\";
    // Adjacent strings: one token.
    CHECK(expandedText(tree, "src/main.c") ==
          "\"src/main.c\" \"src" + separator + "h.h\" \"src" + separator + "sub/d.h\" \"d.h\" \"./inc" + separator + "i.h\" \"deep/lone.h\"");
    const Result bad = tokensIn(tree, { "bad.c", "--expanded" });
    CHECK(bad.code == 1 && problemsNamed(bad).size() == 1 && sameRows(programOf(expandedRows(tree, "bad.c", false, problemsNamed(bad))), { "after" }));
    CHECK(bad.err.find("forge tokens: bad.c:1: header that cannot be read: ") != std::string::npos && bad.err.find("/q/bad.h: ") != std::string::npos);
#ifdef _WIN32
    CHECK(sameRows(programOf(expandedRows(tree, "cased.c")), { "twice", "twice", "twice", "once", "plain", "plain", "accent", "end" }));
#else
    CHECK(sameRows(programOf(expandedRows(tree, "cased.c")), { "twice", "once", "plain", "accent", "end" }));
#endif
    CHECK(linkDirectory(tree + "out", outside.substr(0, outside.size() - 1)) && linkDirectory(tree + "alias", tree + "real"));
    // A link that leads outside the repository leads to a header that is read as any other.
    CHECK(sameRows(programOf(expandedRows(tree, "linked.c")), { "secret", "once", "end" }));
    removeTree(tree);
    removeTree(outside);
    // An `#include_next` in a file found in an include directory goes on from the next one and does
    // not end at the one file of the repository that a plain `#include` falls back on, whichever of
    // the two comes first.
    const std::string next = makeSourceTree(
        { { "q/h.h", "#include_next <z.h>\nafter\n" },
          { "inc/z.h", "found\n" },
          { "m.cpp", "#include <z.h>\n#include \"h.h\"\nend\n" },
          { "n.cpp", "#include \"h.h\"\n#include <z.h>\nend\n" },
          { "compile_commands.json", "[{\"directory\":\".\",\"file\":\"m.cpp\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-iquote\",\"q\",\"-c\",\"m.cpp\"]},"
                                                                                                                                                                                                        "{\"directory\":\".\",\"file\":\"n.cpp\",\"arguments\":[\"" +
                                         testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-iquote\",\"q\",\"-c\",\"n.cpp\"]}]" } },
        true);
    CHECK(expandedText(next, "m.cpp") == "found after end" && expandedText(next, "n.cpp") == "after found end");
    removeTree(next);
    // One directory reached under two names, through `-I ./lib` and as the one file of the
    // repository: a header beside a file there has the name of the way its includer came.
    const std::string twice = makeSourceTree({ { "lib/x/a.h", "#include \"y.h\"\n" },
                                               { "lib/x/y.h", "__FILE__\n" },
                                               { "m.cpp", "#include <x/a.h>\n#include <a.h>\n" },
                                               { "compile_commands.json", "[{\"directory\":\".\",\"file\":\"m.cpp\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-I./lib\",\"-c\",\"m.cpp\"]}]" } },
                                             true);
    CHECK(expandedText(twice, "m.cpp") == "\"./lib" + separator + "x" + separator + "y.h\" \"lib/x" + separator + "y.h\"");
    removeTree(twice);
}

// A header that an include directory outside the repository has is read as one of the repository
// is: its macros and tokens are the unit's, and `__has_include` finds it.
void headersOutsideTheRepositoryAreRead()
{
    const std::string outside = slashes(makeSourceTree({ { "o.h", "#define FROM_O 1\nouter\n" }, { "sub/q.h", "q\n" } }, true));
    const std::string tree = makeSourceTree({ { "m.cpp", "#include <o.h>\n#if __has_include(<sub/q.h>)\n#include <sub/q.h>\n#endif\nFROM_O\n" } }, true);
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"m.cpp\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-I" + outside + "\",\"-c\",\"m.cpp\"]}]");
    CHECK(expandedText(tree, "m.cpp") == "outer q 1");
    const Result all = tokensIn(tree, { "--all", "--expanded" });
    CHECK(all.code == 0 && unwalked(all.err).empty() && all.out.find("includes resolved 2: 2 read in place") != std::string::npos);
    removeTree(tree);
    removeAll(outside);
}

// Where a compiler's headers are installed: on Windows the INCLUDE variable's directories, else the
// newest MSVC and Windows SDK, newest by the numbers of their versions and not by their text (14.39
// is newer than 14.4, 22621 than 9999), in either Program Files directory; on Linux gcc's
// directories, the newest libstdc++ and gcc (13 is newer than 9), of the triple that names linux,
// laid out as Debian or as Fedora lays them out.
void installedHeadersAreFoundFromTheirLayout()
{
    const std::string windows = slashes(makeTempDir());
    const std::string a = windows + "a";
    const std::string b = windows + "b";
    for (std::string_view file : { "a/Microsoft Visual Studio/2019/BuildTools/VC/Tools/MSVC/14.29.30133/include/vector",
                                   "b/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.39.33519/include/vector",
                                   "b/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.4.1/include/vector", "a/Windows Kits/10/Include/10.0.9999.0/ucrt/stdio.h",
                                   "b/Windows Kits/10/Include/10.0.22621.0/ucrt/stdio.h", "b/Windows Kits/10/Include/10.0.22621.0/um/windows.h",
                                   "b/Windows Kits/10/Include/10.0.22621.0/shared/sdkddkver.h" })
        writeSourceFile(windows, file, "");
    const std::vector<std::string> programFiles{ a, b };
    const std::string kit = b + "/Windows Kits/10/Include/10.0.22621.0/";
    CHECK(sameRows(windowsHeaderDirectories(std::nullopt, programFiles),
                   { b + "/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.39.33519/include", kit + "ucrt", kit + "um", kit + "shared" }));
    CHECK(sameRows(windowsHeaderDirectories("C:/x;;D:\\y\\", programFiles), { "C:/x", "D:\\y\\" }));
    CHECK(windowsHeaderDirectories(std::nullopt, std::vector<std::string>{ windows + "none" }).empty());
    removeAll(windows);

    const std::string debian = slashes(makeTempDir());
    for (std::string_view file : { "usr/include/c++/9/vector", "usr/include/c++/13/vector", "usr/include/c++/v1/vector", "usr/include/x86_64-linux-gnu/c++/13/bits/c++config.h",
                                   "usr/include/c++/13/backward/hash_map", "usr/lib/gcc/x86_64-elf/14/include/stddef.h", "usr/lib/gcc/x86_64-linux-gnu/9/include/stddef.h",
                                   "usr/lib/gcc/x86_64-linux-gnu/13/include/stddef.h", "usr/lib/gcc/aarch64-linux-gnu/14/include/stddef.h",
                                   "usr/include/x86_64-linux-gnu/sys/types.h", "usr/include/stdio.h" })
        writeSourceFile(debian, file, "");
    const std::string gcc = debian + "usr/lib/gcc/x86_64-linux-gnu/13/include";
    CHECK(sameRows(linuxHeaderDirectories(debian, "x86_64", false), { debian + "usr/include/c++/13", debian + "usr/include/x86_64-linux-gnu/c++/13", debian + "usr/include/c++/13/backward",
                                                                      gcc, debian + "usr/include/x86_64-linux-gnu", debian + "usr/include" }));
    CHECK(sameRows(linuxHeaderDirectories(debian, "x86_64", true), { gcc, debian + "usr/include/x86_64-linux-gnu", debian + "usr/include" }));
    writeSourceFile(debian, "usr/local/include/local.h", "");
    CHECK(sameRows(linuxHeaderDirectories(debian, "aarch64", true),
                   { debian + "usr/lib/gcc/aarch64-linux-gnu/14/include", debian + "usr/local/include", debian + "usr/include" }));
    removeAll(debian);
    const std::string fedora = slashes(makeTempDir());
    for (std::string_view file : { "usr/include/c++/14/vector", "usr/include/c++/14/x86_64-redhat-linux/bits/c++config.h",
                                   "usr/lib/gcc/x86_64-redhat-linux/14/include/stddef.h", "usr/include/stdio.h" })
        writeSourceFile(fedora, file, "");
    CHECK(sameRows(linuxHeaderDirectories(fedora, "x86_64", false), { fedora + "usr/include/c++/14", fedora + "usr/include/c++/14/x86_64-redhat-linux",
                                                                      fedora + "usr/lib/gcc/x86_64-redhat-linux/14/include", fedora + "usr/include" }));
    removeAll(fedora);
}

// The host's separator, which clang-cl puts between the parts of a path it makes.
constexpr std::string_view hostSeparator = std::filesystem::path::preferred_separator == '/' ? "/" : "\\";

// A path as clang-cl spells it: parts joined by the host's separator.
std::string spelled(std::initializer_list<std::string_view> parts)
{
    std::string path;
    for (std::string_view part : parts)
        path.append(path.empty() ? "" : hostSeparator).append(part);
    return path;
}

// The directories clang-cl derives from `/winsysroot` and its companions are those `clang-cl -v`
// (23.1.1, on Windows) lists for the same options over the same tree, each expected list copied
// from its output. A version is newest by its numbers, as clang's `VersionTuple` reads them:
// 14.100.0 is newer than 14.44 and 14.9, Windows Kits 10 than 9, and a name that is no version
// (15-preview) or no directory (16.0) is none; a version has up to five numbers, of which the
// second keeps 31 bits (15.2147483648 is 15.0), a fourth is below 2^20 and a fifth below 2^10. A
// version named is read so too (010.0.09.0 is 10.0.9.0) and its first number names the Windows
// Kits. The SDK's cppwinrt is searched from 10.0.17134 on, its ucrt only when MSVC's own has no
// stdlib.h. A directory the options name that is not there is a problem.
void msvcDirectoriesAreClangClsOwn()
{
    const std::string tree = slashes(makeTempDir());
    for (std::string_view file :
         { "root/VC/Tools/MSVC/14.9.1/include/stdlib.h", "root/VC/Tools/MSVC/14.44.35207/include/v.h", "root/VC/Tools/MSVC/14.100.0/include/v.h",
           "root/VC/Tools/MSVC/14.100.0/atlmfc/include/a.h", "root/VC/Tools/MSVC/15-preview/include/v.h", "root/VC/Tools/MSVC/16.0",
           "root/DIA SDK/include/d.h", "root/Windows Kits/9/Include/9.0/um/w.h", "root/Windows Kits/10/Include/10.0.17134.0/um/w.h",
           "root/Windows Kits/10/Include/10.0.9.0/ucrt/w.h", "root/Windows Kits/10/Include/10.0.9.0/shared/w.h", "root/Windows Kits/10/Include/10.0.9.0/um/w.h",
           "root/Windows Kits/10/Include/10.0.9.0/winrt/w.h", "root/Windows Kits/10/Include/10.0.9.0/cppwinrt/w.h", "root/Windows Kits/10/Include/10.0.26100.0/ucrt/w.h",
           "root/Windows Kits/10/Include/10.0.26100.0/shared/w.h", "root/Windows Kits/10/Include/10.0.26100.0/um/w.h",
           "root/Windows Kits/10/Include/10.0.26100.0/winrt/w.h", "root/Windows Kits/10/Include/10.0.26100.0/cppwinrt/w.h", "other/vc/include/v.h",
           "other/kit/Include/10.0.1.0/um/w.h", "other/kit/Include/10.0.20000.0/um/w.h", "edge/VC/Tools/MSVC/15.1/include/v.h",
           "edge/VC/Tools/MSVC/15.1.0.0.1/include/v.h", "edge/VC/Tools/MSVC/15.2147483648/include/v.h", "edge/VC/Tools/MSVC/99.0.0.1048576/include/v.h",
           "edge/VC/Tools/MSVC/99.0.0.0.1024/include/v.h", "edge/VC/Tools/MSVC/99.0.0.0.0.0/include/v.h", "other/old/Include/w.h" })
        writeSourceFile(tree, file, "");
    const std::string directory = tree.substr(0, tree.size() - 1);
    const std::string dia = spelled({ "root", "DIA SDK", "include" });
    const std::string kit = spelled({ "root", "Windows Kits", "10", "Include", "10.0.26100.0" });
    const Strings newest{ spelled({ "root", "VC", "Tools", "MSVC", "14.100.0", "include" }),
                          spelled({ "root", "VC", "Tools", "MSVC", "14.100.0", "atlmfc", "include" }),
                          spelled({ kit, "ucrt" }),
                          spelled({ kit, "shared" }),
                          spelled({ kit, "um" }),
                          spelled({ kit, "winrt" }),
                          spelled({ kit, "cppwinrt" }) };
    auto with = [&](Strings first, const Strings& rest) {
        first.insert(first.end(), rest.begin(), rest.end());
        return first;
    };
    // The directories of the options set, relative to the tree.
    auto read = [&](auto set) {
        MsvcOptions options;
        options.directory = directory;
        set(options);
        return msvcHeaderDirectories(options, InstalledMsvc{});
    };
    const MsvcDirectories plain = read([](MsvcOptions& o) { o.winsysroot = "root"; o.diaOfSysroot = true; });
    CHECK(sameRows(plain.directories, with({ dia }, newest)) && plain.problem.empty());
    // Versions named: 14.9.1 has stdlib.h, so no ucrt; 10.0.9.0 is before cppwinrt.
    const std::string old = spelled({ "root", "Windows Kits", "10", "Include", "10.0.9.0" });
    CHECK(sameRows(read([](MsvcOptions& o) { o.winsysroot = "root"; o.vctoolsversion = "14.9.1"; o.winsdkversion = "10.0.9.0"; o.diaOfSysroot = true; })
                       .directories,
                   { dia, spelled({ "root", "VC", "Tools", "MSVC", "14.9.1", "include" }), spelled({ old, "shared" }), spelled({ old, "um" }), spelled({ old, "winrt" }) }));
    // `/vctoolsdir` and `/winsdkdir`, which `/winsysroot` overrides, and a `/diasdkdir` without its
    // include directory.
    CHECK(sameRows(read([](MsvcOptions& o) { o.vctoolsdir = "other/vc"; o.winsdkdir = "other/kit"; }).directories,
                   { spelled({ "other/vc", "include" }), spelled({ "other/kit", "Include", "10.0.20000.0", "um" }) }));
    CHECK(sameRows(read([](MsvcOptions& o) { o.winsysroot = "root"; o.vctoolsdir = "other/vc"; o.winsdkdir = "other/kit"; o.diasdkdir = "other"; })
                       .directories,
                   newest));
    // `/X` leaves the DIA SDK's.
    CHECK(sameRows(read([](MsvcOptions& o) { o.winsysroot = "root"; o.diaOfSysroot = true; o.withoutLibraries = true; }).directories, { dia }));
    // Missing: the root, a version named, a version of the SDK named.
    const MsvcDirectories none = read([](MsvcOptions& o) { o.winsysroot = "none"; o.diaOfSysroot = true; });
    CHECK(none.directories.empty() && !none.problem.empty() && none.missing == "none");
    const MsvcDirectories noTools = read([](MsvcOptions& o) { o.winsysroot = "root"; o.vctoolsversion = "99.0"; o.diaOfSysroot = true; });
    CHECK(sameRows(noTools.directories, with({ dia }, Strings(newest.begin() + 2, newest.end()))) && noTools.missing == spelled({ "root", "VC", "Tools", "MSVC", "99.0" }));
    const MsvcDirectories noKit = read([](MsvcOptions& o) { o.winsysroot = "root"; o.winsdkversion = "10.0.17134"; o.diaOfSysroot = true; });
    CHECK(sameRows(noKit.directories, with({ dia }, Strings(newest.begin(), newest.begin() + 2))) &&
          noKit.missing == spelled({ "root", "Windows Kits", "10", "Include", "10.0.17134" }));
    const MsvcDirectories edge = read([](MsvcOptions& o) { o.winsysroot = "edge"; o.diaOfSysroot = true; });
    CHECK(sameRows(edge.directories, { spelled({ "edge", "VC", "Tools", "MSVC", "15.1.0.0.1", "include" }) }) &&
          edge.missing == spelled({ "edge", "Windows Kits", "Include" }));
    CHECK(sameRows(read([](MsvcOptions& o) { o.winsysroot = "root"; o.winsdkversion = "9.0"; o.diaOfSysroot = true; }).directories,
                   { dia, newest[0], newest[1], spelled({ "root", "Windows Kits", "9", "Include", "9.0", "um" }) }));
    CHECK(sameRows(read([](MsvcOptions& o) { o.winsysroot = "root"; o.winsdkversion = "010.0.09.0"; o.diaOfSysroot = true; }).directories,
                   { dia, newest[0], newest[1], spelled({ old, "ucrt" }), spelled({ old, "shared" }), spelled({ old, "um" }), spelled({ old, "winrt" }) }));
    // An SDK without versions, and a version of zeros, which is as none.
    CHECK(sameRows(read([](MsvcOptions& o) { o.vctoolsdir = "other/vc"; o.winsdkdir = "other/old"; }).directories,
                   { spelled({ "other/vc", "include" }), spelled({ "other/old", "Include" }) }));
    CHECK(sameRows(read([](MsvcOptions& o) { o.winsysroot = "root"; o.winsdkversion = "0"; o.diaOfSysroot = true; }).directories, with({ dia }, newest)));
    removeAll(tree);
}

// A clang-cl command's `/winsysroot` and its companions (`/vctoolsdir`, `/vctoolsversion`,
// `/winsdkdir`, `/winsdkversion`, `/diasdkdir`, the last of which and `/winsysroot` names the DIA
// SDK) are read in each spelling clang-cl takes (`/` or `-`, the value joined or the next argument,
// not through `/clang:`), their directories searched after those of `/external:I` and `/imsvc`;
// `/X` leaves them out, `-nostdinc` those of `/imsvc` too. One that is not there is a problem.
void clangClFindsMsvcInItsSysroot()
{
    const std::string outside = slashes(makeTempDir());
    for (const auto& [file, text] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
             { "root/VC/Tools/MSVC/14.9.1/include/v.h", "#define V old\n" },
             { "root/VC/Tools/MSVC/14.100.0/include/v.h", "#define V new\n" },
             { "root/VC/Tools/MSVC/14.100.0/include/o.h", "#define O msvc\n" },
             { "root/VC/Tools/MSVC/14.100.0/include/p.h", "#define P msvc\n" },
             { "root/Windows Kits/10/Include/10.0.26100.0/um/w.h", "#define W um\n" },
             { "root/Windows Kits/10/Include/10.0.17134.0/um/w.h", "#define W older\n" },
             { "dia/include/d.h", "#define D own\n" },
             { "root/DIA SDK/include/d.h", "#define D dia\n" },
             { "ims/o.h", "#define O imsvc\n" },
             { "ims/p.h", "#define P imsvc\n" },
             { "ext/o.h", "#define O external\n" } })
        writeSourceFile(outside, file, text);
    const std::string root = outside + "root";
    const std::string tree = makeSourceTree({ { "a.cpp", "#include <v.h>\n#include <w.h>\nV W\n" },
                                              { "b.cpp", "#include <v.h>\n#include <w.h>\nV W\n" },
                                              { "c.cpp", "#include <v.h>\nV\n" },
                                              { "d.cpp", "#include <o.h>\n#include <p.h>\nO P\n" },
                                              { "e.cpp", "#include <v.h>\n#include <d.h>\nV D\n" },
                                              { "f.cpp", "#include <p.h>\n#include <v.h>\nP V\n" },
                                              { "g.cpp", "#include <v.h>\nV\n" },
                                              { "h.cpp", "#include <v.h>\nV\n" },
                                              { "i.cpp", "#include <v.h>\n#include <w.h>\nV W\n" },
                                              { "j.cpp", "#include <d.h>\nD\n" } },
                                            true);
    std::string entries;
    for (const auto& [file, options] : std::initializer_list<std::pair<std::string_view, std::string>>{
             { "a.cpp", "\"-winsysroot\",\"" + root + "\"" },
             { "b.cpp", "\"/winsysroot" + root + "\",\"/vctoolsversion14.9.1\",\"/winsdkversion10.0.17134.0\"" },
             { "c.cpp", "\"/winsysroot\",\"" + root + "\",\"-vctoolsversion\",\"14.9.1\"" },
             { "d.cpp", "\"/imsvc" + outside + "ims\",\"/winsysroot\",\"" + root + "\",\"/external:I\",\"" + outside + "ext\"" },
             { "e.cpp", "\"/X\",\"/winsysroot\",\"" + root + "\"" },
             { "f.cpp", "\"-nostdinc\",\"/imsvc" + outside + "ims\",\"/winsysroot\",\"" + root + "\"" },
             { "g.cpp", "\"/clang:-winsysroot\",\"/clang:" + root + "\",\"/X\"" },
             { "h.cpp", "\"/winsysroot\",\"" + outside + "none\"" },
             { "i.cpp", "\"/vctoolsdir\",\"" + root + "/VC/Tools/MSVC/14.9.1\",\"/winsdkdir\",\"" + root + "/Windows Kits/10\"" },
             { "j.cpp", "\"/winsysroot\",\"" + root + "\",\"/diasdkdir\",\"" + outside + "dia\"" } })
        entries += std::string(entries.empty() ? "" : ",") + "{\"directory\":\".\",\"file\":\"" + std::string(file) +
                   "\",\"arguments\":[\"" + testCompiler("clang-cl") + "\",\"--target=x86_64-pc-windows-msvc\"," + options + ",\"/c\",\"" + std::string(file) + "\"]}";
    writeFixture(tree + "compile_commands.json", "[" + entries + "]");
    CHECK(expandedText(tree, "a.cpp") == "new um");
    CHECK(expandedText(tree, "b.cpp") == "old older");
    CHECK(expandedText(tree, "c.cpp") == "old");
    CHECK(expandedText(tree, "d.cpp") == "external imsvc");
    CHECK(expandedText(tree, "e.cpp") == "V dia");
    CHECK(expandedText(tree, "f.cpp") == "P V");
    CHECK(expandedText(tree, "g.cpp") == "V");
    CHECK(expandedText(tree, "i.cpp") == "old um");
    CHECK(expandedText(tree, "j.cpp") == "own");
    CHECK(expandedText(tree, "h.cpp", { "forge tokens: h.cpp:1: MSVC or Windows SDK directory that is not there: " + outside + "none" }) == "V");
    removeTree(tree);
    removeAll(outside);
}

// Without `/winsysroot` or `/vctoolsdir` a clang-cl command searches the MSVC and Windows SDK that
// clang-cl 23.1.1 finds on the machine (`installedMsvc`), each list from the environment copied
// from `clang-cl -v /E` over the same tree, and those of the scan of the Program Files directories,
// which stands in for clang's query of the Visual Studio setup API and of the registry, laid out as
// clang-cl lists an installed Visual Studio 2022 (MSVC's include and atlmfc\include, the SDK's
// ucrt, shared, um, winrt and cppwinrt). INCLUDE's directories, as written but for one separator at
// the end, then EXTERNAL_INCLUDE's, unless an option names MSVC, the SDK or a version of either;
// else MSVC from VCToolsInstallDir, VCINSTALLDIR, or the first directory of PATH with cl.exe beside
// link.exe that is a toolchain's bin, else the newest scanned (14.39 is newer than 14.4, and than
// 14.38 of another edition), with a version named under it; the SDK the newest scanned (22621 is
// newer than 9999 and 10240, which has no cppwinrt), with a version named as written. A run says
// once what it scanned; no MSVC or SDK found is a problem, and so is an INCLUDE of no directory
// that is there. `/X` and `-nostdlibinc` (through `/clang:`) leave out all but the DIA SDK's, and
// a command with `/winsysroot` reads nothing of the machine.
void clangClFindsAnInstalledMsvc()
{
    const std::string tree = makeTempDir();
    for (const auto& [file, text] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
             { "a/Microsoft Visual Studio/2019/BuildTools/VC/Tools/MSVC/14.29.30133/include/v.h", "#define V 2019\n" },
             { "a/Microsoft Visual Studio/2022/Professional/VC/Tools/MSVC/14.38.33130/include/v.h", "#define V professional\n" },
             { "b/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.39.33519/include/v.h", "#define V community\n" },
             { "b/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.39.33519/atlmfc/include/a.h", "" },
             { "b/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.4.1/include/v.h", "#define V older\n" },
             { "a/Windows Kits/10/Include/10.0.9999.0/ucrt/w.h", "#define W 9999\n" },
             { "b/Windows Kits/10/Include/10.0.10240.0/ucrt/w.h", "#define W 10240\n" },
             { "b/Windows Kits/10/Include/10.0.10240.0/um/u.h", "" },
             { "b/Windows Kits/10/Include/10.0.10240.0/cppwinrt/c.h", "" },
             { "b/Windows Kits/10/Include/10.0.22621.0/ucrt/w.h", "#define W 22621\n" },
             { "b/Windows Kits/10/Include/10.0.22621.0/shared/s.h", "" },
             { "b/Windows Kits/10/Include/10.0.22621.0/um/u.h", "" },
             { "b/Windows Kits/10/Include/10.0.22621.0/winrt/r.h", "" },
             { "b/Windows Kits/10/Include/10.0.22621.0/cppwinrt/c.h", "" },
             { "root/VC/Tools/MSVC/14.9.1/include/v.h", "" },
             { "root/Windows Kits/10/Include/10.0.26100.0/um/u.h", "" },
             { "inc1/i.h", "" },
             { "inc2/i.h", "" },
             { "ext/e.h", "" },
             { "dia/include/d.h", "#define D dia\n" },
             { "env/14.1/include/v.h", "" },
             { "vc/VC/include/v.h", "" },
             { "path/VC/Tools/MSVC/14.0/bin/Hostx64/x64/cl.exe", "" },
             { "path/VC/Tools/MSVC/14.0/bin/Hostx64/x64/link.exe", "" },
             { "old/VC/bin/cl.exe", "" },
             { "old/VC/bin/link.exe", "" },
             { "old/VC/bin/amd64/cl.exe", "" },
             { "old/VC/bin/amd64/link.exe", "" },
             { "alone/VC/bin/cl.exe", "" },
             { "internal/amd64ret/bin/amd64/cl.exe", "" },
             { "internal/amd64ret/bin/amd64/link.exe", "" },
             { "internal/amd64ret/inc/v.h", "" } })
        writeSourceFile(tree, file, text);
    const std::string top = tree.substr(0, tree.size() - 1);
    // The path of parts under the tree, as the environment and clang-cl spell it.
    auto at = [&](std::initializer_list<std::string_view> parts) {
        std::string path = top;
        for (std::string_view part : parts)
            path.append(hostSeparator).append(part);
        return path;
    };
    auto with = [](Strings first, const Strings& rest) {
        first.insert(first.end(), rest.begin(), rest.end());
        return first;
    };
    const Strings programFiles{ at({ "a" }), at({ "b" }) };
    const std::string tools = at({ "b", "Microsoft Visual Studio", "2022", "Community", "VC", "Tools", "MSVC", "14.39.33519" });
    const std::string kit = at({ "b", "Windows Kits", "10", "Include", "10.0.22621.0" });
    const Strings sdk{ spelled({ kit, "ucrt" }), spelled({ kit, "shared" }), spelled({ kit, "um" }), spelled({ kit, "winrt" }), spelled({ kit, "cppwinrt" }) };
    const Strings studio = with({ spelled({ tools, "include" }), spelled({ tools, "atlmfc", "include" }) }, sdk);
    const std::string noMsvc = "no MSVC found in the command (/winsysroot, /vctoolsdir), INCLUDE or EXTERNAL_INCLUDE (not read with /vctoolsversion, /winsdkdir or "
                               "/winsdkversion), VCToolsInstallDir, VCINSTALLDIR, PATH (cl.exe beside link.exe) or ProgramFiles and ProgramFiles(x86) (Microsoft Visual Studio)";
    const std::string noSdk = "no Windows SDK found in the command (/winsysroot, /winsdkdir) or ProgramFiles and ProgramFiles(x86) (Windows Kits/10/Include/<version>)";
    // The directories of a command with the options set, on a machine of environment.
    auto read = [&](const MsvcEnvironment& environment, auto set) {
        MsvcOptions options;
        options.directory = top;
        set(options);
        return msvcHeaderDirectories(options, installedMsvc(environment));
    };
    auto plain = [](MsvcOptions&) {};
    const MsvcDirectories scanned = read({ .programFiles = programFiles }, plain);
    CHECK(sameRows(scanned.directories, studio) && scanned.problem.empty() && scanned.toolsScanned && scanned.kitScanned);

    // INCLUDE first, as written, then EXTERNAL_INCLUDE, over all the rest.
    const std::string include = at({ "inc1" }) + std::string(hostSeparator) + ";;" + at({ "none" }) + ";" + at({ "inc2" });
    const std::string external = at({ "ext" });
    const std::string env = at({ "env", "14.1" }) + std::string(hostSeparator);
    const MsvcEnvironment everything{ .include = include, .externalInclude = external, .vcToolsInstallDir = env, .programFiles = programFiles };
    const MsvcDirectories listed = read(everything, plain);
    CHECK(sameRows(listed.directories, { at({ "inc1" }), at({ "inc2" }), external }) && listed.problem.empty() && !listed.toolsScanned && !listed.kitScanned);
    CHECK(sameRows(read({ .externalInclude = external, .programFiles = programFiles }, plain).directories, { external }));
    const MsvcDirectories nowhere = read({ .include = at({ "none" }), .programFiles = programFiles }, plain);
    CHECK(nowhere.directories.empty() && nowhere.problem == "no directory of INCLUDE or EXTERNAL_INCLUDE, which clang-cl reads in place of finding MSVC, is there");
    // A version named: not INCLUDE, and that version under what is scanned.
    const std::string older = at({ "b", "Microsoft Visual Studio", "2022", "Community", "VC", "Tools", "MSVC", "14.4.1" });
    CHECK(sameRows(read({ .include = include, .programFiles = programFiles }, [](MsvcOptions& o) { o.vctoolsversion = "14.4.1"; }).directories,
                   with({ spelled({ older, "include" }) }, sdk)));
    const std::string first = at({ "b", "Windows Kits", "10", "Include", "10.0.10240.0" });
    CHECK(sameRows(read({ .include = include, .programFiles = programFiles }, [](MsvcOptions& o) { o.winsdkversion = "10.0.10240.0"; }).directories,
                   { studio[0], studio[1], spelled({ first, "ucrt" }), spelled({ first, "um" }) }));

    // MSVC from VCToolsInstallDir over VCINSTALLDIR, PATH and the scan, then from VCINSTALLDIR.
    const std::string vc = at({ "vc", "VC" });
    const std::string toolsBin = spelled({ at({ "path", "VC", "Tools", "MSVC", "14.0" }), "bin", "Hostx64", "x64" });
    const MsvcDirectories fromEnvironment = read({ .vcToolsInstallDir = env, .vcInstallDir = vc, .path = toolsBin, .programFiles = programFiles }, plain);
    CHECK(sameRows(fromEnvironment.directories, with({ at({ "env", "14.1", "include" }) }, sdk)) && !fromEnvironment.toolsScanned && fromEnvironment.kitScanned);
    CHECK(sameRows(read({ .vcInstallDir = vc, .path = toolsBin, .programFiles = programFiles }, plain).directories, with({ spelled({ vc, "include" }) }, sdk)));
    // From PATH: the first directory with cl.exe beside link.exe that is a toolchain's bin, and the
    // name of its include directory.
    const std::string list = hostSeparator == "/" ? ":" : ";";
    auto onPath = [&](const std::string& path) {
        const InstalledMsvc found = installedMsvc({ .path = path });
        return found.tools + " " + std::string(found.toolsInclude);
    };
    CHECK(onPath(at({ "none" }) + list + at({ "alone", "VC", "bin" }) + list + toolsBin) == at({ "path", "VC", "Tools", "MSVC", "14.0" }) + " include");
    CHECK(onPath(at({ "old", "VC", "bin", "amd64" })) == at({ "old", "VC" }) + " include");
    CHECK(onPath(at({ "old", "VC", "bin" })) == at({ "old", "VC" }) + " include");
    CHECK(onPath(at({ "internal", "amd64ret", "bin", "amd64" })) == at({ "internal", "amd64ret" }) + " inc");
    CHECK(onPath(toolsBin + std::string(hostSeparator)) == " include");
    const MsvcDirectories internal = read({ .path = at({ "internal", "amd64ret", "bin", "amd64" }) }, plain);
    CHECK(sameRows(internal.directories, { at({ "internal", "amd64ret", "inc" }) }) && internal.problem == noSdk);

    // Nothing found, a directory named that is not there.
    const MsvcDirectories nothing = read({}, plain);
    CHECK(nothing.directories.empty() && nothing.problem == noMsvc);
    const MsvcDirectories missing = read({ .vcToolsInstallDir = at({ "none" }), .programFiles = programFiles }, plain);
    CHECK(sameRows(missing.directories, sdk) && missing.problem == "MSVC or Windows SDK directory that is not there:" && missing.missing == at({ "none" }));

    // `/X` leaves out all but the DIA SDK's; `/winsysroot` and `/winsdkdir` name their own.
    CHECK(read(everything, [](MsvcOptions& o) { o.withoutLibraries = true; }).directories.empty());
    const std::string dia = at({ "dia" });
    CHECK(sameRows(read(everything, [&](MsvcOptions& o) { o.diasdkdir = dia; o.withoutLibraries = true; }).directories, { spelled({ dia, "include" }) }));
    const std::string root = at({ "root" });
    auto rooted = [&](MsvcOptions& o) { o.winsysroot = root; };
    const MsvcDirectories alone = read({}, rooted);
    const MsvcDirectories machine = read(everything, rooted);
    CHECK(alone.directories.size() == 2 && sameRows(machine.directories, alone.directories) && !machine.toolsScanned && !machine.kitScanned);
    const std::string rootKit = spelled({ root, "Windows Kits", "10" });
    const MsvcDirectories ownKit = read({ .include = include, .programFiles = programFiles }, [&](MsvcOptions& o) { o.winsdkdir = rootKit; });
    CHECK(sameRows(ownKit.directories, { studio[0], studio[1], spelled({ rootKit, "Include", "10.0.26100.0", "um" }) }) && ownKit.toolsScanned && !ownKit.kitScanned);

    // A run reads them from the environment it was started with (`startingEnvironment`), here
    // without any, says once what it scanned, and names what it does not find. PATH keeps its
    // directories but those with a cl.exe, and git.
    std::string path;
    const std::string machinePath = environmentValue("PATH");
    for (std::string_view rest = machinePath; !rest.empty();) {
        const std::string_view entry = rest.substr(0, rest.find(list[0]));
        rest.remove_prefix(std::min(entry.size() + 1, rest.size()));
        std::error_code error;
        if (!std::filesystem::exists(pathFromUtf8(std::string(entry) + "/cl.exe"), error))
            path.append(path.empty() ? "" : list).append(entry);
    }
    const StartingEnvironment started = std::exchange(startingEnvironment(), StartingEnvironment{});
    const ScopedVariable variables[] = { { "INCLUDE", std::nullopt }, { "LIB", std::nullopt }, { "PATH", path }, { "ProgramFiles", programFiles[0] }, { "ProgramFiles(x86)", programFiles[1] } };
    // The INCLUDE of a fetched MSVC that forge sets once started is not one clang-cl would read.
#ifdef _WIN32
    const ScopedVariable cache("LOCALAPPDATA", top);
    const MsvcSysroot fetched = msvcSysroot(top);
    for (std::string_view rest = fetched.include; !rest.empty();) {
        const std::string directory(rest.substr(0, rest.find(';')));
        rest.remove_prefix(std::min(directory.size() + 1, rest.size()));
        std::filesystem::create_directories(pathFromUtf8(directory));
        writeFixture(directory + "\\v.h", "#define V fetched\n");
        writeFixture(directory + "\\w.h", "#define W fetched\n");
    }
    adoptFetchedMsvc();
    CHECK(environmentValue("INCLUDE") == fetched.include);
#else
    const ScopedVariable fetched("INCLUDE", at({ "inc1" }));
#endif
    const std::string units = makeSourceTree({ { "m.cpp", "#include <v.h>\n#include <w.h>\nV W\n" }, { "n.cpp", "#include <v.h>\n#include <d.h>\nV D\n" }, { "x.cpp", "#include <v.h>\n#include <w.h>\nV W\n" } },
                                             true);
    std::string entries;
    for (const auto& [file, option] : { std::pair{ "m.cpp", std::string("/c") }, std::pair{ "n.cpp", "/clang:-nostdlibinc\",\"/diasdkdir" + slashes(dia) },
                                        std::pair{ "x.cpp", std::string("/X") } })
        entries += std::string(entries.empty() ? "" : ",") + "{\"directory\":\".\",\"file\":\"" + file + "\",\"arguments\":[\"" + testCompiler("clang-cl") +
                   "\",\"--target=x86_64-pc-windows-msvc\",\"" + option + "\",\"" + file + "\"]}";
    writeFixture(units + "compile_commands.json", "[" + entries + "]");
    const Result run = tokensIn(units, { "m.cpp", "--expanded" });
    CHECK(run.code == 0 && sameRows(problemsNamed(run), { "forge tokens: MSVC and the Windows SDK found by scanning ProgramFiles and ProgramFiles(x86), in place of "
                                                          "clang-cl's query of the Visual Studio setup API and of the registry" }));
    CHECK(sameRows(programOf(printedRows(run)), { "community", "22621" }));
    CHECK(expandedText(units, "n.cpp") == "V dia");
    CHECK(expandedText(units, "x.cpp") == "V W");
    {
        const ScopedVariable none[] = { { "ProgramFiles", at({ "none" }) }, { "ProgramFiles(x86)", at({ "none" }) } };
        CHECK(expandedText(units, "m.cpp", { "forge tokens: m.cpp:1: " + noMsvc }) == "V W");
    }
    startingEnvironment() = started;
    removeTree(units);
    removeAll(tree);
}

// Runs test, then checks that the variables it sets, which later tests' child processes inherit
// (INCLUDE and LIB for a link, PATH, the Program Files directories, LOCALAPPDATA's toolchain
// cache), have the values they had before it, unset ones unset: a `forge run` link read a removed
// LIB when INCLUDE and LIB started unset. test: the test to run.
void leavesTheEnvironmentAsItFoundIt(void (*test)())
{
    const std::optional<std::string> include = getEnvVar("INCLUDE"), lib = getEnvVar("LIB"), path = getEnvVar("PATH"), programFiles = getEnvVar("ProgramFiles"),
                                     programFilesX86 = getEnvVar("ProgramFiles(x86)"), localAppData = getEnvVar("LOCALAPPDATA");
    test();
    CHECK(getEnvVar("INCLUDE") == include);
    CHECK(getEnvVar("LIB") == lib);
    CHECK(getEnvVar("PATH") == path);
    CHECK(getEnvVar("ProgramFiles") == programFiles);
    CHECK(getEnvVar("ProgramFiles(x86)") == programFilesX86);
    CHECK(getEnvVar("LOCALAPPDATA") == localAppData);
}

// A path as the host spells it: path's parts after the directory of the tree, made canonical as
// forge makes a compiler's file, joined by the host's separator.
std::string hostSpelled(const std::string& tree, std::initializer_list<std::string_view> parts)
{
    std::filesystem::path path = std::filesystem::canonical(pathFromUtf8(tree));
    for (std::string_view part : parts)
        path /= pathFromUtf8(part);
    const std::u8string text = path.make_preferred().u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

// A command's compiler searches its own headers, each list copied from `clang-cl -v` and `clang
// -v` (23.1.1, Windows) over the same tree with clang's binaries linked into llvm/bin: clang's
// resource directory (llvm/lib/clang/23/include, as clang spells it) after the directories of
// -isystem and /external:I and before those of /imsvc and of /winsysroot, and kept by /X;
// -nobuiltininc leaves it out, -nostdinc all but -I, -isystem, /external:I and -idirafter; the last
// -resource-dir names it instead, also through `/clang:` with its value behind another. clang names
// its own major; forge takes the newest that has an include directory (23 rather than 9, 30 for a
// clang whose 31 has none). A compiler path is under the command's directory, a bare name on PATH.
// A compiler that is not there, a clang without lib/clang, a compiler forge does not know and a
// -resource-dir without an include directory are problems; cl has no headers of its own.
void aCommandSearchesItsCompilersOwnHeaders()
{
    const std::string tree = slashes(makeTempDir());
    for (std::string_view file : { "llvm/bin/clang-cl.exe", "llvm/bin/clang.exe", "llvm/bin/clang", "llvm/bin/cc.exe", "llvm/lib/clang/9/include/o.h",
                                   "llvm/lib/clang/23/include/o.h", "newer/bin/clang.exe", "newer/lib/clang/30/include/o.h", "newer/lib/clang/31/lib/o.h",
                                   "bare/bin/clang.exe", "msvc/VC/Tools/MSVC/14.44.35207/include/o.h", "msvc/Windows Kits/10/Include/10.0.26100.0/ucrt/o.h",
                                   "msvc/Windows Kits/10/Include/10.0.26100.0/shared/o.h", "msvc/Windows Kits/10/Include/10.0.26100.0/um/o.h",
                                   "msvc/Windows Kits/10/Include/10.0.26100.0/winrt/o.h", "inc/o.h", "ims/o.h", "ext/o.h", "isys/o.h", "after/o.h", "rd/include/o.h" })
        writeSourceFile(tree, file, "");
    const std::string kit = spelled({ "msvc", "Windows Kits", "10", "Include", "10.0.26100.0" });
    const Strings msvc{ spelled({ "msvc", "VC", "Tools", "MSVC", "14.44.35207", "include" }), spelled({ kit, "ucrt" }), spelled({ kit, "shared" }),
                        spelled({ kit, "um" }), spelled({ kit, "winrt" }) };
    const std::string resource = hostSpelled(tree, { "llvm", "lib", "clang", "23", "include" });
    const std::string clangCl = tree + "llvm/bin/clang-cl.exe";
    const std::string clang = tree + "llvm/bin/clang.exe";
    auto with = [](Strings first, const Strings& rest) {
        first.insert(first.end(), rest.begin(), rest.end());
        return first;
    };
    auto search = [&](std::vector<std::string> arguments, bool c = false) {
        arguments.push_back(c ? "a.c" : "a.cpp");
        return commandSearchList(CompileCommand{ tree.substr(0, tree.size() - 1), c ? "a.c" : "a.cpp", std::move(arguments) }, c, tree);
    };
    // Each list equal to what the compiler lists, without a problem.
    auto lists = [&](std::vector<std::string> arguments, const Strings& expected, bool c = false) {
        const CommandSearch found = search(std::move(arguments), c);
        return sameRows(found.directories, expected) && found.problem.empty();
    };
    const std::vector<std::string> sysroot{ "/Iinc", "/imsvcims", "/winsysroot", "msvc" };
    auto clArguments = [&](std::initializer_list<std::string> more) {
        std::vector<std::string> arguments{ clangCl };
        arguments.insert(arguments.end(), sysroot.begin(), sysroot.end());
        arguments.insert(arguments.end(), more);
        return arguments;
    };
    CHECK(lists({ clangCl, "/Iinc", "/external:Iext", "/clang:-isystem", "/clang:isys", "/imsvcims", "/clang:-idirafter", "/clang:after", "/winsysroot", "msvc" },
                with(with({ "inc", "ext", "isys", resource, "ims" }, msvc), { "after" })));
    CHECK(lists(clArguments({ "/X" }), { "inc", resource, "ims" }));
    // clang drops one separator at the end of a directory (`clang-cl -v`: `/I a\\\` is `a\\`).
    CHECK(lists({ clangCl, "/X", "/Iinc//" }, { "inc/", resource }));
    CHECK(lists(clArguments({ "-nobuiltininc" }), with({ "inc", "ims" }, msvc)));
    CHECK(lists(clArguments({ "/clang:-nobuiltininc" }), with({ "inc", "ims" }, msvc)));
    CHECK(lists({ clangCl, "/Iinc", "/external:Iext", "/imsvcims", "/winsysroot", "msvc", "/clang:-idirafter", "/clang:after", "/clang:-nostdinc" }, { "inc", "ext", "after" }));
    CHECK(lists(clArguments({ "-resource-dir=rd" }), with({ "inc", spelled({ "rd", "include" }), "ims" }, msvc)));
    CHECK(lists(clArguments({ "/clang:-resource-dir", "/clang:rd" }), with({ "inc", spelled({ "rd", "include" }), "ims" }, msvc)));
    CHECK(lists(clArguments({ "/clang:-nostdlibinc" }), { "inc", resource, "ims" }));
    // For Linux, with a sysroot of nothing (`clang -v` gives the same lists).
    const std::vector<std::string> gnu{ "--target=x86_64-unknown-linux-gnu", "--sysroot=none", "-Iinc", "-isystem", "isys", "-idirafter", "after" };
    auto clangArguments = [&](std::string compiler, std::initializer_list<std::string> more) {
        std::vector<std::string> arguments{ std::move(compiler) };
        arguments.insert(arguments.end(), gnu.begin(), gnu.end());
        arguments.insert(arguments.end(), more);
        return arguments;
    };
    CHECK(lists(clangArguments(clang, {}), { "inc", "isys", resource, "after" }, true));
    CHECK(lists(clangArguments(clang, { "-nobuiltininc" }), { "inc", "isys", "after" }, true));
    CHECK(lists(clangArguments(clang, { "-nostdinc" }), { "inc", "isys", "after" }, true));
    CHECK(lists(clangArguments(clang, { "-resource-dir", "rd" }), { "inc", "isys", spelled({ "rd", "include" }), "after" }, true));
    CHECK(lists(clangArguments(clang, { "-resource-dir", "rd", "-resource-dir=llvm/lib/clang/9" }), { "inc", "isys", "llvm/lib/clang/9" + std::string(hostSeparator) + "include", "after" }, true));
    // Not compared with a clang: another major, a relative path, a bare name, cl.
    CHECK(lists(clangArguments(tree + "newer/bin/clang.exe", {}), { "inc", "isys", hostSpelled(tree, { "newer", "lib", "clang", "30", "include" }), "after" }, true));
    CHECK(lists(clangArguments("llvm/bin/clang.exe", {}), { "inc", "isys", resource, "after" }, true));
    {
        ScopedVariable path("PATH", tree + "none" + (hostSeparator == "/" ? ":" : ";") + tree + "llvm/bin");
        CHECK(lists(clangArguments("clang", {}), { "inc", "isys", resource, "after" }, true));
    }
    CHECK(lists({ "cl.exe", "/X", "/Iinc" }, { "inc" }));
    auto problem = [&](std::vector<std::string> arguments) { return search(std::move(arguments), true).problem; };
    CHECK(problem(clangArguments(tree + "none/clang.exe", {})) == "compiler that is not on this machine: " + tree + "none/clang.exe");
    CHECK(problem(clangArguments(tree + "bare/bin/clang.exe", {})) ==
          "clang without its own headers, no lib/clang/<version>/include under: " + slashes(hostSpelled(tree, { "bare" })));
    // clang's GNU driver for another target than Linux, MinGW and MSVC among them, searches its
    // system's directories, which forge does not derive; with -nostdlibinc none.
    CHECK(problem(clangArguments(clang, { "--target=x86_64-w64-windows-gnu" })) == "clang for a target whose system headers forge does not look for: x86_64-w64-windows-gnu");
    CHECK(problem(clangArguments(clang, { "--target=x86_64-pc-windows-msvc" })) == "clang for a target whose system headers forge does not look for: x86_64-pc-windows-msvc");
    CHECK(problem(clangArguments(clang, { "--target=x86_64-pc-windows-msvc", "-nostdlibinc" })).empty());
    CHECK(problem(clangArguments(tree + "llvm/bin/cc.exe", {})) == "compiler whose own headers forge does not know: " + slashes(hostSpelled(tree, { "llvm", "bin", "cc.exe" })));
    const CommandSearch named = search(clangArguments(clang, { "-resource-dir=none" }), true);
    CHECK(sameRows(named.directories, { "inc", "isys", "after" }) && named.problem == "-resource-dir without an include directory: none");
    // A missing compiler is named where it is read, and nothing of it is looked for under
    // -nostdinc.
    const std::string units = makeSourceTree({ { "a.cpp", "#include <o.h>\n" }, { "b.cpp", "#include <o.h>\n" } }, true);
    writeFixture(units + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"a.cpp\",\"arguments\":[\"" + tree + "none/clang.exe\",\"-I" + tree +
                                                      "inc\",\"-c\",\"a.cpp\"]},{\"directory\":\".\",\"file\":\"b.cpp\",\"arguments\":[\"" + tree +
                                                      "none/clang.exe\",\"-nostdinc\",\"-I" + tree + "inc\",\"-c\",\"b.cpp\"]}]");
    CHECK(expandedText(units, "a.cpp", { "forge tokens: a.cpp:1: compiler that is not on this machine: " + tree + "none/clang.exe" }).empty());
    CHECK(expandedText(units, "b.cpp").empty());
    removeTree(units);
    removeAll(tree);
}

// clang's endian.h is the system's when a directory after clang's own has one, and its own macros
// otherwise: `__has_include_next` and `#include_next` from clang's resource directory look in the
// directories after it. Checked against `clang -E` (23.1.1) over the same tree with clang's own
// endian.h, whose branches this one has.
void clangsEndianHeaderDefersToTheSystems()
{
    const std::string outside = slashes(makeTempDir());
    writeSourceFile(outside, "llvm/bin/clang.exe", "");
    writeSourceFile(outside, "llvm/lib/clang/23/include/endian.h",
                    "#ifndef __CLANG_ENDIAN_H\n#define __CLANG_ENDIAN_H\n#if __has_include_next(<endian.h>)\n#include_next <endian.h>\n#else\n#define BYTE_ORDER "
                    "__BYTE_ORDER__\n#endif\n#endif\n");
    writeSourceFile(outside, "sys/endian.h", "#define BYTE_ORDER system\n");
    const std::string tree = slashes(makeSourceTree({ { "a.c", "#include <endian.h>\nBYTE_ORDER\n" }, { "b.c", "#include <endian.h>\nBYTE_ORDER\n" } }, true));
    std::string entries;
    for (const auto& [file, options] : { std::pair{ "a.c", "" }, std::pair{ "b.c", "\"-idirafter\",\"sys\"," } })
        entries += std::string(entries.empty() ? "" : ",") + "{\"directory\":\"" + outside + "\",\"file\":\"" + tree + file + "\",\"arguments\":[\"llvm/bin/clang.exe\"," +
                   "\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=none\"," + options + "\"-c\",\"" + tree + file + "\"]}";
    writeFixture(tree + "compile_commands.json", "[" + entries + "]");
    CHECK(expandedText(tree, "a.c") == "1234");
    CHECK(expandedText(tree, "b.c") == "system");
    removeTree(tree);
    removeAll(outside);
}

// clang's `__building_module(name)`, which its own stddef.h asks, is 0 and answered: forge builds
// no module.
void buildingModuleIsZero()
{
    const std::string tree = makeSourceTree({ { "m.c", "#if __building_module(_Builtin_stddef)\nyes\n#else\nno\n#endif\n" } }, true);
    CHECK(expandedText(tree, "m.c") == "no");
    const Result all = tokensIn(tree, { "--all", "--expanded" });
    CHECK(all.out.find("\ncompiler queries 1: __building_module 1\ncompiler queries without an answer 0\n") != std::string::npos);
    removeTree(tree);
}

// clang's own stddef.h, read from the pinned LLVM's resource directory through a command that names
// its clang, gives the tokens `clang -E` (23.1.1, --target=x86_64-unknown-linux-gnu) gives: its
// headers ask `__building_module`, which is 0. Skipped, and said so, without the pinned LLVM.
void clangsOwnStddefReadsAsClangDoes()
{
#ifdef _WIN32
    const std::string clang = toolchainDirectory(toolchainCacheRoot()) + "\\clang.exe";
#else
    const std::string clang = toolchainDirectory(toolchainCacheRoot()) + "/clang";
#endif
    std::error_code error;
    if (toolchainCacheRoot().empty() || !std::filesystem::is_regular_file(pathFromUtf8(clang), error)) {
        skip("no pinned LLVM in the toolchain cache (clangsOwnStddefReadsAsClangDoes)");
        return;
    }
    const std::string tree = makeSourceTree({ { "s.c", "#include <stddef.h>\nsize_t n = sizeof(ptrdiff_t) + offsetof(struct S, m);\nmax_align_t* p;\n" } }, true);
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"s.c\",\"arguments\":[\"" + slashes(clang) +
                                                     "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=none\",\"-c\",\"s.c\"]}]");
    CHECK(expandedText(tree, "s.c") ==
          "typedef long int ptrdiff_t ; typedef long unsigned int size_t ; typedef int wchar_t ; typedef struct { long long __clang_max_align_nonce1 __attribute__ ( "
          "( __aligned__ ( __alignof__ ( long long ) ) ) ) ; long double __clang_max_align_nonce2 __attribute__ ( ( __aligned__ ( __alignof__ ( long double ) ) "
          ") ) ; } max_align_t ; size_t n = sizeof ( ptrdiff_t ) + __builtin_offsetof ( struct S , m ) ; max_align_t * p ;");
    removeTree(tree);
}

// What gcc writes to stderr under `-E -v` on empty input, around its two lists: quote, the
// directories of `#include "..."` alone; angled, those of both forms. end: its line end.
std::string gccSaid(const Strings& quote, const Strings& angled, std::string_view end = "\n")
{
    std::string text = "Using built-in specs.\n";
    text.append("ignoring nonexistent directory \"/none\"").append(end).append("#include \"...\" search starts here:").append(end);
    for (const std::string& directory : quote)
        text.append(" ").append(directory).append(end);
    text.append("#include <...> search starts here:").append(end);
    for (const std::string& directory : angled)
        text.append(" ").append(directory).append(end);
    return text.append("End of search list.").append(end);
}

// A gcc command searches, after its -I directories, the directories its gcc lists under `-E -v` in
// that order, the C list for C and for C++ under -nostdinc++, and none under -nostdinc; a directory
// listed for `#include "..."` alone only for that form. Each directory's o.h names it and includes
// the next, so a unit's text is the list. Ubuntu 24.04 (GitHub's runner): g++ is gcc 13 and lists
// 13's directories, though gcc 14's are beside them, the newest that forge's scan of /usr/lib/gcc
// took. MinGW (gcc 15.2.0 in C:/mingw64): no usr/bin, paths spelled through bin/.., lines ending in
// CR LF.
void aGccCommandReadsTheDirectoriesItsGccLists()
{
    ScopedVariable mode(childModeEnvVar, "compiler");
    const std::string ubuntu = slashes(makeTempDir());
    const std::string triple = "x86_64-linux-gnu";
    const std::vector<std::pair<std::string, std::string>> ubuntuDirectories{
        { "usr/include/c++/13", "c13" },
        { "usr/include/" + triple + "/c++/13", "t13" },
        { "usr/include/c++/13/backward", "b13" },
        { "usr/include/c++/14", "c14" },
        { "usr/include/" + triple + "/c++/14", "t14" },
        { "usr/include/c++/14/backward", "b14" },
        { "usr/lib/gcc/" + triple + "/13/include", "g13" },
        { "usr/lib/gcc/" + triple + "/14/include", "g14" },
        { "usr/local/include", "local" },
        { "usr/include/" + triple, "triple" },
        { "usr/include", "usr" },
    };
    for (const auto& [directory, tag] : ubuntuDirectories)
        writeSourceFile(ubuntu, directory + "/o.h", tag == "usr" ? "usr\n" : tag + "\n#include_next <o.h>\n");
    writeSourceFile(ubuntu, "quote/q.h", "quoted\n");
    writeSourceFile(ubuntu, "quote/p.h", "angled\n");
    auto under = [](const std::string& root, std::initializer_list<std::string> paths) {
        Strings made;
        for (const std::string& path : paths)
            made.push_back(root + path);
        return made;
    };
    const Strings c = under(ubuntu, { "usr/lib/gcc/" + triple + "/13/include", "usr/local/include", "usr/include/" + triple, "usr/include" });
    Strings cxx = under(ubuntu, { "usr/include/c++/13", "usr/include/" + triple + "/c++/13", "usr/include/c++/13/backward" });
    cxx.insert(cxx.end(), c.begin(), c.end());
    const std::string gcc = fakeCompiler(ubuntu + "usr/bin", "gcc");
    writeFixture(gcc + ".c", gccSaid({ ubuntu + "quote" }, c));
    writeFixture(gcc + ".c++", gccSaid({ ubuntu + "quote" }, cxx));
    const std::string units = "#include <o.h>\n#include \"q.h\"\n#include <p.h>\n";
    const std::string tree = makeSourceTree({ { "inc/o.h", "i\n#include_next <o.h>\n" }, { "a.cpp", units }, { "c.c", units }, { "n.cpp", units }, { "s.cpp", units } }, true);
    std::string entries;
    for (const auto& [file, option] : { std::pair{ "a.cpp", "" }, std::pair{ "c.c", "" }, std::pair{ "n.cpp", "\"-nostdinc++\"," }, std::pair{ "s.cpp", "\"-nostdinc\"," } })
        entries += std::string(entries.empty() ? "[" : ",") + "{\"directory\":\".\",\"file\":\"" + file + "\",\"arguments\":[\"" + gcc + "\",\"-Iinc\"," + option + "\"-c\",\"" + file +
                   "\"]}";
    writeFixture(tree + "compile_commands.json", entries + "]");
    CHECK(expandedText(tree, "a.cpp") == "i c13 t13 b13 g13 local triple usr quoted");
    CHECK(expandedText(tree, "c.c") == "i g13 local triple usr quoted");
    CHECK(expandedText(tree, "n.cpp") == "i g13 local triple usr quoted");
    CHECK(expandedText(tree, "s.cpp") == "i");
    removeTree(tree);
    removeAll(ubuntu);

    const std::string mingw = slashes(makeTempDir());
    const std::string version = "mingw64/bin/../lib/gcc/x86_64-w64-mingw32/15.2.0/";
    const Strings mingwC = under(mingw, { version + "include", version + "include-fixed", "mingw64/bin/../x86_64-w64-mingw32/include" });
    Strings mingwCxx = under(mingw, { version + "include/c++", version + "include/c++/x86_64-w64-mingw32", version + "include/c++/backward" });
    mingwCxx.insert(mingwCxx.end(), mingwC.begin(), mingwC.end());
    for (std::size_t i = 0; i < mingwCxx.size(); ++i)
        writeSourceFile(mingw, lexicallyNormal(mingwCxx[i]).substr(mingw.size()) + "/o.h", "m" + std::string(1, static_cast<char>('0' + i)) + (i + 1 < mingwCxx.size() ? "\n#include_next <o.h>\n" : "\n"));
    const std::string mingwGcc = fakeCompiler(mingw + "mingw64/bin", "gcc");
    writeFixture(mingwGcc + ".c", gccSaid({}, mingwC, "\r\n"));
    writeFixture(mingwGcc + ".c++", gccSaid({}, mingwCxx, "\r\n"));
    const std::string own = makeSourceTree({ { "a.cpp", "#include <o.h>\n" }, { "c.c", "#include <o.h>\n" } }, true);
    writeFixture(own + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"a.cpp\",\"arguments\":[\"" + mingwGcc + "\",\"-c\",\"a.cpp\"]},{\"directory\":\".\",\"file\":\"c.c\",\"arguments\":[\"" +
                                                    mingwGcc + "\",\"-c\",\"c.c\"]}]");
    CHECK(expandedText(own, "a.cpp") == "m0 m1 m2 m3 m4 m5");
    CHECK(expandedText(own, "c.c") == "m3 m4 m5");
    removeTree(own);
    removeAll(mingw);
}

// A compiler in the repository is code of whatever was cloned, and forge does not run it: named as
// a relative path that resolves into the tree, or found on PATH in a directory of the tree, it is a
// problem of the unit, which reads none of its headers. So is a link in the tree to a gcc outside
// it, which could lead to any program. Each fake would leave a record of a run.
void aCompilerInsideTheRepositoryIsNotRun()
{
    ScopedVariable mode(childModeEnvVar, "compiler");
    const std::string outside = slashes(makeTempDir());
    writeSourceFile(outside, "include/o.h", "found\n");
    const std::string tree = slashes(makeSourceTree({ { "a.c", "#include <o.h>\nA\n" }, { "b.c", "#include <o.h>\nB\n" }, { "c.c", "#include <o.h>\nC\n" } }, true));
    const std::string gcc = fakeCompiler(tree + "tools", "gcc");
    writeFixture(gcc + ".c", gccSaid({}, { outside + "include" }));
    const std::string outsideGcc = fakeCompiler(outside + "bin", "gcc");
    writeFixture(outsideGcc + ".c", gccSaid({}, { outside + "include" }));
    const std::string link = tree + "link/" + gcc.substr(gcc.rfind('/') + 1);
    std::error_code error;
    std::filesystem::create_directories(pathFromUtf8(tree + "link"), error);
    std::error_code linkError;
    std::filesystem::create_symlink(pathFromUtf8(outsideGcc), pathFromUtf8(link), linkError);
    const bool linked = !linkError;
    std::string entries;
    for (const auto& [file, compiler] : { std::pair{ "a.c", gcc.substr(tree.size()) }, std::pair{ "b.c", std::string("gcc") }, std::pair{ "c.c", link } })
        entries += std::string(entries.empty() ? "[" : ",") + "{\"directory\":\".\",\"file\":\"" + file + "\",\"arguments\":[\"" + compiler + "\",\"-c\",\"" + file + "\"]}";
    writeFixture(tree + "compile_commands.json", entries + "]");
    auto real = [&](const std::string& path) { return pathToUtf8(std::filesystem::canonical(pathFromUtf8(path), error)); };
    const std::string inside = "compiler inside the repository is not run: " + real(gcc);
    CHECK(expandedText(tree, "a.c", { "forge tokens: a.c:1: " + inside }) == "A");
    {
        ScopedVariable path("PATH", tree + "tools");
        CHECK(expandedText(tree, "b.c", { "forge tokens: b.c:1: " + inside }) == "B");
    }
    if (linked)
        CHECK(expandedText(tree, "c.c", { "forge tokens: c.c:1: compiler inside the repository is not run: " + real(tree + "link") + link.substr(link.rfind('/')) }) == "C");
    else
        skip("no symbolic link made here (aCompilerInsideTheRepositoryIsNotRun): " + linkError.message());
    CHECK(!std::filesystem::exists(pathFromUtf8(gcc + ".runs"), error) && !std::filesystem::exists(pathFromUtf8(outsideGcc + ".runs"), error));
    removeTree(tree);
    removeAll(outside);
}

// A gcc is asked once a run for each language it compiles, by `-x <language> -E -v -`; one that
// exits with an error or lists no directories is a problem of each unit that names it.
void aGccIsAskedOnceForEachLanguage()
{
    ScopedVariable mode(childModeEnvVar, "compiler");
    const std::string root = slashes(makeTempDir());
    writeSourceFile(root, "include/o.h", "found\n");
    const std::string gcc = fakeCompiler(root + "bin", "gcc");
    writeFixture(gcc + ".c", gccSaid({}, { root + "include" }));
    writeFixture(gcc + ".c++", gccSaid({}, { root + "include" }));
    const std::string failing = fakeCompiler(root + "failing", "gcc"); // no failing.c: it exits 1
    const std::string silent = fakeCompiler(root + "silent", "gcc");
    writeFixture(silent + ".c", "gcc version 13.3.0\n");
    const std::string tree = makeSourceTree({ { "a.cpp", "#include <o.h>\n" }, { "b.cpp", "#include <o.h>\n" }, { "c.c", "#include <o.h>\n" }, { "d.c", "#include <o.h>\nD\n" }, { "e.c", "#include <o.h>\nE\n" } },
                                            true);
    std::string entries;
    for (const auto& [file, compiler, option] : { std::tuple{ "a.cpp", gcc, "-DONE" }, std::tuple{ "b.cpp", gcc, "-DTWO" }, std::tuple{ "c.c", gcc, "-DTHREE" },
                                                  std::tuple{ "d.c", failing, "-DFOUR" }, std::tuple{ "e.c", silent, "-DFIVE" } })
        entries += std::string(entries.empty() ? "[" : ",") + "{\"directory\":\".\",\"file\":\"" + file + "\",\"arguments\":[\"" + compiler + "\",\"" + option + "\",\"-c\",\"" + file +
                   "\"]}";
    writeFixture(tree + "compile_commands.json", entries + "]");
    // One session reads every unit: a.cpp and b.cpp, of two configurations, share one query.
    (void)tokensIn(tree, { "--all", "--expanded" });
    Strings runs;
    const std::string ran = readFile(gcc + ".runs").value_or("");
    for (std::string_view line : splitLines(ran))
        runs.emplace_back(line);
    std::ranges::sort(runs);
    CHECK(sameRows(runs, { "-x c -E -v -", "-x c++ -E -v -" }));
    std::error_code error;
    auto real = [&](const std::string& path) { return pathToUtf8(std::filesystem::canonical(pathFromUtf8(path), error)); };
    CHECK(expandedText(tree, "c.c") == "found");
    CHECK(expandedText(tree, "d.c", { "forge tokens: d.c:1: gcc that did not list its include directories under -E -v: " + real(failing) + " (exit code 1)" }) == "D");
    CHECK(expandedText(tree, "e.c", { "forge tokens: e.c:1: gcc that did not list its include directories under -E -v: " + real(silent) + " (no search list)" }) == "E");
    removeTree(tree);
    removeAll(root);
}

// clang for a Linux target searches libstdc++'s directories of the gcc installation it picks, its
// own, then the system's, each list copied from `clang++ -v -E` (23.1.1, --target=x86_64-unknown-
// linux-gnu) with --sysroot naming the same tree: of gcc 8, 9 and 10 the newest with crtbegin.o
// (9), whose C++ headers are Debian's (include/x86_64-linux-gnu/c++/9); gcc 9 rather than 9.3.0, a
// version without a minor being newer, under a later triple (Red Hat's, its own c++/9/<triple>).
// C has no libstdc++'s, -nostdinc++ neither, -nostdlibinc only clang's own. libc++, a Gentoo
// configuration, a 64-bit multilib directory and a newer 32-bit gcc with one forge does not follow,
// and names.
void clangForLinuxSearchesTheGccInstallation()
{
    const std::string tree = slashes(makeTempDir());
    for (std::string_view file :
         { "llvm/bin/clang.exe", "llvm/lib/clang/23/include/o.h", "inc/o.h", "sr/usr/lib/gcc/x86_64-linux-gnu/8/crtbegin.o", "sr/usr/lib/gcc/x86_64-linux-gnu/9/crtbegin.o",
           "sr/usr/lib/gcc/x86_64-linux-gnu/9/include/o.h", "sr/usr/lib/gcc/x86_64-linux-gnu/10/include/o.h", "sr/usr/include/c++/8/o.h", "sr/usr/include/c++/9/backward/o.h",
           "sr/usr/include/c++/10/o.h", "sr/usr/include/x86_64-linux-gnu/c++/9/o.h", "sr/usr/local/include/o.h", "sr/include/o.h",
           "redhat/usr/lib/gcc/x86_64-linux-gnu/9.3.0/crtbegin.o", "redhat/usr/lib/gcc/x86_64-redhat-linux/9/crtbegin.o",
           "redhat/usr/include/c++/9/x86_64-redhat-linux/o.h", "redhat/usr/include/c++/9/backward/o.h", "redhat/usr/include/c++/9.3.0/o.h",
           "gentoo/etc/env.d/gcc/config", "multilib/usr/lib/gcc/x86_64-linux-gnu/9/64/crtbegin.o", "biarch/usr/lib/gcc/x86_64-linux-gnu/9/crtbegin.o",
           "biarch/usr/lib/gcc/i686-linux-gnu/10/64/crtbegin.o", "older/usr/lib/gcc/x86_64-linux-gnu/9/crtbegin.o", "older/usr/lib/gcc/i686-linux-gnu/8/64/crtbegin.o" })
        writeSourceFile(tree, file, "");
    const std::string resource = hostSpelled(tree, { "llvm", "lib", "clang", "23", "include" });
    auto search = [&](std::string_view sysroot, std::initializer_list<std::string> more, bool c = false) {
        std::vector<std::string> arguments{ tree + "llvm/bin/clang.exe", "--target=x86_64-linux-gnu", "--sysroot=" + std::string(sysroot), "-Iinc" };
        arguments.insert(arguments.end(), more);
        arguments.push_back(c ? "a.c" : "a.cpp");
        return commandSearchList(CompileCommand{ tree.substr(0, tree.size() - 1), c ? "a.c" : "a.cpp", std::move(arguments) }, c, tree);
    };
    const std::string gcc = "sr/usr/lib/gcc/x86_64-linux-gnu/9/../../../..";
    const Strings system{ resource, "sr/usr/local/include", "sr/usr/include/x86_64-linux-gnu", "sr/include", "sr/usr/include" };
    Strings cxx{ "inc", gcc + "/include/c++/9", gcc + "/include/x86_64-linux-gnu/c++/9", gcc + "/include/c++/9/backward" };
    cxx.insert(cxx.end(), system.begin(), system.end());
    Strings c{ "inc" };
    c.insert(c.end(), system.begin(), system.end());
    const CommandSearch found = search("sr", {});
    CHECK(sameRows(found.directories, cxx) && found.problem.empty());
    CHECK(sameRows(search("sr", {}, true).directories, c));
    CHECK(sameRows(search("sr", { "-nostdinc++" }).directories, c));
    CHECK(sameRows(search("sr", { "-nostdlibinc" }).directories, { "inc", resource }));
    const std::string redhat = "redhat/usr/lib/gcc/x86_64-redhat-linux/9/../../../..";
    CHECK(sameRows(search("redhat", {}).directories,
                   { "inc", redhat + "/include/c++/9", redhat + "/include/c++/9/x86_64-redhat-linux", redhat + "/include/c++/9/backward", resource, "redhat/usr/include" }));
    const CommandSearch libcxx = search("sr", { "-stdlib=libc++" });
    CHECK(sameRows(libcxx.directories, c) && libcxx.problem == "libc++ for a Linux target, whose headers forge does not look for: -stdlib=libc++");
    CHECK(search("gentoo", {}).problem == "clang reads a Gentoo gcc configuration forge does not: gentoo/etc/env.d/gcc");
    CHECK(search("multilib", {}).problem == "gcc with a 64-bit multilib directory, which forge does not read: multilib/usr/lib/gcc/x86_64-linux-gnu/9");
    // A 32-bit gcc with a 64-bit multilib newer than the 64-bit one clang takes (`clang -v`:
    // i686-linux-gnu/10 over x86_64-linux-gnu/9, not i686-linux-gnu/8).
    CHECK(search("biarch", {}).problem == "32-bit gcc with a 64-bit multilib directory, which forge does not read: biarch/usr/lib/gcc/i686-linux-gnu/10");
    CHECK(search("older", {}).problem.empty());
    removeAll(tree);
}

// The clang on PATH, where it targets Linux by itself, searches the directories `clang++ -v -E`
// lists. Skipped, and said so, where there is none.
void linuxClangOnPathSearchesAsItSays()
{
    const auto ran = runProcess("clang++", std::vector<std::string>{ "-xc++", "-E", "-v", "-" }, "");
    if (!ran || ran->exitCode != 0 || ran->err.find("Target: ") == std::string::npos || ran->err.find("-linux-gnu\n") == std::string::npos) {
        skip("no Linux clang++ on PATH (linuxClangOnPathSearchesAsItSays)");
        return;
    }
    Strings listed;
    bool in = false;
    for (std::string_view line : splitLines(ran->err)) {
        if (line.starts_with("End of search list."))
            in = false;
        if (in)
            listed.push_back(lexicallyNormal(line.substr(line.find_first_not_of(' '))));
        if (line.starts_with("#include <...> search starts here:"))
            in = true;
    }
    const std::string directory = slashes(makeTempDir());
    CommandSearch found = commandSearchList(CompileCommand{ directory, "a.cpp", { "clang++", "-c", "a.cpp" } }, false, directory);
    for (std::string& path : found.directories)
        path = lexicallyNormal(path);
    CHECK(!listed.empty() && sameRows(found.directories, listed) && found.problem.empty());
    removeAll(directory);
}

// The options of clang and gcc that change where headers are searched for and that forge does not
// follow are named, each the first of its command, and their values are not read as options:
// -isystem-after is not -isystem, -I- not -I. --sysroot is followed only by clang for Linux.
void unfollowedSearchOptionsAreNamed()
{
    const std::string clang = testCompiler("clang");
    const std::string tree = makeSourceTree({ { "a.c", "#include <o.h>\n" } }, true);
    std::string entries;
    const std::vector<std::pair<std::string, std::string>> cases{
        { "-I-", "\"-I-\"" },
        { "-m32", "\"-m32\"" },
        { "-isystem-after", "\"-isystem-after\",\"x\"" },
        { "-iprefix", "\"-iprefix\",\"p\"" },
        { "-iwithprefixbefore", "\"-iwithprefixbefore\",\"w\"" },
        { "--gcc-toolchain=/opt/gcc", "\"--gcc-toolchain=/opt/gcc\"" },
        { "-F", "\"-F\",\"frameworks\"" },
        { "--sysroot", "\"--target=x86_64-pc-windows-msvc\",\"--sysroot=s\"" },
    };
    for (const auto& [named, options] : cases) {
        writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"a.c\",\"arguments\":[\"" + slashes(clang) + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" +
                                                         testSysroot() + "\"," + options + ",\"-c\",\"a.c\"]}]");
        const Result run = tokensIn(tree, { "a.c", "--expanded" });
        CHECK(run.err.find("a.c:1: option of the compile command that forge does not read: " + named + "\n") != std::string::npos);
    }
    removeTree(tree);
}

// The directories of the machine's own gcc and g++, found on PATH as a build runs them, are those
// `gcc -v -E` lists, a CR before a line's end not part of a directory. Skipped, and said so, where
// there is no gcc.
void gccOnPathSearchesAsItSays()
{
    for (const bool c : { true, false }) {
        const std::string compiler = c ? "gcc" : "g++";
        const auto ran = runProcess(compiler, std::vector<std::string>{ c ? "-xc" : "-xc++", "-E", "-v", "-" }, "");
        if (!ran || ran->exitCode != 0) {
            skip("no " + compiler + " on PATH (gccOnPathSearchesAsItSays)");
            continue;
        }
        Strings listed;
        bool in = false;
        for (std::string_view line : splitLines(ran->err)) {
            if (line.ends_with('\r'))
                line.remove_suffix(1);
            if (line.starts_with("End of search list."))
                in = false;
            if (in)
                listed.push_back(lexicallyNormal(line.substr(line.find_first_not_of(' '))));
            if (line.starts_with("#include <...> search starts here:"))
                in = true;
        }
        const std::string directory = slashes(makeTempDir());
        CommandSearch found = commandSearchList(CompileCommand{ directory, c ? "a.c" : "a.cpp", { compiler, "-c", c ? "a.c" : "a.cpp" } }, c, directory);
        for (std::string& path : found.directories)
            path = lexicallyNormal(path);
        CHECK(!listed.empty() && sameRows(found.directories, listed) && found.problem.empty());
        removeAll(directory);
    }
}

// A unit without a compile command is searched in the platform's installed headers after the
// repository's, a header in quotes too: on Windows, as clang for the host searches them, the pinned
// LLVM's own (lib/clang/<version>/include in the toolchain cache) before those of the INCLUDE
// variable, so that C++ reads clang's iso646.h and not Microsoft's, which defines `and` and the
// rest, keywords of C++. Without any, a run says so once and reads on.
void aUnitWithoutACommandReadsTheInstalledHeaders()
{
    const std::string tree = makeSourceTree({ { "m.cpp", "#include <w.h>\n#include <iso646.h>\n#include <cpuid.h>\nW and CPUID\n" }, { "c.c", "#include \"w.h\"\nW\n" } }, true);
#ifdef _WIN32
    const std::string installed = makeSourceTree({ { "w.h", "#define W installed\n" }, { "iso646.h", "#define and &&\n" } }, true);
    const std::string cache = slashes(makeTempDir());
    const std::string resource = "toolchains/llvm-" + std::string(clangFormatVersion) + "/lib/clang/23/include/";
    writeSourceFile(cache, resource + "iso646.h", "#ifndef __cplusplus\n#define and &&\n#endif\n");
    writeSourceFile(cache, resource + "cpuid.h", "#define CPUID clang\n");
    const std::string root = cache.substr(0, cache.size() - 1);
    {
        ScopedVariable include("INCLUDE", installed);
        ScopedVariable local("LOCALAPPDATA", root);
        CHECK(expandedText(tree, "m.cpp") == "installed and clang" && expandedText(tree, "c.c") == "installed");
    }
    const std::string empty = makeTempDir();
    ScopedVariable include("INCLUDE", std::nullopt);
    ScopedVariable programs("ProgramFiles", empty);
    ScopedVariable programs86("ProgramFiles(x86)", empty);
    const std::string noMsvc = "forge tokens: no MSVC or Windows SDK found (INCLUDE is not set, and no Visual Studio or Windows SDK is under ProgramFiles or ProgramFiles(x86)): "
                               "2 units without a compile command were read without their headers; install the Visual Studio Build Tools with the C++ workload, or run "
                               "toolkit/fetchMsvc.sh from a clone of forge's repository\n";
    {
        ScopedVariable local("LOCALAPPDATA", root);
        const Result all = tokensIn(tree, { "--all", "--expanded" });
        CHECK(all.code == 0 && unwalked(all.err) == noMsvc && all.out.find("includes unresolved 2:") != std::string::npos);
    }
    ScopedVariable local("LOCALAPPDATA", root + "/none");
    const Result all = tokensIn(tree, { "--all", "--expanded" });
    CHECK(all.code == 0 && all.out.find("includes unresolved 4:") != std::string::npos &&
          unwalked(all.err) == "forge tokens: no clang's own headers beside forge or in the toolchain cache (no lib/clang/<version>/include beside " + forgeExecutable() + " or " + root +
                                   "/none\\toolchains\\llvm-" + std::string(clangFormatVersion) + "\\bin): units without a compile command read none of them\n" + noMsvc);
    removeAll(cache);
    removeAll(empty);
    removeAll(installed);
#else
    // On Linux those the g++ on PATH lists, here a fake's, whose stddef.h defines NULL.
    const std::string root = slashes(makeTempDir());
    writeSourceFile(root, "include/stddef.h", "#define NULL 0\n");
    const std::string gxx = fakeCompiler(root + "bin", "g++");
    writeFixture(gxx + ".c++", gccSaid({}, { root + "include" }));
    const std::string own = makeSourceTree({ { "n.cpp", "#include <stddef.h>\n#ifdef NULL\nyes\n#endif\n" } }, true);
    {
        ScopedVariable mode(childModeEnvVar, "compiler");
        ScopedVariable path("PATH", root + "bin");
        CHECK(expandedText(own, "n.cpp") == "yes");
    }
    // Without one outside the repository, gcc's directories found under /usr, said once.
#if defined(__aarch64__)
    const bool found = !linuxHeaderDirectories("/", "aarch64", false).empty();
#else
    const bool found = !linuxHeaderDirectories("/", "x86_64", false).empty();
#endif
    {
        ScopedVariable path("PATH", root + "none");
        const Result all = tokensIn(own, { "--all", "--expanded" });
        CHECK(unwalked(all.err) == (found ? "forge tokens: no g++ on PATH outside the repository to ask for its include directories: units without a compile command read gcc's "
                                            "directories found under /usr\n"
                                          : "forge tokens: no installed headers found (no g++ on PATH outside the repository, and none of gcc's directories is under /usr): "
                                            "units without a compile command read only the repository's headers\n"));
    }
    removeTree(own);
    removeAll(root);
#endif
    removeTree(tree);
}

#ifdef _WIN32
// A release ships clang's own headers beside forge.exe, lib/clang/<version>/include in its folder
// as an LLVM has them beside clang's bin: a unit without a compile command reads them when there is
// no pinned LLVM in the toolchain cache, and the pinned LLVM's when both are there. Without forge's
// path, neither there, the note says Windows did not give it.
void clangsHeadersBesideForgeAreReadWithoutThePinnedLlvm()
{
    const std::string tree = makeSourceTree({ { "m.c", "#include <cpuid.h>\nCPUID\n" } }, true);
    const std::string installed = makeSourceTree({ { "w.h", "\n" } }, true);
    const std::string release = slashes(makeTempDir());
    writeSourceFile(release, "lib/clang/23/include/cpuid.h", "#define CPUID beside\n");
    const std::string cache = slashes(makeTempDir());
    writeSourceFile(cache, "toolchains/llvm-" + std::string(clangFormatVersion) + "/lib/clang/23/include/cpuid.h", "#define CPUID cache\n");
    const std::string forge = std::exchange(forgeExecutable(), release + "forge.exe");
    ScopedVariable include("INCLUDE", installed);
    {
        ScopedVariable local("LOCALAPPDATA", cache + "none");
        CHECK(expandedText(tree, "m.c") == "beside");
    }
    {
        ScopedVariable local("LOCALAPPDATA", cache.substr(0, cache.size() - 1));
        CHECK(expandedText(tree, "m.c") == "cache");
    }
    // Without forge's own path no folder beside it is searched: not the working directory's
    // lib/clang, which the parent of an empty path would make it.
    const std::string inside = makeSourceTree({ { "m.c", "#include <cpuid.h>\nCPUID\n" }, { "lib/clang/23/include/cpuid.h", "#define CPUID inside\n" } }, true);
    forgeExecutable().clear();
    {
        ScopedVariable local("LOCALAPPDATA", cache + "none");
        const Result run = tokensIn(inside, { "m.c", "--expanded" });
        CHECK(run.code == 0 && run.err.find("(no lib/clang/<version>/include beside forge.exe, whose path Windows did not give or " + cache + "none\\toolchains\\") !=
                                   std::string::npos);
    }
    forgeExecutable() = forge;
    removeTree(inside);
    removeAll(cache);
    removeAll(release);
    removeTree(installed);
    removeTree(tree);
}
#endif

// `forge similar --source` and `forge tokens --resolved` say on stderr, once each after what they
// print, which of the platform's installed headers a unit without a compile command was read
// without, and say nothing of them when all were found; stdout is the same either way, but for the
// time `--resolved` took. On Windows clang's own are missing, on Linux the gcc on PATH to ask.
void parseRunsSayWhichInstalledHeadersWereNotFound()
{
    const std::string tree = makeSourceTree({ { "a.c", "#include <stddef.h>\nint one(int x) { return x + 1; }\n" } }, true);
    struct Runs {
        Result similar;
        Result resolved;
    };
    auto run = [&] {
        Runs runs;
        withCurrentDirectory(tree, [&] {
            runs.similar = runForge({ "similar", "--source", "--all", "--text", "--jobs", "2" });
            runs.resolved = runForge({ "tokens", "--all", "--resolved" });
        });
        return runs;
    };
#ifdef _WIN32
    const std::string installed = makeSourceTree({ { "stddef.h", "\n" } }, true);
    const std::string cache = slashes(makeTempDir());
    const std::string root = cache.substr(0, cache.size() - 1);
    writeSourceFile(cache, "toolchains/llvm-" + std::string(clangFormatVersion) + "/lib/clang/23/include/cpuid.h", "\n");
    ScopedVariable include("INCLUDE", installed);
    Runs found;
    {
        ScopedVariable local("LOCALAPPDATA", root);
        found = run();
    }
    ScopedVariable local("LOCALAPPDATA", root + "/none");
    const Runs missing = run();
    const bool sameHeaders = true;
    const std::string note = "no clang's own headers beside forge or in the toolchain cache (no lib/clang/<version>/include beside " + forgeExecutable() + " or " + root +
                             "/none\\toolchains\\llvm-" + std::string(clangFormatVersion) + "\\bin): units without a compile command read none of them\n";
    removeAll(cache);
    removeTree(installed);
#else
#if defined(__aarch64__)
    const Strings usr = linuxHeaderDirectories("/", "aarch64", true);
#else
    const Strings usr = linuxHeaderDirectories("/", "x86_64", true);
#endif
    const bool underUsr = !usr.empty();
    // The fake gcc lists the directories forge finds under /usr without one, so that both runs read
    // the same headers and only stderr differs (measured on a CI runner: with the fake's own
    // stddef.h on one side and /usr's on the other, --resolved counted different declarations).
    // With none under /usr the run without gcc reads no stddef.h, and the outputs are not compared.
    const std::string root = slashes(makeTempDir());
    writeSourceFile(root, "include/stddef.h", "\n");
    const std::string gcc = fakeCompiler(root + "bin", "gcc");
    writeFixture(gcc + ".c", gccSaid({}, underUsr ? usr : Strings{ root + "include" }));
    ScopedVariable mode(childModeEnvVar, "compiler");
    Runs found;
    {
        ScopedVariable path("PATH", root + "bin");
        found = run();
    }
    ScopedVariable path("PATH", root + "none");
    const Runs missing = run();
    const bool sameHeaders = underUsr;
    if (!sameHeaders)
        skip("no gcc directories under /usr: the outputs with and without gcc are not compared (parseRunsSayWhichInstalledHeadersWereNotFound)");
    const std::string note = underUsr ? "no gcc on PATH outside the repository to ask for its include directories: units without a compile command read gcc's directories found under /usr\n"
                                      : "no installed headers found (no gcc on PATH outside the repository, and none of gcc's directories is under /usr): units without a compile command read only the repository's headers\n";
    removeAll(root);
#endif
    CHECK(found.similar.code == 0 && found.resolved.code == 0 && missing.similar.code == 0 && missing.resolved.code == 0);
    CHECK(found.similar.err.find("forge similar: no ") == std::string::npos && found.resolved.err.find("forge tokens: no ") == std::string::npos);
    CHECK(missing.similar.err.ends_with("\nforge similar: " + note) && missing.resolved.err.ends_with("forge tokens: " + note));
    CHECK(!sameHeaders || (missing.similar.out == found.similar.out && untimed(missing.resolved.out) == untimed(found.resolved.out) && !untimed(found.resolved.out).empty()));
    removeTree(tree);
}

// When git did not list the files and the walk below the working directory failed too, here as the
// directory was gone by the time the files were asked for, the listing's error says both, and
// `SourceSession::walkNote` says nothing: no file was walked.
void aWalkThatFailedSaysSoAndNotThatTheFilesWereWalked()
{
    const std::string tree = makeSourceTree({ { "a.c", "int a;\n" } }, true);
    SourceSession session;
    std::expected<void, std::string> started;
    withCurrentDirectory(tree, [&] { started = session.start(); });
    removeTree(tree);
    const auto sources = session.sources();
    const std::string error = sources ? std::string() : sources.error();
    CHECK(started && error.starts_with("git did not list the files (not in a git repository: ") &&
          error.find("), and the walk in its place failed: path not found: ") != std::string::npos);
    CHECK(session.walkNote().empty());
}

// Outside a git repository, or with no git to run, the files are every file below the working
// directory that no .gitignore names: `forge similar --source`, `forge tokens --all` and
// `--resolved` say so once on stderr with the reason, after what they print, and print what they
// print in a repository of the same files. In one they say nothing of it. git's reason of several
// lines is said on the note's one line.
void aRunOutsideGitSaysItWalkedTheTree()
{
    constexpr std::string_view one = "int one(int x) { return x + 1; }\nint two(int x) { return x + 1; }\n";
    const std::string plain = makeSourceTree({ { "a.c", one } }, true);
    const std::string repository = makeSourceTree({ { "a.c", one } });
    // A tree of its own: forge keeps git's answer for a directory while its .git directories stay.
    const std::string gitless = makeSourceTree({ { "a.c", one } }, true);
    const std::string traced = makeSourceTree({ { "a.c", one } }, true);
    auto runs = [](const std::string& tree) {
        std::vector<Result> made;
        withCurrentDirectory(tree, [&] {
            made.push_back(runForge({ "similar", "--source", "--all", "--text", "--jobs", "2" }));
            made.push_back(runForge({ "tokens", "--all" }));
            made.push_back(runForge({ "tokens", "--all", "--resolved" }));
        });
        return made;
    };
    const std::vector<Result> walked = runs(plain);
    const std::vector<Result> listed = runs(repository);
    std::vector<Result> unrun;
    {
        ScopedVariable path("PATH", gitless + "none");
        unrun = runs(gitless);
    }
    std::vector<Result> traces;
    {
        // git then writes lines of its trace to stderr before its error.
        ScopedVariable trace("GIT_TRACE", "1");
        traces = runs(traced);
    }
    const std::string_view commands[] = { "forge similar: ", "forge tokens: ", "forge tokens: " };
    for (std::size_t i = 0; i < 3; ++i) {
        const std::string said = std::string(commands[i]) + "git did not list the files (";
        const std::size_t note = walked[i].err.rfind(said + "not in a git repository: ");
        CHECK(walked[i].code == 0 && listed[i].code == 0 && untimed(walked[i].out) == untimed(listed[i].out));
        CHECK(note != std::string::npos && walked[i].err.find(said) == note && walked[i].err.ends_with(" that no .gitignore names\n") &&
              walked[i].err.find("): read every file below ", note) != std::string::npos);
        CHECK(listed[i].err.find("git did not list") == std::string::npos);
        const std::size_t unstarted = unrun[i].err.find(said + "cannot start git: ");
        CHECK(unrun[i].code == 0 && untimed(unrun[i].out) == untimed(listed[i].out) && unstarted != std::string::npos && unrun[i].err.rfind(said) == unstarted);
        // The note's line: none when there is no note.
        const std::size_t traceNote = std::min(traces[i].err.find(said + "not in a git repository: "), traces[i].err.size());
        const std::string_view traceLine = std::string_view(traces[i].err).substr(traceNote, traces[i].err.find('\n', traceNote) - traceNote);
        CHECK(traces[i].code == 0 && traceLine.find(" trace: built-in: git rev-parse ") != std::string::npos &&
              traceLine.find(" fatal: not a git repository") != std::string::npos && traceLine.ends_with(" that no .gitignore names"));
        CHECK(std::ranges::all_of(splitLines(traces[i].err), [&](std::string_view line) { return line.starts_with(commands[i]); }));
    }
    removeTree(plain);
    removeTree(repository);
    removeTree(gitless);
    removeTree(traced);
}

// Workers' `MissingHeaders` added, as `parseRepository` adds them: each note once, sorted; why no
// MSVC was found, from the worker that says it; each unit read without MSVC once, so that the count
// is of the units all of them read, one that two workers name counted once. One unit is said in the
// singular.
void missingHeadersAddedAreTheUnionOfTheWorkers()
{
    MissingHeaders first{ { "b note" }, {}, { "/t/b.cpp" } };
    first.add(MissingHeaders{ { "a note", "b note" }, "INCLUDE names no directory", { "/t/a.c", "/t/b.cpp" } });
    const Strings said = { "a note", "b note",
                           "no MSVC or Windows SDK found (INCLUDE names no directory): 2 units without a compile command were read without their headers; install the "
                           "Visual Studio Build Tools with the C++ workload, or run toolkit/fetchMsvc.sh from a clone of forge's repository" };
    CHECK(first.lines() == said);
    const MissingHeaders one{ {}, "INCLUDE names no directory", { "/t/a.c" } };
    const Strings saidOfOne = { "no MSVC or Windows SDK found (INCLUDE names no directory): 1 unit without a compile command was read without its headers; install the "
                                "Visual Studio Build Tools with the C++ workload, or run toolkit/fetchMsvc.sh from a clone of forge's repository" };
    CHECK(one.lines() == saidOfOne);
}

#ifdef _WIN32
// With no MSVC or Windows SDK found, `forge similar --source` and the parse commands say so once on
// stderr, after what they print: what was not found, how many units without a compile command were
// read without those headers, and how to get them. What they print is the same as with them found.
// similar's two workers each read one of the two units, its first unit held until the second is
// read (FORGE_MATCH_HOLD_FIRST_UNIT), so the count is of both whatever the threads' timing.
void aRunWithoutMsvcSaysHowToGetIt()
{
    constexpr std::string_view copies = "int one(int x) { int y = x * 3; if (y > 7) y -= 2; return y + 1; }\n"
                                        "int two(int x) { int y = x * 3; if (y > 7) y -= 2; return y + 1; }\n";
    const std::string tree = makeSourceTree({ { "a.c", copies }, { "b.cpp", copies } }, true);
    const std::string installed = makeSourceTree({ { "w.h", "\n" } }, true);
    const std::string empty = makeTempDir();
    ScopedVariable programs("ProgramFiles", empty);
    ScopedVariable programs86("ProgramFiles(x86)", empty);
    ScopedVariable hold("FORGE_MATCH_HOLD_FIRST_UNIT", "1");
    auto run = [&] {
        std::vector<Result> made;
        withCurrentDirectory(tree, [&] {
            made.push_back(runForge({ "similar", "--source", "--all", "--text", "--jobs", "2" }));
            made.push_back(runForge({ "tokens", "--all", "--resolved" }));
            made.push_back(runForge({ "tokens", "--all", "--expanded" }));
        });
        return made;
    };
    std::vector<Result> found;
    {
        ScopedVariable include("INCLUDE", installed);
        found = run();
    }
    ScopedVariable include("INCLUDE", std::nullopt);
    const std::vector<Result> missing = run();
    const std::string note = "no MSVC or Windows SDK found (INCLUDE is not set, and no Visual Studio or Windows SDK is under ProgramFiles or ProgramFiles(x86)): 2 units "
                             "without a compile command were read without their headers; install the Visual Studio Build Tools with the C++ workload, or run "
                             "toolkit/fetchMsvc.sh from a clone of forge's repository\n";
    const std::string_view commands[] = { "forge similar: ", "forge tokens: ", "forge tokens: " };
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(found[i].code == 0 && missing[i].code == 0 && untimed(missing[i].out) == untimed(found[i].out) && !found[i].out.empty());
        CHECK(found[i].err.find("MSVC") == std::string::npos);
        const std::size_t at = missing[i].err.find(std::string(commands[i]) + note);
        CHECK(at != std::string::npos && missing[i].err.find("MSVC", at + commands[i].size() + 8) == std::string::npos);
    }
    // An unreadable file was not read without its headers: it is counted unreadable, not here.
    const std::string withBad = makeSourceTree({ { "a.c", copies }, { "b.cpp", copies }, { "bad.c", "int \xff;\n" } }, true);
    Result bad;
    withCurrentDirectory(withBad, [&] { bad = runForge({ "similar", "--source", "--all", "--text", "--jobs", "2" }); });
    CHECK(bad.code == 0 && bad.err.find("forge similar: " + note) != std::string::npos);
    removeTree(withBad);
    removeAll(empty);
    removeTree(installed);
    removeTree(tree);
}
#endif

// An expanded token says which call it comes from and whether the user wrote it there: a token of a
// macro's body stands where its call starts, an argument's token where it was written, and a call
// written inside another's arguments has that one as its parent.
void expandedTokensCarryTheirCallAndPlace()
{
    const std::string tree = makeSourceTree({ { "p.cpp", "#define SQ(x) ((x) * (x))\n#define NEG(y) -y\nint r = SQ(\n    NEG(4));\n" } }, true);
    CHECK(sameRows(expandedRows(tree, "p.cpp", true),
                   { "3:1  keyword  -  -  -  int", "3:5  name  -  -  -  r", "3:7  operator  -  -  -  =", "3:9  operator  -  SQ  -  (", "3:9  operator  -  SQ  -  (",
                     "4:5  operator  -  NEG<SQ  -  -", "4:9  literal  INT=4  (NEG)<SQ  -  4", "3:9  operator  -  SQ  -  )", "3:9  operator  -  SQ  -  *", "3:9  operator  -  SQ  -  (",
                     "4:5  operator  -  NEG<SQ  -  -", "4:9  literal  INT=4  (NEG)<SQ  -  4", "3:9  operator  -  SQ  -  )", "3:9  operator  -  SQ  -  )", "4:12  operator  -  -  -  ;" }));
    const JsonValue document = parseOutput(tokensIn(tree, { "p.cpp:4-4", "--expanded", "--json" }));
    CHECK(sameRows(members(document, "tokens", { "spelling", "invocation", "argument" }), { "- 1 false", "4 1 true", "- 1 false", "4 1 true", "; - -" }));
    CHECK(sameRows(members(document, "invocations", { "macro", "line", "column", "endLine", "endColumn", "parent" }), { "SQ 3 9 4 12 -", "NEG 4 5 4 11 0" }));
    removeTree(tree);
}

// Every token says where it is written and names every call it went through. A token of a macro's
// body is written in the `#define`; what `#` and `##` make is marked and placed at the `#` and at
// the left operand. A call a body makes whose arguments stand in the program ends there, and so
// does the text its macro's call replaced. An argument a call passes on names the inner call, with
// the outer one as that call's parent; tokens a call made before another took them as arguments
// name that first call through a record under the second. A call that leaves no token and an
// argument the macro drops are recorded. Each expected position was counted in the text below.
void tokensNameWhereTheyAreWrittenAndEveryCallTheyWentThrough()
{
    const std::string tree = makeSourceTree({ { "m.cpp", "#define ID(x) x\n#define TWICE(a) ID(a) ID(a)\n#define CAT(a, b) a##b\n#define STR(a) #a\n#define OBJ G\n"
                                                         "#define G(x) x\n#define ARGS() (7)\n#define EVAL(x) x\n#define UNUSED(a, b) b\n#define EMPTY\n"
                                                         "int TWICE(v);\nCAT(p, q) STR(s t)\nOBJ\n(1)\nEVAL(G ARGS())\nUNUSED(gone, kept) EMPTY end\n" } },
                                            true);
    const Result run = tokensIn(tree, { "m.cpp", "--expanded", "--json" });
    const JsonValue document = parseOutput(run);
    CHECK(run.code == 0);
    CHECK(sameRows(members(document, "tokens", { "spelling", "line", "column", "invocation", "argument", "origin", "spelledLine", "spelledColumn" }),
                   { "int 11 1 - - - - -", "v 11 11 1 true - - -", "v 11 11 2 true - - -", "; 11 13 - - - - -", "pq 12 1 3 false pasted 12 5",
                     "\"s t\" 12 11 4 false stringified 4 16", "1 14 2 6 true - - -", "7 15 8 10 false - 7 17", "kept 16 14 11 true - - -", "end 16 26 - - - - -" }));
    CHECK(sameRows(members(document, "invocations", { "macro", "line", "column", "endLine", "endColumn", "parent", "written", "outer", "copyOf", "definitionLine", "firstToken", "endToken" }),
                   { "TWICE 11 5 11 13 - - - - 2 1 3", "ID 2 18 2 23 0 0 0 - 1 - -", "ID 2 24 2 29 0 0 0 - 1 - -", "CAT 12 1 12 10 - - - - 3 4 5", "STR 12 11 12 19 - - - - 4 5 6",
                     "OBJ 13 1 14 4 - - - - 5 6 7", "G 5 13 14 4 5 5 5 - 6 - -", "EVAL 15 1 15 15 - - - - 8 7 8", "ARGS 15 8 15 14 7 - 7 - 7 - -", "G 15 6 7 19 7 - 7 - 6 - -",
                     "ARGS 15 8 15 14 9 - 7 8 7 - -", "UNUSED 16 1 16 19 - - - - 9 8 9", "EMPTY 16 20 16 25 - - - - 10 9 9" }));
    const JsonValue* invocations = document.get("invocations");
    if (invocations != nullptr && invocations->arrVal.size() == 13)
        CHECK(sameRows(members(invocations->arrVal[11], "arguments", { "line", "column", "endLine", "endColumn", "uses" }), { "16 8 16 12 0", "16 14 16 18 1" }));
    // The rows name the same calls, innermost first.
    const Result rows = tokensIn(tree, { "m.cpp", "--expanded" });
    for (std::string_view row : { "14:2  literal  ONE  (G)<OBJ  -  1\n", "15:8  literal  INT=7  ARGS<G<EVAL  -  7\n", "11:11  name  -  (ID)<TWICE  -  v\n" })
        CHECK(rows.out.find(row) != std::string::npos);
    removeTree(tree);
    // A name with a line splice in it ends after its last character, on the next line, and one
    // spelled with universal character names after the last of them, however long it is.
    const std::string spliced = makeSourceTree({ { "s.cpp", "#define EMPTY\n#define VAL 1\n#define \\u00e9t 2\nEMP\\\nTY VA\\\nL;\n\\N{LATIN SMALL LETTER E WITH ACUTE}t \\u{e9}t \\U000000e9t;\n" } }, true);
    CHECK(sameRows(members(parseOutput(tokensIn(spliced, { "s.cpp", "--expanded", "--json" })), "invocations", { "macro", "line", "column", "endLine", "endColumn" }),
                   { "EMPTY 4 1 5 3", "VAL 5 4 6 2", "\xC3\xA9t 7 1 7 37", "\xC3\xA9t 7 38 7 45", "\xC3\xA9t 7 46 7 57" }));
    removeTree(spliced);
}

// The line table gives the line and the column of every byte as counting from the start of the text
// does: on lines of ASCII and of longer characters, on a line longer than a block of the table,
// where a block holds nothing but line ends, and at the end of the text.
void linesGiveTheLineAndColumnOfEveryByte()
{
    const std::string text = "int caf\xC3\xA9 = 1; // \xE2\x82\xAC\n" + std::string(200, 'x') + "\n" + std::string(100, '\n') + "\xF0\x9F\x98\x80 last";
    const SourceLines lines(text);
    std::uint32_t line = 1;
    std::uint32_t column = 1;
    std::uint32_t wrong = 0;
    for (std::uint32_t at = 0; at <= text.size(); ++at) {
        wrong += lines.line(at) != line || lines.column(at) != column || lines.start(line) > at;
        if (at == text.size())
            break;
        if (text[at] == '\n') {
            ++line;
            column = 1;
        } else if ((static_cast<unsigned char>(text[at]) & 0xC0) != 0x80) {
            ++column;
        }
    }
    CHECK(wrong == 0 && lines.count() == 103 && line == 103);
}

// A unit serves a parser through forge.h: its tokens between two places of a file, also of an
// included one, are found by place; a token of a macro stands for its call's text; and the text as
// written comes back from the unit, with the call that left no token and the argument no macro
// used.
void aUnitIsSlicedByPlaceAndGivesBackTheTextAsWritten()
{
    const std::string tree = makeSourceTree({ { "main.cpp", "#define ADD(a, b) ((a) + (b))\n#define DROP(a)\n#define NOTHING\n#include \"part.h\"\n"
                                                            "int f() { return ADD(1, 2); }\nDROP(gone) NOTHING\n#if 0\nint off;\n#endif\nint g() { return twice(ADD(3,\n 4)); }\n" },
                                              { "part.h", "inline int twice(int x) { return ADD(x, x); }\n" },
                                              { "call.cpp", "#define G(x, y) x + y\nint f = 3 + G(1,\n#if 0\nno\n#endif\n2);\n" } },
                                            true);
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        SourceUnit unit;
        CHECK(session.start().has_value());
        const auto main = session.preprocess("main.cpp", unit);
        CHECK(main.has_value() && unit.problems.empty() && unit.truncated.empty() && unit.readings.size() == 2);
        if (!main || unit.readings.size() != 2)
            return;
        const SourceNames& names = session.names();
        const SourceText text = session.text(*main);
        auto offsetOf = [](std::string_view in, std::string_view what) { return static_cast<std::uint32_t>(in.find(what)); };
        auto spelled = [&](std::span<const SourceToken> tokens) {
            std::string all;
            for (const SourceToken& token : tokens) {
                all += names.text(token.spelling);
                all += ' ';
            }
            return all;
        };
        // The body of g by its braces, f by its line, the header from the place of its `#include`
        // and from its own text.
        const std::uint32_t open = offsetOf(text.text, "{ return twice");
        const std::span<const SourceToken> body = unit.slice(*main, open, static_cast<std::uint32_t>(text.text.rfind('}')) + 1);
        CHECK(spelled(body) == "{ return twice ( ( ( 3 ) + ( 4 ) ) ) ; } ");
        CHECK(spelled(unit.slice(*main, text.lines->start(5), text.lines->start(6))) == "int f ( ) { return ( ( 1 ) + ( 2 ) ) ; } ");
        CHECK(spelled(unit.slice(*main, text.lines->start(4), text.lines->start(5))) == "inline int twice ( int x ) { return ( ( x ) + ( x ) ) ; } ");
        const std::uint32_t part = unit.readings[1].file;
        const SourceText partText = session.text(part);
        CHECK(partText.path.ends_with("/part.h") && spelled(unit.slice(part, offsetOf(partText.text, "{"), static_cast<std::uint32_t>(partText.text.size()))) == "{ return ( ( x ) + ( x ) ) ; } ");
        CHECK(unit.slice(*main, 0, 0).empty() && unit.slice(part + 1000, 0, 100).empty());
        if (body.size() != 16)
            return;
        // The `+` of ADD's body is written in the `#define` and stands for the call, which ends on
        // the next line; the 3 stands where the user wrote it.
        const SourcePlace call = unit.place(body[8]);
        CHECK(body[8].file == *main && body[8].offset == offsetOf(text.text, "+") && (body[8].flags & tokenBody) && body[8].origin == TokenOrigin::written);
        CHECK(call.file == *main && call.begin == offsetOf(text.text, "ADD(3") && call.end == offsetOf(text.text, "));") + 1);
        CHECK(text.lines->line(call.begin) == 10 && text.lines->column(call.begin) == 24 && text.lines->line(call.end - 1) == 11);
        CHECK(unit.place(body[6]).begin == offsetOf(text.text, "3,") && !(body[6].flags & tokenBody) && unit.invocations[body[6].invocation].macro == unit.invocations[body[8].invocation].macro);

        // The text as written: the tokens no call took, and for each call in the file's own text
        // the tokens of the text it replaced.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> written; // where, and the spelling
        for (const SourceToken& token : unit.tokens)
            if (token.invocation == 0 && token.file == *main)
                written.emplace_back(token.offset, token.spelling);
        std::size_t calls = 0;
        std::size_t withoutTokens = 0;
        std::size_t unused = 0;
        for (const SourceInvocation& invocation : unit.invocations) {
            if (invocation.macro == 0 || invocation.parent != 0 || invocation.inDirective || invocation.file != *main)
                continue;
            ++calls;
            withoutTokens += invocation.firstToken == invocation.endToken;
            for (const SourceArgument& argument : std::span<const SourceArgument>(unit.arguments).subspan(invocation.firstArgument, invocation.argumentCount))
                unused += argument.uses == 0;
            for (const SourceToken& token : text.tokens)
                if (token.offset >= invocation.begin && token.offset < invocation.end)
                    written.emplace_back(token.offset, token.spelling);
        }
        std::ranges::sort(written);
        // What the file holds from line 5 on, without the lines of `#if 0` and `#endif`.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> expected;
        for (const SourceToken& token : text.tokens)
            if (const std::uint32_t line = text.lines->line(token.offset); line >= 5 && line != 7 && line != 9)
                expected.emplace_back(token.offset, token.spelling);
        CHECK(written == expected && expected.size() == 39 && calls == 4 && withoutTokens == 2 && unused == 1);
        // A call whose arguments hold an inactive branch: its tokens and the branch's stand at the
        // call's start, so that the unit's tokens keep the order of their places.
        SourceUnit called;
        const auto other = session.preprocess("call.cpp", called);
        CHECK(other.has_value());
        if (!other)
            return;
        const SourceText callText = session.text(*other);
        auto lineSlice = [&](std::uint32_t from, std::uint32_t to) { return spelled(called.slice(*other, callText.lines->start(from), callText.lines->start(to))); };
        CHECK(lineSlice(2, 3) == "int f = 3 + no 1 + 2 " && lineSlice(3, 7) == "; ");
    });
    removeTree(tree);
}

// Every unit starts from the macros of its own command and of nothing else, in whatever order the
// units of one run are read: what a unit before it defined or removed is gone, a second
// configuration has its own macros, and a line of the command that defines nothing is a problem of
// each unit that has it.
void unitsStartFromTheMacrosOfTheirCommand()
{
    const std::string tree = makeSourceTree(
        { { "a.c", "int a = X;\n#undef X\n#define X 9\n#define ONLY_A 1\nint again = X;\n" },
          { "b.c", "int b = X;\n#ifdef ONLY_A\nleaked\n#endif\n" },
          { "c.cpp", "int c = X;\n" },
          { "compile_commands.json", "[{\"directory\":\".\",\"file\":\"a.c\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-DX=1\",\"-D1bad=3\",\"-c\",\"a.c\"]},"
                                                                                                                                                                                                    "{\"directory\":\".\",\"file\":\"b.c\",\"arguments\":[\"" +
                                         testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-DX=1\",\"-D1bad=3\",\"-c\",\"b.c\"]},"
                                                                                                                                           "{\"directory\":\".\",\"file\":\"c.cpp\",\"arguments\":[\"" +
                                         testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-DX=2\",\"-c\",\"c.cpp\"]}]" } },
        true);
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        SourceUnit unit;
        // The program of the unit of file: its tokens' spellings, a blank after each.
        auto read = [&](const std::string& file) {
            std::string text;
            if (!session.preprocess(file, unit))
                return text;
            for (const SourceToken& token : unit.tokens)
                if (!(token.flags & tokenInactive))
                    text.append(session.names().text(token.spelling)).append(" ");
            return text;
        };
        for (int round = 0; round < 2; ++round) {
            CHECK(read("a.c") == "int a = 1 ; int again = 9 ; " && unit.problems.size() == 1);
            CHECK(read("b.c") == "int b = 1 ; " && unit.problems.size() == 1);
            CHECK(read("c.cpp") == "int c = 2 ; " && unit.problems.size() == 0);
        }
    });
    const Result all = tokensIn(tree, { "--all", "--expanded" });
    CHECK(all.code == 1 && all.out.find("\nproblems 2\n") != std::string::npos && all.err.find("2 problems\n") != std::string::npos);
    removeTree(tree);
}

// What a command needs of a session beside a unit: the repository's C and C++ files, those the run
// over the repository reads, a path as it is shown, the dialect a unit was read in, and the split
// of `<file>:<first>-<last>`.
void aSessionListsSourcesShowsPathsAndAUnitSaysItsDialect()
{
    const std::string tree = makeSourceTree({ { "b.c", "int b;\n" },
                                              { "sub/a.cpp", "int a;\n" },
                                              { "notes.txt", "text\n" },
                                              { "h.hpp", "\n" },
                                              { "compile_commands.json", "[{\"directory\":\".\",\"file\":\"b.c\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c17\",\"-c\",\"b.c\"]},"
                                                                                                                                                                                                                                        "{\"directory\":\".\",\"file\":\"sub/a.cpp\",\"arguments\":[\"" +
                                                                             testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c++20\",\"-c\",\"sub/a.cpp\"]}]" } },
                                            true);
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        const auto sources = session.sources();
        CHECK(sources.has_value());
        if (!sources)
            return;
        Strings shown;
        for (const std::string& path : *sources)
            shown.emplace_back(session.shown(path));
        std::ranges::sort(shown);
        CHECK(sameRows(shown, { "b.c", "h.hpp", "sub/a.cpp" }));
        CHECK(session.shown("/elsewhere/x.c") == "/elsewhere/x.c");
        SourceUnit unit;
        CHECK(session.preprocess("b.c", unit).has_value() && unit.mode.c && unit.mode.standard == 201710 && !unit.mode.gnu);
        CHECK(session.preprocess("sub/a.cpp", unit).has_value() && !unit.mode.c && unit.mode.standard == 202002);
    });
    CHECK(tokensIn(tree, { "--all" }).out.starts_with("files 3 "));
    const auto whole = splitTarget("C:/dir/file.cpp");
    const auto ranged = splitTarget("C:/dir/file.cpp:3-9");
    CHECK(whole && whole->first == "C:/dir/file.cpp" && !whole->second);
    CHECK(ranged && ranged->first == "C:/dir/file.cpp" && ranged->second && ranged->second->first == 3 && ranged->second->last == 9);
    CHECK(!splitTarget("file.cpp:9-3") && splitTarget("file.cpp:9-3").error().ends_with("the first line is after the last"));
    removeTree(tree);
}

// A command is configured once a session, and one that differs from another in a single argument or
// in its directory alone is configured anew: the configuration is kept by all `readCommand` reads,
// compared byte for byte (`Session::configure`). b.cpp's command is a.cpp's but for one define,
// c.cpp's but for its directory, whose `inc` holds another h.h; no command names its file. Each
// unit reads its own values, also when read again after the others.
void aCommandDifferingInOneArgumentIsConfiguredAnew()
{
    auto entry = [](std::string_view directory, std::string_view file, std::string_view define) {
        return "{\"directory\":\"" + std::string(directory) + "\",\"file\":\"" + std::string(file) +
               "\",\"arguments\":[\"clang\",\"--target=x86_64-unknown-linux-gnu\",\"-std=c++23\",\"-Iinc\",\"" + std::string(define) + "\",\"-c\"]}";
    };
    const std::string text = "#include \"h.h\"\nint value = V * 10 + W;\n";
    const std::string tree = makeSourceTree({ { "a.cpp", text },
                                              { "b.cpp", text },
                                              { "sub/c.cpp", text },
                                              { "inc/h.h", "#define W 1\n" },
                                              { "sub/inc/h.h", "#define W 2\n" },
                                              { "compile_commands.json", "[" + entry(".", "a.cpp", "-DV=3") + "," + entry(".", "b.cpp", "-DV=4") + "," +
                                                                             entry("sub", "c.cpp", "-DV=3") + "]" } },
                                            true);
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        SourceUnit unit;
        // The spellings of the unit's tokens from `=` to `;`.
        auto value = [&](std::string_view path) {
            std::string spelled;
            if (!session.preprocess(path, unit).has_value())
                return spelled;
            bool after = false;
            for (const SourceToken& token : unit.tokens) {
                const std::string_view spelling = session.names().text(token.spelling);
                if (spelling == ";")
                    after = false;
                if (after)
                    spelled.append(spelling).append(" ");
                after = after || spelling == "=";
            }
            return spelled;
        };
        CHECK(value("a.cpp") == "3 * 10 + 1 ");
        CHECK(value("b.cpp") == "4 * 10 + 1 ");
        CHECK(value("sub/c.cpp") == "3 * 10 + 2 ");
        CHECK(value("a.cpp") == "3 * 10 + 1 ");
    });
    removeTree(tree);
}

// A path that `isCanonicalUnder` accepts is the one canonicalPath makes of it, and the paths that
// canonicalPath would change are refused: "." and "..", doubled and back slashes, a trailing slash,
// dot or space, a Windows device name, a ':' or a byte beyond ASCII, and the root spelled with
// another case (its first letter, a drive's on Windows, and its last directory's), which
// canonicalPath respells. One rule on every platform: these are refused on Linux too.
void aPathTakenAsCanonicalIsWhatCanonicalPathMakes()
{
    std::error_code error;
    std::string root = lexicallyNormal(pathToUtf8(std::filesystem::current_path(error)));
    while (root.size() > 1 && root.ends_with('/'))
        root.pop_back();
    CHECK(!error && canonicalPath(root + "/a", root) == root + "/a");
    auto flipped = [&](bool last) {
        std::string spelled = root;
        for (std::size_t n = 0; n < spelled.size(); ++n) {
            char& c = spelled[last ? spelled.size() - 1 - n : n];
            if (c >= 'a' && c <= 'z')
                c = static_cast<char>(c - 'a' + 'A');
            else if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
            else
                continue;
            break;
        }
        return spelled;
    };
    for (const std::string_view rest : { "/a.cpp", "/sub/b.h", "/.hidden", "/common.h", "/a..b/c", "/connect.c" }) {
        const std::string path = root + std::string(rest);
        CHECK(isCanonicalUnder(path, root) && canonicalPath(path, root) == path);
    }
    std::vector<std::string> refused = { "a.cpp", root, root + "/", flipped(false) + "/a.cpp", flipped(true) + "/a.cpp" };
    for (const std::string_view rest : { "/./a.cpp", "/sub/../a.cpp", "/sub/..", "//a.cpp", "\\a.cpp", "/sub\\a.cpp", "/a.cpp/", "/a.cpp.", "/a.cpp ", "/...", "/CON",
                                         "/con.txt", "/aux", "/Nul.h", "/COM1", "/lpt2.c", "/a:b", "/a$b", "/caf\xC3\xA9.c" })
        refused.push_back(root + std::string(rest));
    for (const std::string& path : refused) {
        CHECK(!isCanonicalUnder(path, root));
        if (isCanonicalUnder(path, root))
            std::fprintf(stderr, "taken as canonical: %s\n", path.c_str());
    }
}

// A header read again under what decided its first reading is replayed, not read: one reading
// stands for each set of macros the header's words and the macros those name have, and for each
// dialect. A header under two macro states is two variants; a macro it does not name changes
// nothing; a header that leaves only macros is two variants when it defines another; a C and a C++
// unit are two. What a unit reads is the same with replay off, on and checked; `check` reads every
// unit both ways and names a unit whose two readings differ in anything.
void repeatedInclusionsAreReplayedExactly()
{
    // A word of a header that no macro was at its first inclusion, and a word of a body of a macro
    // the header calls, are macros at its second. 70 of each: the names of at least one block of 64
    // (`Preprocessor::mayExpand`) are then untouched until after the first inclusion.
    std::string words;
    std::string body = "#define M";
    std::string defineWords;
    std::string defineBody;
    for (int i = 0; i < 70; ++i) {
        words += " W" + decimal(i);
        body += " N" + decimal(i);
        defineWords += "#define W" + decimal(i) + " v\n";
        defineBody += "#define N" + decimal(i) + " n\n";
    }
    const std::string tree = makeSourceTree(
        { { "h.h", "#ifdef A\nint a;\n#else\nint b;\n#endif\n" },
          { "d.h", "#ifdef A\n#define B 1\n#else\n#define B 2\n#endif\n" },
          { "two.cpp", "#include \"h.h\"\n#define A\n#include \"h.h\"\n#include \"h.h\"\n#define Z 1\n#include \"h.h\"\n#include \"d.h\"\nB\n#undef A\n#include \"d.h\"\nB\n" },
          { "one.c", "#include \"h.h\"\n" },
          { "one.cpp", "#include \"h.h\"\n" },
          { "g.h", "#ifndef G_H\n#define G_H\n#include \"n.h\"\n#define SQ(x) ((x) * (x))\nint g = SQ(__LINE__);\nconst char* f = __FILE__;\n#endif\n" },
          { "n.h", "#pragma once\n#line 40 \"renamed.h\"\nint n = __LINE__;\n#include \"missing.h\"\n#define CAT(a, b) a ## b\nint CAT(x, y);\n" },
          { "p.h", "#if 1 +\n#endif\nint p = UNDEF + 1;\n#ifdef A\nint pa;\n#else\nint pb;\n#endif\n\"strings\" \"joined\";\nSQ(2);\n" },
          { "c.h", "int c = __COUNTER__;\n" },
          { "inner.h", "#include \"p.h\"\n#include \"c.h\"\n" },
          { "a.cpp", "#include \"g.h\"\n#include \"g.h\"\n#include \"p.h\"\n#define A\n#include \"p.h\"\n#include \"inner.h\"\n#include \"inner.h\"\n" },
          { "b.cpp", "#define SQ(x) x\n#include \"p.h\"\n#include \"g.h\"\n#include \"n.h\"\n#include \"inner.h\"\n" },
          { "c.c", "#include \"p.h\"\n#include \"g.h\"\n" },
          { "w.h", words + "\n" },
          { "m.h", "M\n" },
          { "fresh.cpp", "#include \"w.h\"\n" + defineWords + "#include \"w.h\"\n" },
          { "body.cpp", body + "\n#include \"m.h\"\n" + defineBody + "#include \"m.h\"\n" } },
        true);
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        session.replay(SourceReplay::on);
        SourceUnit unit;
        CHECK(session.preprocess("two.cpp", unit).has_value() && unit.readings.size() == 7);
        if (unit.readings.size() != 7)
            return;
        auto variant = [&](std::size_t reading) { return unit.readings[reading].variant; };
        CHECK(variant(0) == 0xFFFFFFFFu && variant(1) != 0xFFFFFFFFu && variant(2) != 0xFFFFFFFFu && variant(1) != variant(2));
        CHECK(variant(3) == variant(2) && variant(4) == variant(2));
        CHECK(variant(5) != 0xFFFFFFFFu && variant(6) != 0xFFFFFFFFu && variant(5) != variant(6));
        std::string program;
        for (const SourceToken& token : unit.tokens)
            if (!(token.flags & tokenInactive))
                program += std::string(session.names().text(token.spelling)) + " ";
        CHECK(program == "int b ; int a ; int a ; int a ; 1 2 ");
        SourceUnit c;
        SourceUnit cxx;
        CHECK(session.preprocess("one.c", c).has_value() && session.preprocess("one.cpp", cxx).has_value() && c.readings.size() == 2 && cxx.readings.size() == 2);
        if (c.readings.size() == 2 && cxx.readings.size() == 2)
            CHECK(c.readings[1].variant != cxx.readings[1].variant && cxx.readings[1].variant == variant(1));
    });
    for (std::string_view file : { "two.cpp", "a.cpp", "b.cpp", "c.c", "fresh.cpp", "body.cpp" }) {
        const Result off = tokensIn(tree, { file, "--expanded", "--json", "--replay", "off" });
        CHECK(tokensIn(tree, { file, "--expanded", "--json" }).out == off.out);
        const Result on = tokensIn(tree, { file, "--expanded", "--json", "--replay", "on" });
        // The same problems, and what replay did after them.
        Strings problems = problemsNamed(on);
        CHECK(!problems.empty() && problems.back().starts_with("forge tokens: replay: "));
        if (!problems.empty())
            problems.pop_back();
        CHECK(on.out == off.out && on.code == off.code && problems == problemsNamed(off));
    }
    // Over the repository: the same counts, and every unit read both ways the same.
    auto withoutSeconds = [](const Result& run) { return run.out.substr(0, run.out.find("seconds ")); };
    const Result off = tokensIn(tree, { "--all", "--expanded" });
    const Result checked = tokensIn(tree, { "--all", "--expanded", "--replay", "check" });
    CHECK(withoutSeconds(checked) == withoutSeconds(off) && checked.code == off.code);
    CHECK(checked.err.find("forge tokens: replay checked 17 units: 0 differ\n") != std::string::npos);
    // For a Windows target a quoted header not beside its includer is looked for beside the files
    // that include that one: inc/sub/a.h's b.h is one/b.h from one/top.cpp and two/b.h from
    // two/two.cpp, so a reading of sub/a.h, found alike from both, replays only under the same
    // includers' directories.
    const std::string walk = makeSourceTree({ { "one/top.cpp", "#include \"sub/a.h\"\n#include \"sub/a.h\"\n" },
                                              { "two/two.cpp", "#include \"sub/a.h\"\n" },
                                              { "inc/sub/a.h", "#include \"b.h\"\n" },
                                              { "one/b.h", "int one;\n" },
                                              { "two/b.h", "int two;\n" } },
                                            true);
    std::string entries;
    for (const std::string_view file : { "one/top.cpp", "two/two.cpp" })
        entries += std::string(entries.empty() ? "" : ",") + "{\"directory\":\".\",\"file\":\"" + std::string(file) +
                   "\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=x86_64-pc-windows-msvc\",\"-nostdlibinc\",\"-Iinc\",\"-c\",\"" + std::string(file) + "\"]}";
    writeFixture(walk + "compile_commands.json", "[" + entries + "]");
    withCurrentDirectory(walk, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        session.replay(SourceReplay::on);
        SourceUnit top;
        SourceUnit other;
        CHECK(session.preprocess("one/top.cpp", top).has_value() && session.preprocess("two/two.cpp", other).has_value() && top.readings.size() == 5 &&
              other.readings.size() == 3);
        if (top.readings.size() == 5 && other.readings.size() == 3)
            CHECK(top.readings[1].variant != 0xFFFFFFFFu && top.readings[3].variant == top.readings[1].variant && other.readings[1].variant != top.readings[1].variant);
    });
    const Result walked = tokensIn(walk, { "--all", "--expanded", "--replay", "check" });
    CHECK(walked.err.find("forge tokens: replay checked 5 units: 0 differ\n") != std::string::npos);
    const Result replayed = tokensIn(walk, { "two/two.cpp", "--expanded", "--replay", "on" });
    CHECK(replayed.out == tokensIn(walk, { "two/two.cpp", "--expanded" }).out && replayed.out.find("two/b.h:1:5  name  -  -  -  two\n") != std::string::npos);
    removeTree(walk);
    CHECK(tokensIn(tree, { "a.cpp", "--replay", "on" }).code == 2);
    CHECK(tokensIn(tree, { "a.cpp", "--expanded", "--replay", "sometimes" }).code == 2);
    removeTree(tree);
}

// A reading that pushes a macro and pops it again leaves the macro as it found it, so it is kept
// and replayed like any other: own.h, read again in own.cpp. One that leaves a push open, or pops
// what a reading before it pushed, rests on the unit's other readings: open.h and close.h, read
// each time, so that open.cpp's second pop gives back the 3 its second push kept and not the 1 of
// its first. So is one whose pop finds no push at all: close.h in bare.cpp, which popper.cpp, where
// a push came before it, then reads and does not replay. And one that pops what a push before it
// kept and pushes again, which leaves as many pushes as it found: swap.h, read in s2.cpp and not
// replayed from s1.cpp. A push is a question of the key like any other: keep.h, which names Z
// nowhere else, replays in z2.cpp only as z2.cpp has Z. And a pop leaves the name with what it had
// before the push: rx.h redefines X between the two, is replayed in x3.cpp, whose X is x1.cpp's,
// and read in x2.cpp, whose X is another, each unit going on with its own X. What a replay leaves
// is what the reading left: rx5.h, which defines X before its push, gives y2.cpp the X of 5 its pop
// gives back.
void aReadingThatRestoresWhatItPushedIsReplayed()
{
    const std::string tree = makeSourceTree(
        { { "own.h", "#pragma push_macro(\"X\")\n#undef X\n#define X 2\nint a = X;\n#pragma pop_macro(\"X\")\n" },
          { "open.h", "#pragma push_macro(\"Y\")\n#undef Y\n#define Y 2\n" },
          { "close.h", "#pragma pop_macro(\"Y\")\n" },
          { "own.cpp", "#define X 1\n#include \"own.h\"\n#include \"own.h\"\nint b = X;\n" },
          { "open.cpp", "#define Y 1\n#include \"open.h\"\nint c = Y;\n#include \"close.h\"\nint d = Y;\n#undef Y\n#define Y 3\n#include \"open.h\"\n#include \"close.h\"\nint e = Y;\n" },
          { "y2.h", "#define Y 2\n" },
          { "bare.cpp", "#include \"y2.h\"\n#include \"close.h\"\nint f = Y;\n" },
          { "popper.cpp", "#define Y 1\n#pragma push_macro(\"Y\")\n#undef Y\n#include \"y2.h\"\n#include \"close.h\"\nint g = Y;\n" },
          { "keep.h", "#pragma push_macro(\"Z\")\n#pragma pop_macro(\"Z\")\nint k;\n" },
          { "z1.cpp", "#define Z 1\n#include \"keep.h\"\nint z = Z;\n" },
          { "z2.cpp", "#define Z 2\n#include \"keep.h\"\nint z = Z;\n" },
          { "swap.h", "#pragma pop_macro(\"Y\")\n#pragma push_macro(\"Y\")\n" },
          { "s1.cpp", "#define Y 1\n#pragma push_macro(\"Y\")\n#undef Y\n#include \"y2.h\"\n#include \"swap.h\"\nint s = Y;\n" },
          { "s2.cpp", "#define Y 3\n#pragma push_macro(\"Y\")\n#undef Y\n#include \"y2.h\"\n#include \"swap.h\"\nint s = Y;\n" },
          { "rx.h", "#pragma push_macro(\"X\")\n#undef X\n#define X 9\n#pragma pop_macro(\"X\")\n" },
          { "x1.h", "#define X 1\n" },
          { "x1.cpp", "#include \"x1.h\"\n#include \"rx.h\"\nint x = X;\n" },
          { "x2.cpp", "#define X 2\n#include \"rx.h\"\nint x = X;\n" },
          { "x3.cpp", "#include \"x1.h\"\n#include \"rx.h\"\nint x = X;\n" },
          { "rx5.h", "#define X 5\n#pragma push_macro(\"X\")\n#undef X\n#define X 9\n#pragma pop_macro(\"X\")\n" },
          { "y1.cpp", "#include \"rx5.h\"\nint x = X;\n" },
          { "y2.cpp", "#include \"rx5.h\"\nint x = X;\n" } },
        true);
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        session.replay(SourceReplay::on);
        auto program = [&](const SourceUnit& unit) {
            std::string text;
            for (const SourceToken& token : unit.tokens)
                if (!(token.flags & tokenInactive))
                    text += std::string(session.names().text(token.spelling)) + " ";
            return text;
        };
        SourceUnit own;
        CHECK(session.preprocess("own.cpp", own).has_value() && own.readings.size() == 3);
        if (own.readings.size() == 3)
            CHECK(own.readings[1].variant != 0xFFFFFFFFu && own.readings[2].variant == own.readings[1].variant);
        CHECK(program(own) == "int a = 2 ; int a = 2 ; int b = 1 ; ");
        SourceUnit open;
        CHECK(session.preprocess("open.cpp", open).has_value() && open.readings.size() == 5);
        if (open.readings.size() == 5)
            CHECK(std::ranges::all_of(open.readings, [](const SourceReading& reading) { return reading.variant == 0xFFFFFFFFu; }));
        CHECK(program(open) == "int c = 2 ; int d = 1 ; int e = 3 ; ");
        SourceUnit bare;
        SourceUnit popper;
        CHECK(session.preprocess("bare.cpp", bare).has_value() && session.preprocess("popper.cpp", popper).has_value() && bare.readings.size() == 3 &&
              popper.readings.size() == 3);
        if (bare.readings.size() == 3 && popper.readings.size() == 3)
            CHECK(bare.readings[2].variant == 0xFFFFFFFFu && popper.readings[2].variant == 0xFFFFFFFFu);
        CHECK(program(bare) == "int f = 2 ; " && program(popper) == "int g = 1 ; ");
        SourceUnit z1;
        SourceUnit z2;
        CHECK(session.preprocess("z1.cpp", z1).has_value() && session.preprocess("z2.cpp", z2).has_value() && z1.readings.size() == 2 && z2.readings.size() == 2);
        if (z1.readings.size() == 2 && z2.readings.size() == 2)
            CHECK(z1.readings[1].variant != 0xFFFFFFFFu && z2.readings[1].variant != z1.readings[1].variant);
        CHECK(program(z2) == "int k ; int z = 2 ; ");
        SourceUnit s1;
        SourceUnit s2;
        CHECK(session.preprocess("s1.cpp", s1).has_value() && session.preprocess("s2.cpp", s2).has_value() && s1.readings.size() == 3 && s2.readings.size() == 3);
        if (s1.readings.size() == 3)
            CHECK(s1.readings[2].variant == 0xFFFFFFFFu);
        CHECK(program(s1) == "int s = 1 ; " && program(s2) == "int s = 3 ; ");
        SourceUnit x1;
        SourceUnit x2;
        SourceUnit x3;
        CHECK(session.preprocess("x1.cpp", x1).has_value() && session.preprocess("x2.cpp", x2).has_value() && session.preprocess("x3.cpp", x3).has_value() &&
              x1.readings.size() == 3 && x2.readings.size() == 2 && x3.readings.size() == 3);
        if (x1.readings.size() == 3 && x2.readings.size() == 2 && x3.readings.size() == 3)
            CHECK(x1.readings[2].variant != 0xFFFFFFFFu && x2.readings[1].variant != x1.readings[2].variant && x3.readings[2].variant == x1.readings[2].variant);
        CHECK(program(x1) == "int x = 1 ; " && program(x2) == "int x = 2 ; " && program(x3) == "int x = 1 ; ");
        SourceUnit y1;
        SourceUnit y2;
        CHECK(session.preprocess("y1.cpp", y1).has_value() && session.preprocess("y2.cpp", y2).has_value() && y1.readings.size() == 2 && y2.readings.size() == 2);
        if (y1.readings.size() == 2 && y2.readings.size() == 2)
            CHECK(y1.readings[1].variant != 0xFFFFFFFFu && y2.readings[1].variant == y1.readings[1].variant);
        CHECK(program(y2) == "int x = 5 ; ");
    });
    for (std::string_view file : { "own.cpp", "open.cpp", "popper.cpp", "s2.cpp", "x2.cpp", "x3.cpp", "y2.cpp" }) {
        const Result off = tokensIn(tree, { file, "--expanded", "--json", "--replay", "off" });
        const Result on = tokensIn(tree, { file, "--expanded", "--json", "--replay", "on" });
        Strings problems = problemsNamed(on);
        CHECK(!problems.empty() && problems.back().starts_with("forge tokens: replay: "));
        if (!problems.empty())
            problems.pop_back();
        CHECK(on.out == off.out && on.code == off.code && problems == problemsNamed(off) && off.err.find("pop_macro") == std::string::npos);
    }
    const Result checked = tokensIn(tree, { "--all", "--expanded", "--replay", "check" });
    CHECK(checked.err.find("forge tokens: replay checked 22 units: 0 differ\n") != std::string::npos);
    removeTree(tree);
}

// With `--replay resource` only clang's own headers replay: r.h, found in the include directory of
// the command's -resource-dir, and q.h, which r.h includes, are read once and replayed in u2.cpp;
// p.h, beside the units, is read each time, where `--replay on` replays it too. A header of the
// resource directory read as a unit of its own (r.h, found beside q.h) is no reading within one.
void onlyClangsOwnHeadersReplayWithReplayResource()
{
    const std::string unit = "#include \"p.h\"\n#include <r.h>\n";
    const std::string tree = makeSourceTree(
        { { "rd/include/r.h", "#include \"q.h\"\nint r;\n" }, { "rd/include/q.h", "int q;\n" }, { "p.h", "int p;\n" }, { "u1.cpp", unit }, { "u2.cpp", unit } }, true);
    std::string entries;
    for (std::string_view file : { "u1.cpp", "u2.cpp" })
        entries.append(entries.empty() ? "[" : ",")
            .append("{\"directory\":\".\",\"file\":\"")
            .append(file)
            .append("\",\"arguments\":[\"clang-cl.exe\",\"/X\",\"-resource-dir=rd\",\"/c\",\"")
            .append(file)
            .append("\"]}");
    writeFixture(tree + "compile_commands.json", entries + "]");
    for (const SourceReplay mode : { SourceReplay::resource, SourceReplay::on }) {
        withCurrentDirectory(tree, [&] {
            SourceSession session;
            CHECK(session.start().has_value());
            session.replay(mode);
            SourceUnit u1;
            SourceUnit u2;
            CHECK(session.preprocess("u1.cpp", u1).has_value() && session.preprocess("u2.cpp", u2).has_value() && u1.readings.size() == 4 && u2.readings.size() == 4);
            if (u1.readings.size() == 4 && u2.readings.size() == 4) {
                CHECK(u1.readings[2].variant != 0xFFFFFFFFu && u2.readings[2].variant == u1.readings[2].variant);
                CHECK((u2.readings[1].variant == 0xFFFFFFFFu) == (mode == SourceReplay::resource));
            }
            std::string text;
            for (const SourceToken& token : u2.tokens)
                if (!(token.flags & tokenInactive))
                    text += std::string(session.names().text(token.spelling)) + " ";
            CHECK(text == "int p ; int q ; int r ; ");
        });
    }
    const Result checked = tokensIn(tree, { "--all", "--expanded", "--replay", "check-resource" });
    CHECK(checked.err.find("forge tokens: replay: 1 inclusions replayed, 2 read (2 kept as variants, 0 not)") != std::string::npos &&
          checked.err.find("forge tokens: replay checked 5 units: 0 differ\n") != std::string::npos);
    const Result off = tokensIn(tree, { "--all", "--expanded", "--replay", "off" });
    const Result resource = tokensIn(tree, { "--all", "--expanded", "--replay", "resource" });
    auto rows = [](const Result& run) {
        Strings kept;
        for (std::string_view row : splitLines(run.out))
            if (!row.starts_with("seconds"))
                kept.emplace_back(row);
        return kept;
    };
    CHECK(rows(resource) == rows(off) && resource.code == off.code);
    removeTree(tree);
#ifdef _WIN32
    // Without a command, the pinned LLVM's include directory is clang's: k.h there replays, w.h of
    // INCLUDE does not.
    const std::string bare = makeSourceTree({ { "v1.cpp", "#include <k.h>\n#include <w.h>\n" }, { "v2.cpp", "#include <k.h>\n#include <w.h>\n" } }, true);
    const std::string installed = makeSourceTree({ { "w.h", "int w;\n" } }, true);
    const std::string cache = slashes(makeTempDir());
    writeSourceFile(cache, "toolchains/llvm-" + std::string(clangFormatVersion) + "/lib/clang/23/include/k.h", "int k;\n");
    {
        ScopedVariable include("INCLUDE", installed);
        ScopedVariable local("LOCALAPPDATA", cache.substr(0, cache.size() - 1));
        withCurrentDirectory(bare, [&] {
            SourceSession session;
            CHECK(session.start().has_value());
            session.replay(SourceReplay::resource);
            SourceUnit v1;
            SourceUnit v2;
            CHECK(session.preprocess("v1.cpp", v1).has_value() && session.preprocess("v2.cpp", v2).has_value() && v1.readings.size() == 3 && v2.readings.size() == 3);
            if (v1.readings.size() == 3 && v2.readings.size() == 3)
                CHECK(v1.readings[1].variant != 0xFFFFFFFFu && v2.readings[1].variant == v1.readings[1].variant && v2.readings[2].variant == 0xFFFFFFFFu);
        });
    }
    removeAll(cache);
    removeAll(installed);
    removeTree(bare);
#endif
}

// Where a working directory is in its repository is asked of git once a process, and again when a
// `.git` came or went between the directory and the top git named, or above it when git named none:
// the answers are git's. A session's start asks it, and running git took most of what starting a
// session cost.
void theRepositoryIsAskedOfGitOnceAPlace()
{
    const std::string tree = makeSourceTree({ { "sub/a.cpp", "int a;\n" } }, true);
    // git names a top by its long names, whichever names the temp directory is spelled with.
    const std::string top = normalizedPath(longPath(slashes(tree.substr(0, tree.size() - 1))));
    const std::string sub = tree + "sub";
    const std::string subTop = normalizedPath(longPath(slashes(sub)));
    auto git = [](const std::string& directory) { CHECK(runProcess("git", std::vector<std::string>{ "init", "-q" }, "", directory).has_value()); };
    auto at = [](const std::string& root, std::string_view prefix) {
        const auto position = repositoryPosition();
        return position.has_value() && normalizedPath(position->root) == root && position->prefix == prefix;
    };
    withCurrentDirectory(sub, [&] {
        const std::size_t before = repositoryPositionRuns();
        CHECK(!repositoryPosition() && !repositoryPosition() && repositoryPositionRuns() == before + 1);
        git(tree);
        CHECK(at(top, "sub/") && at(top, "sub/") && repositoryPositionRuns() == before + 2);
        SourceSession first;
        SourceSession second;
        CHECK(first.start().has_value() && second.start().has_value() && repositoryPositionRuns() == before + 2);
        git(sub);
        CHECK(at(subTop, "") && at(subTop, "") && repositoryPositionRuns() == before + 3);
        removeAll(sub + "/.git/");
        CHECK(at(top, "sub/") && repositoryPositionRuns() == before + 4);
        removeAll(tree + ".git/");
        CHECK(!repositoryPosition() && repositoryPositionRuns() == before + 5);
    });
    removeAll(tree);
}

// A C++ unit's standard library is the one its command asks for with -stdlib=, else Microsoft's for
// a cl-style command, else its target's: libc++ for Darwin, FreeBSD, Android and OpenBSD,
// Microsoft's for a Windows target with Microsoft's environment, libstdc++ for any other. A unit
// without a command has the host's; a C unit has none.
void aUnitSaysItsStandardLibrary()
{
    using enum SourceLibrary;
    const std::pair<std::string_view, std::pair<std::string_view, SourceLibrary>> cases[] = {
        { "linux.cpp", { "\"clang++\",\"--target=x86_64-unknown-linux-gnu\"", libstdcxx } },
        { "asked.cpp", { "\"clang++\",\"--target=x86_64-unknown-linux-gnu\",\"-stdlib=libc++\"", libcxx } },
        { "darwin.cpp", { "\"clang++\",\"--target=arm64-apple-darwin\"", libcxx } },
        { "gnuOnDarwin.cpp", { "\"clang++\",\"--target=x86_64-apple-darwin\",\"-stdlib=libstdc++\"", libstdcxx } },
        { "platform.cpp", { "\"clang++\",\"--target=x86_64-apple-darwin\",\"-stdlib=platform\"", libcxx } },
        { "freebsd.cpp", { "\"clang++\",\"--target=x86_64-unknown-freebsd14.0\"", libcxx } },
        { "android.cpp", { "\"clang++\",\"-target\",\"aarch64-linux-android30\"", libcxx } },
        { "openbsd.cpp", { "\"clang++\",\"--target=x86_64-unknown-openbsd\"", libcxx } },
        { "windows.cpp", { "\"clang++\",\"--target=x86_64-pc-windows-msvc\"", microsoftStl } },
        { "mingw.cpp", { "\"clang++\",\"--target=x86_64-w64-windows-gnu\"", libstdcxx } },
        { "cl.cpp", { "\"clang-cl\",\"--target=x86_64-pc-windows-msvc\",\"/MD\"", microsoftStl } },
        { "clLibcxx.cpp", { "\"clang-cl\",\"--target=x86_64-pc-windows-msvc\",\"/clang:-stdlib=libc++\"", libcxx } },
        { "plain.c", { "\"clang\",\"--target=x86_64-apple-darwin\"", none } },
    };
    std::string entries;
    for (const auto& [file, command] : cases)
        entries += std::string(entries.empty() ? "" : ",") + "{\"directory\":\".\",\"file\":\"" + std::string(file) + "\",\"arguments\":[" + std::string(command.first) +
                   ",\"-c\",\"" + std::string(file) + "\"]}";
    const std::string tree = makeSourceTree({ { "compile_commands.json", "[" + entries + "]" } }, true);
    for (const auto& [file, command] : cases)
        writeFixture(tree + std::string(file), "int x;\n");
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        for (const auto& [file, command] : cases) {
            SourceUnit unit;
            const bool read = session.preprocess(file, unit).has_value();
            if (!read || unit.mode.library != command.second)
                std::fprintf(stderr, "%.*s: library %d\n", static_cast<int>(file.size()), file.data(), static_cast<int>(unit.mode.library));
            CHECK(read && unit.mode.library == command.second);
        }
    });
    // An -stdlib forge does not know is named, as clang rejects it.
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"linux.cpp\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-stdlib=libfoo\",\"-c\",\"linux.cpp\"]}]");
    CHECK(tokensIn(tree, { "linux.cpp", "--expanded" }).err.find("option of the compile command that forge does not read: -stdlib=libfoo") != std::string::npos);
    removeAll(tree);
    const std::string bare = makeSourceTree({ { "a.cpp", "int a;\n" }, { "b.c", "int b;\n" } }, true);
    withCurrentDirectory(bare, [&] {
        SourceSession session;
        SourceUnit cxx;
        SourceUnit c;
        CHECK(session.start().has_value() && session.preprocess("a.cpp", cxx).has_value() && session.preprocess("b.c", c).has_value());
#if defined(_WIN32)
        CHECK(cxx.mode.library == SourceLibrary::microsoftStl);
#elif defined(__APPLE__)
        CHECK(cxx.mode.library == SourceLibrary::libcxx);
#else
        CHECK(cxx.mode.library == SourceLibrary::libstdcxx);
#endif
        CHECK(c.mode.library == SourceLibrary::none && newestMode(true).library == SourceLibrary::none && newestMode(false).library == cxx.mode.library);
    });
    removeTree(bare);
}

// No input hangs, crashes or takes memory without bound: a file that includes itself, a macro that
// doubles its four tokens 40 times, a call nested 201 deep in its own arguments, a chain of 70000
// macros that each name the next, a `##` and a `#` that double a text 40 times, a macro that
// doubles its calls of an empty one 24 times and one that doubles its calls with 64 arguments 17
// times each stop at their limit, are named and counted as truncated; a call that never closes and
// directives without their operands are problems. The run over the repository then exits 1 and says
// how many. Two macros that call each other 200000 times through the text after them are within
// every limit: each call takes tokens that came through the first one, 200000 parents up.
void limitsStopAUnitAndAreNamed()
{
    std::string empties = "#define E\n#define B0 E E\n";
    for (int i = 1; i < 24; ++i)
        empties += "#define B" + decimal(i) + " B" + decimal(i - 1) + " B" + decimal(i - 1) + "\n";
    const std::string commas(63, ',');
    std::string arguments = "#define F(";
    for (int i = 0; i < 64; ++i)
        arguments += (i == 0 ? "a" : ", a") + decimal(i);
    arguments += ")\n#define D0 F(" + commas + ") F(" + commas + ")\n";
    for (int i = 1; i < 17; ++i)
        arguments += "#define D" + decimal(i) + " D" + decimal(i - 1) + " D" + decimal(i - 1) + "\n";
    std::string distant = "#define G(x) H\n#define H(x) G\n#define OUT G";
    for (int i = 0; i < 200000; ++i)
        distant += " (t)";
    std::string doubling = "#define A0 x x x x\n";
    for (int i = 1; i < 40; ++i)
        doubling += "#define A" + decimal(i) + " A" + decimal(i - 1) + " A" + decimal(i - 1) + "\n";
    std::string chain = "#define C0 x\n";
    for (int i = 1; i <= 70000; ++i)
        chain += "#define C" + decimal(i) + " C" + decimal(i - 1) + "\n";
    std::string pasting = "#define P0(a) a\n";
    std::string quoting = "#define Q0(a) a\n";
    for (int i = 1; i < 40; ++i) {
        pasting += "#define P" + decimal(i) + "(a) P" + decimal(i - 1) + "(a##a)\n";
        quoting += "#define Q" + decimal(i) + "(a) Q" + decimal(i - 1) + "(#a #a)\n";
    }
    std::string nested = "#define ID(x) x\n";
    for (int i = 0; i < 201; ++i)
        nested += "ID(";
    nested += "1" + std::string(201, ')') + "\n";
    const std::string tree = makeSourceTree({ { "loop.cpp", "#include \"loop.cpp\"\nx\n" },
                                              { "bomb.cpp", doubling + "A39\n" },
                                              { "chain.cpp", chain + "C70000\n" },
                                              { "paste.cpp", pasting + "P39(x)\n" },
                                              { "quote.cpp", quoting + "Q39(x)\n" },
                                              { "calls.cpp", empties + "B23\n" },
                                              { "args.cpp", arguments + "D16\n" },
                                              { "far.cpp", distant + "\nOUT\n" },
                                              { "nest.cpp", nested },
                                              { "stops.cpp", "int before;\n#error stop here\nint after;\n" },
                                              { "broken.cpp", "#define F(a, b) a b\n#if\n#else\n#elif\n#endif\n#endif\n#include\n#define\n#if (((\n#endif\nF(1\n" } },
                                            true);
    const Result run = tokensIn(tree, { "--all", "--expanded", "--json" });
    const JsonValue document = parseOutput(run);
    CHECK(run.code == 1 && member(document, "files") == 11 && member(document, "truncated") == 8 && member(document, "problems") == 8);
    // No unit holds more than the limit: what would pass it is not written.
    CHECK(member(document, "tokens") <= 11 * 4194304);
    CHECK(expandedText(tree, "far.cpp") == "G");
    for (std::string_view line : { "forge tokens: loop.cpp: read in part: includes nested more than 200 deep\n", "forge tokens: bomb.cpp: read in part: more than 4194304 tokens\n",
                                   "forge tokens: calls.cpp: read in part: more than 4194304 macro calls\n",
                                   "forge tokens: args.cpp: read in part: more than 4194304 arguments of macro calls\n",
                                   "forge tokens: chain.cpp: read in part: macro replacements nested more than 65536 deep\n",
                                   "forge tokens: paste.cpp: read in part: more than 16777216 bytes of text made by # and ##\n",
                                   "forge tokens: quote.cpp: read in part: more than 16777216 bytes of text made by # and ##\n",
                                   "forge tokens: 8 files read in part, 8 problems\n",
                                   "forge tokens: nest.cpp: read in part: macro calls nested more than 200 deep in their arguments\n",
                                   "forge tokens: broken.cpp:2: condition that cannot be evaluated\n", "forge tokens: broken.cpp:4: #elif after #else\n", "forge tokens: broken.cpp:6: #endif without #if\n", "forge tokens: broken.cpp:7: #include without a header's name\n", "forge tokens: broken.cpp:8: #define without a macro name\n",
                                   "forge tokens: broken.cpp:11: no closing parenthesis for macro F\n", "forge tokens: stops.cpp:2: #error: stop here\n" })
        CHECK(run.err.find(line) != std::string::npos);
    // An #error stops nothing: the file is read to its end, the place is named, and the exit code
    // says so when the file itself was asked for.
    const Result stops = tokensIn(tree, { "stops.cpp", "--expanded" });
    CHECK(stops.code == 1 && stops.out.find("3:5  name  -  -  -  after\n") != std::string::npos && stops.err.find("forge tokens: stops.cpp:2: #error: stop here\n") != std::string::npos);
    removeAll(tree);
    // The include depth is clang's: a header that includes itself 199 times below the unit is read
    // whole, 200 times is not (clang 23.1.1: `#include nested too deeply`).
    for (const int depth : { 199, 200 }) {
        const std::string header = "#if __INCLUDE_LEVEL__ < " + decimal(depth) + "\n#include \"r.h\"\n#else\nlevel\n#endif\n";
        const std::string deep = makeSourceTree({ { "m.c", "#include \"r.h\"\n" }, { "r.h", header } }, true);
        const Result read = tokensIn(deep, { "m.c", "--expanded" });
        const bool stopped = read.err.find("forge tokens: m.c: read in part: includes nested more than 200 deep\n") != std::string::npos;
        CHECK(read.code == (depth == 200 ? 1 : 0) && stopped == (depth == 200));
        removeAll(deep);
    }
    // 22 files without tokens, each of which includes the next twice, make 2^23 - 1 readings: they
    // stop at 4194304, which no token would (1.5 s to the stop, measured 2026-12-16).
    const std::string readings = makeSourceTree({ { "m.cpp", "#include \"h0.h\"\n" }, { "h22.h", "" } }, true);
    for (int i = 0; i < 22; ++i) {
        const std::string next = "#include \"h" + decimal(i + 1) + ".h\"\n";
        writeFixture(readings + "h" + decimal(i) + ".h", next + next);
    }
    const Result many = tokensIn(readings, { "m.cpp", "--expanded" });
    CHECK(many.code == 1 && many.err.ends_with("forge tokens: m.cpp: read in part: more than 4194304 readings of files\n"));
    removeAll(readings);
}

// A .h is read in the language of the file that includes it, and as C++ when read alone.
void includedHeadersTakeTheIncludersLanguage()
{
    const std::string tree = makeSourceTree({ { "c.c", "#include \"shared.h\"\n" }, { "cxx.cpp", "#include \"shared.h\"\n" }, { "shared.h", "class restrict;\n" } }, true);
    CHECK(sameRows(expandedRows(tree, "c.c"), { "name  -  -  -  class", "keyword  -  -  -  restrict", "operator  -  -  -  ;" }));
    CHECK(sameRows(expandedRows(tree, "cxx.cpp"), { "keyword  -  -  -  class", "name  -  -  -  restrict", "operator  -  -  -  ;" }));
    CHECK(sameRows(expandedRows(tree, "shared.h"), { "keyword  -  -  -  class", "name  -  -  -  restrict", "operator  -  -  -  ;" }));
    removeTree(tree);
}

// `--reference` runs the pinned clang only on jobs that are its own: a command whose last argument
// takes a value (`-I`) would take forge's -E as it, and clang would then link, with the command's
// --ld-path= (a fake that records its runs). The unit is that problem, and nothing runs.
void referenceRunsOnlyClangsOwnJobs()
{
    const std::string tree = makeSourceTree({ { "a.c", "int a;\n" } }, true);
    const ScopedVariable mode(childModeEnvVar, "compiler");
    const std::string linker = fakeCompiler(tree + "tools", "ld");
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"a.c\",\"arguments\":[\"clang\",\"--target=x86_64-linux-gnu\",\"--ld-path=" + slashes(linker) +
                                                     "\",\"a.c\",\"-I\"]}]");
    const Result run = tokensIn(tree, { "--reference", "a.c" });
    CHECK((run.out + run.err).find("a.c: -I, the command's last argument, takes a value: clang would take forge's -E as it, so forge cannot pass the command") != std::string::npos);
    std::error_code error;
    CHECK(!std::filesystem::exists(pathFromUtf8(linker + ".runs"), error));
    removeTree(tree);
}

// `--reference` sets forge's expanded tokens of a file against the pinned clang's. They are equal
// when every macro is the repository's or clang's own: a header neither finds counts as nothing,
// strings join across the branch between them, `_Pragma` leaves the program, a raw string keeps a
// line that starts with #, and a header gives each unit of the run what that unit's macros make of
// it. A difference is put down to the macro clang has from outside the repository and forge does
// not, through the whole of its call, or to the condition that asked for it, in the file or around
// the definition of a macro the place calls (the innermost such condition, and never an include
// guard), and anything else is other.
void referenceComparesWithClangAndNamesTheCause()
{
    const std::string tree = makeSourceTree({ { "src/same.cpp", "#include <nowhere/missing.h>\n#include <only.h>\n#include \"defs.h\"\n#define TWICE(x) x x\n"
                                                                "int a = TWICE(ONE) + DEEP;\nconst char* s = \"a\" \"b\" STR(c  d);\n#if defined(ABSENT)\nint no;\n#else\n"
                                                                "int yes = __LINE__ + LIST(1, 2);\n#endif\n"
                                                                "const char* t = \"x\"\n#ifdef ABSENT\n\"no\"\n#else\n\"yes\"\n#endif\n\"z\";\n"
                                                                "_Pragma(\"pack(push, 1)\") struct P { char c; }; _Pragma(\"pack(pop)\")\n"
                                                                "const char* r = R\"(a\n#define X\nb)\";\n"
                                                                "#ifdef __clang__\nint major = __clang_major__;\n#endif\n" },
                                              { "deep/only.h", "#define DEEP 7\n" } });
    const std::string outside = makeSourceTree({ { "sys.h", "#define OUTSIDE 3\n#define WRAP(x) ((x) + 0)\n" } }, true);
    writeFixture(tree + "src/defs.h", "#ifndef DEFS_H\n#define DEFS_H\n#define ONE 1\n#define STAMP __DATE__\n#define STR(x) #x\n#define LIST(...) __VA_OPT__(f)(__VA_ARGS__)\n"
                                      "#ifndef NOBODY_HAS\n#ifdef OUTSIDE\n#define EXPORT __attribute__((used))\n#else\n#define EXPORT\n#endif\n#endif\n#endif\n");
    writeFixture(tree + "src/system.cpp", "#include \"defs.h\"\nint v = OUTSIDE;\nlong w = 1;\nEXPORT int e;\n#ifdef OUTSIDE\nshort c;\n#endif\nchar d = STAMP[0];\nint u = WRAP(5);\nint q = LOCAL;\n");
    writeFixture(tree + "src/pre.h", "#define LOCAL 5\n");
    // Two units that give one header different macros: neither may see the other's.
    writeFixture(tree + "src/mode.h", "#pragma once\n#if MODE == 1\n#define NAME one\n#else\n#define NAME two\n#endif\n");
    writeFixture(tree + "src/one.cpp", "#define MODE 1\n#include \"mode.h\"\nint NAME;\n");
    writeFixture(tree + "src/two.cpp", "#define MODE 2\n#include \"mode.h\"\nint NAME;\n");

    Result run = tokensIn(tree, { "--reference", "src/same.cpp", "src/one.cpp", "src/two.cpp" });
    CHECK(run.code == 1 && run.err.empty() &&
          run.out == "src/same.cpp: the same 58 tokens, compared with 1 header stubbed and 1 found by forge's search\n"
                     "src/one.cpp: equal, 3 tokens\nsrc/two.cpp: equal, 3 tokens\n"
                     "units 3: 2 equal, 1 the same with help, 0 different, 0 not compared\ndifferences 0\nsystem macro 0\ncondition 0\nother 0\n");

    // A unit forge names a problem in is never equal, whatever its tokens: clang only warns of what
    // follows a header's name, and both read the header.
    writeFixture(tree + "src/extra.cpp", "#include \"defs.h\" junk\nint z = ONE;\n");
    run = tokensIn(tree, { "--reference", "src/extra.cpp" });
    CHECK(run.code == 1 && run.out == "src/extra.cpp: not equal, the same 5 tokens of a unit with 1 problem\n");
    removeAll(tree + "src/extra.cpp");

    // With a database the command is the entry's. Its forced includes forge does not read: the
    // macros of the one outside the repository are clang's own, and the macro of the one inside is
    // put down to nothing. `__DATE__` is the same text on both sides.
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"src/same.cpp\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-DABSENT\",\"-Ideep\",\"-c\",\"src/same.cpp\"]},"
                                                                                                                                                                                                                           "{\"directory\":\".\",\"file\":\"src/system.cpp\",\"arguments\":[\"" +
                                                     testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-include\",\"" +
                                                     slashes(outside) + "sys.h\",\"-include\",\"src/pre.h\",\"-c\",\"src/system.cpp\"]}]");
    run = tokensIn(tree, { "--reference", "--all", "--top", "3" });
    CHECK(run.code == 1 && run.err.empty());
    CHECK(run.out == "src/same.cpp: the same 49 tokens, compared with 1 header stubbed\n"
                     "src/system.cpp: 7 differences in 46 tokens: 4 system macro, 2 condition, 1 other\n"
                     "  2: system macro OUTSIDE\n    forge: OUTSIDE\n    clang: 3\n"
                     "  4: condition on OUTSIDE\n    forge:\n    clang: __attribute__ ( ( used ) )\n"
                     "  6: condition on OUTSIDE\n    forge:\n    clang: short c ;\n"
                     "units 2: 0 equal, 1 the same with help, 1 different, 0 not compared\ndifferences 7\nsystem macro 4: WRAP 3, OUTSIDE 1\ncondition 2: OUTSIDE 2\nother 1\n");

    // A file the database does not name has no command to give clang.
    run = tokensIn(tree, { "--reference", "src/one.cpp" });
    CHECK(run.code == 2 && run.out.empty() && run.err == "forge tokens: src/one.cpp: compile_commands.json has no entry for it\n");
    removeTree(tree);
    removeTree(outside);
}

// `--reference` as a gate. A token is equal by its spelling and by what clang's lexer calls it. A
// unit clang names an error in is not compared. A unit whose clang read a stub is not equal, a
// header clang has itself is no stub, and a stub is one unit's alone: it answers no other unit's
// `__has_include`. A line of a raw string that reads as a line marker and a # of the program first
// on its line are the program's text, and a raw string's line end is one whether or not a carriage
// return stands before it. `__FILE__` in a header only forge's search found, and in one found beside
// it, is a difference of its own cause. A path with two entries is two units. And a cause needs
// clang's own word: a macro from outside is one only while it is defined (not after an `#undef`
// outside the repository either), and a condition only when clang has its macro where the condition
// stands. What clang alone has right after the `)` of such a macro's call is that call's.
void referenceIsAGate()
{
    const std::string tree = makeSourceTree({ { "src/kind.c", "#include <absent/defs.h>\nvoid* p = NULL;\nint t = true;\n" },
                                              { "src/stop.cpp", "#error stop\nint x;\n" },
                                              { "lib/inner/named.h", "#include \"beside.h\"\nconst char* where = __FILE__;\n" },
                                              { "lib/inner/beside.h", "const char* next = __FILE__;\n" },
                                              { "src/named.cpp", "#include <inner/named.h>\nint n;\n" },
                                              { "src/stub.cpp", "#include <stddef.h>\n#include <absent/thing.h>\nsize_t n = 1;\n" },
                                              { "src/asks.cpp", "#if __has_include(<absent/thing.h>)\nint has;\n#endif\nint b;\n" },
                                              { "src/probed.cpp", "#if !__has_include(\"absent/x.h\")\n#include \"absent/x.h\"\n#endif\nint ok;\n" },
                                              { "src/text.cpp", "#define H #\nH define X 1\nconst char* r = R\"(a\n# 1 \"elsewhere.h\"\nb)\";\nint after = X;\nconst char* w = R\"(c\r\nd)\";\n" } });
    Result run = tokensIn(tree, { "--reference", "src/kind.c" });
    // Without a database the unit is C23 to both, where `true` is a keyword.
    CHECK(run.code == 1 && run.err.empty() &&
          run.out == "src/kind.c: 1 difference in 11 tokens: 0 system macro, 0 condition, 1 other, compared with 1 header stubbed\n"
                     "  2: other\n    forge: NULL (literal)\n    clang: NULL (identifier)\n");
    run = tokensIn(tree, { "--reference", "src/stop.cpp" });
    CHECK(run.code == 2 && run.out.empty() && run.err == "forge tokens: src/stop.cpp: clang: error: stop\n");
    // A stub clang did not read, which its `__has_include` found where forge found nothing, helped
    // too.
    run = tokensIn(tree, { "--reference", "src/stub.cpp", "src/probed.cpp", "src/asks.cpp", "src/text.cpp" });
    CHECK(run.code == 1 && run.err.empty() &&
          run.out == "src/stub.cpp: the same 5 tokens, compared with 1 header stubbed\n"
                     "src/probed.cpp: the same 3 tokens, compared with 1 header stubbed\n"
                     "src/asks.cpp: 1 difference in 3 tokens: 0 system macro, 0 condition, 1 other\n  2: other\n    forge: has ; int\n    clang:\n"
                     "src/text.cpp: equal, 23 tokens\n"
                     "units 4: 1 equal, 2 the same with help, 1 different, 0 not compared\ndifferences 1\nsystem macro 0\ncondition 0\nother 1\n");
    run = tokensIn(tree, { "--reference", "src/named.cpp" });
    CHECK(run.code == 1 && run.err.empty() &&
          run.out.starts_with("src/named.cpp: 2 differences in 17 tokens: 0 system macro, 0 condition, 0 other, 2 header names, compared with 2 headers found by forge's search\n"
                              "  lib/inner/beside.h:1: header name\n    forge: \"lib/inner") &&
          run.out.contains("beside.h\"\n  lib/inner/named.h:2: header name\n    forge: \"lib/inner/named.h\"\n    clang: \""));

    const std::string outside = makeSourceTree({ { "sys.h", "#define OUTSIDE 3\n#define GONE 1\n#undef GONE\n#define PLUS(x) (x) + 1\n" } }, true);
    writeFixture(tree + "src/pre.h", "#define LOCAL 5\n#define PACK(x) 0\n");
    writeFixture(tree + "src/twice.cpp", "#if N == 2\nint two;\n#endif\nint n = N;\n");
    writeFixture(tree + "src/live.cpp", "int v = OUTSIDE;\n#undef OUTSIDE\nint w = PACK(OUTSIDE);\n#ifndef GHOST\nint g = PACK(1);\n#endif\nint k = PACK(GONE);\nint p = PLUS(5);\n");
    writeFixture(tree + "compile_commands.json", "[{\"directory\":\".\",\"file\":\"src/twice.cpp\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-DN=1\",\"-c\",\"src/twice.cpp\"]},"
                                                                                                                                                                                                                            "{\"directory\":\".\",\"file\":\"src/twice.cpp\",\"arguments\":[\"" +
                                                     testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-DN=2\",\"-c\",\"src/twice.cpp\"]},"
                                                                                                                                                         "{\"directory\":\".\",\"file\":\"src/live.cpp\",\"arguments\":[\"" +
                                                     testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-include\",\"" +
                                                     slashes(outside) + "sys.h\",\"-include\",\"src/pre.h\",\"-c\",\"src/live.cpp\"]}]");
    run = tokensIn(tree, { "--reference", "--all" });
    CHECK(run.code == 1 && run.err.empty() &&
          run.out == "src/twice.cpp (entry 1): equal, 5 tokens\nsrc/twice.cpp (entry 2): equal, 8 tokens\n"
                     "src/live.cpp: 6 differences in 29 tokens: 3 system macro, 0 condition, 3 other\n"
                     "  1: system macro OUTSIDE\n    forge: OUTSIDE\n    clang: 3\n"
                     "  3: other\n    forge: PACK ( OUTSIDE )\n    clang: 0\n"
                     "  5: other\n    forge: PACK ( 1 )\n    clang: 0\n"
                     "  7: other\n    forge: PACK ( GONE )\n    clang: 0\n"
                     "  8: system macro PLUS\n    forge: PLUS\n    clang:\n"
                     "  8: system macro PLUS\n    forge:\n    clang: + 1\n"
                     "units 3: 2 equal, 0 the same with help, 1 different, 0 not compared\ndifferences 6\nsystem macro 3: PLUS 2, OUTSIDE 1\ncondition 0\nother 3\n");
    run = tokensIn(tree, { "--reference", "src/twice.cpp" });
    CHECK(run.code == 0 && run.out.starts_with("src/twice.cpp (entry 1): equal, 5 tokens\nsrc/twice.cpp (entry 2): equal, 8 tokens\nunits 2: 2 equal,"));
    removeTree(tree);
    removeTree(outside);
}

// A repository whose directory is reached by its 8.3 short name (`LONGNA~1`; GitHub's Windows
// runners have their temp directory so) reads as from its long name, which git names its top by:
// a file the command line names has its database entry, the paths shown are below the top, and git
// is not asked again for the place. So does a directory outside a repository. Skipped, and said so,
// off Windows and where the volume makes no short names.
void aDirectoryReachedByItsShortNameReadsAsByItsLongName()
{
#ifdef _WIN32
    const std::string outer = makeTempDir();
    const std::string tree = outer + "longNamedRepository\\";
    writeSourceFile(tree, "src/one.cpp", "#include \"one.h\"\nint b = A + B;\n");
    writeSourceFile(tree, "src/one.h", "#define A 1\nint a;\n");
    // Two entries, so that a file not found in the database is not read with its own command by
    // chance.
    std::string entries;
    for (const std::string_view file : { "zero", "one" })
        entries += std::string(entries.empty() ? "[" : ",") + "{\"directory\":\".\",\"file\":\"src/" + std::string(file) + ".cpp\",\"arguments\":[\"" + testCompiler("clang++") +
                   "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-DB=" + std::string(file) + "\",\"-c\",\"src/" + std::string(file) + ".cpp\"]}";
    writeFixture(tree + "compile_commands.json", entries + "]");
    writeSourceFile(tree, "src/zero.cpp", "int z;\n");
    makeRepository(tree, { "-A" }, "sources", __LINE__);
    // tree as Windows spells it with every name long, or with every name that has one short.
    auto spelled = [&](decltype(&GetLongPathNameW) convert) {
        const std::wstring wide = utf8ToUtf16(tree);
        std::wstring out(convert(wide.c_str(), nullptr, 0), L'\0');
        out.resize(out.empty() ? 0 : convert(wide.c_str(), out.data(), static_cast<DWORD>(out.size())));
        return utf16ToUtf8(out);
    };
    const std::string longTree = spelled(&GetLongPathNameW);
    const std::string shortTree = spelled(&GetShortPathNameW);
    CHECK(!longTree.empty() && !shortTree.empty());
    if (!shortTree.contains("\\LONGNA~")) {
        skip("the temp directory's volume makes no 8.3 short names (aDirectoryReachedByItsShortNameReadsAsByItsLongName)");
        removeAll(outer);
        return;
    }
    const Result compared = tokensIn(longTree, { "--reference", "src/one.cpp" });
    CHECK(compared.code == 0 && compared.out == "src/one.cpp: equal, 10 tokens\n" && compared.err.empty());
    const Result comparedShort = tokensIn(shortTree, { "--reference", "src/one.cpp" });
    CHECK(comparedShort.code == compared.code && comparedShort.out == compared.out && comparedShort.err == compared.err);
    const Result expanded = tokensIn(longTree, { "src/one.cpp", "--expanded" });
    CHECK(expanded.code == 0 && expanded.out.starts_with("src/one.h:2:1  ") && expanded.out.contains("\n2:13  name  -  B  -  one\n"));
    const Result expandedShort = tokensIn(shortTree, { "src/one.cpp", "--expanded" });
    CHECK(expandedShort.code == expanded.code && expandedShort.out == expanded.out);
    // git, asked from the long spelling, is not asked again from the short one: the place is one.
    withCurrentDirectory(longTree, [] { CHECK(repositoryPosition().has_value()); });
    withCurrentDirectory(shortTree, [] {
        const std::size_t before = repositoryPositionRuns();
        CHECK(repositoryPosition().has_value() && repositoryPositionRuns() == before);
    });
    // Outside a repository the top is the working directory, which is then spelled long too.
    removeAll(tree + ".git/");
    const Result plainShort = tokensIn(shortTree, { "src/one.cpp", "--expanded" });
    CHECK(plainShort.code == expanded.code && plainShort.out == expanded.out);
    removeAll(outer);
#else
    skip("no 8.3 short names off Windows (aDirectoryReachedByItsShortNameReadsAsByItsLongName)");
#endif
}

// A unit starts with the macros clang predefines for the target, the driver and the standard of its
// command, whatever machine forge runs on; a target the data has nothing for, also one with a
// version of its system, is a problem of the unit, which is then read with the host's. `-ansi` is
// the oldest standard; an option that changes the unit's text and that forge does not read is a
// problem: another language than the file's, a forced include, Microsoft's extensions against the
// target. So is a trigraph where the standard has them, which forge does not read.
void unitsStartWithTheMacrosOfTheirCommand()
{
    const std::string probe = "#if defined(__linux__) && defined(__aarch64__) && !defined(_WIN32) && !defined(__APPLE__) && __cplusplus == 201103L && defined(__GNUC__)\nlinuxArm\n#endif\n"
                              "#if defined(_MSC_VER) && defined(_WIN64) && defined(_M_X64) && !defined(__linux__) && _MSVC_LANG == 202002L\nwindowsCl\n#endif\n"
                              "#if defined(__APPLE__) && defined(__x86_64__) && !defined(__linux__) && __STDC_VERSION__ == 199901L && !defined(__cplusplus)\nappleC\n#endif\n";
    const std::string tree = makeSourceTree({ { "a.cpp", probe } });
    for (const char* name : { "b.cpp", "c.c", "d.cpp" })
        writeFixture(tree + name, probe);
    writeFixture(tree + "compile_commands.json",
                 "[{\"directory\":\".\",\"file\":\"a.cpp\",\"arguments\":[\"" + testCompiler("clang++") + "\",\"--target=aarch64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c++11\",\"-c\",\"a.cpp\"]},"
                                                                                                                                                                                     "{\"directory\":\".\",\"file\":\"b.cpp\",\"arguments\":[\"" +
                     testCompiler("clang-cl") + "\",\"--target=x86_64-pc-windows-msvc\",\"/X\",\"/std:c++20\",\"/c\",\"b.cpp\"]},"
                                                "{\"directory\":\".\",\"file\":\"c.c\",\"arguments\":[\"" +
                     testCompiler("clang") + "\",\"-target\",\"x86_64-apple-darwin\",\"-nostdlibinc\",\"-std=c99\",\"-c\",\"c.c\"]},"
                                             "{\"directory\":\".\",\"file\":\"d.cpp\",\"arguments\":[\"" +
                     testCompiler("clang++") + "\",\"--target=riscv64-unknown-elf\",\"-nostdlibinc\",\"-c\",\"d.cpp\"]}]");
    CHECK(expandedText(tree, "a.cpp") == "linuxArm");
    CHECK(expandedText(tree, "b.cpp") == "windowsCl");
    CHECK(expandedText(tree, "c.c") == "appleC");
    const Result unknown = tokensIn(tree, { "d.cpp", "--expanded" });
    CHECK(unknown.code == 1 && unknown.err.find("forge tokens: d.cpp:1: no predefined macros for the target riscv64-unknown-elf\n") != std::string::npos);
    removeTree(tree);
    const std::string options = makeSourceTree(
        { { "a.c", "#if defined(__STRICT_ANSI__) && !defined(__STDC_VERSION__)\nansi\n#endif\n" },
          { "b.cpp", "b\n" },
          { "c.cpp", "c\n" },
          { "d.cpp", "d\n" },
          { "e.cpp", "e\n" },
          { "f.cpp", "f\n" },
          { "compile_commands.json", "[{\"directory\":\".\",\"file\":\"a.c\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-ansi\",\"-c\",\"a.c\"]},"
                                                                                                                                                                                                    "{\"directory\":\".\",\"file\":\"b.cpp\",\"arguments\":[\"" +
                                         testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-x\",\"c\",\"-c\",\"b.cpp\"]},"
                                                                                                                                           "{\"directory\":\".\",\"file\":\"c.cpp\",\"arguments\":[\"" +
                                         testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-include\",\"pre.h\",\"-c\",\"c.cpp\"]},"
                                                                                                                                             "{\"directory\":\".\",\"file\":\"d.cpp\",\"arguments\":[\"" +
                                         testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-fms-extensions\",\"-c\",\"d.cpp\"]},"
                                                                                                                                             "{\"directory\":\".\",\"file\":\"e.cpp\",\"arguments\":[\"" +
                                         testCompiler("clang++") + "\",\"--target=x86_64-apple-macos14\",\"-nostdlibinc\",\"-c\",\"e.cpp\"]},"
                                                                   "{\"directory\":\".\",\"file\":\"f.cpp\",\"arguments\":[\"" +
                                         testCompiler("clang++") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-include-pch\",\"pre.pch\",\"-c\",\"f.cpp\"]}]" } },
        true);
    CHECK(expandedText(options, "a.c") == "ansi");
    for (const auto& [file, problem] : { std::pair{ "b.cpp", "b.cpp:1: option of the compile command that forge does not read: -x c" },
                                         std::pair{ "c.cpp", "c.cpp:1: option of the compile command that forge does not read: forced include pre.h" },
                                         std::pair{ "d.cpp", "d.cpp:1: option of the compile command that forge does not read: -fms-extensions" },
                                         std::pair{ "e.cpp", "e.cpp:1: no predefined macros for the target x86_64-apple-macos14" },
                                         std::pair{ "f.cpp", "f.cpp:1: option of the compile command that forge does not read: forced include pre.pch" } }) {
        const Result run = tokensIn(options, { file, "--expanded" });
        CHECK(run.code == 1 && problemsNamed(run) == Strings{ "forge tokens: " + std::string(problem) });
    }
    removeTree(options);
    // Where the standard has trigraphs (C before 2023, C++ before 2017, without gcc's dialect) or
    // the last of `-trigraphs`, `-ftrigraphs` and `-fno-trigraphs` asks for them, forge does not
    // read them and names the file at its first; elsewhere they are text, as in clang.
    const std::string trigraphs = makeSourceTree(
        { { "t.c", "int a;\n?\?=define T 1\nT ?\?(\n" },
          { "g.c", "?\?=define T 1\n" },
          { "n.cpp", "?\?=define T 1\n" },
          { "gt.c", "?\?=define T 1\n" },
          { "nt.c", "?\?=define T 1\n" },
          { "compile_commands.json", "[{\"directory\":\".\",\"file\":\"t.c\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c11\",\"-c\",\"t.c\"]},"
                                                                                                                                                                                                    "{\"directory\":\".\",\"file\":\"g.c\",\"arguments\":[\"" +
                                         testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=gnu11\",\"-c\",\"g.c\"]},"
                                                                                                                                           "{\"directory\":\".\",\"file\":\"n.cpp\",\"arguments\":[\"" +
                                         testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c++17\",\"-c\",\"n.cpp\"]},"
                                                                                                                                           "{\"directory\":\".\",\"file\":\"gt.c\",\"arguments\":[\"" +
                                         testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=gnu11\",\"-trigraphs\",\"-c\",\"gt.c\"]},"
                                                                                                                                           "{\"directory\":\".\",\"file\":\"nt.c\",\"arguments\":[\"" +
                                         testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c11\",\"-ftrigraphs\",\"-fno-trigraphs\",\"-c\",\"nt.c\"]}]" } },
        true);
    const Result strict = tokensIn(trigraphs, { "t.c", "--expanded" });
    CHECK(strict.code == 1 && problemsNamed(strict) == Strings{ "forge tokens: t.c:2: trigraph, which forge does not read" });
    CHECK(tokensIn(trigraphs, { "g.c", "--expanded" }).code == 0 && tokensIn(trigraphs, { "n.cpp", "--expanded" }).code == 0 && tokensIn(trigraphs, { "nt.c", "--expanded" }).code == 0);
    const Result asked = tokensIn(trigraphs, { "gt.c", "--expanded" });
    CHECK(asked.code == 1 && problemsNamed(asked) == Strings{ "forge tokens: gt.c:1: trigraph, which forge does not read" });
    removeTree(trigraphs);
}


// SourceSession::preprocess with an arm: each conditional of the unit's own file takes that arm,
// counted from 0, or its last when it has fewer; the files it includes keep the arms their macros
// give (k.h keeps k1). `#ifdef FOO` (one arm) is open in every pass; `#if C` with `#if D ... #else`
// inside it is open in pass 1 too, so d1 is read. `#if F` inside the `#else` of `#if E` is open
// only where that `#else` is. g.h, included twice, is read once in every pass.
void aForcedArmReadsTheUnitsConditionalsInThatArm()
{
    const std::string tree = makeSourceTree({ { "x.cpp", "#ifdef FOO\na0\n#endif\n#if A\nb0\n#else\nb1\n#endif\n#if B == 1\nc0\n#elif B == 2\nc1\n#else\nc2\n#endif\n"
                                                         "#if C\n#if D\nd0\n#else\nd1\n#endif\n#endif\n#if E\ne0\n#else\n#if F\nf0\n#endif\n#endif\n"
                                                         "#include \"g.h\"\n#include \"g.h\"\n#include \"k.h\"\n" },
                                              { "g.h", "#ifndef G_H\n#define G_H\ng0\n#endif\n" },
                                              { "k.h", "#if K\nk0\n#else\nk1\n#endif\n" } },
                                            true);
    writeFixture(tree + "compile_commands.json",
                 "[{\"directory\":\".\",\"file\":\"x.cpp\",\"arguments\":[\"" + testCompiler("clang") + "\",\"--target=x86_64-unknown-linux-gnu\",\"--sysroot=" + testSysroot() + "\",\"-std=c++23\",\"-c\",\"x.cpp\"]}]");
    withCurrentDirectory(tree, [&] {
        SourceSession session;
        CHECK(session.start().has_value());
        SourceUnit unit;
        // The program of x.cpp read with arm: its tokens' spellings, a blank after each.
        auto read = [&](std::optional<std::uint32_t> arm) {
            std::string text;
            if (!session.preprocess("x.cpp", unit, arm))
                return text;
            for (const SourceToken& token : unit.tokens)
                if (!(token.flags & tokenInactive))
                    text.append(session.names().text(token.spelling)).append(" ");
            return text;
        };
        CHECK(read(std::nullopt) == "b1 c2 g0 k1 ");
        CHECK(read(0) == "a0 b0 c0 d0 e0 g0 k1 ");
        CHECK(read(1) == "a0 b1 c1 d1 f0 g0 k1 ");
        CHECK(read(2) == "a0 b1 c2 d1 f0 g0 k1 ");
        CHECK(read(std::nullopt) == "b1 c2 g0 k1 ");
    });
    removeTree(tree);
}

} // namespace

int runSourceTests()
{
    const int before = failures;
    scannerGivesEachLiteralItsClass();
    scannerReadsOperatorsDigraphsAndAlternativeTokens();
    scannerTakesTheLanguageFromTheExtension();
    scannerFollowsTheUnitsStandard();
    aUnitWithoutACommandIsReadInTheNewestDialect();
    scannerSplicesLinesAndKeepsEachTokensPlace();
    scannerReadsHeaderNamesAndNeverFails();
    tokensCommandTakesARangeAndJsonAndNamesItsErrors();
    macrosExpandAsTheStandardSays();
    theStandardsExamplesExpandAsInClang();
    directivesAroundACallAreReadAsClangReadsThem();
    shiftStaysOneTokenThroughExpansion();
    variableArgumentsComeAndGoAsInClang();
    definitionsAreCheckedAndTheLaterOneWins();
    directivesAreObeyedOrNamed();
    literalsAreNamedFoldedAndKeptInPieces();
    importAndModuleAreKeywordsWhereTheyStartADirective();
    conditionsAreComputedAsClangComputesThem();
    conditionsForgeRefusesAreNamed();
    whatConditionsRestOnIsCounted();
    inactiveBranchesAreMarkedAndTheirDirectivesIgnored();
    includesAreReadInPlaceWithTheMacrosOfThePlace();
    anUnreadableFileFailsTheRunOverTheRepository();
    includesResolveBesideThenRootsThenTheOnlyFile();
    includesSearchAsClangAndNameWhatTheyRefuse();
    headersOutsideTheRepositoryAreRead();
    installedHeadersAreFoundFromTheirLayout();
    msvcDirectoriesAreClangClsOwn();
    clangClFindsMsvcInItsSysroot();
    leavesTheEnvironmentAsItFoundIt(clangClFindsAnInstalledMsvc);
    aCommandSearchesItsCompilersOwnHeaders();
    clangsEndianHeaderDefersToTheSystems();
    buildingModuleIsZero();
    clangsOwnStddefReadsAsClangDoes();
    aGccCommandReadsTheDirectoriesItsGccLists();
    aCompilerInsideTheRepositoryIsNotRun();
    aGccIsAskedOnceForEachLanguage();
    gccOnPathSearchesAsItSays();
    clangForLinuxSearchesTheGccInstallation();
    linuxClangOnPathSearchesAsItSays();
    unfollowedSearchOptionsAreNamed();
    aUnitWithoutACommandReadsTheInstalledHeaders();
#ifdef _WIN32
    clangsHeadersBesideForgeAreReadWithoutThePinnedLlvm();
#endif
    parseRunsSayWhichInstalledHeadersWereNotFound();
    aWalkThatFailedSaysSoAndNotThatTheFilesWereWalked();
    aRunOutsideGitSaysItWalkedTheTree();
    missingHeadersAddedAreTheUnionOfTheWorkers();
#ifdef _WIN32
    aRunWithoutMsvcSaysHowToGetIt();
#endif
    aSearchAsksTheFileSystemOnceAPath();
    aSearchThatRestsOnTheIncludersIsMadeForEachOfThem();
    expandedTokensCarryTheirCallAndPlace();
    tokensNameWhereTheyAreWrittenAndEveryCallTheyWentThrough();
    linesGiveTheLineAndColumnOfEveryByte();
    aUnitIsSlicedByPlaceAndGivesBackTheTextAsWritten();
    repeatedInclusionsAreReplayedExactly();
    aReadingThatRestoresWhatItPushedIsReplayed();
    onlyClangsOwnHeadersReplayWithReplayResource();
    aSessionListsSourcesShowsPathsAndAUnitSaysItsDialect();
    aCommandDifferingInOneArgumentIsConfiguredAnew();
    aPathTakenAsCanonicalIsWhatCanonicalPathMakes();
    aUnitSaysItsStandardLibrary();
    theRepositoryIsAskedOfGitOnceAPlace();
    unitsStartFromTheMacrosOfTheirCommand();
    limitsStopAUnitAndAreNamed();
    includedHeadersTakeTheIncludersLanguage();
    referenceComparesWithClangAndNamesTheCause();
    referenceRunsOnlyClangsOwnJobs();
    referenceIsAGate();
    aDirectoryReachedByItsShortNameReadsAsByItsLongName();
    unitsStartWithTheMacrosOfTheirCommand();
    aForcedArmReadsTheUnitsConditionalsInThatArm();
    return failures == before ? 0 : 1;
}
