// Tests of grep.cpp, run by tests.cpp.
#include "tests.h"

namespace {
struct GrepRunCapture {
    int code = 0;
    std::string out;
    std::string err;
};

GrepRunCapture runGrep(std::span<const std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    GrepRunCapture cap;
    Sink out{ &cap.out, writeString, false };
    Sink err{ &cap.err, writeString, false };
    JsonIo io{ [stdinText = std::move(stdinText)]() -> std::expected<std::string, std::string> { return stdinText; },
               [stdinTty]() -> bool { return stdinTty; } };
    cap.code = runGrepWithIo(args, out, err, io);
    return cap;
}

GrepRunCapture runGrep(std::initializer_list<std::string_view> args, std::string stdinText = {}, bool stdinTty = false)
{
    return runGrep(std::span<const std::string_view>(args.begin(), args.size()), std::move(stdinText), stdinTty);
}

// Whether pattern (with options) matches line.
bool grepMatches(std::string_view pattern, std::string_view line, GrepPatternOptions options = {})
{
    auto matcher = compileGrepPattern(pattern, options);
    CHECK(matcher.has_value());
    return matcher && matcher->matchLine(line);
}

// The 1-based numbers of the selected lines of text, and optionally the stored text of every stored
// line.
std::vector<std::uint64_t> grepSelectedLines(std::string_view pattern, std::string_view text, const GrepSearchOptions& options = {},
                                             GrepPatternOptions patternOptions = {})
{
    auto matcher = compileGrepPattern(pattern, patternOptions);
    CHECK(matcher.has_value());
    std::vector<std::uint64_t> lines;
    if (!matcher)
        return lines;
    GrepFileHits hits = searchGrepBuffer(text, *matcher, options);
    for (const GrepLine& l : hits.lines)
        if (!l.context)
            lines.push_back(l.line);
    return lines;
}

// "ignored", "kept" (re-included by '!') or "none" for relPath under the rules of ignoreText.
std::string grepIgnore(std::string_view ignoreText, std::string_view relPath, bool isDirectory = false)
{
    std::vector<GrepIgnoreRule> rules = parseGrepIgnoreFile(ignoreText);
    auto decision = grepIgnoreDecision(rules, relPath, isDirectory);
    return !decision ? "none" : (*decision ? "ignored" : "kept");
}

void grepWriteFile(const std::string& dir, std::string_view relative, std::string_view content)
{
    std::filesystem::path path = pathFromUtf8(dir + std::string(relative));
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream file(path, std::ios::binary);
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
    CHECK(file.good());
}

void grepRegexSyntaxAndSemantics()
{
    // Literals, '.', anchors and groups, over code points
    CHECK(grepMatches("a.c", "abc"));
    CHECK(grepMatches("a.c", "a\xC3\xA9"
                             "c"));
    CHECK(!grepMatches("a.c", "a\xC3\xA9\xC3\xA9"
                              "c"));
    CHECK(grepMatches("^ab+c$", "abbbc") && !grepMatches("^ab+c$", "abxc") && !grepMatches("^ab+c$", "xabc"));
    CHECK(grepMatches("colou?r", "my color") && grepMatches("colou?r", "colour") && !grepMatches("colou?r", "colr"));
    CHECK(grepMatches("(foo|bar)baz", "xbarbaz") && !grepMatches("(foo|bar)baz", "foobar"));
    CHECK(grepMatches("(?:ab)+c?$", "xxabab") && !grepMatches("^(?:ab)+c?$", "aba"));
    CHECK(grepMatches("^$", "") && !grepMatches("^$", " "));
    CHECK(grepMatches("x*", "") && grepMatches("x*", "anything"));
    CHECK(grepMatches("(a*)*b", "aaab") && !grepMatches("(a*)*b", "aaac"));

    // Counted repeats, classes and escapes
    CHECK(!grepMatches("a{2,3}", "a") && grepMatches("a{2,3}", "aa") && grepMatches("^a{2,3}$", "aaa") && !grepMatches("^a{2,3}$", "aaaa"));
    CHECK(grepMatches("^a{2}$", "aa") && grepMatches("^a{2,}$", "aaaaa") && !grepMatches("^a{2,}$", "a"));
    CHECK(grepMatches("\\d{3}-\\d{4}", "call 555-1234") && !grepMatches("\\d{3}-\\d{4}", "55-1234"));
    CHECK(grepMatches("[^0-9]+", "12a") && !grepMatches("^[^0-9]+$", "123"));
    CHECK(grepMatches("^[[:alpha:]]+$", "abc") && !grepMatches("^[[:alpha:]]+$", "ab1"));
    CHECK(grepMatches("\\w+@\\w+", "me@host") && grepMatches("\\S+", "x") && !grepMatches("\\S", "  "));
    CHECK(grepMatches("a\\.b", "a.b") && !grepMatches("a\\.b", "axb"));
    CHECK(grepMatches("[à-ÿ]", "é") && !grepMatches("[à-ÿ]", "e"));
    CHECK(grepMatches("\\bcat\\b", "a cat.") && !grepMatches("\\bcat\\b", "concat") && grepMatches("\\Bcat", "concat"));
    CHECK(grepMatches("a$|^b", "xa") && grepMatches("a$|^b", "bx") && !grepMatches("a$|^b", "xax"));

    // A lazy '?' picks the same lines; stray invalid UTF-8 matches '.' but not a letter class
    CHECK(grepMatches("a.*?b", "a--b"));
    CHECK(grepMatches("a.b", "a\xFF"
                             "b") &&
          !grepMatches("a[a-z]b", "a\xFF"
                                  "b"));

    // Options: -i folds ASCII, Latin-1, Greek and Cyrillic; -w; -F
    GrepPatternOptions ignoreCase;
    ignoreCase.ignoreCase = true;
    CHECK(grepMatches("needle", "A NEEDLE", ignoreCase) && grepMatches("[a-z]+", "ABC", ignoreCase) && grepMatches("É", "é", ignoreCase));
    CHECK(grepMatches("ΣΑΣ", "σας", ignoreCase) == false && grepMatches("Привет", "привет", ignoreCase));
    CHECK(!grepMatches("needle", "A NEEDLE"));
    GrepPatternOptions word;
    word.wholeWord = true;
    CHECK(!grepMatches("foo", "foo_bar", word) && grepMatches("foo", "a foo b", word) && grepMatches("foo", "foo-bar", word));
    CHECK(grepMatches("foo.*", "foo bar", word) && !grepMatches("foo", "foobar foo_", word));
    GrepPatternOptions fixed;
    fixed.fixed = true;
    CHECK(!grepMatches("a.c", "abc", fixed) && grepMatches("a.c", "xa.cx", fixed) && grepMatches("(a|b)*", "(a|b)*", fixed));
    fixed.ignoreCase = true;
    CHECK(grepMatches("A.C", "a.c", fixed) && !grepMatches("A.C", "abc", fixed));

    // The literal prefilter: what it extracts and when it is the whole answer
    auto plain = compileGrepPattern("hello", {});
    CHECK(plain && plain->requiredLiteral() == "hello" && plain->isPureLiteral());
    auto mixed = compileGrepPattern("ab+cdef\\d", {});
    CHECK(mixed && mixed->requiredLiteral() == "cdef" && !mixed->isPureLiteral());
    auto folded = compileGrepPattern("Hello", ignoreCase);
    CHECK(folded && folded->requiredLiteral() == "hello" && folded->isPureLiteral());
    auto anchored = compileGrepPattern("^hello", {});
    CHECK(anchored && anchored->requiredLiteral() == "hello" && !anchored->isPureLiteral());
    auto leftmost = compileGrepPattern("b+", {});
    std::size_t column = 99;
    CHECK(leftmost && leftmost->matchLine("aabbb", &column) && column == 2);
    auto alternation = compileGrepPattern("xyz|b", {});
    CHECK(alternation && alternation->matchLine("aab xyz", &column) && column == 2);

    // Unsupported syntax is rejected by name, never approximated
    for (std::string_view bad : { "(a)\\1", "(?=a)", "(?<n>a)", "(?i)a", "a**", "a++", "a{1001}", "a{3,2}", "a{,3}", "(", ")", "[a", "[z-a]", "\\q", "\\p{L}", "*a",
                                  "^*", "[[:foo:]]" }) {
        auto r = compileGrepPattern(bad, {});
        CHECK(!r && r.error().starts_with("invalid pattern: "));
    }
    CHECK(!compileGrepPattern("a\nb", {}));
    CHECK(!compileGrepPattern("a{1000}{1000}", {}));
    CHECK(compileGrepPattern("(?:)", {}).has_value() && compileGrepPattern("a{0}", {}).has_value());

    // Linear time: this pattern takes exponential time in a backtracking engine
    std::string spoiler(5000, 'a');
    CHECK(!grepMatches("(a*)*b", spoiler) && !grepMatches("(a|aa)+$b", spoiler));
}

void grepLiteralFinderSimdEqualsScalar()
{
    CHECK(grepFindLiteral("hello world", "world") == 6 && grepFindLiteral("hello", "xyz") == std::string::npos);
    CHECK(grepFindLiteral("abc", "") == 0 && grepFindLiteral("ab", "abc") == std::string::npos);
    CHECK(grepFindLiteral("say HeLLo", "hello", true) == 4 && grepFindLiteral("say HeLLo", "hello", false) == std::string::npos);
    std::string long40(40, 'x');
    CHECK(grepFindLiteral(long40 + "needle", "needle") == 40 && grepFindLiteral(long40 + "needle", "needle", false, false) == 40);
    CHECK(grepFindLiteral(long40 + "NEEDLE", "needle", true) == 40);

    // A deterministic sweep over small alphabets and every length around the 16-byte vector width
    std::uint32_t state = 12345;
    auto next = [&] {
        state = state * 1664525u + 1013904223u;
        return state >> 16;
    };
    int disagreements = 0;
    for (int trial = 0; trial < 4000; ++trial) {
        std::string haystack(next() % 80, 'a');
        for (char& c : haystack)
            c = "aAbB"[next() % 4];
        std::string needle(1 + next() % 5, 'a');
        for (char& c : needle)
            c = "aAbB"[next() % 4];
        for (bool ignoreCase : { false, true }) {
            std::size_t simd = grepFindLiteral(haystack, needle, ignoreCase, true);
            std::size_t scalar = grepFindLiteral(haystack, needle, ignoreCase, false);
            std::string h = haystack, n = needle;
            if (ignoreCase) {
                for (char& c : h)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                for (char& c : n)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            std::size_t reference = h.find(n);
            if (simd != scalar || scalar != reference)
                ++disagreements;
        }
    }
    CHECK(disagreements == 0);
}

void grepBufferSearch()
{
    const std::string text = "one\ntwo needle\nthree\nfour needle\nfive\n";
    CHECK((grepSelectedLines("needle", text) == std::vector<std::uint64_t>{ 2, 4 }));
    GrepSearchOptions invert;
    invert.invert = true;
    CHECK((grepSelectedLines("needle", text, invert) == std::vector<std::uint64_t>{ 1, 3, 5 }));

    auto matcher = compileGrepPattern("needle", {});
    GrepSearchOptions column;
    column.needColumn = true;
    GrepFileHits hits = searchGrepBuffer(text, *matcher, column);
    CHECK(hits.total == 2 && hits.lines.size() == 2 && hits.lines[0].column == 5 && hits.lines[1].column == 6);
    CHECK(std::string_view(hits.text).substr(hits.lines[0].textOffset, hits.lines[0].textLength) == "two needle");

    // Context: each line once, flags and ordinals set
    GrepSearchOptions context;
    context.before = 1;
    context.after = 1;
    GrepFileHits withContext = searchGrepBuffer(text, *matcher, context);
    CHECK(withContext.total == 2 && withContext.lines.size() == 5);
    CHECK(withContext.lines[0].context && !withContext.lines[1].context && withContext.lines[2].context && withContext.lines[2].line == 3 &&
          withContext.lines[2].ordinal == 0 && !withContext.lines[3].context && withContext.lines[3].ordinal == 1 && withContext.lines[4].context);
    GrepSearchOptions wide;
    wide.before = 100;
    wide.after = 100;
    CHECK(searchGrepBuffer(text, *matcher, wide).lines.size() == 5);
    GrepSearchOptions beforeOne;
    beforeOne.before = 1;
    CHECK(searchGrepBuffer("\nneedle\n", *matcher, beforeOne).lines.size() == 2);

    // The total stays exact past the storage cap; maxSelected stops the scan
    GrepSearchOptions capped;
    capped.maxStored = 1;
    GrepFileHits cappedHits = searchGrepBuffer(text, *matcher, capped);
    CHECK(cappedHits.total == 2 && cappedHits.lines.size() == 1);
    GrepSearchOptions stopped;
    stopped.maxSelected = 1;
    CHECK(searchGrepBuffer(text, *matcher, stopped).total == 1);
    GrepSearchOptions countOnly;
    countOnly.collect = false;
    GrepFileHits counted = searchGrepBuffer(text, *matcher, countOnly);
    CHECK(counted.total == 2 && counted.lines.empty());

    // Line ends: CRLF is stripped, a last line needs no '\n', an empty buffer has no lines
    CHECK((grepSelectedLines("needle$", "a\r\nneedle\r\nb") == std::vector<std::uint64_t>{ 2 }));
    CHECK((grepSelectedLines("needle", "needle") == std::vector<std::uint64_t>{ 1 }));
    CHECK(grepSelectedLines("x*", "").empty());
    CHECK((grepSelectedLines("^$", "a\n\nb\n\n") == std::vector<std::uint64_t>{ 2, 4 }));
    CHECK((grepSelectedLines("b", "a\nb\n\nb") == std::vector<std::uint64_t>{ 2, 4 }));

    // A literal found inside a long run of non-matching lines still reports the right line number
    std::string many;
    for (int i = 0; i < 5000; ++i)
        many += "filler line\n";
    many += "the needle\n";
    CHECK((grepSelectedLines("needle", many) == std::vector<std::uint64_t>{ 5001 }));
}

void grepIgnoreRules()
{
    CHECK(grepIgnore("*.log", "a.log") == "ignored" && grepIgnore("*.log", "dir/a.log") == "ignored" && grepIgnore("*.log", "a.txt") == "none");
    CHECK(grepIgnore("build/", "build", true) == "ignored" && grepIgnore("build/", "build") == "none");
    CHECK(grepIgnore("/root.txt", "root.txt") == "ignored" && grepIgnore("/root.txt", "sub/root.txt") == "none");
    CHECK(grepIgnore("docs/*.md", "docs/a.md") == "ignored" && grepIgnore("docs/*.md", "x/docs/a.md") == "none" &&
          grepIgnore("docs/*.md", "docs/sub/a.md") == "none");
    CHECK(grepIgnore("**/gen", "gen") == "ignored" && grepIgnore("**/gen", "a/b/gen") == "ignored");
    CHECK(grepIgnore("a/**/z", "a/z") == "ignored" && grepIgnore("a/**/z", "a/b/c/z") == "ignored" && grepIgnore("a/**/z", "b/z") == "none");
    CHECK(grepIgnore("out/**", "out/x/y") == "ignored" && grepIgnore("out/**", "out", true) == "none");
    CHECK(grepIgnore("*.log\n!keep.log", "keep.log") == "kept" && grepIgnore("*.log\n!keep.log", "a.log") == "ignored");
    CHECK(grepIgnore("!keep.log\n*.log", "keep.log") == "ignored");
    CHECK(grepIgnore("\\#hash", "#hash") == "ignored" && grepIgnore("# comment", "comment") == "none" && grepIgnore("\\!x", "!x") == "ignored");
    CHECK(grepIgnore("a  ", "a") == "ignored" && grepIgnore("a\\ ", "a ") == "ignored");
    CHECK(grepIgnore("f?.c", "fa.c") == "ignored" && grepIgnore("f?.c", "f.c") == "none");
    CHECK(grepIgnore("[abc].txt", "b.txt") == "ignored" && grepIgnore("[abc].txt", "d.txt") == "none" && grepIgnore("[!abc].txt", "d.txt") == "ignored");
    CHECK(grepIgnore("[a-c].txt", "b.txt") == "ignored" && grepIgnore("*é*", "café") == "ignored");
    CHECK(grepIgnore("\xEF\xBB\xBF*.o\r\n", "x.o") == "ignored");
    CHECK(parseGrepIgnoreFile("\n#c\n  \n").empty() && parseGrepIgnoreFile("a\nb\n").size() == 2);
    auto rule = parseGrepIgnoreLine("!/a/b/");
    CHECK(rule && rule->negate && rule->dirOnly && rule->anchored && rule->segments.size() == 2);
}

void grepCommandOnATree()
{
    std::string dir = makeTempDir();
    std::string shown = dir;
    for (char& c : shown)
        if (c == '\\')
            c = '/';
    grepWriteFile(dir, ".gitignore", "*.log\nbuild/\n!keep.log\n/rootonly.txt\n");
    grepWriteFile(dir, "a.txt", "alpha\nbeta needle\ngamma\nneedle again\n");
    grepWriteFile(dir, "b.log", "needle in log\n");
    grepWriteFile(dir, "keep.log", "needle keep\n");
    grepWriteFile(dir, "rootonly.txt", "needle\n");
    grepWriteFile(dir, "build/x.txt", "needle\n");
    grepWriteFile(dir, "sub/.gitignore", "inner.txt\n*.tmp\n");
    grepWriteFile(dir, "sub/rootonly.txt", "needle sub\n");
    grepWriteFile(dir, "sub/inner.txt", "needle\n");
    grepWriteFile(dir, "sub/c.txt", "needle one\nneedle two\n");
    grepWriteFile(dir, "bin.dat", std::string_view("needle\0binary\n", 14));
    grepWriteFile(dir, ".git/config", "needle\n");

    // Default run: ignore rules, binary skipping, sorted output, every counter
    auto json = runGrep({ "--json", "needle", dir });
    CHECK(json.code == 0 && json.err.empty());
    auto doc = parseJson(json.out);
    CHECK(doc.has_value());
    if (doc) {
        CHECK(doc->get("total")->intOr() == 6 && doc->get("returned")->intOr() == 6 && !doc->get("truncated")->boolOr());
        CHECK(doc->get("skippedBinary")->intOr() == 1 && doc->get("skippedIgnored")->intOr() == 4 && doc->get("accessDeniedCount")->intOr() == 0);
        CHECK(doc->get("filesSearched")->intOr() == 6 && doc->get("filesMatched")->intOr() == 4);
        CHECK(doc->get("ignoreFilesUsed")->intOr() == 2 && doc->get("ignoreRulesUsed")->intOr() == 6 && doc->get("ignoreEnabled")->boolOr());
        const auto& matches = doc->get("matches")->arrVal;
        CHECK(matches.size() == 6);
        if (matches.size() == 6) {
            CHECK(matches[0].get("path")->strVal == shown + "a.txt" && matches[0].get("line")->intOr() == 2 && matches[0].get("col")->intOr() == 6 &&
                  matches[0].get("text")->strVal == "beta needle");
            CHECK(matches[2].get("path")->strVal == shown + "keep.log" && matches[3].get("path")->strVal == shown + "sub/c.txt" &&
                  matches[5].get("path")->strVal == shown + "sub/rootonly.txt");
        }
    }

    // Thread count never changes the output
    auto one = runGrep({ "--json", "--jobs", "1", "needle", dir });
    auto four = runGrep({ "--json", "-j4", "needle", dir });
    CHECK(one.out == four.out && one.out == json.out);

    // A wider tree (many directories, nested rules): the walk's output order and counters do not
    // depend on the thread count.
    grepWriteFile(dir, "wide/.gitignore", "skip*\n");
    for (int d = 0; d < 12; ++d)
        for (int e = 0; e < 3; ++e) {
            std::string leaf = "wide/d" + std::to_string(d) + "/e" + std::to_string(e) + "/";
            grepWriteFile(dir, leaf + "f.txt", "needle " + std::to_string(d * 3 + e) + "\n");
            grepWriteFile(dir, leaf + "skip.txt", "needle\n");
        }
    auto wide1 = runGrep({ "--json", "--jobs", "1", "needle", dir });
    auto wide2 = runGrep({ "--json", "-j", "2", "needle", dir });
    auto wide8 = runGrep({ "--json", "--jobs=8", "needle", dir });
    auto wideText = runGrep({ "-j", "8", "needle", dir + "wide" });
    CHECK(wide1.out == wide2.out && wide1.out == wide8.out && wide1.out != json.out);
    CHECK(std::count(wideText.out.begin(), wideText.out.end(), '\n') == 36 && wideText.out.find("skip.txt") == std::string::npos);
    std::filesystem::remove_all(pathFromUtf8(dir + "wide"));

    // --no-ignore, --binary, --top, --count, --files, --max-per-file, --glob, --type
    auto noIgnore = parseJson(runGrep({ "--json", "--no-ignore", "needle", dir }).out);
    CHECK(noIgnore && noIgnore->get("total")->intOr() == 10 && noIgnore->get("skippedIgnored")->intOr() == 0 && !noIgnore->get("ignoreEnabled")->boolOr());
    auto binary = parseJson(runGrep({ "--json", "--binary", "needle", dir }).out);
    CHECK(binary && binary->get("total")->intOr() == 7 && binary->get("skippedBinary")->intOr() == 0);
    auto limited = runGrep({ "--json", "--top", "2", "needle", dir });
    auto limitedDoc = parseJson(limited.out);
    CHECK(limitedDoc && limitedDoc->get("total")->intOr() == 6 && limitedDoc->get("returned")->intOr() == 2 && limitedDoc->get("truncated")->boolOr() &&
          limitedDoc->get("matches")->arrVal.size() == 2);
    auto limitedPlain = runGrep({ "--top", "2", "needle", dir });
    CHECK(limitedPlain.code == 0 && limitedPlain.err.find("showing 2 of 6") != std::string::npos);
    auto counts = parseJson(runGrep({ "--json", "-c", "needle", dir }).out);
    CHECK(counts && counts->get("counts")->arrVal.size() == 4 && counts->get("counts")->arrVal[0].get("count")->intOr() == 2 &&
          counts->get("total")->intOr() == 6 && counts->get("returned")->intOr() == 4 && !counts->get("truncated")->boolOr());
    auto countsLimited = parseJson(runGrep({ "--json", "-c", "--top", "2", "needle", dir }).out);
    CHECK(countsLimited && countsLimited->get("counts")->arrVal.size() == 2 && countsLimited->get("total")->intOr() == 6 &&
          countsLimited->get("returned")->intOr() == 2 && countsLimited->get("truncated")->boolOr());
    auto countsLimitedText = runGrep({ "-c", "--top", "2", "needle", dir });
    CHECK(countsLimitedText.code == 0 && countsLimitedText.err.find("showing 2 of 4 files") != std::string::npos);
    auto files = parseJson(runGrep({ "--json", "-l", "needle", dir }).out);
    CHECK(files && files->get("files")->arrVal.size() == 4 && files->get("total")->intOr() == 4);
    CHECK(runGrep({ "-l", "needle", dir }).out == shown + "a.txt\n" + shown + "keep.log\n" + shown + "sub/c.txt\n" + shown + "sub/rootonly.txt\n");
    auto perFile = parseJson(runGrep({ "--json", "-m", "1", "needle", dir }).out);
    CHECK(perFile && perFile->get("total")->intOr() == 4);
    auto glob = parseJson(runGrep({ "--json", "--glob", "!*.log", "needle", dir }).out);
    CHECK(glob && glob->get("total")->intOr() == 5);
    // --glob obeys argument order (last matching rule wins) and supports dir-only globs.
    auto globReinclude = parseJson(runGrep({ "--json", "--glob", "!*.log", "--glob", "keep.log", "needle", dir }).out);
    CHECK(globReinclude && globReinclude->get("total")->intOr() == 1);
    auto globExclAfterIncl = parseJson(runGrep({ "--json", "--glob", "*.txt", "--glob", "!a.txt", "needle", dir }).out);
    auto globInclAfterExcl = parseJson(runGrep({ "--json", "--glob", "!a.txt", "--glob", "*.txt", "needle", dir }).out);
    CHECK(globExclAfterIncl && globExclAfterIncl->get("total")->intOr() == 3);
    CHECK(globInclAfterExcl && globInclAfterExcl->get("total")->intOr() == 5);
    auto globDirExclude = parseJson(runGrep({ "--json", "--glob", "!sub/", "needle", dir }).out);
    CHECK(globDirExclude && globDirExclude->get("total")->intOr() == 3);
    auto type = parseJson(runGrep({ "--json", "--type", "txt", "needle", dir }).out);
    CHECK(type && type->get("total")->intOr() == 5 && type->get("skippedFiltered")->intOr() == 4);
    CHECK(parseJson(runGrep({ "--json", "-v", "-c", "needle", dir + "a.txt" }).out)->get("total")->intOr() == 2);
    // -v --json omits "col" (no match span exists on an inverted line).
    auto invJson = parseJson(runGrep({ "--json", "-v", "needle", dir + "a.txt" }).out);
    CHECK(invJson && invJson->get("matches")->arrVal.size() == 2 && invJson->get("matches")->arrVal[0].get("col") == nullptr);
    // Searching a subdirectory with a trailing slash loads ancestor and local .gitignore once each.
    auto subTrailing = parseJson(runGrep({ "--json", "needle", dir + "sub/" }).out);
    CHECK(subTrailing && subTrailing->get("total")->intOr() == 3 && subTrailing->get("ignoreFilesUsed")->intOr() == 2);
    // Multi-file --top with -A preserves after-context on the boundary file even when the next line
    // also matches.
    auto multiAfter = runGrep({ "-A1", "--top", "4", "needle", dir + "a.txt", dir + "keep.log", dir + "sub/c.txt" });
    CHECK(multiAfter.out.find("sub/c.txt:1:needle one\n" + shown + "sub/c.txt-2-needle two\n") != std::string::npos);

    // Plain output and context
    std::string a = shown + "a.txt";
    CHECK(runGrep({ "-C1", "needle", dir + "a.txt" }).out == a + "-1-alpha\n" + a + ":2:beta needle\n" + a + "-3-gamma\n" + a + ":4:needle again\n");
    grepWriteFile(dir, "d.txt", "needle\nx\nx\nx\nneedle\n");
    std::string d = shown + "d.txt";
    CHECK(runGrep({ "-C1", "needle", dir + "d.txt" }).out == d + ":1:needle\n" + d + "-2-x\n--\n" + d + "-4-x\n" + d + ":5:needle\n");
    CHECK(runGrep({ "needle", dir + "d.txt" }).out == d + ":1:needle\n" + d + ":5:needle\n");
    grepWriteFile(dir, "crlf.txt", "needle\r\nother\r\n");
    CHECK(runGrep({ "needle$", dir + "crlf.txt" }).out == shown + "crlf.txt:1:needle\n");

    std::error_code ec;
    std::filesystem::remove_all(pathFromUtf8(dir), ec);
    removeAll(dir);
}

void grepStdinAndArguments()
{
    CHECK(runGrep({ "needle" }, "a needle\nb\n").out == "(stdin):1:a needle\n");
    CHECK(runGrep({ "needle", "-" }, "a needle\nb\n").code == 0);
    CHECK(runGrep({ "-v", "a" }, "a\nb\n").out == "(stdin):2:b\n");
    CHECK(runGrep({ "-F", "-i", "A.C" }, "a.c\nabc\n").out == "(stdin):1:a.c\n");
    CHECK(runGrep({ "-iw", "the" }, "The end\nother\n").out == "(stdin):1:The end\n");
    CHECK(runGrep({ "-e", "-x" }, "a -x\n").out == "(stdin):1:a -x\n");
    CHECK(runGrep({ "--", "-x" }, "a -x\n").code == 0);
    CHECK(runGrep({ "-A1", "a" }, "a\nb\nc\n").out == "(stdin):1:a\n(stdin)-2-b\n");
    // -A with --top keeps after-context even when the immediately following line also matches.
    CHECK(runGrep({ "-A1", "--top", "1", "a" }, "a1\na2\nb\n").out == "(stdin):1:a1\n(stdin)-2-a2\n");
    // --json sanitizes invalid UTF-8 bytes in file content to U+FFFD so output is valid UTF-8 JSON.
    auto badUtf8Line = runGrep({ "--json", "caf" }, "caf\xE9\n");
    CHECK(badUtf8Line.code == 0 && validateUtf8(badUtf8Line.out));
    auto badUtf8Doc = parseJson(badUtf8Line.out);
    CHECK(badUtf8Doc && badUtf8Doc->get("matches")->arrVal[0].get("text")->strVal == "caf\xEF\xBF\xBD");
    // Invalid UTF-8 pattern is rejected with exit 2.
    auto badUtf8Pat = runGrep({ "\xFF" }, "a\n");
    CHECK(badUtf8Pat.code == 2 && badUtf8Pat.err.find("UTF-8") != std::string::npos);
    CHECK(runGrep({ "zzz" }, "a\n").code == 1 && runGrep({ "zzz" }, "a\n").out.empty());

    auto binary = runGrep({ "needle" }, std::string("a\0needle", 8));
    CHECK(binary.code == 1 && binary.err.find("binary") != std::string::npos);
    CHECK(runGrep({ "--binary", "needle" }, std::string("a\0needle", 8)).code == 0);

    auto tty = runGrep({ "x" }, "", true);
    CHECK(tty.code == 2 && tty.out.empty() && tty.err.find("terminal") != std::string::npos);
    auto help = runGrep({ "--help" });
    CHECK(help.code == 0 && help.err.empty() && help.out.find("usage: forge grep") != std::string::npos);
    CHECK(runGrep({ "-h" }).code == 0);

    // Every bad argument is a named error on stderr, exit 2, nothing on stdout
    for (std::initializer_list<std::string_view> bad : { std::initializer_list<std::string_view>{}, { "--bogus", "x" }, { "-z", "x" }, { "--top", "x", "p" }, { "--top" }, { "--jobs", "0", "p" }, { "-m", "0", "p" }, { "--files", "--count", "p" }, { "--type", "nope", "p" }, { "(a)\\1" }, { "p", "no-such-path-for-forge-grep" }, { "--json=1", "p" } }) {
        auto r = runGrep(bad, "x\n");
        CHECK(r.code == 2 && r.out.empty() && r.err.find("forge grep:") == 0);
    }
}

// The spans find reports for pattern in line from offset from (empty when nothing matches).
std::vector<std::size_t> grepSpans(std::string_view pattern, std::string_view line, std::size_t from = 0, GrepPatternOptions options = {})
{
    options.captures = true;
    auto matcher = compileGrepPattern(pattern, options);
    CHECK(matcher.has_value());
    std::vector<std::size_t> spans;
    if (!matcher || !matcher->find(line, from, spans))
        return {};
    return spans;
}

void grepCaptureSpans()
{
    const std::size_t no = std::string_view::npos;
    using Spans = std::vector<std::size_t>;
    // Groups number by their '(' from the left; (?:..) does not count; an unused group is unset
    CHECK((grepSpans("(\\w+)=(\\d+)", "x key=42;") == Spans{ 2, 8, 2, 5, 6, 8 }));
    CHECK((grepSpans("a(?:b)(c)", "abc") == Spans{ 0, 3, 2, 3 }));
    CHECK((grepSpans("((a)b)", "ab") == Spans{ 0, 2, 0, 2, 0, 1 }));
    CHECK((grepSpans("(a)|(b)", "b") == Spans{ 0, 1, no, no, 0, 1 }));
    CHECK((grepSpans("(\\d)+", "x123") == Spans{ 1, 4, 3, 4 }));
    // Leftmost-first: the earlier alternative wins, greedy takes most, lazy least
    CHECK((grepSpans("(a|ab)(c|bcd)", "abcd") == Spans{ 0, 4, 0, 1, 1, 4 }));
    CHECK((grepSpans("a.*b", "a1b2b") == Spans{ 0, 5 }) && (grepSpans("a.*?b", "a1b2b") == Spans{ 0, 3 }));
    CHECK((grepSpans("a{1,3}?", "aaa") == Spans{ 0, 1 }) && (grepSpans("a{1,3}", "aaa") == Spans{ 0, 3 }));
    CHECK((grepSpans("x*", "abc", 1) == Spans{ 1, 1 }) && grepSpans("zz", "abc").empty());
    // From an offset, anchors and \b still see the whole line
    CHECK(grepSpans("^a", "aa", 1).empty() && (grepSpans("\\bb", "ab b", 1) == Spans{ 3, 4 }));
    // -i, -w and -F
    GrepPatternOptions folded;
    folded.ignoreCase = true;
    CHECK((grepSpans("(É)", "café", 0, folded) == Spans{ 3, 5, 3, 5 }));
    GrepPatternOptions word;
    word.wholeWord = true;
    CHECK((grepSpans("foo", "foobar foo", 0, word) == Spans{ 7, 10 }));
    GrepPatternOptions fixed;
    fixed.fixed = true;
    CHECK((grepSpans("(a)", "x(a)", 0, fixed) == Spans{ 1, 4 }));
    GrepPatternOptions captures;
    captures.captures = true;
    CHECK(compileGrepPattern("(a)(?:b)(c)", captures)->groupCount() == 2 && compileGrepPattern("(a)(c)", {})->groupCount() == 0);

    // find's start agrees with the leftmost column matchLine reports on every line of a
    // deterministic sweep
    std::uint32_t state = 777;
    auto next = [&] {
        state = state * 1664525u + 1013904223u;
        return state >> 16;
    };
    int disagreements = 0;
    for (std::string_view pattern : { "a+b", "(a|b)*c", "a?b?c", "[ab]{2,3}", "\\bab", "(a|ab)(c|bcd)", "a.*?b", "b+$", "^a*", "(ab|a)(bc)?" }) {
        GrepPatternOptions plain;
        GrepPatternOptions withCaptures;
        withCaptures.captures = true;
        auto search = compileGrepPattern(pattern, plain);
        auto capture = compileGrepPattern(pattern, withCaptures);
        for (int trial = 0; trial < 300; ++trial) {
            std::string line(next() % 12, 'a');
            for (char& c : line)
                c = "abcd "[next() % 5];
            std::size_t column = 0;
            bool matched = search->matchLine(line, &column);
            std::vector<std::size_t> spans;
            bool found = capture->find(line, 0, spans);
            if (matched != found || (found && spans[0] != column))
                ++disagreements;
        }
    }
    CHECK(disagreements == 0);
}

// grepReplaceBuffer for pattern and template on bytes; configure adjusts the spec and the pattern
// options.
GrepReplaceResult grepReplace(std::string_view pattern, std::string_view replacement, std::string_view bytes,
                              const std::function<void(GrepReplaceSpec&)>& configure = {}, GrepPatternOptions options = {})
{
    options.captures = true;
    auto matcher = compileGrepPattern(pattern, options);
    CHECK(matcher.has_value());
    if (!matcher)
        return {};
    auto parsed = parseGrepReplaceTemplate(replacement, options.fixed, matcher->groupCount());
    CHECK(parsed.has_value());
    if (!parsed)
        return {};
    GrepReplaceSpec spec;
    spec.matcher = &*matcher;
    spec.replacement = *parsed;
    if (configure)
        configure(spec);
    return grepReplaceBuffer(bytes, spec);
}

// The buffer after the replacement, or "(unchanged)" when nothing was replaced.
std::string grepReplaced(std::string_view pattern, std::string_view replacement, std::string_view bytes,
                         const std::function<void(GrepReplaceSpec&)>& configure = {}, GrepPatternOptions options = {})
{
    GrepReplaceResult r = grepReplace(pattern, replacement, bytes, configure, options);
    return r.replacements == 0 ? std::string("(unchanged)") : r.text;
}

void grepReplaceTemplatesAndBuffers()
{
    // Group references, $0, $$, ${N} next to a digit
    CHECK(grepReplaced("(\\w+)\\.size\\(\\)", "std::size($1)", "a.size() + b.size()\nnone\n") == "std::size(a) + std::size(b)\nnone\n");
    CHECK(grepReplace("(\\w+)\\.size\\(\\)", "std::size($1)", "a.size() + b.size()\nnone\n").replacements == 2);
    CHECK(grepReplaced("(\\w)(\\w)", "$2$1", "ab cd\n") == "ba dc\n");
    CHECK(grepReplaced("(x)", "${1}0 $0 $$1", "x\n") == "x0 x $1\n");
    CHECK(grepReplaced("(a)|(b)", "[$1$2]", "ab\n") == "[a][b]\n");
    // -F: the pattern and the template are both literal
    GrepPatternOptions fixed;
    fixed.fixed = true;
    CHECK(grepReplaced("a.b", "$1$$", "x a.b axb\n", {}, fixed) == "x $1$$ axb\n");
    // Bad templates are named errors
    for (std::string_view bad : { "$", "a$", "$x", "${1", "${}", "${x}" }) {
        auto r = parseGrepReplaceTemplate(bad, false, 2);
        CHECK(!r && r.error().find("'$'") != std::string::npos);
    }
    auto missing = parseGrepReplaceTemplate("$3", false, 2);
    CHECK(!missing && missing.error() == "--replace: $3 refers to group 3, but the pattern has 2 capture groups");
    CHECK(!parseGrepReplaceTemplate("${2}", false, 1) && parseGrepReplaceTemplate("${1}", false, 1));
    CHECK(!parseGrepReplaceTemplate("a\nb", false, 0) && !parseGrepReplaceTemplate("a\rb", true, 0) && !parseGrepReplaceTemplate("\xFF", true, 0));

    // A byte-order mark is not part of line 1 and is kept; CRLF, LF, mixed endings and a missing
    // last LF stay
    CHECK(grepReplaced("^foo", "baz", "\xEF\xBB\xBF"
                                      "foo\r\nfoo x\r\nlast foo") == "\xEF\xBB\xBF"
                                                                     "baz\r\nbaz x\r\nlast foo");
    CHECK(grepReplaced("foo$", "bar", "a foo\r\nb foo\nc foo") == "a bar\r\nb bar\nc bar");
    CHECK(grepReplaced("a", "b", "a1\r\na2\na3\r\n\r\na4") == "b1\r\nb2\nb3\r\n\r\nb4");
    CHECK(grepReplaced("é", "e", "\xEF\xBB\xBF"
                                 "café\r\n") == "\xEF\xBB\xBF"
                                                "cafe\r\n");
    CHECK(grepReplaced("zz", "y", "\xEF\xBB\xBF"
                                  "a\r\n") == "(unchanged)");

    // Matches do not overlap; an empty match where the last one ended is skipped
    CHECK(grepReplaced("aa", "b", "aaa\n") == "ba\n");
    CHECK(grepReplaced("x*", "-", "abc") == "-a-b-c-");
    CHECK(grepReplaced("a*", "-", "baaac") == "-b-c-");
    CHECK(grepReplaced("$", ";", "a\r\nb\n") == "a;\r\nb;\n");

    // Line guards: every --when must match, any --unless excludes
    std::string guarded = "x keep\nx\nx keep skip\nx keep too\n";
    CHECK(grepReplaced("x", "y", guarded, [&](GrepReplaceSpec& s) {
              s.whenLine.push_back(*compileGrepPattern("keep", {}));
              s.unlessLine.push_back(*compileGrepPattern("skip", {}));
          }) == "y keep\nx\nx keep skip\ny keep too\n");
    CHECK(grepReplaced("x", "y", guarded, [&](GrepReplaceSpec& s) {
              s.whenLine.push_back(*compileGrepPattern("keep", {}));
              s.whenLine.push_back(*compileGrepPattern("too", {}));
          }) == "x keep\nx\nx keep skip\ny keep too\n");
    // File guards look at every line of the buffer
    CHECK(grepReplaced("x", "y", guarded, [&](GrepReplaceSpec& s) { s.whenFile.push_back(*compileGrepPattern("^#include", {})); }) == "(unchanged)");
    CHECK(grepReplaced("x", "y", "#include <a>\nx\n", [&](GrepReplaceSpec& s) { s.whenFile.push_back(*compileGrepPattern("^#include", {})); }) ==
          "#include <a>\ny\n");
    CHECK(grepReplaced("x", "y", guarded, [&](GrepReplaceSpec& s) { s.unlessFile.push_back(*compileGrepPattern("skip", {})); }) == "(unchanged)");
    // Line ranges are 1-based and inclusive, counted with the byte-order mark ignored
    CHECK(grepReplaced("x", "y", "\xEF\xBB\xBFx\nx\nx\nx\n", [](GrepReplaceSpec& s) {
              s.firstLine = 2;
              s.lastLine = 3;
          }) == "\xEF\xBB\xBFx\ny\ny\nx\n");
    CHECK(grepReplaced("x", "y", "x\nx\n", [](GrepReplaceSpec& s) { s.firstLine = 3; }) == "(unchanged)");
}

// A text of the lines 1 to 20, each replaced by changes[line] where given.
std::string grepNumberedLines(const std::map<int, std::string>& changes = {})
{
    std::string text;
    for (int i = 1; i <= 20; ++i)
        text += (changes.count(i) ? changes.at(i) : std::to_string(i)) + "\n";
    return text;
}

// unifiedDiff against goldens produced by git diff --no-index -c core.autocrlf=false (git 2.x,
// 2026-12-03).
void grepUnifiedDiffMatchesGitGoldens()
{
    std::string head = "--- a/old\n+++ b/new\n";
    auto diff = [](std::string_view oldText, std::string_view newText) { return unifiedDiff("a/old", "b/new", oldText, newText); };
    // Two changes with 7 unchanged lines between them: two hunks
    CHECK(diff(grepNumberedLines(), grepNumberedLines({ { 3, "three" }, { 11, "eleven" } })) ==
          head + "@@ -1,6 +1,6 @@\n 1\n 2\n-3\n+three\n 4\n 5\n 6\n@@ -8,7 +8,7 @@\n 8\n 9\n 10\n-11\n+eleven\n 12\n 13\n 14\n");
    // 6 unchanged lines between: one hunk; then a separate hunk near the end
    CHECK(diff(grepNumberedLines(), grepNumberedLines({ { 3, "three" }, { 10, "ten" }, { 19, "eighteen" } })) ==
          head + "@@ -1,13 +1,13 @@\n 1\n 2\n-3\n+three\n 4\n 5\n 6\n 7\n 8\n 9\n-10\n+ten\n 11\n 12\n 13\n" +
              "@@ -16,5 +16,5 @@\n 16\n 17\n 18\n-19\n+eighteen\n 20\n");
    // A CR is part of its line; a last line without LF is marked
    CHECK(diff("a\r\nb\r\nc", "a\r\nB\nc\n") == head + "@@ -1,3 +1,3 @@\n a\r\n-b\r\n-c\n\\ No newline at end of file\n+B\n+c\n");
    CHECK(diff("a\nb\n", "a\nb") == head + "@@ -1,2 +1,2 @@\n a\n-b\n+b\n\\ No newline at end of file\n");
    // Empty sides and single lines
    CHECK(diff("", "x\ny\n") == head + "@@ -0,0 +1,2 @@\n+x\n+y\n");
    CHECK(diff("x\ny\n", "") == head + "@@ -1,2 +0,0 @@\n-x\n-y\n");
    CHECK(diff("a\n", "b\n") == head + "@@ -1 +1 @@\n-a\n+b\n");
    CHECK(diff("same\n", "same\n").empty());
}

void grepReplaceRefusesAFileChangedSinceRead()
{
    std::string dir = makeTempDir();
    std::string path = dir + "f.txt";
    grepWriteFile(dir, "f.txt", "old\n");
    auto read = readFile(path);
    CHECK(read && *read == "old\n");
    grepWriteFile(dir, "f.txt", "edited elsewhere\n");
    auto stale = replaceFileContentsIfUnchanged(path, *read, "new\n");
    CHECK(!stale && stale.error().find("changed on disk") != std::string::npos);
    CHECK(readFile(path).value_or("") == "edited elsewhere\n");
    CHECK(replaceFileContentsIfUnchanged(path, "edited elsewhere\n", "new\n") && readFile(path).value_or("") == "new\n");
    removeAll(dir);
}

void grepReplaceCommand()
{
    std::string dir = makeTempDir();
    std::string shown = dir;
    for (char& c : shown)
        if (c == '\\')
            c = '/';
    const std::string bomCrlf = "\xEF\xBB\xBF"
                                "int foo;\r\nfoo();\r\n";
    grepWriteFile(dir, "a.txt", "one foo\ntwo\nthree foo\n");
    grepWriteFile(dir, "sub/b.cpp", bomCrlf);
    grepWriteFile(dir, "c.txt", "nothing\n");
    grepWriteFile(dir, "bin.dat", std::string_view("x\0y\n", 4));
    auto content = [&](std::string_view name) { return readFile(dir + std::string(name)).value_or("(unreadable)"); };

    // The preview is a unified diff and writes nothing
    std::string expected = "--- a/" + shown + "a.txt\n+++ b/" + shown + "a.txt\n@@ -1,3 +1,3 @@\n-one foo\n+one bar\n two\n-three foo\n+three bar\n" +
                           "--- a/" + shown + "sub/b.cpp\n+++ b/" + shown + "sub/b.cpp\n@@ -1,2 +1,2 @@\n" +
                           "-\xEF\xBB\xBFint foo;\r\n-foo();\r\n+\xEF\xBB\xBFint bar;\r\n+bar();\r\n";
    auto preview = runGrep({ "--replace", "bar", "foo", dir });
    CHECK(preview.code == 0 && preview.out == expected && preview.err.find("4 replacements in 2 files (preview") != std::string::npos);
    CHECK(content("a.txt") == "one foo\ntwo\nthree foo\n" && content("sub/b.cpp") == bomCrlf);
    CHECK(runGrep({ "--replace", "bar", "--jobs", "1", "foo", dir }).out == runGrep({ "--replace", "bar", "-j", "4", "foo", dir }).out);
    auto json = parseJson(runGrep({ "--json", "--replace", "bar", "foo", dir }).out);
    CHECK(json && !json->get("applied")->boolOr() && json->get("filesScanned")->intOr() == 3 && json->get("filesChanged")->intOr() == 2 &&
          json->get("replacements")->intOr() == 4 && json->get("skippedBinary")->intOr() == 1 && json->get("skipped")->arrVal.empty());
    if (json && json->get("files")->arrVal.size() == 2)
        CHECK(json->get("files")->arrVal[0].get("path")->strVal == shown + "a.txt" && json->get("files")->arrVal[0].get("replacements")->intOr() == 2);

    // Guards through the command line
    auto guarded = runGrep({ "--replace", "bar", "--unless", "three", "--lines", "1:2", "foo", dir + "a.txt" });
    CHECK(guarded.code == 0 && guarded.out.find("+one bar\n") != std::string::npos && guarded.out.find("three bar") == std::string::npos);
    CHECK(runGrep({ "--replace", "bar", "--when-file", "int", "foo", dir }).out.find("a.txt") == std::string::npos);

    // --apply writes, keeping the byte-order mark and CRLF; a second run has nothing to do
    auto applied = runGrep({ "--replace", "bar", "--apply", "foo", dir });
    CHECK(applied.code == 0 && applied.out.empty() && applied.err.find("4 replacements written in 2 files") != std::string::npos);
    CHECK(content("a.txt") == "one bar\ntwo\nthree bar\n" &&
          content("sub/b.cpp") == "\xEF\xBB\xBF"
                                  "int bar;\r\nbar();\r\n");
    CHECK(content("bin.dat") == std::string("x\0y\n", 4));
    auto again = runGrep({ "--replace", "bar", "--apply", "foo", dir });
    CHECK(again.code == 1 && again.out.empty());

    // A binary or invalid UTF-8 file that would change is refused by name, and then nothing is
    // written
    grepWriteFile(dir, "bin2.dat", std::string_view("bar\0\n", 5));
    grepWriteFile(dir, "latin1.txt", "bar caf\xE9\n");
    auto refused = runGrep({ "--json", "--replace", "baz", "--apply", "bar", dir });
    auto refusedDoc = parseJson(refused.out);
    CHECK(refused.code == 2 && refusedDoc && !refusedDoc->get("applied")->boolOr() && refusedDoc->get("skipped")->arrVal.size() == 2);
    if (refusedDoc && refusedDoc->get("skipped")->arrVal.size() == 2) {
        CHECK(refusedDoc->get("skipped")->arrVal[0].get("path")->strVal == shown + "bin2.dat" &&
              refusedDoc->get("skipped")->arrVal[0].get("reason")->strVal.find("binary") != std::string::npos);
        CHECK(refusedDoc->get("skipped")->arrVal[1].get("reason")->strVal.find("UTF-8") != std::string::npos);
    }
    CHECK(content("a.txt") == "one bar\ntwo\nthree bar\n" && content("latin1.txt") == "bar caf\xE9\n");
    auto refusedText = runGrep({ "--replace", "baz", "bar", dir });
    CHECK(refusedText.code == 2 && refusedText.err.find(shown + "bin2.dat: binary") != std::string::npos);

    // Bad combinations are named errors, exit 2, nothing on stdout
    for (const std::vector<std::string_view>& bad : std::vector<std::vector<std::string_view>>{ { "--apply", "x", "p" }, { "--when", "y", "x", "p" }, { "--lines", "1:2", "x", "p" }, { "--replace", "y", "-v", "x", "p" }, { "--replace", "y", "-c", "x", "p" }, { "--replace", "y", "-C", "2", "x", "p" }, { "--replace", "y", "x" }, { "--replace", "y", "x", "-" }, { "--replace", "y", "--lines", "3:1", "x", "p" }, { "--replace", "y", "--lines", "0:1", "x", "p" }, { "--replace", "y", "--lines", "a", "x", "p" } }) {
        auto r = runGrep(bad, "x\n");
        CHECK(r.code == 2 && r.out.empty() && r.err.find("forge grep:") == 0);
    }
    auto noGroup = runGrep({ "--replace", "$2", "(o)", dir + "a.txt" });
    CHECK(noGroup.code == 2 && noGroup.err.find("refers to group 2, but the pattern has 1 capture group") != std::string::npos);
    auto badGuard = runGrep({ "--replace", "y", "--when", "(", "o", dir + "a.txt" });
    CHECK(badGuard.code == 2 && badGuard.err.find("invalid pattern") != std::string::npos);
    removeAll(dir);
}

#ifdef _WIN32
void grepRealStdinIsBinaryAndNulIsEmptyInput()
{
    const std::string executable = testExecutablePath();
    const std::string forge = executable.substr(0, executable.find_last_of("/\\") + 1) + "forge.exe";
    auto piped = runProcess(forge, std::vector<std::string>{ "grep", "b" }, "a\r\nb\r\n");
    CHECK(piped.has_value() && piped->exitCode == 0 && piped->out == "(stdin):2:b\n");
    auto empty = runProcess("C:\\Windows\\System32\\cmd.exe", std::vector<std::string>{ "/c", forge + " grep x <nul" }, "");
    CHECK(empty.has_value() && empty->exitCode == 1 && empty->out.empty() && empty->err.empty());
    // Searching "./" never emits a spurious leading "/".
    std::string dir = makeTempDir();
    std::string root = dir.substr(0, dir.size() - 1);
    grepWriteFile(dir, "top.txt", "needle\n");
    {
        auto prevCwd = std::filesystem::current_path();
        std::filesystem::current_path(pathFromUtf8(root));
        auto relDotSlash = runGrep({ "needle", "./" });
        std::filesystem::current_path(prevCwd);
        CHECK(relDotSlash.code == 0 && relDotSlash.out == "top.txt:1:needle\n");
    }
    // Deep path past MAX_PATH (>260 chars) is walked and matched via \\?\.
    std::wstring longDir = L"\\\\?\\" + utf8ToUtf16(root);
    for (int i = 0; i < 5; ++i) {
        longDir += L"\\" + std::wstring(60, L'G');
        CHECK(CreateDirectoryW(longDir.c_str(), nullptr) != 0);
    }
    HANDLE longFile = CreateFileW((longDir + L"\\deep.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(longFile != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    WriteFile(longFile, "deep needle\n", 12, &written, nullptr);
    CloseHandle(longFile);
    auto longSearch = runGrep({ "deep needle", root });
    CHECK(longSearch.code == 0 && longSearch.out.find("/deep.txt:1:deep needle\n") != std::string::npos);
    std::error_code ignored;
    std::filesystem::remove_all(std::filesystem::path(L"\\\\?\\" + utf8ToUtf16(root) + L"\\" + std::wstring(60, L'G')), ignored);
    removeAll(dir);
}
#endif
} // namespace

int runGrepTests()
{
    int before = checks, failedBefore = failures;
#ifdef _WIN32
    grepRealStdinIsBinaryAndNulIsEmptyInput();
#endif
    grepRegexSyntaxAndSemantics();
    grepLiteralFinderSimdEqualsScalar();
    grepBufferSearch();
    grepIgnoreRules();
    grepCommandOnATree();
    grepStdinAndArguments();
    grepCaptureSpans();
    grepReplaceTemplatesAndBuffers();
    grepUnifiedDiffMatchesGitGoldens();
    grepReplaceRefusesAFileChangedSinceRead();
    grepReplaceCommand();
    std::fprintf(stderr, "grep: %d checks, %d failures\n", checks - before, failures - failedBefore);
    return failures == failedBefore ? 0 : 1;
}
