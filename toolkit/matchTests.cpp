#include "tests.h"

namespace {

// One finding of `forge similar --source`: its two places as file and lines.
struct MatchFinding {
    std::string hereFile;
    std::int64_t hereFirst = 0;
    std::int64_t hereLast = 0;
    std::string originalFile;
    std::int64_t originalFirst = 0;
    std::int64_t originalLast = 0;
};

// `forge similar --source --all` (JSON, every group) run in a tree that holds files alone (no
// repository, no compile database). jobs: the --jobs value.
JsonValue matchOfTree(std::initializer_list<std::pair<std::string_view, std::string_view>> files, std::string_view jobs = "2")
{
    const std::string tree = makeSourceTree(files, true);
    Result run;
    withCurrentDirectory(tree, [&] { run = runForge({ "similar", "--source", "--all", "--top", "0", "--jobs", jobs }); });
    removeAll(tree);
    CHECK(run.code == 0);
    return parseOutput(run);
}

// Each group's copies but its first (the reference), each paired with that reference: here the
// copy, original the reference.
std::vector<MatchFinding> findingsOf(const JsonValue& document)
{
    std::vector<MatchFinding> found;
    const JsonValue* list = document.get("groups");
    CHECK(list != nullptr && list->isArray());
    if (list == nullptr)
        return found;
    for (const JsonValue& group : list->arrVal) {
        const JsonValue* copies = group.get("members");
        if (copies == nullptr || copies->arrVal.empty())
            continue;
        const JsonValue& reference = copies->arrVal[0];
        for (std::size_t k = 1; k < copies->arrVal.size(); ++k) {
            const JsonValue& copy = copies->arrVal[k];
            found.push_back({ copy.get("file")->strVal, copy.get("first")->intOr(), copy.get("last")->intOr(), reference.get("file")->strVal,
                              reference.get("first")->intOr(), reference.get("last")->intOr() });
        }
    }
    return found;
}

// One group of `forge similar --source`: its lane and kind, and each copy's file, first line,
// whether it is the one to keep, and its kind and differing literals against the reference (the
// first).
struct MatchGroup {
    std::string lane;
    std::string kind;
    std::int64_t tokens = 0;
    struct Copy {
        std::string file;
        std::int64_t first = 0;
        std::int64_t last = 0;
        bool keep = false;
        std::string kind;
        std::int64_t literals = 0;
    };
    std::vector<Copy> copies;
    std::vector<MatchGroup> related;
};

std::vector<MatchGroup> groupsIn(const JsonValue* list)
{
    std::vector<MatchGroup> result;
    for (const JsonValue& group : list->arrVal) {
        MatchGroup& added = result.emplace_back();
        added.lane = group.get("lane")->strVal;
        added.kind = group.get("kind")->strVal;
        added.tokens = group.get("tokens")->intOr();
        for (const JsonValue& copy : group.get("members")->arrVal) {
            const JsonValue* kind = copy.get("kind");
            const JsonValue* literals = copy.get("literals");
            added.copies.push_back({ copy.get("file")->strVal, copy.get("first")->intOr(), copy.get("last")->intOr(), copy.get("keep")->boolVal, kind != nullptr ? kind->strVal : "",
                                     literals != nullptr ? literals->intOr() : 0 });
        }
        if (const JsonValue* related = group.get("related"))
            added.related = groupsIn(related);
    }
    return result;
}

std::vector<MatchGroup> groupsOf(const JsonValue& document)
{
    const JsonValue* list = document.get("groups");
    CHECK(list != nullptr && list->isArray());
    return list != nullptr ? groupsIn(list) : std::vector<MatchGroup>{};
}

// Every group of entries: each entry, then the groups listed under it.
std::vector<MatchGroup> withRelated(const std::vector<MatchGroup>& entries)
{
    std::vector<MatchGroup> all;
    for (const MatchGroup& entry : entries) {
        all.push_back(entry);
        all.insert(all.end(), entry.related.begin(), entry.related.end());
    }
    return all;
}

std::int64_t summaryCount(const JsonValue& document, std::string_view key)
{
    const JsonValue* summary = document.get("summary");
    const JsonValue* value = summary != nullptr ? summary->get(key) : nullptr;
    return value != nullptr ? value->intOr(-1) : -1;
}

constexpr std::string_view sumOfSquares = R"(int sumOfSquares(const int* values, int count)
{
    int total = 0;
    for (int i = 0; i < count; ++i) {
        int value = values[i];
        total += value * value;
    }
    return total;
}
)";

constexpr std::string_view squaresTotal = R"(int squaresTotal(const int* items, int size)
{
    int acc = 0;
    for (int k = 0; k < size; ++k) {
        int item = items[k];
        acc += item * item;
    }
    return acc;
}
)";

// A function copied into another file with every name changed is found, as the two functions' lines
// (the anchors cover their bodies, lines 2 to 9; a whole function is shown from its declaration).
void aRenamedCopyInAnotherFileIsFound()
{
    const JsonValue document = matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", squaresTotal } });
    const std::vector<MatchFinding> found = findingsOf(document);
    CHECK(found.size() == 1);
    if (found.size() != 1)
        return;
    const MatchFinding& f = found[0];
    CHECK((f.hereFile == "a.cpp" && f.originalFile == "b.cpp") || (f.hereFile == "b.cpp" && f.originalFile == "a.cpp"));
    CHECK(f.hereFirst == 1 && f.hereLast == 9 && f.originalFirst == 1 && f.originalLast == 9);
}

// Three functions equal up to renaming are one class: indexed once, and one group of three copies.
void bodiesEqualUpToRenamingAreCollapsed()
{
    constexpr std::string_view third = R"(int third(const int* xs, int n)
{
    int s = 0;
    for (int j = 0; j < n; ++j) {
        int x = xs[j];
        s += x * x;
    }
    return s;
}
)";
    const JsonValue document = matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", squaresTotal }, { "c.cpp", third } });
    CHECK(summaryCount(document, "functions") == 3);
    CHECK(summaryCount(document, "classes") == 1);
    CHECK(summaryCount(document, "groups") == 1);
    CHECK(findingsOf(document).size() == 2);
}

// A block written twice inside one function is found: the function is paired with itself, and the
// two places do not overlap.
void aBlockRepeatedInsideOneFunctionIsFound()
{
    constexpr std::string_view twice = R"(void twice(int* a, int* b, int n)
{
    for (int i = 0; i < n; ++i) {
        if (a[i] < 0)
            a[i] = -a[i];
        a[i] = a[i] * 2 + 1;
    }
    for (int j = 0; j < n; ++j) {
        if (b[j] < 0)
            b[j] = -b[j];
        b[j] = b[j] * 2 + 1;
    }
}
)";
    const std::vector<MatchFinding> found = findingsOf(matchOfTree({ { "twice.cpp", twice } }));
    CHECK(found.size() == 1);
    if (found.size() != 1)
        return;
    const MatchFinding& f = found[0];
    CHECK(f.hereFile == "twice.cpp" && f.originalFile == "twice.cpp");
    CHECK(f.hereLast < f.originalFirst || f.originalLast < f.hereFirst);
    CHECK(std::min(f.hereFirst, f.originalFirst) >= 3 && std::max(f.hereLast, f.originalLast) <= 12);
}

// The refine stage's bar: a shared run of 25 tokens in two longer bodies that differ otherwise is a
// candidate and not a finding (under 30 tokens and under half of either body); with the `while`
// loop after it shared too, the pair is a finding.
void aShortSharedRunIsACandidateAndNotAFinding()
{
    constexpr std::string_view loopFirst = R"(int first(const int* values, int count)
{
    int total = 0;
    for (int i = 0; i < count; ++i)
        total += values[i];
    while (count > 3) {
        count = count / 2 - 1;
        values = values + 1;
    }
    if (count == 7)
        return -1;
    return total * 3;
}
)";
    constexpr std::string_view loopSecond = R"(int second(const int* values, int count)
{
    int total = 0;
    for (int i = 0; i < count; ++i)
        total += values[i];
    switch (count) {
    case 1:
        return 4;
    case 2:
        return total;
    default:
        break;
    }
    do {
        --count;
    } while (count);
    return total + 9;
}
)";
    constexpr std::string_view loopThird = R"(int third(const int* values, int count)
{
    int total = 0;
    for (int i = 0; i < count; ++i)
        total += values[i];
    while (count > 3) {
        count = count / 2 - 1;
        values = values + 1;
    }
    switch (count) {
    case 1:
        return 4;
    case 2:
        return total;
    default:
        break;
    }
    do {
        --count;
    } while (count);
    return total + 9;
}
)";
    const JsonValue apart = matchOfTree({ { "a.cpp", loopFirst }, { "b.cpp", loopSecond } });
    CHECK(summaryCount(apart, "candidates") == 1);
    CHECK(findingsOf(apart).empty());
    const JsonValue together = matchOfTree({ { "a.cpp", loopFirst }, { "c.cpp", loopThird } });
    CHECK(findingsOf(together).size() == 1);
}

// A member function defined out of its class, in a unit whose class comes from a header that
// another unit reads too, is a unit of its own and found.
void anOutOfLineMemberIsFound()
{
    constexpr std::string_view header = "struct C {\n    int f(const int* values, int count);\n};\n";
    constexpr std::string_view member = R"(#include "c.h"
int C::f(const int* values, int count)
{
    int total = 0;
    for (int i = 0; i < count; ++i) {
        int value = values[i];
        total += value * value;
    }
    return total;
}
)";
    const std::string first = "#include \"c.h\"\n" + std::string(sumOfSquares);
    const std::vector<MatchFinding> found = findingsOf(matchOfTree({ { "c.h", header }, { "a.cpp", first }, { "b.cpp", member } }));
    CHECK(found.size() == 1);
    if (found.size() == 1)
        CHECK((found[0].hereFile == "b.cpp" && found[0].hereFirst == 2) || (found[0].originalFile == "b.cpp" && found[0].originalFirst == 2));
}

// An anchor holds one renaming: the names of one side map one to one onto the other's. Line 5 of
// these copies maps `a` to `y` where line 2 mapped it to `x`, so the anchor ends at line 4; the
// copy then grows over the statements that pair (line 5, line 6, the body's braces) into the whole
// function, shown from its declaration, and is edited.
void aCopyGrowsPastWhereTheRenamingBreaks()
{
    constexpr std::string_view left = R"(int f(int a, int b) {
    int t = a + b;
    for (int i = 0; i < a; ++i)
        t += b * i;
    a = t;
    return t;
}
)";
    constexpr std::string_view right = R"(int g(int x, int y) {
    int s = x + y;
    for (int k = 0; k < x; ++k)
        s += y * k;
    y = s;
    return s;
}
)";
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", left }, { "b.cpp", right } }));
    CHECK(found.size() == 1 && found[0].kind == "edited");
    if (found.size() == 1)
        for (const MatchGroup::Copy& copy : found[0].copies)
            CHECK(copy.first == 1 && copy.last == 7);
}

// A function a header defines is one body however many units read it, in C and in C++ alike: it is
// not paired with itself.
void aHeaderFunctionReadByManyUnitsIsOneBody()
{
    constexpr std::string_view header = R"(static inline int sumOf(const int* values, int count)
{
    int total = 0;
    for (int i = 0; i < count; ++i) {
        int value = values[i];
        total += value * value;
    }
    return total;
}
)";
    const JsonValue document = matchOfTree({ { "h.h", header }, { "a.c", "#include \"h.h\"\n" }, { "b.cpp", "#include \"h.h\"\n" }, { "c.cpp", "#include \"h.h\"\n" } });
    CHECK(summaryCount(document, "functions") == 1);
    CHECK(findingsOf(document).empty());
}

// A compound statement is a unit of its own from 20 tokens up to 85% of the block it lies in: the
// first loop of f (20 tokens) is one, its second (17 tokens) is not, nor is the loop of g (26 of
// the body's 28 tokens).
void blocksAreUnitsFromTwentyTokensToMostOfTheirParent()
{
    constexpr std::string_view text = R"(int f(const int* v, int n)
{
    int s = 0;
    for (int i = 0; i < n; ++i) s += v[i];
    for (int i = 0; i < n; ++i) s += i;
    return s;
}
void g(int n, int s)
{
    for (int i = 0; i < n; ++i) {
        s += i * i;
        s -= 1;
    }
}
)";
    CHECK(summaryCount(matchOfTree({ { "f.cpp", text } }), "matchUnits") == 3);
}

// The output does not depend on the number of threads: units read on one thread or on several, a
// header's function claimed by whichever unit, give the same findings in the same order and the
// same search (postings, hits, candidates, pairs: they change with any fingerprint). With
// FORGE_MATCH_HOLD_FIRST_UNIT the first unit (0main.c) waits until the second has read, so
// 0part.c's own reading of its function, which 0main.c includes and then claims, runs first and
// meets `aaLaunch` (a macro in 0main.c, a call in 0part.c alone); on one thread it never runs. Read
// on sqlite (test/tt3_*.c in test/threadtest3.c): spellings numbered among all those met moved with
// such a reading, and every fingerprint with them; numbered among those the kept bodies use, they
// do not.
void theOutputDoesNotDependOnTheThreads()
{
    constexpr std::string_view header = R"(static inline int sumOf(const int* v, int n)
{
    int s = 0;
    for (int i = 0; i < n; ++i) {
        s += v[i] * v[i];
        if (s > 1000)
            s -= 1000;
    }
    return s;
}
)";
    constexpr std::string_view part = R"(static int stress(int* values, int count, int limit)
{
    int total = 0;
    for (int i = 0; i < count; ++i) {
        total += aaLaunch(values[i], limit) - aaLaunch(i, count);
        if (total > limit)
            total = aaLaunch(total % limit, 3);
    }
    return total;
}
)";
    const std::string first = "static int firstOf(int* values, int count)\n{\n    return count > 0 ? values[0] * 3 - values[count - 1] : 0;\n}\n"
                              "#define aaLaunch(x, y) ((x) * (y) + 1)\n#include \"0part.c\"\n";
    std::string a = "#include \"h.h\"\n" + std::string(sumOfSquares);
    std::string b = "#include \"h.h\"\n" + std::string(squaresTotal);
    auto run = [&](std::string_view jobs) {
        JsonValue document = matchOfTree({ { "0main.c", first }, { "0part.c", part }, { "h.h", header }, { "a.cpp", a }, { "b.cpp", b }, { "c.c", "#include \"h.h\"\n" } }, jobs);
        std::string text;
        const JsonValue* list = document.get("groups");
        CHECK(list != nullptr);
        if (list != nullptr)
            text += formatJsonValue(*list);
        const JsonValue* summary = document.get("summary");
        CHECK(summary != nullptr);
        if (summary != nullptr)
            for (const char* key : { "postings", "hits", "candidates", "pairs" })
                text += " " + formatJsonValue(*summary->get(key));
        return text;
    };
    const char* variable = "FORGE_MATCH_HOLD_FIRST_UNIT";
    const std::optional<std::string> saved = getEnvVar(variable);
#ifdef _WIN32
    _putenv_s(variable, "1");
#else
    setenv(variable, "1", 1);
#endif
    const std::string one = run("1");
    CHECK(one.find("a.cpp") != std::string::npos);
    CHECK(run("3") == one);
    CHECK(run("10") == one);
#ifdef _WIN32
    _putenv_s(variable, saved ? saved->c_str() : "");
#else
    if (saved)
        setenv(variable, saved->c_str(), 1);
    else
        unsetenv(variable);
#endif
}

// Each copy's kind against the reference: the same text is identical, the same text with every name
// changed is renamed, and one literal changed (in the middle, of the same class) makes it edited,
// with that literal counted.
void eachCopyHasItsKind()
{
    std::string bounded(sumOfSquares);
    bounded.replace(bounded.find("        total += value * value;\n"), 0, "        total %= 1000;\n");
    std::string otherBound = bounded;
    otherBound.replace(otherBound.find("1000"), 4, "999");
    const std::vector<MatchGroup> same = groupsOf(matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", sumOfSquares } }));
    const std::vector<MatchGroup> renamed = groupsOf(matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", squaresTotal } }));
    const std::vector<MatchGroup> edited = groupsOf(matchOfTree({ { "a.cpp", bounded }, { "b.cpp", otherBound } }));
    CHECK(same.size() == 1 && same[0].kind == "identical");
    CHECK(renamed.size() == 1 && renamed[0].kind == "renamed");
    CHECK(edited.size() == 1 && edited[0].kind == "edited" && edited[0].copies.size() == 2 && edited[0].copies[1].literals == 1);
}

// Copies only between test files, example programs, or files that each define `main` (programs
// built on their own) are a lane of their own, below production code; where a test file and
// production code hold a copy, the production copy is the one to keep, even when the test file is
// listed first. A copy inside one program, or between a program and other code, is production.
void testCodeIsItsOwnLaneAndNeverTheCopyToKeep()
{
    const std::vector<MatchGroup> tests = groupsOf(matchOfTree({ { "test/a.cpp", sumOfSquares }, { "test/b.cpp", squaresTotal } }));
    CHECK(tests.size() == 1 && tests[0].lane == "tests, examples, programs and other projects");
    const std::vector<MatchGroup> examples = groupsOf(matchOfTree({ { "examples/one/main.cpp", sumOfSquares }, { "examples/two/main.cpp", squaresTotal } }));
    CHECK(examples.size() == 1 && examples[0].lane == "tests, examples, programs and other projects");
    const std::string mainFunction = "\nint main(int count, char** words)\n{\n    return count > 1 ? words[1][0] : 0;\n}\n";
    const std::vector<MatchGroup> programs = groupsOf(matchOfTree({ { "showOne.cpp", std::string(sumOfSquares) + mainFunction }, { "showTwo.cpp", std::string(squaresTotal) + mainFunction } }));
    CHECK(!programs.empty() && programs[0].lane == "tests, examples, programs and other projects");
    const std::vector<MatchGroup> oneProgram = groupsOf(matchOfTree({ { "showOne.cpp", std::string(sumOfSquares) + mainFunction }, { "library.cpp", squaresTotal } }));
    CHECK(oneProgram.size() == 1 && oneProgram[0].lane == "production");
    const std::vector<MatchGroup> inOneProgram = groupsOf(matchOfTree({ { "showOne.cpp", std::string(sumOfSquares) + std::string(squaresTotal) + mainFunction } }));
    CHECK(inOneProgram.size() == 1 && inOneProgram[0].lane == "production");
    const std::vector<MatchGroup> mixed = groupsOf(matchOfTree({ { "aTest.cpp", sumOfSquares }, { "b.cpp", squaresTotal } }));
    CHECK(mixed.size() == 1 && mixed[0].lane == "production");
    if (mixed.size() == 1)
        for (const MatchGroup::Copy& copy : mixed[0].copies)
            CHECK(copy.keep == (copy.file == "b.cpp"));
}

// An example program by its file name: a word of its stem is demo, example, sample or tutorial (or
// a plural), the stem split at other characters, at a change between letters and digits, and at a
// capital that starts a word. A word that only holds one (resample) is not.
void anExampleByItsFileNameIsItsOwnLane()
{
    const std::pair<std::string_view, std::string_view> aside[] = { { "imgui_demo.cpp", "app_demo.cpp" },
                                                                    { "sample_0_benchmark.cpp", "sample_1_benchmark.cpp" },
                                                                    { "TinyAudioExample.cpp", "WindowExamples.cpp" },
                                                                    { "example1.cpp", "example2.cpp" },
                                                                    { "NO_SYS_SampleCode.cpp", "GLTutorialCode.cpp" } };
    for (const auto& [first, second] : aside) {
        const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { first, sumOfSquares }, { second, squaresTotal } }));
        if (found.size() != 1 || found[0].lane != "tests, examples, programs and other projects")
            std::fprintf(stderr, "  files %.*s\n", static_cast<int>(first.size()), first.data());
        CHECK(found.size() == 1 && found[0].lane == "tests, examples, programs and other projects");
    }
    const std::vector<MatchGroup> words = groupsOf(matchOfTree({ { "resample.cpp", sumOfSquares }, { "demolish.cpp", squaresTotal } }));
    CHECK(words.size() == 1 && words[0].lane == "production");
}

// A generator's mark leaves a file out only when it marks that file: a comment saying another file
// is generated, or a string holding generated code's banner, leaves its file in.
void aGeneratorMarkMustMarkTheFileItself()
{
    const std::string generated = "/* DO NOT EDIT THIS FILE - it is machine generated */\n" + std::string(sumOfSquares);
    const std::string another = "// The \"table.h\" include file is an automatically generated file.\n// Do not edit table.h directly.\n// The test vectors in this file were generated from a script.\n" + std::string(sumOfSquares);
    const std::string banner = "const char* banner = \"This file has been automatically generated by a tool\";\n" + std::string(squaresTotal);
    const JsonValue document = matchOfTree({ { "gen.cpp", generated }, { "a.cpp", another }, { "b.cpp", banner } });
    CHECK(summaryCount(document, "generated") == 1);
    const JsonValue* leftOut = document.get("summary")->get("leftOut");
    CHECK(leftOut != nullptr && leftOut->arrVal.size() == 1 && leftOut->arrVal[0].get("file")->strVal == "gen.cpp");
    const std::vector<MatchGroup> found = groupsOf(document);
    CHECK(found.size() == 1 && found[0].copies.size() == 2);
}

// A copy's size counts each written token once: a function of eight calls to one macro holds well
// over 100 tokens once expanded, and some 10 written inside it (its arguments and its `return`).
// The macro is defined once, in a header: its definition is a unit of its own.
void aCopysSizeCountsWrittenTokens()
{
    constexpr std::string_view text = R"(#include "step.h"
unsigned mix(unsigned v)
{
    STEP(v) STEP(v) STEP(v) STEP(v) STEP(v) STEP(v) STEP(v) STEP(v)
    return v;
}
)";
    const std::vector<MatchGroup> found =
        groupsOf(matchOfTree({ { "step.h", "#define STEP(x) x = x * 31 + 7; x ^= x >> 3; x += 11;\n" }, { "a.cpp", text }, { "b.cpp", text } }));
    CHECK(found.size() == 1 && found[0].tokens > 0 && found[0].tokens < 20);
}

// A group inside a larger one is left out: two copies of a function holding a repeated block are
// one group for the function and one for the repeat inside it (listed under it: the same files),
// not a third for the block's two copies.
void aGroupInsideALargerOneIsLeftOut()
{
    constexpr std::string_view text = R"(int twice(const int* a, const int* b, int n)
{
    int s = 0;
    for (int i = 0; i < n; ++i) {
        int v = a[i] * 3 + 1;
        if (v > 100)
            v -= 100;
        s += v * v;
    }
    for (int i = 0; i < n; ++i) {
        int v = b[i] * 3 + 1;
        if (v > 100)
            v -= 100;
        s += v * v;
    }
    return s;
}
)";
    const JsonValue document = matchOfTree({ { "a.cpp", text }, { "b.cpp", text } });
    const std::vector<MatchGroup> found = groupsOf(document);
    CHECK(found.size() == 1 && found[0].related.size() == 1);
}

// A copy is whole statements, balanced: it neither starts with the end of a block it is not in nor
// ends inside a block it opened. Here the two functions share the end of their first block (lines 5
// and 6) and the head of their loop (lines 7 to 9), whose third statement differs; the first
// statements, an `if` and a `while`, do not pair, so the copy does not grow over them.
void aCopyIsWholeBalancedStatements()
{
    constexpr std::string_view first = R"(int first(int n, int* out)
{
    if (n < 0) {
        report("negative value given to the first one", n);
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        int value = out[i] * 3 + n;
        out[i] = value > 100 ? value - 100 : value;
        first(out, i, value);
    }
    return n;
}
)";
    constexpr std::string_view second = R"(int second(int n, int* out)
{
    while (n > 64) {
        warn(n, 64);
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        int value = out[i] * 3 + n;
        out[i] = value > 100 ? value - 100 : value;
        second[i] = { out, value };
    }
    return n;
}
)";
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", first }, { "b.cpp", second } }));
    for (const MatchGroup& group : found)
        for (const MatchGroup::Copy& copy : group.copies)
            CHECK(copy.first > 6 && (copy.first != 7 || copy.last >= 11));
}

// Repeated cases of one switch: case 0 and case 2 are one copy, case 1 and case 3 another, and
// grown they align two ways (cases 0 and 1 against 2 and 3, cases 1 and 2 against 3 and 4). Merging
// those two alignments would make one copy whose sides overlap, which is no copy at all, and either
// alignment spans two cases: each case is a copy of its own, and case 0 (lines 6 to 16) is found.
void repeatedCasesAreFoundWhenTheirAlignmentsOverlap()
{
    constexpr std::string_view source = R"(void faceMap(int face, int n0, int n1, int n2, Array& out)
{
    int q0, q1;
    switch (face) {
    case 0:
        q0 = n0;
        q1 = n1;
        if (out.size() != q0 * q1) {
            out = Array(q0 * q1);
            out.fill(0);
        }
        for (int i = 0; i < n0 * n1; ++i) {
            out[i] = i;
        }
        break;
    case 1:
        q0 = n0;
        q1 = n2;
        if (out.size() != q0 * q1) {
            out = Array(q0 * q1);
            out.fill(0);
        }
        for (int k = 0; k < n2; k++) {
            for (int i = 0; i < n0; ++i) {
                out[k * n0 + i] = n0 * n1 * k + i;
            }
        }
        break;
    case 2:
        q0 = n1;
        q1 = n2;
        if (out.size() != q0 * q1) {
            out = Array(q0 * q1);
            out.fill(0);
        }
        for (int i = 0; i < n1 * n2; i++) {
            out[i] = n0 - 1 + i * n0;
        }
        break;
    case 3:
        q0 = n0;
        q1 = n2;
        if (out.size() != q0 * q1) {
            out = Array(q0 * q1);
            out.fill(0);
        }
        for (int k = 0; k < n2; k++) {
            for (int i = 0; i < n0; ++i) {
                out[n0 * (n1 - 1) + k * n0 * n1 + i] = n0 * n1 * k + i;
            }
        }
        break;
    case 4:
        q0 = n1;
        q1 = n2;
        if (out.size() != q0 * q1) {
            out = Array(q0 * q1);
            out.fill(0);
        }
        for (int i = 0; i < n1 * n2; i++) {
            out[i] = i * n0;
        }
        break;
    case 5:
        q0 = n0;
        q1 = n1;
        if (out.size() != q0 * q1) {
            out = Array(q0 * q1);
            out.fill(0);
        }
        for (int i = 0; i < n0 * n1; i++) {
            out[i] = n0 * n1 * (n2 - 1) + i;
        }
        break;
    default:
        fail("face value (> 5) is out of range");
        break;
    }
}
)";
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", "struct Array;\n" + std::string(source) } }));
    bool caseZero = false;
    for (const MatchGroup& entry : found) {
        std::vector<MatchGroup> groups = entry.related;
        groups.push_back(entry);
        for (const MatchGroup& group : groups)
            for (const MatchGroup::Copy& copy : group.copies)
                caseZero = caseZero || (copy.first == 6 && copy.last == 16);
    }
    CHECK(caseZero);
}

// Two cases of one switch, renamed copies of a braced block and its `break`: the block's core and
// the `break` each grow into the whole case, and the two grown copies are one, the union of their
// pairs (merging by order alone kept the `break` and lost the core, and the case with it).
void renamedCasesAreOneCopyOfTheWholeCase()
{
    constexpr std::string_view source = R"(struct Graph;
struct Composite;
void transfer(Graph& graph, Composite& composite, char tag)
{
    switch (tag) {
    case 'V': {
        PointMap& pointMap = graph.allPoints();
        for (int i = 0; i < composite.items.size(); i++) {
            composite.geometry.push_back(pointMap[composite.items[i].id()]);
        }
    } break;
    case 'S':
    case 'E': {
        SegmentMap& segmentMap = graph.allSegments();
        for (int i = 0; i < composite.items.size(); i++) {
            composite.geometry.push_back(segmentMap[composite.items[i].id()]);
        }
    } break;
    default:
        fail(tag);
    }
}
)";
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", source } }));
    CHECK(found.size() == 1 && found[0].kind == "edited"); // the second case has two labels
    if (found.size() == 1 && found[0].copies.size() == 2)
        CHECK(found[0].copies[0].first + found[0].copies[1].first == 6 + 12 && found[0].copies[0].last + found[0].copies[1].last == 11 + 18);
}

// Six alike loops in a row, not in a switch: a body paired with itself aligns them shifted by one
// loop and by two, and merging two such alignments would make a copy whose sides overlap, which is
// no copy and left the first loop in no group.
void repeatedLoopsKeepTheirFirstLoop()
{
    std::string source = "void scaleAll(double* a, double* b, double* c, double* d, double* e, double* f, int n, double s)\n{\n";
    for (const char* name : { "a", "b", "c", "d", "e", "f" })
        source += std::string("    for (int i = 0; i < n; ++i) {\n        ") + name + "[i] = " + name + "[i] * s + " + name + "[n - 1 - i] / (s + 1.0);\n    }\n";
    source += "}\n";
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", source } }));
    bool first = false;
    for (const MatchGroup& entry : found) {
        std::vector<MatchGroup> groups = entry.related;
        groups.push_back(entry);
        for (const MatchGroup& group : groups)
            for (const MatchGroup::Copy& copy : group.copies)
                first = first || copy.first == 3;
    }
    CHECK(first);
}

// Two option chains (each one `if`-`else` statement) that share one branch of 30 tokens and differ
// in every other: the shared branch is the copy, not the two chains, though the chains' tokens are
// half alike (keywords, brackets, `arg ==`): a run under half of a statement does not make it one
// statement written twice.
void aSharedBranchDoesNotMakeTwoChainsACopy()
{
    auto chain = [](std::string_view name, std::string_view rest) {
        return "struct Options;\nint parseCount(const char*, int, int, const char*);\nvoid " + std::string(name) +
               R"((Options& options, const char* arg, const char* value)
{
    if (equal(arg, "--jobs")) {
        options.jobs = parseCount(value, 1, 256, "jobs") + options.reserved * 2 - 1;
    })" + std::string(rest) +
               "\n}\n";
    };
    const std::string first = chain("parseFirst", R"( else if (equal(arg, "--json")) {
        options.json = true;
    } else if (equal(arg, "--top")) {
        options.top = parseCount(value, 0, 1000, "top");
    } else if (equal(arg, "--quiet")) {
        options.quiet = !options.verbose;
    })");
    const std::string second = chain("parseSecond", R"( else if (equal(arg, "--depth")) {
        options.depth = depthOf(value) + 1;
    } else if (equal(arg, "--color")) {
        setColor(options, value[0] == 'y');
    } else {
        fail(arg);
    })");
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", first }, { "b.cpp", second } }));
    for (const MatchGroup& group : found)
        for (const MatchGroup::Copy& copy : group.copies)
            CHECK(copy.first >= 5 && copy.last <= 7);
}

// The large functions' two statements before their loop.
constexpr std::string_view statementsBeforeTheLoop = "    prepare(values, count);\n    for (int k = 0; k < limit; k += 2)\n        values[k % count] -= weights[k % 7] * 2;\n";

// Four functions that share a loop: two large ones (c.cpp and d.cpp) copied whole, which hold two
// statements before it, and two small ones (a.cpp and b.cpp), listed first, which hold a `return
// total` after it. a.cpp starts with `first` and holds `after` between the loop and its return,
// b.cpp starts with a statement of its own. Every line of the copies is written alike.
JsonValue loopOfFourFunctions(std::string_view first, std::string_view after = "")
{
    const std::string loop = R"(    for (int i = 0; i < count; ++i) {
        if (values[i] > limit)
            values[i] = limit - (values[i] - limit) / 2;
        total += values[i] * weights[i % 7];
    }
)";
    auto large = [&](std::string_view name) {
        return "int " + std::string(name) + "(int* values, const int* weights, int count, int limit)\n{\n    int total = count * 3;\n" +
               std::string(statementsBeforeTheLoop) + loop + "    record(values, count, total);\n    flush(total > limit ? limit : total, count);\n    return total - limit;\n}\n";
    };
    auto small = [&](std::string_view name, std::string_view start, std::string_view end) {
        return "int " + std::string(name) + "(int* values, const int* weights, int count, int limit, int total)\n{\n" + std::string(start) + loop +
               std::string(end) + "    return total;\n}\n";
    };
    const std::string declared = "void record(int*, int, int);\nvoid flush(int, int);\nvoid prepare(int*, int);\n";
    return matchOfTree({ { "a.cpp", declared + small("clampThird", first, after) },
                         { "b.cpp", declared + small("clampFourth", "    total += limit;\n", "") },
                         { "c.cpp", declared + large("clampFirst") },
                         { "d.cpp", declared + large("clampSecond") } });
}

// A group half of whose copies a larger group holds keeps the other half: the large functions,
// copied whole, hold the loop the small ones also copy, so the loop's group stands with the small
// functions' copies (a.cpp listed first, so it is the loop group's reference).
void aGroupKeepsTheCopiesALargerGroupDoesNotHold()
{
    bool smallPair = false;
    for (const MatchGroup& group : withRelated(groupsOf(loopOfFourFunctions("    report(count);\n")))) {
        bool first = false, second = false;
        for (const MatchGroup::Copy& copy : group.copies) {
            first = first || copy.file == "a.cpp";
            second = second || copy.file == "b.cpp";
        }
        smallPair = smallPair || (first && second);
    }
    CHECK(smallPair);
}

// A group with a copy on a place of a higher-ranked entry's group (the two copies overlapping by
// half of each) is listed under that entry. Here the copy of the declaration and the first loop
// (lines 3-5 and 11-13) heads an entry; the first function's two loops (4-5 and 6-7), alike as a
// repeat inside it, stood as a second entry listing lines 4-5 again (reduced from a file of
// `ConSLAM` where it did).
void aGroupOnAnEntrysPlaceIsListedUnderIt()
{
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", R"(void growBuffer(char* newData, const char* oldData, int count, int offset)
{
    int index, oldSize, newSize;
    for (index = 0; index < oldSize; ++index)
        newData[index] = oldData[index];
    for (; index < offset; ++index)
        newData[index] = 0;
}
void shrinkBuffer(char* newData, const char* oldData, int count, int offset)
{
    int index, oldSize, newSize;
    for (index = 0; index < offset; ++index)
        newData[index] = oldData[index];
    for (; index < newSize; ++index)
        newData[index] = oldData[index + count];
}
)" } }));
    std::vector<std::pair<std::size_t, MatchGroup::Copy>> places; // entry, copy
    for (std::size_t e = 0; e < found.size(); ++e)
        for (const MatchGroup& group : withRelated({ found[e] }))
            for (const MatchGroup::Copy& copy : group.copies)
                places.emplace_back(e, copy);
    CHECK(places.size() >= 5);
    for (const auto& [e, x] : places)
        for (const auto& [f, y] : places)
            CHECK(e == f || 2 * (std::min(x.last, y.last) - std::max(x.first, y.first) + 1) < std::max(x.last - x.first, y.last - y.first) + 1);
}

// A copy shown as identical copies what its group shows of the reference, so written alike it spans
// as many lines; a copy of another part is shown as edited. Here a.cpp (the reference, listed
// first) copies the large functions' two statements before the loop and the loop (6-13), and the
// loop and its return with b.cpp (7-12). Before, the group showed a.cpp over both parts (6-14) and
// every copy as identical (read on `cpython` and folly: 42 lines against 30, 328 tokens against
// 316).
void everyCopyOfAGroupCopiesOnePart()
{
    bool partOfB = false; // b.cpp's copy, shown as edited
    for (const MatchGroup& group : withRelated(groupsOf(loopOfFourFunctions(statementsBeforeTheLoop)))) {
        const std::int64_t lines = group.copies[0].last - group.copies[0].first;
        for (const MatchGroup::Copy& copy : group.copies) {
            CHECK(!(copy.kind == "identical" || (copy.kind.empty() && group.kind == "identical")) || copy.last - copy.first == lines);
            partOfB = partOfB || (copy.file == "b.cpp" && copy.first == 7 && copy.last == 12 && copy.kind == "edited");
        }
    }
    CHECK(partOfB);
}

// A group shows its reference over the part its copies copy when a fold has taken away the copies
// of the part it was formed on: here a.cpp copies the loop and the `record` call after it with the
// large functions, and the loop alone with b.cpp; the large functions' whole group takes their
// copies, and the loop's group shows a.cpp's loop (7-11) as identical to b.cpp's. Without, it
// showed a.cpp 7-12 against b.cpp 7-11, edited.
void aFoldedGroupShowsThePartItsCopiesCopy()
{
    bool loop = false;
    for (const MatchGroup& group : withRelated(groupsOf(loopOfFourFunctions("    report(count);\n", "    record(values, count, total);\n"))))
        loop = loop || (group.kind == "identical" && group.copies.size() == 2 &&
                        std::ranges::all_of(group.copies, [](const MatchGroup::Copy& copy) { return (copy.file == "a.cpp" || copy.file == "b.cpp") && copy.first == 7 && copy.last == 11; }));
    CHECK(loop);
}

// One body of blocks q q p q q p q (q an `if`, p a loop): it repeats q p q, lines 7-17 as 18-28.
// Paired with itself it aligns two ways, and the copies of the two alignments overlap on both
// sides; merged, the one copy's sides would overlap, which is no copy, and the repeat was lost.
void twoAlignmentsOfOneBodyStayApart()
{
    auto q = [](char v) {
        return std::string("    if (") + v + "[0] > limit) {\n        " + v + "[0] = limit - (" + v + "[0] - limit) / 2;\n        total += " + v +
               "[0] * weight;\n    }\n";
    };
    auto p = [](char v) { return std::string("    for (int i = 0; i < n; ++i) {\n        ") + v + "[i] = " + v + "[i] * s + " + v + "[n - 1 - i] / (s + 1.0);\n    }\n"; };
    const std::string source = "void work(double* a, double* b, double* c, double* d, int n, double s, double limit, double weight, double total)\n{\n" + q('a') +
                               q('a') + p('a') + q('d') + q('a') + p('b') + q('a') + "}\n";
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", source } }));
    CHECK(found.size() == 1);
    if (found.size() == 1 && found[0].copies.size() == 2)
        CHECK(found[0].copies[0].first + found[0].copies[1].first == 7 + 18 && found[0].copies[0].last + found[0].copies[1].last == 17 + 28);
}

// Two option chains, alike but for a branch the second inserts in the middle, each branch doing
// something of its own shape: an `if` with its `else if`s is one list of branches, so the inserted
// branch is skipped and the rest pair. Nested as the tree holds them (each `else if` inside the one
// before), the inserted branch shifts every level after it and only the tail paired.
void anInsertedBranchLeavesTheChainOneCopy()
{
    auto chain = [](std::string_view name, std::string_view type, std::string_view inserted) {
        return "int " + std::string(name) + "(int count, const char** args, " + std::string(type) + "& options)\n{\n" +
               R"(    for (int i = 1; i < count; ++i) {
        const char* arg = args[i];
        if (equal(arg, "--jobs"))
            options.jobs = parseCount(args[++i]);
        else if (equal(arg, "--quiet"))
            options.quiet = true;
)" + std::string(inserted) +
               R"(        else if (equal(arg, "--out")) {
            options.out = args[++i];
            options.haveOut = true;
        } else if (equal(arg, "--level"))
            options.level = clampLevel(parseCount(args[++i]), 0, 9);
        else if (equal(arg, "--name"))
            appendName(options.names, args[++i]);
        else
            return reportUnknown(arg);
    }
    return 0;
}
)";
    };
    const std::string first = chain("readOptions", "Options", "");
    const std::string second = chain("readSettings", "Settings", R"(        else if (equal(arg, "--verbose")) {
            for (int k = 0; k < 3; ++k)
                options.verbosity[k] = true;
        }
)");
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", first }, { "b.cpp", second } }));
    CHECK(found.size() == 1);
    if (found.size() == 1 && found[0].copies.size() == 2)
        CHECK(found[0].copies[0].first == 1 && found[0].copies[1].first == 1);
}

// Two dispatchers that share their first statements, then each an `if`-`else if` chain whose
// conditions are alike (`equal(word, "...")`) and whose branches do unrelated things: the copy is
// the shared statements. The chains' own tokens pair, but a statement whose children do not pair is
// not one statement written twice, so the copy does not grow into the chains.
void alikeConditionsDoNotMakeAChainACopy()
{
    auto dispatcher = [](std::string_view name, std::string_view branches) {
        return "int " + std::string(name) + R"((const char* word, Machine& machine)
{
    const std::size_t length = std::strlen(word);
    if (length == 0 || length > machine.longestWord)
        return machine.reject(word, length);
    machine.history.push_back(std::string(word, length));
)" + std::string(branches) +
               "    return 0;\n}\n";
    };
    const std::string first = dispatcher("readOptions", R"(    if (equal(word, "start"))
        machine.jobs = parseCount(word + 6);
    else if (equal(word, "stop"))
        machine.quiet = true;
    else if (equal(word, "reset"))
        machine.out = word;
    else if (equal(word, "dump"))
        machine.level = 9;
    else if (equal(word, "step"))
        appendName(machine.names, word);
    else if (equal(word, "trace"))
        machine.color = !machine.color;
)");
    const std::string second = dispatcher("dispatchCommand", R"(    if (equal(word, "start"))
        machine.begin();
    else if (equal(word, "stop"))
        return 1;
    else if (equal(word, "reset"))
        throw ResetRequest{};
    else if (equal(word, "dump"))
        printState(stdout, machine, 0);
    else if (equal(word, "step"))
        ++machine.ticks;
    else if (equal(word, "trace"))
        machine.trace = machine.trace + 1;
)");
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", first }, { "b.cpp", second } }));
    CHECK(found.size() == 1);
    for (const MatchGroup& group : found)
        for (const MatchGroup::Copy& copy : group.copies)
            CHECK(copy.first == 3 && copy.last == 6);
}

// The bar on an enclosing statement's anchored share, both ways. Two loops whose one statement
// differs only at its end: the anchored run covers most of each loop, which grows to the whole
// functions, edited. Two checks of a view-typed value alike in every statement but with a different
// test and message: the anchored run is under half of each `if`, and the bar refuses it. (Without
// the bar the checks are one copy; the bar is kept for time, measured in `enclosingCore`.)
void anEnclosingStatementNeedsHalfOfItAnchored()
{
    constexpr std::string_view loops = R"(double weighFirst(const double* values, const double* weights, int count, double offset)
{
    double total = 0;
    for (int i = 0; i < count; ++i)
        total += values[i] * weights[i % 7] + values[count - 1 - i] / (weights[i % 5] + 1.0) - offset;
    return total;
}

double weighSecond(const double* values, const double* weights, int count, double bias)
{
    double sum = 1;
    for (int i = 0; i < count; ++i)
        sum += values[i] * weights[i % 7] + values[count - 1 - i] / (weights[i % 5] + 1.0) - bias * 2;
    return sum / count;
}
)";
    const std::vector<MatchGroup> kept = groupsOf(matchOfTree({ { "a.cpp", loops } }));
    CHECK(kept.size() == 1);
    if (kept.size() == 1 && kept[0].copies.size() == 2)
        CHECK(kept[0].copies[0].first + kept[0].copies[1].first == 1 + 9 && kept[0].copies[0].last + kept[0].copies[1].last == 7 + 15);
    constexpr std::string_view checks = R"(void checkReturn(Checker& checker, Cursor cursor, Cursor function, Context& context)
{
    Type returned = resultType(typeOf(function));
    if (checker.enabled(Trap::danglingView) && isViewType(returned)) {
        Source source = classifySource(firstChild(cursor), function);
        if (source != Source::safe) {
            checker.add(Trap::danglingView, cursor, context, std::string("returning view bound to ") + std::string(labelOf(source)));
        }
    }
    checkNarrowing(firstChild(cursor), returned, cursor, context);
}

void checkField(Checker& checker, Cursor field, Cursor init, Context& context)
{
    Type declared = typeOf(field);
    if (checker.enabled(Trap::danglingView) && isViewType(declared)) {
        Source source = classifySource(init, nullCursor());
        if (source == Source::temporary) {
            checker.add(Trap::danglingView, init, context, "member view '" + spellingOf(field) + "' default-initialized from temporary");
        }
    }
    checkNarrowing(init, declared, init, context);
}
)";
    CHECK(groupsOf(matchOfTree({ { "a.cpp", checks } })).empty());
}

// A generated body of 800 statements of one shape (as a generated model's forward pass writes
// them): each fingerprint stands in it about 800 times, and pairing every place with every later
// one made such bodies hold 1.2e9 pairs. Each place pairs with at most the 256 after it, so the
// pairs stay within 256 times the postings, and the pairs not formed are counted and said.
void aRepeatedFingerprintPairsWithTheNextPlacesOnly()
{
    auto number = [](int value) {
        char digits[16];
        return std::string(digits, std::to_chars(digits, digits + sizeof(digits), value).ptr);
    };
    std::string source = "void forward(const double* q, const double* qd, double* tmp)\n{\n";
    for (int k = 0; k < 800; ++k) {
        std::string line = "    tmp[";
        line += number(k + 2);
        line += "] = q[";
        line += number(k % 7);
        line += "] * tmp[";
        line += number(k);
        line += "] + qd[";
        line += number(k % 5);
        line += "] * tmp[";
        line += number(k + 1);
        source += line + "];\n";
    }
    source += "}\n";
    const std::string tree = makeSourceTree({ { "model.cpp", source } }, true);
    Result run;
    withCurrentDirectory(tree, [&] { run = runForge({ "similar", "--source", "--all", "--top", "0", "--jobs", "2" }); });
    removeAll(tree);
    CHECK(run.code == 0);
    const JsonValue document = parseOutput(run);
    const JsonValue* summary = document.get("summary");
    CHECK(summary != nullptr);
    if (summary == nullptr)
        return;
    const std::int64_t hits = summary->get("hits")->intOr(), postings = summary->get("postings")->intOr();
    CHECK(postings > 0 && hits <= 256 * postings);
    CHECK(summary->get("hitsNotFormed")->intOr() > 0);
    CHECK(run.err.find("not formed") != std::string::npos);
}

// A predicate written twice, the second with one more alternative: the anchors cover the first's
// alternatives, which end `;` on one side and `||` on the other, so no whole statement is
// identical. The `return` statements around them pair as one statement edited, and the copy is the
// two whole functions, edited.
void aCopyOfPartOfOneStatementGrowsToTheStatement()
{
    constexpr std::string_view first = R"(bool isCallable(int kind)
{
    return kind == functionDecl || kind == methodDecl || kind == constructorDecl ||
           kind == destructorDecl || kind == conversionDecl;
}
)";
    constexpr std::string_view second = R"(bool isCallable(int kind)
{
    return kind == functionDecl || kind == methodDecl || kind == constructorDecl ||
           kind == destructorDecl || kind == conversionDecl || kind == templateDecl;
}
)";
    const std::string names = "enum { functionDecl, methodDecl, constructorDecl, destructorDecl, conversionDecl, templateDecl };\n";
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", names + std::string(first) }, { "b.cpp", names + std::string(second) } }));
    CHECK(found.size() == 1 && found[0].kind == "edited");
    if (found.size() == 1)
        for (const MatchGroup::Copy& copy : found[0].copies)
            CHECK(copy.first == 2 && copy.last == 6);
}

// A copy grows only over statements that pair: names the copy does not rename pair only with
// themselves, and a statement that shares only brackets and separators with the other side's (line
// 7, two calls of two arguments) does not pair, so the copy ends at line 6.
void aCopyDoesNotGrowOverStatementsThatShareOnlySyntax()
{
    auto function = [](std::string_view name, std::string_view last) {
        return "void " + std::string(name) + R"((int* values, int count, int limit)
{
    int total = 0;
    for (int i = 0; i < count; ++i)
        total += values[i] * values[i] - limit;
    total = total / (count + 1) + limit * 2;
)" + std::string(last) +
               "}\n";
    };
    const std::string declared = "void audit(int, int*);\nvoid notify(int, int);\n";
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", declared + function("first", "    audit(total, values);\n") },
                                                                 { "b.cpp", declared + function("second", "    notify(limit, count);\n") } }));
    CHECK(found.size() == 1);
    if (found.size() == 1)
        for (const MatchGroup::Copy& copy : found[0].copies)
            CHECK(copy.first == 5 && copy.last == 8);
}

// Code in an inactive `#if` branch is not compared, but two copies whose inactive branches differ
// are not identical: they are edited.
void anInactiveBranchThatDiffersMakesACopyEdited()
{
    auto withBranch = [](std::string_view branch) {
        std::string text(sumOfSquares);
        text.replace(text.find("    return total;"), 0, "#if defined(SLOW_SUMS)\n" + std::string(branch) + "#endif\n");
        return text;
    };
    const std::vector<MatchGroup> same = groupsOf(matchOfTree({ { "a.cpp", withBranch("    total = slow(total);\n") }, { "b.cpp", withBranch("    total = slow(total);\n") } }));
    CHECK(same.size() == 1 && same[0].kind == "identical");
    const std::vector<MatchGroup> other = groupsOf(matchOfTree({ { "a.cpp", withBranch("    total = slow(total);\n") }, { "b.cpp", withBranch("    total = slower(total, 2);\n") } }));
    CHECK(other.size() == 1 && other[0].kind == "edited");
}

// Two copies in the two arms of one conditional are found, though a configuration reads only one
// (FunctionReader reads the other arm too). Each holds a call that expands to nothing, kept as a
// token: the copy from the arm not taken keeps its own (its reading's calls, not the
// configuration's), so the two are identical, not edited.
void copiesInTwoArmsOfAConditionalAreFound()
{
    std::string function(sumOfSquares);
    function.replace(function.find("        total +="), 0, "        CHECK_ARGS(value);\n");
    const std::string text = "#define CHECK_ARGS(x)\n#if defined(USE_FAST_SUMS)\n" + function + "#else\n" + function + "#endif\n";
    const std::vector<MatchGroup> groups = groupsOf(matchOfTree({ { "a.cpp", text } }));
    CHECK(groups.size() == 1 && groups[0].kind == "identical");
}

// A copy in a nested arm the configuration does not take is found when the only pass that opens it
// is a later one (FunctionReader reads the passes that first open such an arm): the inner
// conditional's `#else` lies in the outer one's third arm, so it opens only in pass 2, while pass 1
// opens the outer one's second arm, which holds another function.
void aCopyInANestedArmOpenedOnlyByALaterPassIsFound()
{
    const std::string text = "#define USE_FAST\n#if defined(USE_FAST)\n" + std::string(sumOfSquares) +
                             "#elif defined(USE_SLOW)\nint slowest() { return 1; }\n#else\n#if defined(USE_OTHER)\nint other() { return 2; }\n#else\n" +
                             std::string(sumOfSquares) + "#endif\n#endif\n";
    const std::vector<MatchGroup> groups = groupsOf(matchOfTree({ { "a.cpp", text } }));
    CHECK(groups.size() == 1 && groups[0].copies.size() == 2);
}

// A group is one clone class, and one pair of functions is one entry: two functions that share two
// blocks unlike each other, with different code between them longer than either (so the blocks are
// two copies, not one edited one), give one entry of two groups of two copies, each the same block
// (as long) on both sides, not one group of four, and not two entries.
void aFindingIsOneCloneClass()
{
    auto function = [](std::string_view middle) {
        return R"(int clampAll(int* values, int count, int low, int high)
{
    int changed = 0;
    for (int i = 0; i < count; ++i) {
        if (values[i] < low) {
            values[i] = low;
            ++changed;
        }
    }
)" + std::string(middle) +
               R"(    int total = 0;
    for (int k = count - 1; k > 0; k -= 2)
        total += values[k] * values[k - 1] - high;
    total = total / 2 + low;
    return changed + total / (count + 1);
}
)";
    };
    const std::string first = function(R"(    report("first pass", changed, count, low);
    changed = changed * 3 + count / 2;
    log(values, count, changed);
    flush(changed > count ? 1 : 0, low);
    if (changed > 100 && low < high) {
        record(values[0], values[count - 1], low + high);
        changed = changed % 100 + (high - low) / 3;
    }
    summary(changed, count, low, high, "after the first pass");
)");
    const std::string second = function(R"(    while (changed > 0 && count > 4) {
        count -= 4;
        changed = (changed + 1) / 2;
    }
    notify("second");
    switch (changed) {
    case 0:
        reset(values, count);
        break;
    case 1:
        mark(values[0], high, low * 2);
        break;
    default:
        spread(values, count, changed * 7);
    }
)");
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", first }, { "b.cpp", second } }));
    CHECK(found.size() == 1 && found[0].related.size() == 1);
    if (found.size() == 1 && found[0].related.size() == 1)
        CHECK(found[0].tokens >= found[0].related[0].tokens); // the largest group first
    if (found.size() == 1 && found[0].related.size() == 1)
        for (const MatchGroup& group : { found[0], found[0].related[0] })
            CHECK(group.copies.size() == 2 && group.copies[0].last - group.copies[0].first == group.copies[1].last - group.copies[1].first);
}

// Someone else's code is left out, counted and named: under a vendored directory, inside a
// submodule `.gitmodules` declares, or in a file whose head says it is a version of another file.
void vendoredCodeIsLeftOut()
{
    const JsonValue document = matchOfTree({ { "third_party/a.cpp", sumOfSquares }, { "third_party/b.cpp", squaresTotal } });
    CHECK(groupsOf(document).empty());
    CHECK(summaryCount(document, "vendored") == 2);
    const JsonValue submodule = matchOfTree({ { ".gitmodules", "[submodule \"lib/zz\"]\n\tpath = lib/zz\n\turl = ../zz\n" }, { "lib/zz/a.cpp", sumOfSquares }, { "lib/zz/b.cpp", squaresTotal } });
    CHECK(groupsOf(submodule).empty());
    CHECK(summaryCount(submodule, "vendored") == 2);
    const std::string modified = "// This is a slightly modified version of stb_sums.c 1.2.\n" + std::string(sumOfSquares);
    const std::string own = "// The sums, after the version of stb_sums.c we read.\n" + std::string(squaresTotal);
    const JsonValue banner = matchOfTree({ { "sums.cpp", modified }, { "a.cpp", own }, { "b.cpp", sumOfSquares } });
    CHECK(summaryCount(banner, "vendored") == 1);
    CHECK(groupsOf(banner).size() == 1);
}

// A function in a file outside the repository (a header beside it, a system header) is no unit: the
// two copies in `../lib/copies.h`, which both units include, make no group; the copies in the
// repository's own files still do. With one job the first function read is the header's, and the
// repository's root is still found: a.cpp's macro is one unit, not two.
void codeOutsideTheRepositoryIsLeftOut()
{
    const std::string include = "#include \"../lib/copies.h\"\n";
    std::string own = include + "#define SQUARE_SUM(a, b) ((a) * (a) + (b) * (b) + (a) * (b))\n" + std::string(sumOfSquares);
    own.replace(own.find("sumOfSquares"), 12, "ownSquares");
    std::string other = include + std::string(squaresTotal);
    other.replace(other.find("squaresTotal"), 12, "ownTotal");
    const std::string header = std::string(sumOfSquares) + std::string(squaresTotal);
    const std::string tree = makeSourceTree({ { "lib/copies.h", header }, { "repo/a.cpp", own }, { "repo/b.cpp", other } }, true);
    Result run;
    withCurrentDirectory(tree + "/repo", [&] { run = runForge({ "similar", "--source", "--all", "--top", "0", "--jobs", "1" }); });
    removeAll(tree);
    CHECK(run.code == 0);
    const JsonValue document = parseOutput(run);
    CHECK(summaryCount(document, "macroUnits") == 1);
    const std::vector<MatchGroup> found = groupsOf(document);
    CHECK(found.size() == 1);
    if (found.size() == 1) {
        CHECK(found[0].copies.size() == 2);
        for (const MatchGroup::Copy& copy : found[0].copies)
            CHECK(copy.file == "a.cpp" || copy.file == "b.cpp");
    }
}

// Whether two copies are found does not depend on code elsewhere in the tree. low.cpp and high.cpp
// share one 12-token run, `ok = system_->SolveInPlace(); return ok; }`, shorter than the 16 tokens
// winnowing always keeps a window of; noise.cpp adds a name that sorts before the run's. With
// window hashes taken from each keyword's rank among the tree's spellings, the pair was found
// without the name and lost with it (and a labelled pair of this form, found with 0 or 15 such
// names, was lost with 1 to 14 and 16 to 40).
void copiesFoundDoNotDependOnUnrelatedNames()
{
    const std::string_view header = "#pragma once\n#define TRACE_METHOD(name, level)\nconst int traceLevel = 0;\n"
                                    "struct Matrix {\n    bool SolveInPlace();\n};\nbool IsValid(Matrix* m);\n"
                                    "struct LowDriver {\n    Matrix* system_;\n    bool Solve();\n};\n"
                                    "struct HighDriver {\n    Matrix* system_;\n    bool Solve();\n};\n";
    const std::string_view low = "#include \"drivers.h\"\n\nbool LowDriver::Solve()\n{\n"
                                 "    TRACE_METHOD(\"LowDriver::Solve\", traceLevel);\n    bool ok;\n"
                                 "    if (IsValid(system_)) {\n        ok = system_->SolveInPlace();\n        return ok;\n    }\n"
                                 "    return true;\n}\n";
    const std::string_view high = "#include \"drivers.h\"\n\nbool HighDriver::Solve()\n{\n"
                                  "    TRACE_METHOD(\"HighDriver::Solve\", traceLevel);\n    bool ok;\n\n"
                                  "    ok = system_->SolveInPlace();\n\n    return ok;\n}\n";
    auto paired = [&](std::string_view noise) {
        const std::string tree = makeSourceTree({ { "src/drivers.h", header }, { "src/low.cpp", low }, { "src/high.cpp", high }, { "src/noise.cpp", noise } });
        Result run;
        withCurrentDirectory(tree, [&] { run = runForge({ "similar", "--source", "--all", "--top", "0", "--jobs", "1" }); });
        removeAll(tree);
        CHECK(run.code == 0);
        for (const MatchGroup& group : groupsOf(parseOutput(run))) {
            bool a = false, b = false;
            for (const MatchGroup::Copy& copy : group.copies) {
                a = a || copy.file == "src/low.cpp";
                b = b || copy.file == "src/high.cpp";
            }
            if (a && b)
                return true;
        }
        return false;
    };
    const bool without = paired("int noise()\n{\n    int total = 0;\n    return total;\n}\n");
    const bool with = paired("int noise()\n{\n    int total = 0;\n    int aa001 = 1;\n    total += aa001;\n    return total;\n}\n");
    CHECK(without == with);
}

// The command leaves its large containers unfreed only when the process ends after run: tests call
// run in-process, where the flag is never set and leaveUnfreed frees what it is given, so a test
// run again and again does not grow. With the flag set, what it is given is never freed.
void containersAreFreedInProcess()
{
    CHECK(!processEndsAfterRun);
    const auto token = std::make_shared<int>(0);
    {
        std::vector<std::shared_ptr<int>> freed{ token };
        leaveUnfreed(std::move(freed));
    }
    CHECK(token.use_count() == 1);
    {
        processEndsAfterRun = true;
        std::vector<std::shared_ptr<int>> kept{ token };
        leaveUnfreed(std::move(kept));
        processEndsAfterRun = false;
    }
    CHECK(token.use_count() == 2);
}

// The files the JSON summary names as another project's by their heads, each as "file mark".
std::vector<std::string> creditedOf(const JsonValue& document)
{
    std::vector<std::string> named;
    const JsonValue* summary = document.get("summary");
    const JsonValue* credited = summary != nullptr ? summary->get("credited") : nullptr;
    CHECK(credited != nullptr && credited->isArray());
    if (credited != nullptr)
        for (const JsonValue& file : credited->arrVal)
            named.push_back(file.get("file")->strVal + " " + file.get("mark")->strVal);
    return named;
}

// A file whose head comment says it is another project's is that project's code: copies only
// between such files go to the lane below production, and none is the copy to keep when the
// repository's own code holds one. Each mark, and what each mark must leave alone: an origin phrase
// then a URL or a file the repository does not hold (not one it holds); "this file is part of X" or
// a first-line banner "X vN.N" for X not the repository (the test tree's folder is named
// forge-format-test-...); a license header whose holder's files lie in one directory and are the
// only holder there; and every file of a directory named as the project two marked files name.
void anotherProjectsCodeByItsHeadIsItsOwnLane()
{
    const std::string license = "// Licensed under the MIT license.\n";
    auto headed = [](std::string_view head, std::string_view body) { return std::string(head) + "\n" + std::string(body); };
    struct Case {
        std::string_view name;
        std::string first, second;
        std::string_view firstFile, secondFile;
        bool credited;
        std::string_view thirdFile = "";
        std::string third = "";
    };
    const Case cases[] = {
        { "origin url", headed("// Taken from https://example.org/sums.", sumOfSquares), headed("// Taken from https://example.org/sums.", squaresTotal), "a.cpp", "b.cpp", true },
        { "origin foreign file", headed("// Adapted from sumslib's kernel.c.", sumOfSquares), headed("// Adapted from sumslib's kernel.c.", squaresTotal), "a.cpp", "b.cpp", true },
        { "origin own file", headed("// Copied from b.cpp.", sumOfSquares), headed("// Copied from a.cpp.", squaresTotal), "a.cpp", "b.cpp", false },
        { "part of", headed("// This file is part of the Sumslib project.", sumOfSquares), headed("// This file is part of the Sumslib project.", squaresTotal), "a.cpp", "b.cpp", true },
        { "part of own", headed("// This file is part of the Forge project.", sumOfSquares), headed("// This file is part of the Forge project.", squaresTotal), "a.cpp", "b.cpp", false },
        { "version", headed("// sumslib.h - v1.26 - public domain", sumOfSquares), headed("// sumslib.h - v1.26 - public domain", squaresTotal), "a.cpp", "b.cpp", true },
        { "version later", headed("// Sums.\n// Changes from v3.0.0: none.", sumOfSquares), headed("// Sums.\n// Changes from v3.0.0: none.", squaresTotal), "a.cpp", "b.cpp", false },
        { "holder", headed("// Copyright (c) 2003-2021 Sums Technologies B.V.\n" + license, sumOfSquares),
          headed("// Copyright 2020, Sums Technologies B.V.\n" + license, squaresTotal), "lib/sums/a.cpp", "lib/sums/b.cpp", true },
        { "holder at the top", headed("// Copyright (c) 2003-2021 Sums Technologies B.V.\n" + license, sumOfSquares),
          headed("// Copyright 2020, Sums Technologies B.V.\n" + license, squaresTotal), "a.cpp", "b.cpp", false },
        { "holder not alone", headed("// Copyright (c) 2003-2021 Sums Technologies B.V.\n" + license, sumOfSquares),
          headed("// Copyright 2020, Sums Technologies B.V.\n" + license, squaresTotal), "lib/sums/a.cpp", "lib/sums/b.cpp", false, "lib/sums/c.h",
          "// Copyright 2020 Ada Lovelace\n" + license + "struct Lovelace;\n" },
    };
    for (const Case& c : cases) {
        const JsonValue document = c.thirdFile.empty() ? matchOfTree({ { c.firstFile, c.first }, { c.secondFile, c.second } })
                                                       : matchOfTree({ { c.firstFile, c.first }, { c.secondFile, c.second }, { c.thirdFile, c.third } });
        const std::vector<MatchGroup> found = groupsOf(document);
        const bool aside = found.size() == 1 && found[0].lane == "tests, examples, programs and other projects";
        if (found.size() != 1 || aside != c.credited)
            std::fprintf(stderr, "  case %.*s: %zu groups\n", static_cast<int>(c.name.size()), c.name.data(), found.size());
        CHECK(found.size() == 1 && aside == c.credited);
        CHECK(creditedOf(document).size() == (c.credited ? 2u : 0u));
    }
    // A directory named as the project its marked files name holds that project's files, marked or
    // not; with one marked file, nothing more is.
    const std::string partOf = "// This file is part of OpenCV project.\nstruct OpenCvPart;\n";
    const JsonValue named = matchOfTree({ { "include/opencv2/core/a.hpp", partOf }, { "include/opencv2/b.hpp", partOf }, { "include/opencv2/flann/c.hpp", sumOfSquares }, { "include/opencv2/flann/d.hpp", squaresTotal } });
    const std::vector<std::string> names = creditedOf(named);
    CHECK(std::ranges::find(names, "include/opencv2/flann/c.hpp named") != names.end());
    const std::vector<MatchGroup> namedGroups = groupsOf(named);
    CHECK(namedGroups.size() == 1 && namedGroups[0].lane == "tests, examples, programs and other projects");
    const JsonValue once = matchOfTree({ { "include/opencv2/core/a.hpp", partOf }, { "include/opencv2/flann/c.hpp", sumOfSquares }, { "include/opencv2/flann/d.hpp", squaresTotal } });
    CHECK(creditedOf(once).size() == 1);
    // A copy between the repository's own code and another project's is production; the own copy is
    // the one to keep.
    const std::vector<MatchGroup> mixed = groupsOf(matchOfTree({ { "a.cpp", headed("// This file is part of the Sumslib project.", sumOfSquares) }, { "b.cpp", squaresTotal } }));
    CHECK(mixed.size() == 1 && mixed[0].lane == "production");
    if (mixed.size() == 1)
        for (const MatchGroup::Copy& copy : mixed[0].copies)
            CHECK(copy.keep == (copy.file == "b.cpp"));
}

// Two functions made of one macro's expansion are one written text, not two copies.
void twoExpansionsOfOneMacroAreNotCopies()
{
    constexpr std::string_view text = R"(#define SUM_BODY(v, n) int s = 0; for (int i = 0; i < n; ++i) { s += v[i] * v[i]; if (s > 100) s -= 100; } return s;
int f(const int* a, int n)
{
    SUM_BODY(a, n)
}
int g(const int* b, int m)
{
    SUM_BODY(b, m)
}
)";
    const JsonValue document = matchOfTree({ { "m.cpp", text } });
    CHECK(groupsOf(document).empty());
    CHECK(summaryCount(document, "sameText") >= 1);
}

// A macro call that expands to nothing keeps one token of its name and arguments: two functions
// made of debug-only checks are copies, and checks of other values make them edited, not renamed.
void aCallThatExpandsToNothingKeepsItsToken()
{
    constexpr std::string_view first = R"(#define CHECK_RANGE(x, low, high)
void checkFirst(int a, int b, int c)
{
    CHECK_RANGE(a, 2, 10);
    CHECK_RANGE(b, 2, 10);
    CHECK_RANGE(c, 2, 10);
    CHECK_RANGE(a + b, 2, 20);
    CHECK_RANGE(b + c, 2, 20);
    CHECK_RANGE(a + c, 2, 20);
}
)";
    std::string second(first);
    for (std::size_t at = second.find("2, "); at != std::string::npos; at = second.find("2, ", at + 3))
        second.replace(at, 1, "3");
    second.replace(second.find("checkFirst"), 10, "checkOther");
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", first }, { "b.cpp", second } }));
    CHECK(found.size() == 1 && found[0].kind == "edited");
}

// A header read twice in one unit (as `cpython`'s `sre.c` reads `sre_lib.h` under three names of
// its functions) gives the function kept for each place the calls that expand to nothing of one
// reading, once each, as one reading gives. Before, the unit's calls held each `T` twice, one for
// each reading, and the function kept counted both: anchored 27, not 25 (`cpython`'s `sre_lib.h`
// copies counted 2 more each).
void aHeaderReadTwiceGivesItsCallsOnce()
{
    constexpr std::string_view header = R"(#define T(x)
int NAME(clampLow)(int a, int b)
{
    T(a);
    if (a < b) {
        T(b);
        return b * 2 + a;
    }
    return a - b;
}
int NAME(clampHigh)(int a, int b)
{
    T(a);
    if (a > b) {
        T(b);
        return b * 3 + a;
    }
    return a - b;
}
)";
    const auto anchored = [](const JsonValue& document) {
        std::vector<std::int64_t> counts;
        const JsonValue* list = document.get("groups");
        if (list != nullptr)
            for (const JsonValue& group : list->arrVal)
                for (const JsonValue& copy : group.get("members")->arrVal)
                    if (const JsonValue* count = copy.get("anchored"))
                        counts.push_back(count->intOr());
        return counts;
    };
    const std::vector<std::int64_t> once = anchored(matchOfTree({ { "z.h", header }, { "u.c", "#define NAME(f) one_##f\n#include \"z.h\"\n" } }));
    constexpr std::string_view twice = "#define NAME(f) one_##f\n#include \"z.h\"\n#undef NAME\n#define NAME(f) two_##f\n#include \"z.h\"\n";
    CHECK(!once.empty());
    CHECK(anchored(matchOfTree({ { "z.h", header }, { "u.c", twice } })) == once);
    // A call's arguments are split as the macro defined at its reading says: `T(x, ...)` makes
    // `T(a, b)` two arguments, `T(...)` one, so the calls at one place differ, and the first
    // reading's, whose function is kept, are the ones to keep: w.c, read with `T(x, ...)` alone,
    // shows which. Kept by place alone, the sort kept later readings' calls here (anchored 134, 49
    // and 30 in three groups, not 210 in one).
    std::string body = "(int a, int b)\n{\n    int total = 0;\n";
    for (int k = 1; k <= 20; ++k) {
        char digits[4];
        body += "    T(a, b);\n    total += a * ";
        body.append(digits, std::to_chars(digits, digits + sizeof digits, k).ptr);
        body += " + b;\n";
    }
    body += "    return total;\n}\n";
    const std::string calls = "int NAME(sum)" + body;
    const std::string other = "#define T(x, ...)\nint sumOther" + body;
    const std::vector<std::int64_t> first = anchored(matchOfTree({ { "z.h", calls }, { "u.c", "#define T(x, ...)\n#define NAME(f) one_##f\n#include \"z.h\"\n" }, { "w.c", other } }));
    constexpr std::string_view redefined = "#define T(x, ...)\n#define NAME(f) one_##f\n#include \"z.h\"\n#undef T\n#undef NAME\n#define T(...)\n#define NAME(f) two_##f\n#include \"z.h\"\n#undef NAME\n#define NAME(f) three_##f\n#include \"z.h\"\n";
    CHECK(!first.empty());
    CHECK(anchored(matchOfTree({ { "z.h", calls }, { "u.c", redefined }, { "w.c", other } })) == first);
}

// Two copies on the same lines of one function are a row of a table, not code to merge: a line that
// repeats itself is not a group.
void copiesOnTheSameLinesAreNotAGroup()
{
    std::string row;
    for (int k = 0; k < 3; ++k)
        row += "total += weigh(values[0], values[1], values[2], values[3]) * scale(count, low, high); ";
    const std::string text = "int weighAll(const int* values, int count, int low, int high)\n{\n    int total = 0;\n    " + row + "\n    return total;\n}\n";
    const JsonValue document = matchOfTree({ { "a.cpp", text } });
    CHECK(summaryCount(document, "pairs") > 0); // the search saw the repeat
    CHECK(groupsOf(document).empty());
}

// A list of statements each one row of the same shape (a flat list of calls, a builder chain whose
// first row differs, callbacks whose first and last rows differ), paired with itself at a shift, is
// one list cut in two, not code to merge: not a group. A block of different statements written
// twice in a row in one function stays a group.
void aListCutInTwoIsNotAGroup()
{
    const std::string_view flat = R"(void bindAll(Table& table, const Options& options, int flags, int id)
{
    if (id < 0)
        return;
    // bind every field of the entry
    bindField(table.entry[id].openReads, options, flags);
    bindField(table.entry[id].openWrites, options, flags);

    bindField(table.entry[id].closeReads, options, flags);
    bindField(table.entry[id].closeWrites, options, flags);

    bindField(table.entry[id].openTests, options, flags);
    bindField(table.entry[id].closeTests, options, flags);
    bindField(table.entry[id].allTests, options, flags);

    bindField(table.entry[id].openGuards, options, flags);
    bindField(table.entry[id].closeGuards, options, flags);
    bindField(table.entry[id].allGuards, options, flags);
}
)";
    const std::string_view chain = R"(Writer& operator<<(Writer& out, const std::pair<int, Lens>& lens)
{
    out << Map::Begin;
    out << Map::Key << LENS_ID << Map::Value << lens.first;
    out << Map::Key << FOCAL_LENGTH <<
        Map::Value << lens.second.focalLength;
    out << Map::Key << APERTURE <<
        Map::Value << lens.second.aperture;
    out << Map::Key << DISTORTION_K1 <<
        Map::Value << lens.second.distortionK1;
    out << Map::Key << DISTORTION_K2 <<
        Map::Value << lens.second.distortionK2;
    out << Map::Key << CENTER_X <<
        Map::Value << lens.second.centerX;
    out << Map::Key << CENTER_Y <<
        Map::Value << lens.second.centerY;
    out << Map::Key << SKEW <<
        Map::Value << lens.second.skew;
    out << Map::Key << SENSOR_WIDTH <<
        Map::Value << lens.second.sensorWidth;
    out << Map::Key << SENSOR_HEIGHT <<
        Map::Value << lens.second.sensorHeight;
    out << Map::Key << PIXEL_PITCH <<
        Map::Value << lens.second.pixelPitch;
    out << Map::End;
    return out;
}
)";
    const std::string_view callbacks = R"(struct Shell {
    void wireMenu();
};
void Shell::wireMenu()
{
    hook(saveAction, &Signal::fired, this, &Shell::saveAll);
    hook(logAction, &Signal::fired, this, [this]() { logPanel->reveal(); });
    hook(mapAction, &Signal::fired, this, [this]() { mapPanel->reveal(); });
    hook(cueAction, &Signal::fired, this, [this]() { cuePanel->reveal(); });
    hook(fixAction, &Signal::fired, this, [this]() { fixPanel->reveal(); });
    hook(cpuAction, &Signal::fired, this, [this]() { cpuPanel->reveal(); });
    hook(busAction, &Signal::fired, this, [this]() { busPanel->reveal(); });
    hook(taskAction, &Signal::fired, this, [this]() { taskPanel->reveal(); });
    hook(dumpAction, &Signal::fired, this, &Shell::dumpAll);
}
)";
    // Rows that differ in most of their names: alike only under the rows' own renaming.
    const std::string_view renamed = R"(void registerAll(Registry& registry, int flags)
{
    registry.open();
    registerOption(openReads, openReadsCount, openReadsLimit, flags);
    registerOption(openWrites, openWritesCount, openWritesLimit, flags);
    registerOption(closeReads, closeReadsCount, closeReadsLimit, flags);
    registerOption(closeWrites, closeWritesCount, closeWritesLimit, flags);
    registerOption(syncReads, syncReadsCount, syncReadsLimit, flags);
    registerOption(syncWrites, syncWritesCount, syncWritesLimit, flags);
    registerOption(dropReads, dropReadsCount, dropReadsLimit, flags);
    registerOption(dropWrites, dropWritesCount, dropWritesLimit, flags);
    registry.close();
}
)";
    for (const std::string_view text : { flat, chain, callbacks, renamed }) {
        const JsonValue document = matchOfTree({ { "a.cpp", text } });
        CHECK(summaryCount(document, "pairs") > 0); // the search saw the repeat
        CHECK(summaryCount(document, "splitLists") > 0);
        CHECK(groupsOf(document).empty());
    }
    // Counter-cases, each one group: a block of three statements written twice in a row, its first
    // two alike and its third not; and one statement written twice, two calls passing one long
    // lambda (each copy one row).
    const std::string_view block = R"(int settle(Ledger& ledger, int first, int second)
{
    int owedFirst = 0, feeFirst = 0, owedSecond = 0, feeSecond = 0;
    owedFirst = ledger.balance(first) - ledger.limit(first);
    feeFirst = ledger.rate(first) * ledger.scale(first);
    report(ledger, first);
    owedSecond = ledger.balance(second) - ledger.limit(second);
    feeSecond = ledger.rate(second) * ledger.scale(second);
    report(ledger, second);
    return owedFirst + feeFirst + owedSecond + feeSecond;
}
)";
    const std::string_view lambdas = R"(struct Runner {
    void start();
};
void Runner::start()
{
    queue.post([this]() {
        int loaded = cache.load(firstKey);
        if (loaded < 0)
            loaded = cache.rebuild(firstKey, 16);
        stats.record(firstKey, loaded);
        log.write("first", loaded);
    });
    queue.post([this]() {
        int loaded = cache.load(secondKey);
        if (loaded < 0)
            loaded = cache.rebuild(secondKey, 16);
        stats.record(secondKey, loaded);
        log.write("second", loaded);
    });
}
)";
    for (const std::string_view text : { block, lambdas }) {
        const JsonValue document = matchOfTree({ { "a.cpp", text } });
        CHECK(groupsOf(document).size() == 1);
        CHECK(summaryCount(document, "splitLists") == 0);
    }
}

// A whole function copied under another name is renamed, not identical, and its copies start at the
// declaration (line 1), not at the body's brace (line 2).
void aFunctionCopiedUnderAnotherNameIsRenamed()
{
    std::string other(sumOfSquares);
    other.replace(other.find("sumOfSquares"), 12, "squareTotal");
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", other } }));
    CHECK(found.size() == 1 && found[0].kind == "renamed");
    if (found.size() == 1)
        for (const MatchGroup::Copy& copy : found[0].copies)
            CHECK(copy.first == 1);
}

// Copies whose directives differ, or stand in other places, compile differently: edited.
void aDirectiveThatDiffersMakesACopyEdited()
{
    auto with = [](std::string_view before, std::string_view directive) {
        std::string text(sumOfSquares);
        text.replace(text.find(before), 0, directive);
        return text;
    };
    const std::string guarded = with("        total += value * value;\n", "#ifndef UNCHECKED\n#endif\n");
    const std::string otherText = with("        total += value * value;\n", "#ifndef UNSAFE\n#endif\n");
    const std::string elsewhere = with("    return total;\n", "#ifndef UNCHECKED\n#endif\n");
    for (const std::string& other : { otherText, elsewhere }) {
        const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", guarded }, { "b.cpp", other } }));
        CHECK(found.size() == 1 && found[0].kind == "edited");
    }
    const std::vector<MatchGroup> same = groupsOf(matchOfTree({ { "a.cpp", guarded }, { "b.cpp", guarded } }));
    CHECK(same.size() == 1 && same[0].kind == "identical");
}

// A copy of three statements, however long, is an idiom, not code to merge: reported, but in the
// small lane. With four statements it ranks with production code. Statements are counted by where
// they end: a `for` and the one statement it repeats are one, and a `;` inside parentheses (a
// `for`'s header) ends none, so a declaration and two one-line loops are three; statements in a
// lambda passed to a call count.
void aCopyOfFewStatementsIsSmall()
{
    auto function = [](std::string_view name, int statements) {
        std::string text = "struct Registry;\nstruct Settings;\nvoid " + std::string(name) + "(Registry& registry, const Settings& settings)\n{\n";
        for (int k = 0; k < statements; ++k)
            text += "    registry.attach(settings.lookup(\"first\", " + std::string(1, static_cast<char>('0' + k)) + "), settings.lookup(\"second\", 2), settings.lookup(\"third\", 3));\n";
        return text + "}\n";
    };
    const std::vector<MatchGroup> three = groupsOf(matchOfTree({ { "a.cpp", function("setUp", 3) }, { "b.cpp", function("prepare", 3) } }));
    CHECK(three.size() == 1 && three[0].lane == "small" && three[0].tokens >= 60);
    const std::vector<MatchGroup> four = groupsOf(matchOfTree({ { "a.cpp", function("setUp", 4) }, { "b.cpp", function("prepare", 4) } }));
    CHECK(four.size() == 1 && four[0].lane == "production");
    // Braces inside a statement are not statements: one initialiser of nested lists, then two
    // statements, is three.
    auto table = [](std::string_view name) {
        return "struct Registry;\nvoid " + std::string(name) +
               "(Registry& registry)\n{\n    const int rows[3][4] = { { 1, 2, 3, 4 }, { 5, 6, 7, 8 }, { 9, 10, 11, 12 } };\n"
               "    registry.attach(rows[0][0], rows[1][1], rows[2][2], rows[0][3], rows[1][2]);\n"
               "    registry.attach(rows[2][0], rows[2][1], rows[1][0], rows[0][1], rows[0][2]);\n}\n";
    };
    const std::vector<MatchGroup> tables = groupsOf(matchOfTree({ { "a.cpp", table("setUp") }, { "b.cpp", table("prepare") } }));
    CHECK(tables.size() == 1 && tables[0].lane == "small");
    auto loops = [](std::string_view name) {
        return "#include <map>\nvoid " + std::string(name) + "(const int* keys, const int* other, int n, int m)\n{\n    std::map<int, int> byKey, byOther;\n" +
               "    for (int i = 0; i < n; ++i)\n        byKey[keys[i]] = keys[i] * 2 + 1;\n    for (int i = 0; i < m; ++i)\n        byOther[other[i]] = other[i] * 3 + 2;\n}\n";
    };
    const std::vector<MatchGroup> loopsFound = groupsOf(matchOfTree({ { "a.cpp", loops("index") }, { "b.cpp", loops("tabulate") } }));
    CHECK(loopsFound.size() == 1 && loopsFound[0].lane == "small");
    constexpr std::string_view apply = "template <typename F> void apply(const int* items, int n, F f) { for (int k = 0; k < n; ++k) f(items[k]); }\n";
    auto lambda = [](std::string_view name) {
        return "#include \"apply.h\"\nvoid " + std::string(name) + "(const int* items, int n, int& total, int& count, int& high, int& low)\n{\n" +
               "    apply(items, n, [&](int x) {\n        total += x * 2;\n        count += 1;\n        high = x > high ? x : high;\n        low = x < low ? x : low;\n    });\n}\n";
    };
    const std::vector<MatchGroup> lambdas = groupsOf(matchOfTree({ { "apply.h", apply }, { "a.cpp", lambda("gather") }, { "b.cpp", lambda("collect") } }));
    CHECK(lambdas.size() == 1 && lambdas[0].lane == "production");
}

// A const and a non-const accessor with one body are an intended C++ pair: reported, but in the low
// lane.
void anIntendedConstPairIsRankedLow()
{
    constexpr std::string_view text = R"(struct Table { int keys[8]; int values[8]; };
const int* find(const Table& t, int key)
{
    for (int i = 0; i < 8; ++i)
        if (t.keys[i] == key)
            return &t.values[i];
    return nullptr;
}
int* findMut(Table& t, int key)
{
    for (int i = 0; i < 8; ++i)
        if (t.keys[i] == key)
            return &t.values[i];
    return nullptr;
}
)";
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "t.cpp", text } }));
    CHECK(found.size() == 1 && found[0].lane == "small");
}

// Intended C++ pairs go to the small lane: the copy or move constructor against the copy or move
// assignment of one class, and explicit specialisations of one template (declared after `template
// <>`, members defined inside a class declared so, or outside it under `Limits<float>::`). Not a
// constructor of one class against another's assignment, and never functions named as twins.
void intendedPairsAreRankedLow()
{
    const std::string steps = R"(
    width = other.width;
    height = other.height;
    depth = other.depth;
    count = width * height * depth;
    cells = new int[count];
    for (int i = 0; i < count; ++i)
        cells[i] = other.cells[i];
)";
    const std::string grid = "struct Grid { int* cells; int width; int height; int depth; int count; Grid(const Grid& other); Grid& operator=(Grid&& other); };\n";
    const std::string mesh = "struct Mesh { int* cells; int width; int height; int depth; int count; Mesh& operator=(const Mesh& other); };\n";
    const std::string constructor = "Grid::Grid(const Grid& other)\n{" + steps + "}\n";
    const std::string gridAssignment = "Grid& Grid::operator=(Grid&& other)\n{" + steps + "    return *this;\n}\n";
    const std::string meshAssignment = "Mesh& Mesh::operator=(const Mesh& other)\n{" + steps + "    return *this;\n}\n";
    const std::vector<MatchGroup> special = groupsOf(matchOfTree({ { "grid.cpp", grid + constructor + gridAssignment } }));
    CHECK(special.size() == 1 && special[0].lane == "small");
    const std::vector<MatchGroup> classes = groupsOf(matchOfTree({ { "grid.cpp", grid + mesh + constructor + meshAssignment } }));
    CHECK(classes.size() == 1 && classes[0].lane == "production");
    // Grid's assignment from a Mesh against Mesh's copy constructor: no pair of one class.
    const std::string fromMesh = "struct Mesh { int* cells; int width; int height; int depth; int count; Mesh(const Mesh& other); };\n"
                                 "struct Grid { int* cells; int width; int height; int depth; int count; Grid& operator=(const Mesh& other); };\n"
                                 "Mesh::Mesh(const Mesh& other)\n{" +
                                 steps + "}\nGrid& Grid::operator=(const Mesh& other)\n{" + steps + "    return *this;\n}\n";
    const std::vector<MatchGroup> converting = groupsOf(matchOfTree({ { "grid.cpp", fromMesh } }));
    CHECK(converting.size() == 1 && converting[0].lane == "production");
    auto clamp = [](std::string_view head, std::string_view type) {
        const std::string t(type);
        return std::string(head) + "(" + t + "* values, int count, " + t + " low, " + t + " high)\n{\n    int changed = 0;\n" +
               "    for (int i = 0; i < count; ++i) {\n        if (values[i] < low) {\n            values[i] = low;\n            ++changed;\n        }\n" +
               "        if (values[i] > high) {\n            values[i] = high;\n            ++changed;\n        }\n    }\n    return changed;\n}\n";
    };
    const std::string primary = "template <typename T> struct Limits;\ntemplate <typename T> int clampAll(T* values, int count, T low, T high);\n";
    const std::string specialisations[] = {
        primary + clamp("template <> int clampAll<float>", "float") + clamp("template <> int clampAll<double>", "double"),
        primary + "template <> struct Limits<float> {\nstatic " + clamp("int clampAll", "float") + "};\ntemplate <> struct Limits<double> {\nstatic " +
            clamp("int clampAll", "double") + "};\n",
        primary + "template <> struct Limits<float> { static int clampAll(float*, int, float, float); };\n" +
            "template <> struct Limits<double> { static int clampAll(double*, int, double, double); };\n" + clamp("int Limits<float>::clampAll", "float") +
            clamp("int Limits<double>::clampAll", "double"),
    };
    for (const std::string& text : specialisations) {
        const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "limits.cpp", text } }));
        CHECK(found.size() == 1 && found[0].lane == "small");
    }
    const std::vector<MatchGroup> twins = groupsOf(matchOfTree(
        { { "twins.cpp", clamp("int clamp_cpu", "float") + clamp("int clamp_gpu", "float") + clamp("int clamp1D", "float") + clamp("int clamp2D", "float") +
                             clamp("int clampInline", "float") + clamp("int clampNN", "float") } }));
    // The six whole functions; the if statements inside them form a small group of their own.
    CHECK(!twins.empty() && twins[0].copies.size() == 6 && twins[0].lane == "production");
}

// A copy a comment admits to ("copied from", "keep ... in sync" and the like) keeps its lane and
// place, marked acknowledged in the JSON and in the text: by the comment block just above a copy or
// a comment inside it; not by a comment above an unrelated function between.
void anAcknowledgedCopyStaysInTheList()
{
    auto acknowledged = [](const JsonValue& document) {
        const JsonValue* list = document.get("groups");
        CHECK(list != nullptr && list->arrVal.size() == 1);
        const JsonValue* mark = list != nullptr && list->arrVal.size() == 1 ? list->arrVal[0].get("acknowledged") : nullptr;
        CHECK(mark != nullptr && list->arrVal[0].get("lane")->strVal == "production");
        return mark != nullptr && mark->boolVal;
    };
    const std::string inside = std::string(squaresTotal).insert(squaresTotal.find("    int acc"), "    // Keep this loop\n    // in sync.\n");
    CHECK(acknowledged(matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", "// Copied from a.cpp.\n" + std::string(squaresTotal) } })));
    CHECK(acknowledged(matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", "/*\n * The same code as sumOfSquares:\n * kept apart for speed.\n */\n" + std::string(squaresTotal) } })));
    CHECK(acknowledged(matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", inside } })));
    CHECK(!acknowledged(matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", std::string(squaresTotal) } })));
    CHECK(!acknowledged(matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", "// Copied from a.cpp.\nint one() { return 1; }\n\n" + std::string(squaresTotal) } })));
    CHECK(!acknowledged(matchOfTree({ { "a.cpp", sumOfSquares }, { "b.cpp", "// Returns a copy of the sum.\n" + std::string(squaresTotal) } })));
    const std::string tree = makeSourceTree({ { "a.cpp", sumOfSquares }, { "b.cpp", "// Copied from a.cpp.\n" + std::string(squaresTotal) } }, true);
    Result run;
    withCurrentDirectory(tree, [&] { run = runForge({ "similar", "--source", "--all", "--text", "--jobs", "2" }); });
    removeAll(tree);
    CHECK(run.code == 0 && run.out.find("; the declarations differ, acknowledged in a comment\n") != std::string::npos);
}

// Macro definitions are units of their own, read from the text as written: one in each file with
// one replacement under two names is a renamed group, on the lines it is written on (a definition
// continued over two lines included), ranked with production code for its four statements (its
// `;`s); the same in a vendored file is no unit. A definition under the 12-token floor is no unit:
// equal ones in both files make no group. The files hold no function, so the units are read from
// the listing alone.
void macroDefinitionsAreUnits()
{
    constexpr std::string_view blend = R"(#define BLEND_CHANNELS(out, a, b, t) do { (out).r = (a).r + ((b).r - (a).r) * (t); \
    (out).g = clampUnit((a).g * (1 - (t))); (out).b = mixBlue(&(a), &(b), t); (out).a = (a).a; } while (0)
)";
    const std::string first = "#define TWICE(x) ((x)+x)\n#define SOLVER_ENTRY(name, NAME) SOLVER_CALL(name ## _d, NAME ## _D)\n" + std::string(blend);
    std::string second = "#define TWICE(x) ((x)+x)\n\n" + std::string(blend);
    second.replace(second.find("BLEND_CHANNELS"), 14, "MIX_CHANNELS");
    const JsonValue document = matchOfTree({ { "a.cpp", first }, { "b.cpp", second }, { "third_party/c.h", blend } });
    CHECK(summaryCount(document, "macroUnits") == 3);
    const std::vector<MatchGroup> found = groupsOf(document);
    CHECK(found.size() == 1);
    if (found.size() != 1)
        return;
    CHECK(found[0].kind == "renamed" && found[0].lane == "production" && found[0].copies.size() == 2);
    for (const MatchGroup::Copy& copy : found[0].copies)
        CHECK(copy.first == 3 && copy.last == 4);
}

// `#if` and `#elif` conditions of 12 tokens or more are units of their own; one of 11 is not. Two
// conditions that differ in one token are an edited copy, whole: a condition ends at its last
// token.
void longConditionsAreUnits()
{
    constexpr std::string_view first = R"(#if defined(ALPHA) && defined(BETA) && !GAMMA
int alpha = 1;
#endif
#if defined(DELTA) && defined(EPSILON) && ZETA
int delta = 1;
#endif
)";
    constexpr std::string_view second = R"(#if defined(OTHER)
int other = 1;
#elif defined(ALPHA) && defined(BETA) && !GAMMA
int beta = 1;
#endif
#if defined(DELTA) && defined(EPSILON) && ZETA
int epsilon = 1;
#endif
)";
    const JsonValue document = matchOfTree({ { "a.cpp", first }, { "b.cpp", second } });
    CHECK(summaryCount(document, "conditionUnits") == 2);
    const std::vector<MatchGroup> found = groupsOf(document);
    CHECK(found.size() == 1 && found[0].kind == "identical");
    if (found.size() == 1)
        for (const MatchGroup::Copy& copy : found[0].copies)
            CHECK(copy.first == (copy.file == "a.cpp" ? 1 : 3) && copy.last == copy.first);
    auto level = [](std::string_view compare) {
        return "#if defined(USE_ALPHA) && defined(USE_BETA) && (ALPHA_LEVEL > 2 || BETA_LEVEL " + std::string(compare) +
               " 3) && !defined(NO_GAMMA) && GAMMA_LEVEL >= 4 && DELTA_LEVEL < 9\nint gamma = 1;\n#endif\n";
    };
    const std::vector<MatchGroup> edited = groupsOf(matchOfTree({ { "a.cpp", level(">") }, { "b.cpp", level(">=") } }));
    CHECK(edited.size() == 1 && edited[0].kind == "edited");
}

// A declaration with an initialiser at file scope (in a namespace or an `extern "C"` block too) is
// a unit of its own, whole: two tables alike under renaming are a group of their lines. Not units:
// a declaration inside a function or a class, a function's declaration with default arguments, an
// alias, a template's default argument. Both sides of an `#if` are read, the second from where the
// first started: a function opened on each side does not hide what follows it.
void fileScopeInitialisedDeclarationsAreUnits()
{
    constexpr std::string_view first = R"(struct Limit { const char* name; int low; int high; };
static const struct Limit limits[] = {
    { "width", 1, 4096 }, { "height", 1, 4096 },
    { "depth", 1, 64 }, { "layers", 1, 16 }
};
int clampWidth(int w)
{
    static const int steps[] = { 1, 2, 4, 8, 16, 32, 64, 128 };
    return w > steps[7] ? steps[7] : w;
}
void configure(int level = 3, int depth = 4, int width = 5, int height = 6);
using Callback = void (*)(int level, int depth, int width, int height);
template <typename Value = int, typename Other = long, typename Third = short> struct Holder;
struct Settings { static constexpr int defaults[] = { 1, 2, 3, 4, 5, 6, 7, 8 }; };
namespace tables { const int primes[] = { 2, 3, 5, 7, 11, 13, 17, 19, 23 }; }
extern "C" { const char* const words[] = { "one", "two", "three", "four", "five" }; }
#ifdef WIDE
int scale(int v) {
#else
int scale(long v) {
#endif
    return v * 2;
}
static const double ratios[] = { 0.5, 0.25, 0.125 };
#ifdef SMALL
static const unsigned sizes[2][2] = { { 1u, 2u }, { 3u, 4u } };
#else
static const long sizes = sizeof(struct Limit) * 4 + 16;
#endif
)";
    constexpr std::string_view second = R"(struct Limit { const char* name; int low; int high; };
static const struct Limit bounds[] = {
    { "width", 1, 4096 }, { "height", 1, 4096 },
    { "depth", 1, 64 }, { "layers", 1, 16 }
};
)";
    const JsonValue document = matchOfTree({ { "a.cpp", first }, { "b.cpp", second } });
    CHECK(summaryCount(document, "declarationUnits") == 7);
    const std::vector<MatchGroup> found = groupsOf(document);
    CHECK(found.size() == 1);
    if (found.size() != 1)
        return;
    CHECK(found[0].kind == "renamed" && found[0].copies.size() == 2);
    for (const MatchGroup::Copy& copy : found[0].copies)
        CHECK(copy.first == 2 && copy.last == 5);
}

// A copy of a whole function is shown from its declaration, but its share counts the bodies' tokens
// alone: when the declarations are spelled apart (`setup` of two classes), the text and the JSON
// say so, so the claim states what it measured. One declaration written twice is not marked, nor a
// whole function against a block of another (one declaration shown).
void aShareSaysWhenTheDeclarationsDiffer()
{
    auto member = [](std::string_view owner) {
        const std::string name(owner);
        return "struct Cloud { int width; int height; };\nstruct " + name + " {\n    Cloud cloud;\n    int x, y, z;\n    void setup(const Cloud& from);\n};\nvoid " + name +
               "::setup(const Cloud& from)\n{\n    cloud = from;\n    x = from.width * 2 + from.height;\n    y = from.height * 3 - from.width;\n"
               "    z = from.width + from.height * 5;\n    cloud.width += x - y;\n}\n";
    };
    auto run = [](const std::string& a, const std::string& b) {
        const std::string tree = makeSourceTree({ { "a.cpp", a }, { "b.cpp", b } }, true);
        Result text, json;
        withCurrentDirectory(tree, [&] {
            text = runForge({ "similar", "--source", "--all", "--text", "--top", "0", "--jobs", "2" });
            json = runForge({ "similar", "--source", "--all", "--top", "0", "--jobs", "2" });
        });
        removeAll(tree);
        CHECK(text.code == 0 && json.code == 0);
        const JsonValue document = parseOutput(json);
        const JsonValue* list = document.get("groups");
        CHECK(list != nullptr && list->arrVal.size() == 1);
        const bool differ = list != nullptr && list->arrVal.size() == 1 && list->arrVal[0].get("declarationsDiffer")->boolVal;
        CHECK(text.out.find(differ ? "100% spelled alike in the bodies; the declarations differ\n" : "100% spelled alike\n") != std::string::npos);
        CHECK(text.out.find(":7-14") != std::string::npos);
        return differ;
    };
    CHECK(run(member("Organized"), member("Plain")));
    CHECK(!run(member("Organized"), member("Organized")));
    std::string block = member("Organized");
    block.replace(block.find("void setup(const Cloud& from);"), 30, "void refresh(const Cloud& from, bool full);");
    block.replace(block.find("::setup(const Cloud& from)\n{\n"), 29, "::refresh(const Cloud& from, bool full)\n{\n    x = x + 1;\n    if (full) {\n");
    block.replace(block.rfind("}\n"), 2, "    } else {\n        cloud.height = from.height / 2;\n        z = z * 2 - y;\n    }\n}\n");
    CHECK(!run(block, member("Plain")));
}

// A function whose copy adds statements inside one block (a device reader that also reads four link
// properties) is one edited copy of the whole function, not fragments around the block: the block
// pairs as one statement, its children pairing over half of the smaller side's children.
void anAddedRunInsideABlockLeavesTheFunctionOneCopy()
{
    auto reader = [](std::string_view name, std::string_view bus, bool link) {
        std::string text = "#include <algorithm>\n#include <string>\n#include <vector>\n#include \"registry.h\"\nstd::vector<Device> " + std::string(name) +
                           "(Registry& registry)\n{\n    std::vector<Device> devices;\n    std::vector<std::string> ids = registry.list(\"" + std::string(bus) +
                           "\", Filter::present | Filter::enumerator);\n    if (ids.empty())\n        return devices;\n    for (const std::string& id : ids) {\n"
                           "        Device dev;\n        dev.id = id;\n        dev.name = registry.text(id, \"FriendlyName\");\n"
                           "        dev.vendor = registry.text(id, \"Manufacturer\");\n        Node node;\n"
                           "        if (registry.locate(&node, static_cast<NodeId>(dev.id.size()), LocateMode::normal) == Result::success) {\n"
                           "            int status = 0, problem = 0;\n            if (node.status(&status, &problem) == Result::success)\n"
                           "                dev.problem = problem;\n            if (dev.kind.empty())\n                dev.kind = node.kindName();\n"
                           "            dev.driver = node.property(Property::driverVersion);\n";
        if (link)
            text += "            int speed = node.number(Property::currentLinkSpeed);\n            int width = node.number(Property::currentLinkWidth);\n"
                    "            int maxSpeed = node.number(Property::maxLinkSpeed);\n            int maxWidth = node.number(Property::maxLinkWidth);\n"
                    "            if (speed || width || maxSpeed || maxWidth)\n                dev.link = Link{ speed, width, maxSpeed, maxWidth };\n";
        return text + "        }\n        devices.push_back(dev);\n    }\n"
                      "    std::sort(devices.begin(), devices.end(), [](const Device& a, const Device& b) { return a.id < b.id; });\n    return devices;\n}\n";
    };
    const std::vector<MatchGroup> found = groupsOf(matchOfTree({ { "a.cpp", reader("readBusA", "BUSA", true) }, { "b.cpp", reader("readBusB", "BUSB", false) } }));
    CHECK(found.size() == 1);
    if (found.size() != 1)
        return;
    CHECK(found[0].kind == "edited" && found[0].related.empty() && found[0].copies.size() == 2);
    for (const MatchGroup::Copy& copy : found[0].copies)
        CHECK(copy.first == 5 && copy.last == (copy.file == "a.cpp" ? 35 : 29));
    // A loop whose block one copy extends by an `if`: the whole function, every one of the
    // shorter's 64 tokens paired, the loop block's braces included.
    constexpr std::string_view table = R"(struct Entry { Entry* next; char* key; };
struct Table { Entry* first; Entry** slots; int size; int count; bool ownsKeys; };
void release(void* p);
void clearTable(Table* table)
{
    Entry* entry = table->first;
    table->first = nullptr;
    release(table->slots);
    table->slots = nullptr;
    table->size = 0;
    while (entry) {
        Entry* following = entry->next;
        if (table->ownsKeys && entry->key) {
            release(entry->key);
        }
        release(entry);
        entry = following;
    }
    table->count = 0;
}
)";
    constexpr std::string_view map = R"(struct Item { Item* next; };
struct Map { Item* first; Item** slots; int size; int count; };
void dispose(void* p);
void clearMap(Map* map)
{
    Item* item = map->first;
    map->first = nullptr;
    dispose(map->slots);
    map->slots = nullptr;
    map->size = 0;
    while (item) {
        Item* following = item->next;
        dispose(item);
        item = following;
    }
    map->count = 0;
}
)";
    const std::vector<MatchGroup> cleared = groupsOf(matchOfTree({ { "a.cpp", table }, { "b.cpp", map } }));
    CHECK(cleared.size() == 1 && cleared[0].kind == "edited" && cleared[0].tokens == 64);
    if (cleared.size() == 1)
        for (const MatchGroup::Copy& copy : cleared[0].copies)
            CHECK(copy.first == 4 && copy.last == (copy.file == "a.cpp" ? 20 : 17));
    // An `else if` chain is not a node of one block: two option parsers that share four branches
    // after two of their own are one copy, whole.
    auto options = [](std::string_view name, std::string_view head, std::string_view last) {
        return "#include <string>\n#include \"options.h\"\nint " + std::string(name) + "(int argc, char** argv, Options& opts)\n{\n" +
               "    for (int i = 1; i < argc; ++i) {\n        std::string arg = argv[i];\n" + std::string(head) +
               "        } else if (arg == \"--sort\") {\n            const char* v = nextValue(argc, argv, i);\n"
               "            if (!v || !validSortField(v))\n                return fail(\"invalid --sort field\", v);\n            opts.sortField = v;\n"
               "        } else if (arg == \"--asc\") {\n            if (opts.ordered && !opts.ascending)\n"
               "                return fail(\"cannot pass both --asc and --desc\", nullptr);\n            opts.ordered = true;\n            opts.ascending = true;\n"
               "        } else if (arg == \"--desc\") {\n            if (opts.ordered && opts.ascending)\n"
               "                return fail(\"cannot pass both --asc and --desc\", nullptr);\n            opts.ordered = true;\n            opts.ascending = false;\n" +
               std::string(last) + "        } else {\n            return fail(\"unknown option\", argv[i]);\n        }\n    }\n    return 0;\n}\n";
    };
    const std::string list = options("parseList",
                                     "        if (arg == \"--json\") {\n            opts.format = Format::json;\n            opts.pretty = false;\n"
                                     "        } else if (arg == \"--all\") {\n            opts.everyUser = true;\n            opts.kernel = includeKernel(opts.everyUser);\n",
                                     "        } else if (arg == \"--top\") {\n            const char* v = nextValue(argc, argv, i);\n"
                                     "            opts.top = v ? parseCount(v) : 0;\n            opts.limited = opts.top > 0;\n");
    const std::string watch = options("parseWatch",
                                      "        if (arg == \"--interval\") {\n            const char* v = nextValue(argc, argv, i);\n"
                                      "            opts.seconds = v ? parseSeconds(v) : 1.0;\n        } else if (arg == \"--once\") {\n"
                                      "            opts.repeat = false;\n            opts.clearScreen = false;\n            opts.bell = !opts.quiet;\n",
                                      "        } else if (arg == \"--name\") {\n            const char* v = nextValue(argc, argv, i);\n            opts.filter = v ? v : \"\";\n");
    const std::vector<MatchGroup> parsers = groupsOf(matchOfTree({ { "a.cpp", list }, { "b.cpp", watch } }));
    CHECK(!parsers.empty() && parsers[0].kind == "edited");
    if (!parsers.empty())
        for (const MatchGroup::Copy& copy : parsers[0].copies)
            CHECK(copy.first == 3 && copy.last == 37);
}

constexpr std::string_view scaleInto = R"(void scaleInto(double* out, const double* in, int n, double s)
{
    for (int i = 0; i < n; ++i) {
        double v = in[i] * s;
        if (v > 1000.0)
            v = 1000.0;
        out[i] = v + 0.5;
    }
}
)";

constexpr std::string_view scaledCopy = R"(void scaledCopy(double* target, const double* source, int count, double factor)
{
    for (int k = 0; k < count; ++k) {
        double w = source[k] * factor;
        if (w > 1000.0)
            w = 1000.0;
        target[k] = w + 0.5;
    }
}
)";

// The forms of `forge similar --source`: --all lists every group as JSON (--text prints them), at
// most --top of them, with the count before the cap in "total"; a range, --changed and --base list
// the groups with a copy on those lines, each with all its copies.
void theSourceFormsSelectGroupsByTheirLines()
{
    const std::string squares = std::string(sumOfSquares) + "\nint unrelated(int x) { return x * 3 + 1; }\n";
    const std::string dir = makeSourceTree({ { "a.cpp", squares }, { "b.cpp", squaresTotal }, { "c.cpp", scaleInto }, { "d.cpp", scaledCopy } }, false);
    auto filesOf = [](const Result& run) {
        std::vector<std::vector<std::string>> files;
        for (const MatchGroup& group : groupsOf(parseOutput(run))) {
            std::vector<std::string> names;
            for (const MatchGroup::Copy& copy : group.copies)
                names.push_back(copy.file);
            std::ranges::sort(names);
            files.push_back(names);
        }
        return files;
    };
    using Files = std::vector<std::vector<std::string>>;
    withCurrentDirectory(dir, [&] {
        const Result all = runForge({ "similar", "--source", "--all", "--jobs", "2" });
        CHECK(all.code == 0 && filesOf(all).size() == 2);
        const JsonValue document = parseOutput(all);
        CHECK(summaryCount(document, "total") == 2 && summaryCount(document, "returned") == 2);
        const Result capped = runForge({ "similar", "--source", "--all", "--top", "1", "--jobs", "2" });
        CHECK(filesOf(capped).size() == 1 && summaryCount(parseOutput(capped), "total") == 2);
        const Result text = runForge({ "similar", "--source", "--all", "--text", "--jobs", "2" });
        CHECK(text.code == 0 && text.out.starts_with("1. ") && text.out.find("\n2. ") != std::string::npos);

        CHECK((filesOf(runForge({ "similar", "--source", "a.cpp:5-5", "--jobs", "2" })) == Files{ { "a.cpp", "b.cpp" } }));
        CHECK((filesOf(runForge({ "similar", "--source", "d.cpp:3-4", "--jobs", "2" })) == Files{ { "c.cpp", "d.cpp" } }));
        CHECK(filesOf(runForge({ "similar", "--source", "a.cpp:11-11", "--jobs", "2" })).empty());
        const Result unknown = runForge({ "similar", "--source", "e.cpp:1-2", "--jobs", "2" });
        CHECK(unknown.code == 2 && unknown.out.empty() && unknown.err.find("e.cpp") != std::string::npos);

        const Result clean = runForge({ "similar", "--source", "--changed", "--jobs", "2" });
        CHECK(clean.code == 0 && clean.out == "{\"groups\":[],\"summary\":{\"total\":0,\"returned\":0}}\n" &&
              clean.err.find("no source file has changed lines") != std::string::npos);
        std::string edited(scaleInto);
        edited.replace(edited.find("v + 0.5"), 7, "v + 0.25");
        writeFixture(dir + "c.cpp", edited);
        const Result changed = runForge({ "similar", "--source", "--changed", "--jobs", "2" });
        CHECK((filesOf(changed) == Files{ { "c.cpp", "d.cpp" } }));
        const std::string first(trim(runGit(dir, { "rev-parse", "HEAD" }, __LINE__)));
        commitFiles(dir, { "-A" }, "edit one line", __LINE__);
        const Result base = runForge({ "similar", "--source", "--base", first, "--jobs", "2" });
        CHECK(base.code == 0 && filesOf(base) == filesOf(changed));
    });
    removeAll(dir);
    // Two groups between the same two files are one entry, the second listed under the first: a
    // range on the second's lines lists the entry.
    const std::string pairs = makeSourceTree({ { "e.cpp", std::string(sumOfSquares) + "\n" + std::string(scaleInto) }, { "f.cpp", std::string(squaresTotal) + "\n" + std::string(scaledCopy) } }, false);
    withCurrentDirectory(pairs, [&] {
        const std::vector<MatchGroup> entries = groupsOf(parseOutput(runForge({ "similar", "--source", "--all", "--jobs", "2" })));
        CHECK(entries.size() == 1 && entries[0].related.size() == 1);
        const int second = entries.size() == 1 && entries[0].related.size() == 1 ? static_cast<int>(entries[0].related[0].copies[0].first) : 0;
        const std::string range = (entries.size() == 1 && entries[0].related.size() == 1 ? entries[0].related[0].copies[0].file : std::string("e.cpp")) + ":" + std::to_string(second + 2) + "-" + std::to_string(second + 2);
        CHECK(groupsOf(parseOutput(runForge({ "similar", "--source", range, "--jobs", "2" }))).size() == 1);
    });
    removeAll(pairs);
}

// --no-tests leaves out groups whose copies are all in test files; --min-tokens is gone, with the
// reason; the IR modes' options are refused beside --source; the forms that read git need a
// repository; one form is needed; `forge match` is no command.
void theSourceOptionsAreCheckedByName()
{
    const std::string dir = makeSourceTree({ { "a_test.cpp", sumOfSquares }, { "b_test.cpp", squaresTotal } }, true);
    withCurrentDirectory(dir, [&] {
        const Result all = runForge({ "similar", "--source", "--all", "--jobs", "2" });
        CHECK(all.code == 0 && groupsOf(parseOutput(all)).size() == 1);
        const Result noTests = runForge({ "similar", "--source", "--all", "--no-tests", "--jobs", "2" });
        CHECK(noTests.code == 0 && groupsOf(parseOutput(noTests)).empty());
        const Result minTokens = runForge({ "similar", "--source", "--all", "--min-tokens", "30" });
        CHECK(minTokens.code == 2 && minTokens.out.empty() && minTokens.err.find("--min-tokens") != std::string::npos &&
              minTokens.err.find("30 tokens") != std::string::npos);
        for (std::vector<std::string_view> option : { std::vector<std::string_view>{ "--like" }, { "--find", "sum" }, { "--compile-commands", "build" }, { "--min-bits", "3" }, { "--cross-file" } }) {
            std::vector<std::string_view> arguments = { "similar", "--source", "--all" };
            arguments.insert(arguments.end(), option.begin(), option.end());
            const Result refused = runForge(arguments);
            CHECK(refused.code == 2 && refused.out.empty() && refused.err.find("--source") != std::string::npos &&
                  refused.err.find(option.front()) != std::string::npos);
        }
        const Result explainFirst = runForge({ "similar", "--explain", "a_test.cpp:1-9", "b_test.cpp:1-9", "--source" });
        CHECK(explainFirst.code == 2 && explainFirst.err.find("--source") != std::string::npos);
        for (std::vector<std::string_view> form : { std::vector<std::string_view>{ "--changed" }, { "--base", "HEAD" }, { "a_test.cpp:1-9" } }) {
            form.insert(form.begin(), { "similar", "--source" });
            const Result outside = runForge(form);
            CHECK(outside.code == 2 && outside.out.empty() && outside.err.find("git") != std::string::npos);
        }
        const Result noForm = runForge({ "similar", "--source", "--jobs", "2" });
        CHECK(noForm.code == 2 && noForm.out.empty());
        const Result twoForms = runForge({ "similar", "--source", "--all", "--changed" });
        CHECK(twoForms.code == 2 && twoForms.out.empty());
        CHECK(runForge({ "match", "--json" }).code == 1);
    });
    removeAll(dir);
}

// A file-scope declaration of more than 512 tokens is an initialiser table (a byte array, a lookup
// table): not a unit, so two copies of one table are no group; one of 511 tokens is still a unit.
void aLongInitialiserTableIsNotAUnit()
{
    auto table = [](std::string_view name, int values) {
        std::string text = "static const unsigned char " + std::string(name) + "[] = {\n";
        for (int k = 0; k < values; ++k)
            text += "    0x" + std::string(1, "0123456789abcdef"[k % 16]) + "0,\n";
        return text + "};\n";
    };
    // A declaration of n values is 2n + 11 tokens: 9 before the values, each value with its `,`,
    // and `};`. 251 values are 513 tokens, 250 are 511.
    const JsonValue longTables = matchOfTree({ { "a.cpp", table("first", 251) }, { "b.cpp", table("second", 251) } });
    CHECK(summaryCount(longTables, "declarationUnits") == 0 && groupsOf(longTables).empty());
    const JsonValue shortTables = matchOfTree({ { "a.cpp", table("first", 250) }, { "b.cpp", table("second", 250) } });
    CHECK(summaryCount(shortTables, "declarationUnits") == 2 && groupsOf(shortTables).size() == 1);
    // Without the last value's `,`: 512 tokens, the most a unit may have.
    auto bare = [&](std::string_view name) {
        std::string text = table(name, 251);
        return text.erase(text.rfind(','), 1);
    };
    CHECK(summaryCount(matchOfTree({ { "a.cpp", bare("first") }, { "b.cpp", bare("second") } }), "declarationUnits") == 2);
    // A macro is code however long: one of 600 tokens written twice is a group.
    auto macro = [](std::string_view name) {
        std::string text = "#define " + std::string(name) + "(x) \\\n";
        for (int k = 0; k < 100; ++k)
            text += "    x = x * " + std::string(1, static_cast<char>('1' + k % 9)) + " + 1; \\\n";
        return text + "    x\n";
    };
    const JsonValue macros = matchOfTree({ { "a.cpp", macro("STEP") }, { "b.cpp", macro("WALK") } });
    CHECK(summaryCount(macros, "macroUnits") == 2 && groupsOf(macros).size() == 1);
}

// Statements written in a header that a function's body includes (an interpreter's cases, the body
// of its `switch`), copied into another such header with every name changed.
constexpr std::string_view casesOne = R"(        case 1: {
            int left = stack[sp - 2];
            int right = stack[sp - 1];
            stack[sp - 2] = left + right;
            sp -= 1;
            break;
        }
        case 2: {
            int left = stack[sp - 2];
            int right = stack[sp - 1];
            if (right == 0)
                return -1;
            stack[sp - 2] = left / right;
            sp -= 1;
            break;
        }
        case 3: {
            int value = stack[sp - 1];
            stack[sp] = value;
            sp += 1;
            break;
        }
)";

constexpr std::string_view casesTwo = R"(        case 1: {
            int a = stack[sp - 2];
            int b = stack[sp - 1];
            stack[sp - 2] = a + b;
            sp -= 1;
            break;
        }
        case 2: {
            int a = stack[sp - 2];
            int b = stack[sp - 1];
            if (b == 0)
                return -1;
            stack[sp - 2] = a / b;
            sp -= 1;
            break;
        }
        case 3: {
            int v = stack[sp - 1];
            stack[sp] = v;
            sp += 1;
            break;
        }
)";

// A function of name whose `switch` holds the statements of each header in included, in order.
std::string includingFunction(std::string_view name, std::initializer_list<std::string_view> included)
{
    std::string text = "int " + std::string(name) + "(int op, int* stack)\n{\n    int sp = 2;\n";
    for (const std::string_view header : included)
        text += "    switch (op) {\n#include \"" + std::string(header) + "\"\n    }\n";
    return text + "    return sp;\n}\n";
}

// The groups whose copies all stand in a file named by suffix.
std::vector<MatchGroup> groupsAllIn(const std::vector<MatchGroup>& groups, std::string_view suffix)
{
    std::vector<MatchGroup> kept;
    for (const MatchGroup& group : groups)
        if (std::ranges::all_of(group.copies, [&](const MatchGroup::Copy& copy) { return copy.file.ends_with(suffix); }))
            kept.push_back(group);
    return kept;
}

// The statements a function's body includes from a header are a unit of that header, placed in it:
// before, the body kept only its own file's tokens and the header, read alone, has no function, so
// the two headers' copied statements were in no unit (2 functions, one group of the 16-token
// `switch` wrappers).
void statementsIncludedInAFunctionAreAUnitOfTheirHeader()
{
    const JsonValue document = matchOfTree({ { "one.c", includingFunction("runOne", { "casesOne.h" }) },
                                             { "two.c", includingFunction("runTwo", { "casesTwo.h" }) },
                                             { "casesOne.h", casesOne },
                                             { "casesTwo.h", casesTwo } });
    CHECK(summaryCount(document, "functions") == 4);
    // The headers' whole statements, lines 1 to 22, are one group (their first two lines repeat
    // inside each header too, a group of its own).
    const std::vector<MatchGroup> headers = groupsAllIn(withRelated(groupsOf(document)), ".h");
    CHECK(std::ranges::count_if(headers, [](const MatchGroup& group) {
              return group.kind == "renamed" && group.copies.size() == 2 &&
                     std::ranges::all_of(group.copies, [](const MatchGroup::Copy& copy) { return copy.first == 1 && copy.last == 22; });
          }) == 1);
}

// A header that a function includes and that its head marks generated (as `cpython`'s case files
// are) is left out as a generated function is: counted, in no group.
void aGeneratedHeaderIncludedInAFunctionIsLeftOut()
{
    const std::string mark = "// This file is generated by a tool.\n";
    const JsonValue document = matchOfTree({ { "one.c", includingFunction("runOne", { "casesOne.h" }) },
                                             { "two.c", includingFunction("runTwo", { "casesTwo.h" }) },
                                             { "casesOne.h", mark + std::string(casesOne) },
                                             { "casesTwo.h", mark + std::string(casesTwo) } });
    CHECK(summaryCount(document, "generated") == 2);
    CHECK(groupsAllIn(withRelated(groupsOf(document)), ".h").empty());
}

// A header included by two functions, and twice by one of them, is one unit read once, from its
// first reading with an active token of its own in the lowest-listed unit (a.c's `runTwice`, after
// `runSkipped`, which reads it under `SKIP`, where only the header it includes has any): its groups
// are those found when one function includes it once. c.c's `TRACE` expands to a call, a.c's to
// nothing, so the two readings' first tokens stand at different offsets: one unit for each file,
// not for each first token.
void aHeaderIncludedByTwoFunctionsIsOneUnit()
{
    auto fragments = [](const JsonValue& document) { return groupsAllIn(withRelated(groupsOf(document)), ".h"); };
    const std::string one = "#ifndef SKIP\n        TRACE(0);\n" + std::string(casesOne) + "#endif\n#include \"last.h\"\n";
    const std::string two = "#ifndef SKIP\n        TRACE(0);\n" + std::string(casesTwo) + "#endif\n";
    const std::string empty = "#define TRACE(x)\n";
    constexpr std::string_view last = "        sp = 0;\n";
    const JsonValue once = matchOfTree({ { "a.c", empty + includingFunction("runOne", { "casesOne.h" }) },
                                         { "b.c", empty + includingFunction("runTwo", { "casesTwo.h" }) },
                                         { "casesOne.h", one },
                                         { "casesTwo.h", two },
                                         { "last.h", last } });
    const std::string skipped = "#define SKIP\n" + includingFunction("runSkipped", { "casesOne.h" }) + "#undef SKIP\n";
    const JsonValue shared = matchOfTree({ { "a.c", empty + skipped + includingFunction("runTwice", { "casesOne.h", "casesOne.h" }) + includingFunction("runAgain", { "casesOne.h" }) },
                                           { "b.c", empty + includingFunction("runTwo", { "casesTwo.h" }) },
                                           { "c.c", "#define TRACE(x) trace(x)\nvoid trace(int);\n" + includingFunction("runThree", { "casesOne.h" }) },
                                           { "casesOne.h", one },
                                           { "casesTwo.h", two },
                                           { "last.h", last } });
    CHECK(summaryCount(shared, "functions") == 8);
    const std::vector<MatchGroup> before = fragments(once);
    const std::vector<MatchGroup> after = fragments(shared);
    CHECK(!before.empty() && after.size() == before.size());
    for (std::size_t g = 0; g < before.size() && g < after.size(); ++g) {
        CHECK(after[g].tokens == before[g].tokens && after[g].copies.size() == before[g].copies.size());
        for (std::size_t c = 0; c < before[g].copies.size() && c < after[g].copies.size(); ++c)
            CHECK(after[g].copies[c].file == before[g].copies[c].file && after[g].copies[c].first == before[g].copies[c].first &&
                  after[g].copies[c].last == before[g].copies[c].last);
    }
}

// A fragment that starts and ends with an `#include` of its own, and whose first and last
// statements are calls that expand to nothing: each file is a unit of its own, and the fragment
// holds both calls, from line 3 to line 26, between its two `#include` lines (the cases' 122
// tokens, `statementsIncludedInAFunctionAreAUnitOfTheirHeader`'s group, the calls and a `;`, 125).
void aFileAFragmentIncludesIsAUnitOfItsOwn()
{
    auto fragment = [](std::string_view name, std::string_view cases) {
        return "// cases\n#include \"head" + std::string(name) + ".h\"\n        TRACE(0);\n" + std::string(cases) + "        TRACE(1)\n#include \"tail" + std::string(name) +
               ".h\"\n";
    };
    const JsonValue document = matchOfTree({ { "one.c", "#define TRACE(x)\n" + includingFunction("runOne", { "casesOne.h" }) },
                                             { "two.c", "#define TRACE(x)\n" + includingFunction("runTwo", { "casesTwo.h" }) },
                                             { "casesOne.h", fragment("One", casesOne) },
                                             { "casesTwo.h", fragment("Two", casesTwo) },
                                             { "headOne.h", "        sp = sp + 0;\n" },
                                             { "headTwo.h", "        sp = sp + 0;\n" },
                                             { "tailOne.h", "        sp = sp - 0;\n" },
                                             { "tailTwo.h", "        sp = sp - 0;\n" } });
    CHECK(summaryCount(document, "functions") == 8);
    const std::vector<MatchGroup> groups = withRelated(groupsOf(document));
    CHECK(std::ranges::count_if(groups, [](const MatchGroup& group) {
              return group.kind == "renamed" && group.tokens == 125 && group.copies.size() == 2 && std::ranges::all_of(group.copies, [](const MatchGroup::Copy& copy) {
                         return copy.file.starts_with("cases") && copy.first == 3 && copy.last == 26;
                     });
          }) == 1);
    for (const std::string_view name : { "head", "tail" })
        CHECK(std::ranges::count_if(groups, [&](const MatchGroup& group) {
                  return std::ranges::all_of(group.copies, [&](const MatchGroup::Copy& copy) { return copy.file.starts_with(name); });
              }) == 1);
}

// A statement that starts in the including function is not the fragment's: the `if` whose body a
// header holds left out, the header's copy (47 tokens, 41 saved, over the 30 of the bar) is three
// statements, under the four a copy needs to rank with production code. Taken in, the `if` ended
// where the block does and counted a fourth.
void aStatementAroundAFragmentIsNotItsOwn()
{
    auto file = [](std::string_view n, std::string_view c, std::string_view x) {
        const std::string name(n), condition(c), values(x);
        return std::pair{ "int step" + name + "(int " + condition + ", int* " + values + ")\n{\n    if (" + condition + ")\n#include \"step" + name + ".h\"\n    return " +
                              values + "[0];\n}\n",
                          "    {\n        " + values + "[0] = " + condition + " * 2 + " + condition + " * " + condition + " + 1;\n        " + values + "[1] = " + condition +
                              " * 3 + " + condition + " * " + condition + " + 2;\n        " + values + "[2] = " + condition + " * 4 + " + condition + " * " + condition +
                              " + 3;\n    }\n" };
    };
    const auto [oneSource, oneHeader] = file("One", "c", "x");
    const auto [twoSource, twoHeader] = file("Two", "d", "y");
    const JsonValue document = matchOfTree({ { "stepOne.c", oneSource }, { "stepTwo.c", twoSource }, { "stepOne.h", oneHeader }, { "stepTwo.h", twoHeader } });
    const std::vector<MatchGroup> headers = groupsAllIn(withRelated(groupsOf(document)), ".h");
    CHECK(headers.size() == 1);
    if (headers.size() == 1)
        CHECK(headers[0].lane == "small" && headers[0].tokens >= 30 && headers[0].copies.size() == 2);
}

// A block around a fragment is not one of the fragment's units: a lambda around the `switch` adds
// its own unit to each including function and none to the fragments. Taken in, each fragment had
// the lambda's block as a second unit of all its tokens (14 units, not 12).
void aBlockAroundAFragmentIsNotItsUnit()
{
    auto tree = [](std::string_view open, std::string_view close) {
        auto source = [&](std::string_view name) {
            return "int run" + std::string(name) + "(int op, int* stack)\n{\n    int sp = 2;\n    " + std::string(open) + "\n        switch (op) {\n#include \"cases" +
                   std::string(name) + ".h\"\n        }\n        return sp;\n    };\n    return " + std::string(close) + ";\n}\n";
        };
        return matchOfTree({ { "one.cpp", source("One") }, { "two.cpp", source("Two") }, { "casesOne.h", casesOne }, { "casesTwo.h", casesTwo } });
    };
    CHECK(summaryCount(tree("auto step = [&] {", "step()"), "matchUnits") == summaryCount(tree("{", "0"), "matchUnits") + 2);
}

// A system header that a function includes is not the repository's code: no unit (`stddef.h` read
// as a fragment, and the headers it includes, were five more).
void aSystemHeaderIncludedInAFunctionIsNoUnit()
{
    const JsonValue document = matchOfTree({ { "one.c", "int f(void)\n{\n#include <stddef.h>\n    return 0;\n}\n" } });
    CHECK(summaryCount(document, "functions") == 1);
}

} // namespace

int runMatchTests()
{
    const int before = failures;
    aRenamedCopyInAnotherFileIsFound();
    bodiesEqualUpToRenamingAreCollapsed();
    aBlockRepeatedInsideOneFunctionIsFound();
    aShortSharedRunIsACandidateAndNotAFinding();
    anOutOfLineMemberIsFound();
    aCopyGrowsPastWhereTheRenamingBreaks();
    aHeaderFunctionReadByManyUnitsIsOneBody();
    blocksAreUnitsFromTwentyTokensToMostOfTheirParent();
    theOutputDoesNotDependOnTheThreads();
    eachCopyHasItsKind();
    testCodeIsItsOwnLaneAndNeverTheCopyToKeep();
    anExampleByItsFileNameIsItsOwnLane();
    vendoredCodeIsLeftOut();
    codeOutsideTheRepositoryIsLeftOut();
    containersAreFreedInProcess();
    copiesFoundDoNotDependOnUnrelatedNames();
    anotherProjectsCodeByItsHeadIsItsOwnLane();
    anInactiveBranchThatDiffersMakesACopyEdited();
    copiesInTwoArmsOfAConditionalAreFound();
    aCopyInANestedArmOpenedOnlyByALaterPassIsFound();
    aFindingIsOneCloneClass();
    aCopyIsWholeBalancedStatements();
    repeatedCasesAreFoundWhenTheirAlignmentsOverlap();
    aCopyOfPartOfOneStatementGrowsToTheStatement();
    renamedCasesAreOneCopyOfTheWholeCase();
    repeatedLoopsKeepTheirFirstLoop();
    aSharedBranchDoesNotMakeTwoChainsACopy();
    aGroupKeepsTheCopiesALargerGroupDoesNotHold();
    aGroupOnAnEntrysPlaceIsListedUnderIt();
    everyCopyOfAGroupCopiesOnePart();
    aFoldedGroupShowsThePartItsCopiesCopy();
    anEnclosingStatementNeedsHalfOfItAnchored();
    aRepeatedFingerprintPairsWithTheNextPlacesOnly();
    twoAlignmentsOfOneBodyStayApart();
    anInsertedBranchLeavesTheChainOneCopy();
    alikeConditionsDoNotMakeAChainACopy();
    aCopyDoesNotGrowOverStatementsThatShareOnlySyntax();
    aCopysSizeCountsWrittenTokens();
    aGroupInsideALargerOneIsLeftOut();
    aGeneratorMarkMustMarkTheFileItself();
    twoExpansionsOfOneMacroAreNotCopies();
    aCallThatExpandsToNothingKeepsItsToken();
    aHeaderReadTwiceGivesItsCallsOnce();
    copiesOnTheSameLinesAreNotAGroup();
    aLongInitialiserTableIsNotAUnit();
    theSourceFormsSelectGroupsByTheirLines();
    theSourceOptionsAreCheckedByName();
    aListCutInTwoIsNotAGroup();
    aFunctionCopiedUnderAnotherNameIsRenamed();
    aDirectiveThatDiffersMakesACopyEdited();
    aCopyOfFewStatementsIsSmall();
    anIntendedConstPairIsRankedLow();
    anAcknowledgedCopyStaysInTheList();
    intendedPairsAreRankedLow();
    macroDefinitionsAreUnits();
    longConditionsAreUnits();
    fileScopeInitialisedDeclarationsAreUnits();
    aShareSaysWhenTheDeclarationsDiffer();
    anAddedRunInsideABlockLeavesTheFunctionOneCopy();
    statementsIncludedInAFunctionAreAUnitOfTheirHeader();
    aGeneratedHeaderIncludedInAFunctionIsLeftOut();
    aHeaderIncludedByTwoFunctionsIsOneUnit();
    aFileAFragmentIncludesIsAUnitOfItsOwn();
    aStatementAroundAFragmentIsNotItsOwn();
    aBlockAroundAFragmentIsNotItsUnit();
    aSystemHeaderIncludedInAFunctionIsNoUnit();
    return failures == before ? 0 : 1;
}
