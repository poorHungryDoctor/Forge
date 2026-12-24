// Tests of format.cpp, run by tests.cpp.
#include "tests.h"

// --- Source decoding: byte-order mark, line endings, UTF-8 (design "Per file" steps 1 and 3;
// "Style", text encoding). ---

namespace {
// A one-byte string holding value, for building UTF-8 fixtures byte by byte: a hex escape in a
// string literal is greedy and would swallow a following hex digit ('a'-'f', '0'-'9'), so invalid
// sequences are built this way rather than as escapes in one literal.
std::string byte(int value)
{
    return std::string(1, static_cast<char>(value));
}

// Checks that decodeSource(bytes) succeeds with exactly the given text, line endings and BOM flag.
void checkDecode(std::string_view bytes, std::string_view text, LineEndings lineEndings, bool bom, int line)
{
    auto result = decodeSource(bytes);
    check(result.has_value(), "decodeSource succeeded", __FILE__, line);
    if (!result)
        return;
    check(result->text == text, "decoded text", __FILE__, line);
    check(result->lineEndings == lineEndings, "decoded line endings", __FILE__, line);
    check(result->byteOrderMark == bom, "decoded byte-order mark", __FILE__, line);
}

#define CHECK_DECODE(bytes, text, lineEndings, bom) checkDecode(bytes, text, lineEndings, bom, __LINE__)

// Checks that encodeSource(decodeSource(bytes)) reproduces bytes exactly (design "Per file" step
// 3).
void checkRoundTrip(std::string_view bytes, int line)
{
    auto decoded = decodeSource(bytes);
    check(decoded.has_value(), "decodeSource succeeded", __FILE__, line);
    if (!decoded)
        return;
    std::string encoded = encodeSource(decoded->text, decoded->lineEndings, decoded->byteOrderMark);
    check(encoded == std::string(bytes), "round trip", __FILE__, line);
}

#define CHECK_ROUND_TRIP(bytes) checkRoundTrip(bytes, __LINE__)

// Checks that decodeSource(bytes) reports the named error.
void checkRejected(std::string_view bytes, std::string_view error, int line)
{
    auto result = decodeSource(bytes);
    check(!result.has_value(), "decodeSource rejected invalid UTF-8", __FILE__, line);
    if (!result)
        check(result.error() == error, "error text", __FILE__, line);
}

#define CHECK_REJECTED(bytes, error) checkRejected(bytes, error, __LINE__)
} // namespace

void lfRoundTrips()
{
    CHECK_DECODE("a\nb\n", "a\nb\n", LineEndings::lf, false);
    CHECK_ROUND_TRIP("a\nb\n");
}

void crlfDecodesToLfAndRoundTrips()
{
    CHECK_DECODE("a\r\nb\r\n", "a\nb\n", LineEndings::crlf, false);
    CHECK_ROUND_TRIP("a\r\nb\r\n");
}

void mixedDecodesToLfAndIsWrittenAsLf()
{
    std::string_view bytes = "a\r\nb\nc\r\n";
    CHECK_DECODE(bytes, "a\nb\nc\n", LineEndings::mixed, false);
    auto decoded = decodeSource(bytes);
    CHECK(decoded.has_value());
    if (decoded)
        CHECK(encodeSource(decoded->text, decoded->lineEndings, decoded->byteOrderMark) == "a\nb\nc\n");
}

// A lone CR (not followed by LF) is ordinary text, never a line ending.
void loneCrSurvivesBothWays()
{
    CHECK_DECODE("a\rb\n", "a\rb\n", LineEndings::lf, false);
    CHECK_ROUND_TRIP("a\rb\n");
}

// \r\r\n decodes to \r\n: a lone CR, then the CRLF line ending.
void crCrLfDecodesToLoneCrThenLf()
{
    CHECK_DECODE("\r\r\n", "\r\n", LineEndings::crlf, false);
    CHECK_ROUND_TRIP("\r\r\n");
}

void bomRemovedThenRestored()
{
    std::string bytes = "\xEF\xBB\xBF"
                        "a\nb\n";
    CHECK_DECODE(bytes, "a\nb\n", LineEndings::lf, true);
    CHECK_ROUND_TRIP(bytes);
}

// A byte-order mark that is not the file's first three bytes is ordinary text;
// EF BB BF is itself valid UTF-8 (U+FEFF), so it is kept, not rejected.
void bomNotAtStartIsOrdinaryText()
{
    std::string bytes = "a"
                        "\xEF\xBB\xBF"
                        "\n";
    CHECK_DECODE(bytes, bytes, LineEndings::lf, false);
    CHECK_ROUND_TRIP(bytes);
}

// Each UTF-8 rejection once. The exact error text (line and byte) is checked on this one, the
// simplest case, and by name only on the rest.
void continuationByteWhereLeadExpectedGivesLineAndByte()
{
    std::string bytes = "first line\nsecond " + byte(0x80) + "third";
    CHECK_REJECTED(bytes, "not valid UTF-8 at line 2, byte 8");
}

// Each lead byte is followed by valid continuation bytes, so only the lead-byte rule can reject it:
// C0 and C1 start only overlong 2-byte forms, and F5-FF would start code points above U+10FFFF.
void invalidLeadBytesAreRejected()
{
    CHECK(!decodeSource("a" + byte(0xC0) + byte(0x80)).has_value());
    CHECK(!decodeSource("a" + byte(0xC1) + byte(0xBF)).has_value());
    CHECK(!decodeSource("a" + byte(0xF5) + byte(0x80) + byte(0x80) + byte(0x80)).has_value());
    CHECK(!decodeSource("a" + byte(0xFF) + byte(0x80) + byte(0x80) + byte(0x80)).has_value());
}

void sequenceCutShortByNonContinuationByteIsRejected()
{
    std::string bytes = "a" + byte(0xE2) + "b";
    auto result = decodeSource(bytes);
    CHECK(!result.has_value());
}

void sequenceCutShortByEndIsRejected()
{
    std::string bytes = "a" + byte(0xE2);
    auto result = decodeSource(bytes);
    CHECK(!result.has_value());
}

// E0 80 80 is a 3-byte form of U+0000 and F0 8F BF BF a 4-byte form of U+FFFF; both are overlong.
void overlongEncodingsAreRejected()
{
    CHECK(!decodeSource("a" + byte(0xE0) + byte(0x80) + byte(0x80)).has_value());
    CHECK(!decodeSource("a" + byte(0xF0) + byte(0x8F) + byte(0xBF) + byte(0xBF)).has_value());
}

void surrogateIsRejected()
{
    std::string bytes = "a" + byte(0xED) + byte(0xA0) + byte(0x80);
    auto result = decodeSource(bytes);
    CHECK(!result.has_value());
}

void aboveMaxCodePointIsRejected()
{
    std::string bytes = "a" + byte(0xF4) + byte(0x90) + byte(0x80) + byte(0x80);
    auto result = decodeSource(bytes);
    CHECK(!result.has_value());
}

// Valid multi-byte text: a 2-byte (section sign), two 3-byte (em dash, rightward arrow) and a
// 4-byte (U+1F600) code point.
void validMultiByteTextIsAccepted()
{
    std::string bytes = "a " + byte(0xC2) + byte(0xA7) + " " + byte(0xE2) + byte(0x80) + byte(0x94) + " " +
                        byte(0xE2) + byte(0x86) + byte(0x92) + " " + byte(0xF0) + byte(0x9F) + byte(0x98) +
                        byte(0x80) + "\n";
    CHECK_ROUND_TRIP(bytes);
}

void emptyInputDecodesToEmptyLf()
{
    CHECK_DECODE("", "", LineEndings::lf, false);
    CHECK_ROUND_TRIP("");
}

// --- changedLines: Myers' line diff (design "Changed-lines mode", "Linear-space diff"). ---

void identicalTextsHaveNoChangedLines()
{
    CHECK(changedLines("a\nb\nc\n", "a\nb\nc\n").empty());
}

void emptyBaseAgainstTrailingNewlineGivesOneRangeCoveringEveryLine()
{
    auto ranges = changedLines("", "a\nb\n");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 1 && ranges[0].last == 2));
}

void emptyBaseAgainstNoTrailingNewlineGivesOneRangeCoveringEveryLine()
{
    auto ranges = changedLines("", "a\nb");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 1 && ranges[0].last == 2));
}

void bothEmptyHaveNoChangedLines()
{
    CHECK(changedLines("", "").empty());
}

void finalNewlineAddedOrRemovedChangesNoLine()
{
    CHECK(changedLines("a\nb\n", "a\nb").empty());
    CHECK(changedLines("a\nb", "a\nb\n").empty());
}

void insertionGivesARangeOnlyOnTheInsertedLine()
{
    auto ranges = changedLines("a\nc\n", "a\nb\nc\n");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 2 && ranges[0].last == 2));
}

void deletionOnlyGivesNoRange()
{
    CHECK(changedLines("a\nb\nc\n", "a\nc\n").empty());
}

void replacementGivesARangeOnTheReplacedLine()
{
    auto ranges = changedLines("a\nX\nc\n", "a\nY\nc\n");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 2 && ranges[0].last == 2));
}

void twoSeparatedHunksGiveTwoRanges()
{
    auto ranges = changedLines("a\nb\nc\nd\ne\n", "a\nX\nc\nY\ne\n");
    CHECK(ranges.size() == 2);
    if (ranges.size() == 2) {
        CHECK((ranges[0].first == 2 && ranges[0].last == 2));
        CHECK((ranges[1].first == 4 && ranges[1].last == 4));
    }
}

// A 2-line deletion and a 3-line insertion at the same spot: distinct from a 1-for-1 replacement,
// this exercises that current's unmatched lines still coalesce into one range even when base and
// current's edited spans have different lengths.
void unequalInsertionAndDeletionAtTheSameSpotGiveOneRange()
{
    auto ranges = changedLines("a\nb\nc\nd\n", "a\nX\nY\nZ\nd\n");
    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 2 && ranges[0].last == 4));
}

// Property test (design "Tests" property 7, extended to changed-lines mode): checked against an
// O(N*M) dynamic-programming LCS reference on random inputs. seed: stated so a failure reproduces.
void changedLinesMatchesADynamicProgrammingLcsReferenceOnRandomInputs()
{
    constexpr unsigned seed = 20260910u;
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> lengthDist(0, 30);
    std::uniform_int_distribution<int> textDist(0, 2);
    constexpr std::string_view texts[] = { "alpha", "beta", "gamma" }; // only 3 values over <=30 lines: many ties

    for (int trial = 0; trial < 2000; ++trial) {
        int baseLen = lengthDist(rng);
        int curLen = lengthDist(rng);
        std::vector<std::string> baseLines, curLines;
        for (int i = 0; i < baseLen; ++i)
            baseLines.push_back(std::string(texts[static_cast<std::size_t>(textDist(rng))]));
        for (int i = 0; i < curLen; ++i)
            curLines.push_back(std::string(texts[static_cast<std::size_t>(textDist(rng))]));

        std::string base, current;
        for (const std::string& l : baseLines)
            base += l + "\n";
        for (const std::string& l : curLines)
            current += l + "\n";

        auto ranges = changedLines(base, current);

        for (std::size_t i = 0; i < ranges.size(); ++i) {
            CHECK(ranges[i].first <= ranges[i].last);
            CHECK(ranges[i].first >= 1);
            CHECK(ranges[i].last <= curLen);
            if (i > 0)
                CHECK(ranges[i].first > ranges[i - 1].last + 1); // ascending, non-overlapping, not adjacent
        }

        std::vector<bool> changed(static_cast<std::size_t>(curLen), false);
        for (const LineRange& r : ranges)
            for (int line = r.first; line <= r.last; ++line)
                changed[static_cast<std::size_t>(line - 1)] = true;

        std::vector<std::string> unchangedSeq;
        for (int i = 0; i < curLen; ++i)
            if (!changed[static_cast<std::size_t>(i)])
                unchangedSeq.push_back(curLines[static_cast<std::size_t>(i)]);

        // A subsequence check: greedily match unchangedSeq's lines, in order, against base's lines.
        std::size_t bi = 0;
        for (const std::string& line : unchangedSeq) {
            while (bi < baseLines.size() && baseLines[bi] != line)
                ++bi;
            CHECK(bi < baseLines.size());
            if (bi < baseLines.size())
                ++bi;
        }

        std::vector<std::vector<int>> dp(baseLines.size() + 1, std::vector<int>(curLines.size() + 1, 0));
        for (std::size_t i = 1; i <= baseLines.size(); ++i)
            for (std::size_t j = 1; j <= curLines.size(); ++j)
                dp[i][j] = baseLines[i - 1] == curLines[j - 1] ? dp[i - 1][j - 1] + 1 : std::max(dp[i - 1][j], dp[i][j - 1]);

        CHECK(static_cast<int>(unchangedSeq.size()) == dp[baseLines.size()][curLines.size()]);
    }
}

// Design "Linear-space diff": the basic algorithm's trace would need about (16,000+1)^2 4-byte ints
// (about 1 GB) for two 8,000-line texts with no line in common (the worst case for D, the number of
// differing lines); Myers' linear-space refinement needs only a few MB. A vector of (N+M)^2 ints
// filled inside changedLines, standing in for that trace, makes this test fail.
void changedLinesOnLargeDisjointTextsUsesLinearSpaceAndReportsItsTime()
{
    constexpr int lineCount = 8000;
    std::string base, current;
    for (int i = 0; i < lineCount; ++i)
        base += "base" + std::to_string(i) + "\n";
    for (int i = 0; i < lineCount; ++i)
        current += "current" + std::to_string(i) + "\n";

#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS before{};
    before.cb = sizeof(before);
    K32GetProcessMemoryInfo(GetCurrentProcess(), &before, sizeof(before));
#else
    struct rusage before{};
    getrusage(RUSAGE_SELF, &before);
#endif

    auto started = std::chrono::steady_clock::now();
    auto ranges = changedLines(base, current);
    auto elapsed = std::chrono::steady_clock::now() - started;

    // PeakWorkingSetSize and ru_maxrss are both a peak since process start (not an instantaneous
    // size), so before/after still isolates the growth this one call caused. ru_maxrss is kilobytes
    // on Linux (unlike PeakWorkingSetSize, already bytes); scaled up to compare.
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS after{};
    after.cb = sizeof(after);
    K32GetProcessMemoryInfo(GetCurrentProcess(), &after, sizeof(after));
    std::size_t beforeBytes = before.PeakWorkingSetSize;
    std::size_t afterBytes = after.PeakWorkingSetSize;
#else
    struct rusage after{};
    getrusage(RUSAGE_SELF, &after);
    std::size_t beforeBytes = static_cast<std::size_t>(before.ru_maxrss) * 1024;
    std::size_t afterBytes = static_cast<std::size_t>(after.ru_maxrss) * 1024;
#endif

    CHECK(ranges.size() == 1);
    if (ranges.size() == 1)
        CHECK((ranges[0].first == 1 && ranges[0].last == lineCount));

    std::size_t grew = afterBytes > beforeBytes ? afterBytes - beforeBytes : 0;
    CHECK(grew < 64u * 1024 * 1024);

    double ms = std::chrono::duration<double, std::milli>(elapsed).count();
    std::fprintf(stderr, "changedLines on two %d-line disjoint texts: %.1f ms, working set grew %zu bytes\n", lineCount,
                 ms, grew);
}

// --- forge format: clang-format + comment reflow fixpoint, and atomic file writes (design "Per
// file", "Style", "Tests"). ---

namespace {
// Misformatted, comment-free C++ that clang-format's own pass changes and then stabilizes in one
// further pass (checked once, in clangFormatChangesAreApplied); reused as the formatFile fixtures'
// starting content so those tests also exercise a real reformat.
constexpr std::string_view misformattedCpp = "int foo(int x,int y){\nif(x>y){\nreturn x;\n}\nreturn y;\n}\n";
} // namespace

void clangFormatChangesAreApplied(std::string_view clangFormat)
{
    std::string_view fileName = "misformatted.cpp";
    std::vector<std::string> args = { "--style=" + std::string(formatStyle), "--assume-filename=" + std::string(fileName) };
    auto direct = runProcess(clangFormat, args, misformattedCpp);
    CHECK(direct.has_value());
    if (!direct)
        return;
    CHECK(direct->exitCode == 0);
    auto result = formatText(clangFormat, formatStyle, fileName, misformattedCpp, "");
    CHECK(result.has_value());
    if (result) {
        CHECK(*result == direct->out);
        CHECK(*result != misformattedCpp);
    }
}

// clang-format 23.1.1 reads "ReflowComments: false" as Never and then moves a block comment's first
// line without its continuation lines: 8 misaligned block comments on the four repos' 124 files,
// against 2 in the inputs and under 17.0.3. The embedded style's IndentOnly moves them together
// (inspect design, "LLVM 23.1.1").
void formatStyleKeepsBlockCommentContinuationAligned(std::string_view clangFormat)
{
    std::vector<std::string> args = { "--style=" + std::string(formatStyle), "--assume-filename=comment.c" };
    auto result = runProcess(clangFormat, args, "int f(int n)\n{\n/* Explains the return,\n * over two lines. */\n    return n;\n}\n");
    CHECK(result.has_value());
    if (!result)
        return;
    CHECK(result->exitCode == 0);
    CHECK(result->out == "int f(int n)\n{\n    /* Explains the return,\n     * over two lines. */\n    return n;\n}\n");
}

// IndentOnly alone also rewrites "//x" as "// x" (seen on Performance's commented-out code); the
// embedded style's SpacesInLineCommentPrefix keeps a line comment's prefix as written, as
// ReflowComments: false did under 17.0.3.
void formatStyleKeepsLineCommentPrefixAsWritten(std::string_view clangFormat)
{
    std::string_view source = "int h(void)\n{\n    //x is kept as written\n    return 0;\n}\n";
    std::vector<std::string> args = { "--style=" + std::string(formatStyle), "--assume-filename=comment.c" };
    auto result = runProcess(clangFormat, args, source);
    CHECK(result.has_value());
    if (!result)
        return;
    CHECK(result->exitCode == 0);
    CHECK(result->out == source);
}

// clang-format adds an end comment to a namespace longer than one line, and with the style's
// SpacesInLineCommentPrefix minimum at 0, 23.1.1 writes it as "} //namespace" (seen in a real C++
// test file). The embedded style adds none, so clang-format writes no comment text of its own
// (inspect design, "LLVM 23.1.1").
void formatStyleAddsNoNamespaceEndComment(std::string_view clangFormat)
{
    std::string_view source = "namespace {\nint x = 0;\nint y = 1;\n}\n";
    std::vector<std::string> args = { "--style=" + std::string(formatStyle), "--assume-filename=namespace.cpp" };
    auto result = runProcess(clangFormat, args, source);
    CHECK(result.has_value());
    if (!result)
        return;
    CHECK(result->exitCode == 0);
    CHECK(result->out == source);
}

// clang-format alone leaves this already-tidy two-line comment untouched (the embedded style only
// re-indents comments); joining it to one line only happens if the reflow pass also ran.
void reflowAppliesAfterClangFormat(std::string_view clangFormat)
{
    auto result = formatText(clangFormat, formatStyle, "reflow.cpp", "// short\n// words\n", "");
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "// short words\n");
}

// From a real C header: the aligned short `case` lines the design names as needing clang-format's
// own pass 2 (design "Per file", "Why 3 passes"), cut to the smallest excerpt that still needs it
// [verified against the real pinned clang-format: pass 1 moves "break;" to its own line under
// CVREF_OP_SMOOTH, pass 2 also re-aligns the other case bodies and is then stable] and wrapped in a
// function so it parses.
void textNeedingASecondPassSettles(std::string_view clangFormat)
{
    std::string_view fileName = "cv_field_inl_excerpt.cpp";
    std::string_view source = "void f()\n"
                              "{\n"
                              "    switch (s[i].op) {\n"
                              "    case CVREF_OP_UNION:  v = fminf(reg[s[i].a],  reg[s[i].b]); break;\n"
                              "    case CVREF_OP_SUB:    v = fmaxf(reg[s[i].a], -reg[s[i].b]); break;\n"
                              "    case CVREF_OP_SMOOTH: v = cvref_smin(reg[s[i].a], reg[s[i].b],\n"
                              "                                         s[i].imm[0]);          break;\n"
                              "    case CVREF_OP_INTERSECT: v = fmaxf(reg[s[i].a], reg[s[i].b]); break;\n"
                              "    case CVREF_OP_SHELL:     v = fabsf(reg[s[i].a]) - s[i].imm[0]; break;\n"
                              "    }\n"
                              "}\n";
    auto once = formatText(clangFormat, formatStyle, fileName, source, "");
    CHECK(once.has_value());
    if (!once)
        return;
    CHECK(*once != source);
    auto twice = formatText(clangFormat, formatStyle, fileName, *once, "");
    CHECK(twice.has_value());
    if (twice)
        CHECK(*twice == *once);
}

void driftGivesNonConvergenceError()
{
    setChildMode("drift");
    auto result = formatText(testExecutablePath(), formatStyle, "drift.cpp", "int x = 1;\n", "");
    setChildMode("");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "did not converge after 3 passes: drift.cpp");
}

void failGivesTheClangFormatErrorWithItsStderr()
{
    setChildMode("fail");
    auto result = formatText(testExecutablePath(), formatStyle, "fail.cpp", "int x = 1;\n", "");
    setChildMode("");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "clang-format failed on fail.cpp: exit 3: fail: pretend clang-format failure");
}

// --- formatText's changed-lines mode against a real HEAD version (design "Changed-lines mode").
// ---

void formatTextWithBaseEqualToCurrentReturnsCurrentWithoutRunningClangFormat(std::string_view clangFormat)
{
    auto result = formatText(clangFormat, formatStyle, "unchanged.cpp", misformattedCpp, misformattedCpp);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == misformattedCpp);

    // No line differs from base, so clang-format is never run: even a path that does not exist
    // gives no error.
    auto resultBadPath =
        formatText("definitely-does-not-exist-forge-test-binary.exe", formatStyle, "unchanged.cpp", misformattedCpp, misformattedCpp);
    CHECK(resultBadPath.has_value());
    if (resultBadPath)
        CHECK(*resultBadPath == misformattedCpp);
}

// One misformatted line inserted into an otherwise-misformatted base: only the inserted line is
// formatted; base's own (still misformatted) lines are byte-identical in the output.
void formatTextFormatsOnlyAnInsertedMisformattedLine(std::string_view clangFormat)
{
    std::string_view base = "int a=1;\nint b=2;\n";
    std::string_view current = "int a=1;\nint c=3;\nint b=2;\n";
    auto result = formatText(clangFormat, formatStyle, "inserted.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "int a=1;\nint c = 3;\nint b=2;\n");
}

// Two comment paragraphs; only the second is edited from base. The edited one is reflowed; the
// unchanged one, though equally eligible, stays exactly as base had it (still two lines).
void formatTextReflowsOnlyTheParagraphContainingAnEditedLine(std::string_view clangFormat)
{
    std::string_view base = "// keep alpha\n"
                            "// keep beta\n"
                            "\n"
                            "// change gamma\n"
                            "// change delta\n";
    std::string_view current = "// keep alpha\n"
                               "// keep beta\n"
                               "\n"
                               "// change GAMMA\n"
                               "// change delta\n";
    auto result = formatText(clangFormat, formatStyle, "reflow_scope.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "// keep alpha\n// keep beta\n\n// change GAMMA change delta\n");
}

// A deletion-only edit gives no ranges at all, so nothing runs, even though both remaining lines
// are themselves misformatted.
void formatTextOnADeletionOnlyEditReturnsCurrentUnchanged(std::string_view clangFormat)
{
    std::string_view base = "int a=1;\nint b=2;\nint c=3;\n";
    std::string_view current = "int a=1;\nint c=3;\n"; // "int b=2;" deleted
    auto result = formatText(clangFormat, formatStyle, "deletion_only.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == current);
}

// clang-format splits an edited "int a; int b;" line into two, shifting every later line down by
// one; the edited comment paragraph right after it is still found and reflowed. Ranges taken before
// clang-format ran would find it too; the blank-lines test below is the one that needs them
// recomputed.
void formatTextRecomputesRangesAfterClangFormatShiftsLines(std::string_view clangFormat)
{
    std::string_view base = "int keep_before;\n"
                            "int placeholder;\n"
                            "// old comment\n"
                            "// paragraph here\n"
                            "int keep_after;\n";
    std::string_view current = "int keep_before;\n"
                               "int a; int b;\n"
                               "// new comment\n"
                               "// paragraph edit\n"
                               "int keep_after;\n";
    auto result = formatText(clangFormat, formatStyle, "shift.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "int keep_before;\nint a;\nint b;\n// new comment paragraph edit\nint keep_after;\n");
}

// The embedded style keeps at most 2 blank lines, so clang-format turns 4 inserted blank lines into
// 2 and the unchanged paragraph after them moves up 2 lines. Ranges taken before clang-format ran
// would then cover that paragraph and reflow it; ranges recomputed against clang-format's output
// (design "Changed-lines mode") leave it as base had it.
void formatTextLeavesAnUnchangedParagraphAloneWhenClangFormatRemovesLinesBeforeIt(std::string_view clangFormat)
{
    std::string_view base = "int x;\n"
                            "// alpha one\n"
                            "// alpha two\n"
                            "int y;\n";
    std::string_view current = "int x;\n"
                               "\n"
                               "\n"
                               "\n"
                               "\n"
                               "// alpha one\n"
                               "// alpha two\n"
                               "int y;\n";
    auto result = formatText(clangFormat, formatStyle, "blank_lines.cpp", current, base);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "int x;\n\n\n// alpha one\n// alpha two\nint y;\n");
}

#ifdef _WIN32
// Design "Command-line length": every other line of an 8,000-line file changed gives too many
// --lines arguments for Windows' command line. Windows only: the ubuntu-24.04 runner accepted 4 MB
// of arguments, far more than a file's --lines reach, and a failed spawn on Linux takes the path
// nonexistentProgramIsANamedError covers.
void formatTextWithMoreRangesThanFitOnACommandLineGivesANamedErrorWithNoCrash(std::string_view clangFormat)
{
    constexpr int lineCount = 8000;
    std::string base, current;
    for (int i = 0; i < lineCount; ++i) {
        base += "int line" + std::to_string(i) + " = 0;\n";
        current += i % 2 == 0 ? "int line" + std::to_string(i) + " = 1;\n" : "int line" + std::to_string(i) + " = 0;\n";
    }
    auto result = formatText(clangFormat, formatStyle, "toolong.cpp", current, base);
    CHECK(!result.has_value());
    if (!result) {
        CHECK(result.error().starts_with("toolong.cpp: "));
        std::fprintf(stderr, "more ranges than fit on a command line give: %s\n", result.error().c_str());
    }
}
#endif

namespace {
// path's current last-write time, for checking a call left a file untouched.
#ifdef _WIN32
FILETIME lastWriteTime(const std::string& path)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    GetFileAttributesExW(utf8ToUtf16(path).c_str(), GetFileExInfoStandard, &data);
    return data.ftLastWriteTime;
}

bool sameTime(FILETIME a, FILETIME b)
{
    return a.dwLowDateTime == b.dwLowDateTime && a.dwHighDateTime == b.dwHighDateTime;
}
#else
struct timespec lastWriteTime(const std::string& path)
{
    struct stat info{};
    stat(path.c_str(), &info);
    return info.st_mtim;
}

bool sameTime(struct timespec a, struct timespec b)
{
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}
#endif
} // namespace

void crlfFileWithBomComesBackFormattedWithCrlfAndTheMark(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    writeFixture(path, encodeSource(misformattedCpp, LineEndings::crlf, true));
    std::string narrowPath = path;

    auto changed = formatFile(clangFormat, FormatTarget{ narrowPath, std::string() });
    CHECK(changed.has_value());
    if (changed)
        CHECK(*changed == true);

    auto rawAfter = readFile(narrowPath);
    CHECK(rawAfter.has_value());
    if (rawAfter) {
        CHECK(rawAfter->starts_with("\xEF\xBB\xBF"));
        CHECK(rawAfter->find("\r\n") != std::string::npos);
        auto decoded = decodeSource(*rawAfter);
        CHECK(decoded.has_value());
        if (decoded) {
            CHECK(decoded->lineEndings == LineEndings::crlf);
            CHECK(decoded->byteOrderMark == true);
        }
    }
    removeAll(dir);
}

void secondFormatFileReturnsFalseAndLeavesTheFileUnchanged(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    writeFixture(path, misformattedCpp);
    std::string narrowPath = path;
    FormatTarget target{ narrowPath, std::string() };

    auto first = formatFile(clangFormat, target);
    CHECK(first.has_value());
    CHECK(first.value_or(false) == true);

    auto beforeBytes = readFile(narrowPath);
    auto beforeTime = lastWriteTime(path);
    CHECK(beforeBytes.has_value());

    auto second = formatFile(clangFormat, target);
    CHECK(second.has_value());
    if (second)
        CHECK(*second == false);

    auto afterBytes = readFile(narrowPath);
    auto afterTime = lastWriteTime(path);
    CHECK(afterBytes.has_value());
    if (beforeBytes && afterBytes)
        CHECK(*beforeBytes == *afterBytes);
    CHECK(sameTime(beforeTime, afterTime));

    removeAll(dir);
}

void invalidUtf8FileGivesTheDecodeErrorAndIsUntouched(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    std::string original = "int x = 1;\n" + byte(0x80) + "\n";
    writeFixture(path, original);
    std::string narrowPath = path;

    auto result = formatFile(clangFormat, FormatTarget{ narrowPath, std::string() });
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error().starts_with(narrowPath + ": not valid UTF-8"));

    auto after = readFile(narrowPath);
    CHECK(after.has_value());
    if (after)
        CHECK(*after == original);

    removeAll(dir);
}

#ifdef _WIN32
void lockedFileGivesAWriteOrReadErrorAndLeavesNoTempFile(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    writeFixture(path, misformattedCpp);

    // No FILE_SHARE_DELETE: readFile's own open (GENERIC_READ, FILE_SHARE_READ) is still compatible
    // and succeeds, but replaceFileContents' ReplaceFileW cannot complete while this handle stays
    // open, so the failure is proven on the write side without ever corrupting the read path. The
    // write waits out the process's whole budget for held files first, made whole here so that the
    // test does not depend on the tests before it.
    resetReplaceHoldBudget();
    HANDLE lock = CreateFileW(utf8ToUtf16(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(lock != INVALID_HANDLE_VALUE);

    auto result = formatFile(clangFormat, FormatTarget{ path, std::string() });
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error().starts_with("cannot write " + path) || result.error().starts_with("cannot read " + path));

    CloseHandle(lock);
    resetReplaceHoldBudget();

    CHECK(filesInDir(dir).size() == 1); // only fixture.cpp: no leftover *.forge-*.tmp file
    removeAll(dir);
}
#else
// An open file does not block rename on POSIX, so
// lockedFileGivesAWriteOrReadErrorAndLeavesNoTempFile's mechanism has no POSIX meaning; a read-only
// directory instead makes replaceFileContents' temporary file impossible to create at all
// (open(O_CREAT) fails outright).
void unwritableDirectoryGivesAWriteErrorAndLeavesNoTempFile(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string path = dir + "fixture.cpp";
    writeFixture(path, misformattedCpp);
    CHECK(chmod(dir.c_str(), 0555) == 0);

    auto result = formatFile(clangFormat, FormatTarget{ path, std::string() });
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error().starts_with("cannot write " + path));

    auto bytes = readFile(path); // reading needs only the directory's search bit, which 0555 keeps
    CHECK(bytes.has_value());
    if (bytes)
        CHECK(*bytes == misformattedCpp);
    CHECK(filesInDir(dir).size() == 1); // only fixture.cpp: no leftover *.forge-*.tmp file

    CHECK(chmod(dir.c_str(), 0755) == 0); // restored before removeAll needs to delete inside dir
    removeAll(dir);
}
#endif

// A file committed with CRLF line endings, edited on one line: the base is decoded like the file
// (design "Changed-lines mode"), so only that line changes.
void formatFileWithACrlfHeadVersionChangesOnlyTheEditedLine(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string narrowDir = dir;
    std::string path = dir + "crlf.cpp";

    writeFixture(path, encodeSource("int a=1;\nint b=2;\n", LineEndings::crlf, false));
    makeRepository(narrowDir, { "crlf.cpp" }, "initial", __LINE__);
    std::string headBase = runGit(narrowDir, { "cat-file", "blob", "HEAD:crlf.cpp" }, __LINE__);

    writeFixture(path, encodeSource("int a=1;\nint c=3;\n", LineEndings::crlf, false));
    std::string narrowPath = path;

    auto changed = formatFile(clangFormat, FormatTarget{ narrowPath, headBase });
    CHECK(changed.has_value());
    CHECK(changed.value_or(false) == true);

    auto after = readFile(narrowPath);
    CHECK(after.has_value());
    if (after)
        CHECK(*after == encodeSource("int a=1;\nint c = 3;\n", LineEndings::crlf, false));

    removeAll(dir);
}

// --- forge format: --all, paths and the worker pool (design "Command line"). ---

void formatAllWithPathsGivesItsError()
{
    Result r = runForge({ "format", "--all", "a.cpp" });
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err == "forge format: give --all or file paths, not both\n");
}

// A non-C/C++ path is rejected before any file is formatted, even one listed first that would
// otherwise change.
void nonCppPathIsRejectedBeforeAnythingIsFormatted()
{
    std::string dir = makeTempDir();
    std::string cppPath = dir + "a.cpp";
    std::string txtPath = dir + "b.txt";
    writeFixture(cppPath, misformattedCpp);
    writeFixture(txtPath, "not c++\n");
    std::string narrowCpp = cppPath;
    std::string narrowTxt = txtPath;

    Result r = runForge({ "format", narrowCpp, narrowTxt });
    CHECK(r.code == 1);
    CHECK(r.out.empty());
    CHECK(r.err == "forge format: not a C or C++ file: " + narrowTxt + "\n");

    auto cppAfter = readFile(narrowCpp);
    CHECK(cppAfter.has_value());
    if (cppAfter)
        CHECK(*cppAfter == misformattedCpp); // untouched, even though it comes first in argv

    removeAll(dir);
}

void formatAllOutsideGitRepositoryGivesTheGitError()
{
    std::string dir = makeTempDir();
    withCurrentDirectory(dir,
                         [&] {
                             Result r = runForge({ "format", "--all" });
                             CHECK(r.code == 1);
                             CHECK(r.out.empty());
                             CHECK(r.err.starts_with("forge format: git failed in .: "));
                             CHECK(r.err.find("git repository") != std::string::npos);
                         });
    removeAll(dir);
}

// Args in the order Z, Y, X: Z and X are misformatted (change), Y is already tidy (does not). The
// expected output keeps Z before X, their order in argv, which a completion-order bug could
// scramble since both format concurrently.
void formatPathsFormatsNamedFilesInArgumentOrderAndSecondRunPrintsNothing()
{
    std::string dir = makeTempDir();
    std::string pathZ = dir + "z.cpp";
    std::string pathY = dir + "y.cpp";
    std::string pathX = dir + "x.cpp";
    writeFixture(pathZ, misformattedCpp);
    writeFixture(pathY, "int x = 1;\n");
    writeFixture(pathX, misformattedCpp);
    std::string narrowZ = pathZ;
    std::string narrowY = pathY;
    std::string narrowX = pathX;

    Result checked = runForge({ "format", narrowZ, "--check", narrowY, narrowX });
    CHECK(checked.code == 1);
    CHECK(checked.out == narrowZ + "\n" + narrowX + "\n");
    CHECK(checked.err.find("2 would change, 1 unchanged, 0 errors") != std::string::npos);
    CHECK(readFile(narrowZ) == misformattedCpp && readFile(narrowX) == misformattedCpp);

    Result r = runForge({ "format", narrowZ, narrowY, narrowX });
    CHECK(r.code == 0);
    CHECK(r.out == narrowZ + "\n" + narrowX + "\n");

    Result r2 = runForge({ "format", narrowZ, narrowY, narrowX });
    CHECK(r2.code == 0);
    CHECK(r2.out.empty());

    Result clean = runForge({ "format", "--check", narrowZ, narrowY, narrowX });
    CHECK(clean.code == 0 && clean.out.empty());

    removeAll(dir);
}

namespace {
// The comment reflow width is the repository's effective ColumnLimit, read with clang-format
// --dump-config so BasedOnStyle inheritance counts; ColumnLimit 0 (no limit) keeps 100.
std::size_t longestLine(std::string_view text)
{
    std::size_t longest = 0;
    std::size_t begin = 0;
    while (begin < text.size()) {
        std::size_t end = text.find('\n', begin);
        if (end == std::string_view::npos)
            end = text.size();
        longest = std::max(longest, end - begin);
        begin = end + 1;
    }
    return longest;
}

std::string longCommentSource()
{
    std::string source = "// ";
    for (int i = 0; i < 60; ++i)
        source += "word" + std::to_string(i % 10) + " ";
    source += "end\nint x;\n";
    return source;
}

// formatText of the long comment under a .clang-format holding config; returns the formatted text.
std::string formatLongCommentUnder(std::string_view clangFormat, std::string_view config)
{
    std::string dir = makeTempDir(); // its own directory: commentReflowWidth caches per .clang-format path
    writeFixture(dir + ".clang-format", std::string(config));
    auto result = formatText(clangFormat, "file:" + dir + ".clang-format", dir + "a.cpp", longCommentSource(), std::string());
    CHECK(result.has_value());
    removeAll(dir);
    return result.value_or(std::string());
}
} // namespace

void commentsWrapAtTheRepositoryColumnLimit(std::string_view clangFormat)
{
    // Inherited: Google's limit is 80; the paragraph must fill close to it, not stop at 100.
    std::string google = formatLongCommentUnder(clangFormat, "BasedOnStyle: Google\n");
    CHECK(longestLine(google) <= 80 && longestLine(google) >= 70);

    std::string sixty = formatLongCommentUnder(clangFormat, "BasedOnStyle: LLVM\nColumnLimit: 60\n");
    CHECK(longestLine(sixty) <= 60 && longestLine(sixty) >= 50);

    // No limit: comments keep 100.
    std::string none = formatLongCommentUnder(clangFormat, "BasedOnStyle: LLVM\nColumnLimit: 0\n");
    CHECK(longestLine(none) <= 100 && longestLine(none) >= 90);

    // ReflowComments: false (Never) turns forge's reflow off as well as clang-format's: the long
    // comment stays one line.
    std::string off = formatLongCommentUnder(clangFormat, "BasedOnStyle: LLVM\nColumnLimit: 60\nReflowComments: false\n");
    CHECK(off == longCommentSource());

    // A .clang-format that clang-format rejects is an error, not a silent default.
    std::string dir = makeTempDir();
    writeFixture(dir + ".clang-format", "ColumnLimit: [\n");
    auto broken = formatText(clangFormat, "file:" + dir + ".clang-format", dir + "a.cpp", longCommentSource(), std::string());
    CHECK(!broken.has_value());
    removeAll(dir);
}

// The repository's .clang-format (two-space LLVM here) formats its file in every form: --all, a
// path given from a directory outside the repository, and the bare form (inspect design, "A
// repository's .clang-format"). twoSpace is clang-format 23.1.1's output for that style [verified].
void everyFormUsesTheRepositoryClangFormat()
{
    constexpr std::string_view twoSpace = "int foo(int x, int y) {\n  if (x > y) {\n    return x;\n  }\n  return y;\n}\n";
    std::string dir = makeTempDir();
    std::string outside = makeTempDir();
    std::string narrowDir = dir;
    std::string cppPath = dir + "a.cpp";
    std::string narrowCpp = cppPath;
    writeFixture(dir + ".clang-format", "BasedOnStyle: LLVM\nIndentWidth: 2\n");
    writeFixture(cppPath, "int x;\n");
    makeRepository(narrowDir, { ".clang-format", "a.cpp" }, "initial", __LINE__);

    writeFixture(cppPath, misformattedCpp);
    withCurrentDirectory(dir, [&] { CHECK(runForge({ "format", "--all" }).code == 0); });
    CHECK(readFile(narrowCpp).value_or(std::string()) == twoSpace);

    writeFixture(cppPath, misformattedCpp);
    withCurrentDirectory(outside, [&] { CHECK(runForge({ "format", narrowCpp }).code == 0); });
    CHECK(readFile(narrowCpp).value_or(std::string()) == twoSpace);

    writeFixture(cppPath, misformattedCpp);
    withCurrentDirectory(dir, [&] { CHECK(runForge({ "format" }).code == 0); });
    CHECK(readFile(narrowCpp).value_or(std::string()) == twoSpace);

    removeAll(dir);
    removeAll(outside);
}

// tracked.txt carries misformatted C++ text too, so a dropped extension filter would visibly
// reformat it (plain prose would pass through clang-format unchanged and hide the bug).
void allFormatsTrackedCppFilesOnlyLeavingUntrackedCppAndTrackedTxtUntouched()
{
    std::string dir = makeTempDir();
    std::string narrowDir = dir;
    std::string trackedCppPath = dir + "tracked.cpp";
    std::string untrackedCppPath = dir + "untracked.cpp";
    std::string trackedTxtPath = dir + "tracked.txt";
    writeFixture(trackedCppPath, misformattedCpp);
    writeFixture(untrackedCppPath, misformattedCpp);
    writeFixture(trackedTxtPath, misformattedCpp);

    makeRepository(narrowDir, { "tracked.cpp", "tracked.txt" }, "initial", __LINE__);

    std::string untrackedBefore = readFile(untrackedCppPath).value_or(std::string());
    std::string txtBefore = readFile(trackedTxtPath).value_or(std::string());

    withCurrentDirectory(dir,
                         [&] {
                             Result checked = runForge({ "format", "--all", "--check" });
                             CHECK(checked.code == 1 && checked.out.ends_with("tracked.cpp\n"));
                             CHECK(readFile(trackedCppPath) == misformattedCpp);
                             Result r = runForge({ "format", "--all" });
                             CHECK(r.code == 0);
                             CHECK(checked.out == r.out);
                             int newlineCount = 0;
                             for (char c : r.out)
                                 if (c == '\n')
                                     ++newlineCount;
                             CHECK(newlineCount == 1); // only tracked.cpp: not untracked.cpp, not tracked.txt
                             CHECK(r.out.ends_with("tracked.cpp\n"));
                             CHECK(r.out.find("untracked.cpp") == std::string::npos);
                         });

    auto trackedCppAfter = readFile(trackedCppPath);
    CHECK(trackedCppAfter.has_value());
    if (trackedCppAfter)
        CHECK(*trackedCppAfter != misformattedCpp);

    auto untrackedAfter = readFile(untrackedCppPath);
    CHECK(untrackedAfter.has_value());
    if (untrackedAfter)
        CHECK(*untrackedAfter == untrackedBefore);

    auto txtAfter = readFile(trackedTxtPath);
    CHECK(txtAfter.has_value());
    if (txtAfter)
        CHECK(*txtAfter == txtBefore);

    removeAll(dir);
}

// --- `forge format` with no arguments: changed-lines mode end to end (design "Command line"). ---

// A committed misformatted file with one inserted misformatted line, plus an untracked misformatted
// file: stdout lists both; the committed file's other lines are unchanged; the untracked file is
// formatted whole; a second run prints nothing on stdout.
void formatWithNoArgumentsFormatsChangedLinesAndUntrackedFilesThenPrintsNothingOnASecondRun()
{
    std::string dir = makeTempDir();
    std::string narrowDir = dir;
    std::string committedPath = dir + "committed.cpp";
    std::string untrackedPath = dir + "untracked.cpp";

    writeFixture(committedPath, "int a = 1;\nint b = 2;\n");
    makeRepository(narrowDir, { "committed.cpp" }, "initial", __LINE__);

    writeFixture(committedPath, "int a = 1;\nint c=3;\nint b = 2;\n"); // one misformatted line inserted
    writeFixture(untrackedPath, misformattedCpp);
    std::string narrowCommitted = committedPath;
    std::string narrowUntracked = untrackedPath;

    withCurrentDirectory(dir,
                         [&] {
                             Result checked = runForge({ "format", "--check" });
                             CHECK(checked.code == 1);
                             CHECK(readFile(narrowCommitted) == "int a = 1;\nint c=3;\nint b = 2;\n");
                             CHECK(readFile(narrowUntracked) == misformattedCpp);
                             Result r = runForge({ "format" });
                             CHECK(r.code == 0);
                             CHECK(checked.out == r.out);
                             CHECK(r.out.find("committed.cpp") != std::string::npos);
                             CHECK(r.out.find("untracked.cpp") != std::string::npos);
                         });

    auto committedAfter = readFile(narrowCommitted);
    CHECK(committedAfter.has_value());
    if (committedAfter) {
        CHECK(committedAfter->starts_with("int a = 1;\n"));
        CHECK(committedAfter->find("int c = 3;\n") != std::string::npos);
        CHECK(committedAfter->ends_with("int b = 2;\n"));
    }

    auto untrackedAfter = readFile(narrowUntracked);
    CHECK(untrackedAfter.has_value());
    if (untrackedAfter)
        CHECK(*untrackedAfter != misformattedCpp);

    withCurrentDirectory(dir,
                         [&] {
                             Result r2 = runForge({ "format" });
                             CHECK(r2.code == 0);
                             CHECK(r2.out.empty());
                         });

    removeAll(dir);
}

void formatWithNoArgumentsOnACleanTreeGivesTheNoFilesMessage()
{
    std::string dir = makeTempDir();
    std::string narrowDir = dir;
    writeFixture(dir + "clean.cpp", "int x = 1;\n");
    makeRepository(narrowDir, { "clean.cpp" }, "initial", __LINE__);

    withCurrentDirectory(dir,
                         [&] {
                             Result r = runForge({ "format" });
                             CHECK(r.code == 0);
                             CHECK(r.out.empty());
                             CHECK(r.err == "forge format: no C/C++ file differs from HEAD\n");
                         });
    removeAll(dir);
}

// Replaces formatWithNoArgumentsGivesItsError (design "Command line": the bare form now runs
// listChangedFiles instead of rejecting the missing --all/paths).
void formatWithNoArgumentsOutsideARepositoryGivesTheGitError()
{
    std::string dir = makeTempDir();
    withCurrentDirectory(dir,
                         [&] {
                             Result r = runForge({ "format" });
                             CHECK(r.code == 1);
                             CHECK(r.out.empty());
                             CHECK(r.err.starts_with("forge format: git failed in .: "));
                             CHECK(r.err.find("git repository") != std::string::npos);
                         });
    removeAll(dir);
}

// `forge format --changed <path>...` formats only changed lines of named tracked files (plus
// untracked named files whole), leaving untouched lines in named files and all unnamed dirty or
// untracked files in the repository untouched.
void formatChangedWithPathsScopesDiffToNamedFilesAndLeavesOtherFilesUntouched()
{
    Result allAndChanged = runForge({ "format", "--all", "--changed" });
    CHECK(allAndChanged.code == 1);
    CHECK(allAndChanged.err == "forge format: give --all or --changed, not both\n");

    std::string outside = makeTempDir();
    writeFixture(outside + "a.cpp", misformattedCpp);
    withCurrentDirectory(outside, [&] {
        Result r = runForge({ "format", "--changed", "a.cpp" });
        CHECK(r.code == 1);
        CHECK(r.out.empty());
        CHECK(r.err.starts_with("forge format: git failed in "));
    });

    std::string dir = makeTempDir();
    std::string targetPath = dir + "target.cpp";
    std::string cleanPath = dir + "clean.cpp";
    std::string oldPath = dir + "oldName.cpp";
    std::string renamedPath = dir + "renamed.cpp";
    std::string namedUntrackedPath = dir + "namedUntracked.cpp";
    std::string otherDirtyPath = dir + "otherDirty.cpp";
    std::string otherUntrackedPath = dir + "otherUntracked.cpp";
    std::string txtPath = dir + "notes.txt";

    // Pre-existing misformatted lines in HEAD stay untouched when only an inserted line changes.
    const std::string targetBase = "int a=1;\nint b=2;\n";
    const std::string targetEdited = "int a=1;\nint c=3;\nint b=2;\n";
    const std::string cleanBase = "int k=9;\n";
    const std::string renamedBase = "int r0=0;\nint r1=1;\n";
    const std::string renamedEdited = "int r0=0;\nint r2=2;\nint r1=1;\n";
    const std::string otherDirtyEdited = "int x=1;\nint y=2;\n";

    writeFixture(targetPath, targetBase);
    writeFixture(cleanPath, cleanBase);
    writeFixture(oldPath, renamedBase);
    writeFixture(otherDirtyPath, "int x=1;\n");
    makeRepository(dir, { "target.cpp", "clean.cpp", "oldName.cpp", "otherDirty.cpp" }, "initial", __LINE__);

    runGit(dir, { "mv", "oldName.cpp", "renamed.cpp" }, __LINE__);
    writeFixture(targetPath, targetEdited);
    writeFixture(renamedPath, renamedEdited);
    writeFixture(namedUntrackedPath, misformattedCpp);
    writeFixture(otherDirtyPath, otherDirtyEdited);
    writeFixture(otherUntrackedPath, misformattedCpp);
    writeFixture(txtPath, "not c++\n");

    withCurrentDirectory(dir, [&] {
        Result badExt = runForge({ "format", "--changed", "target.cpp", "notes.txt" });
        CHECK(badExt.code == 1);
        CHECK(badExt.err == "forge format: not a C or C++ file: notes.txt\n");
        CHECK(readFile(targetPath) == targetEdited);

        Result checked = runForge({ "format", "--changed", "--check", "target.cpp", "clean.cpp",
                                    "renamed.cpp", "namedUntracked.cpp" });
        CHECK(checked.code == 1);
        CHECK(checked.out == "target.cpp\nrenamed.cpp\nnamedUntracked.cpp\n");
        CHECK(checked.err.find("3 would change, 1 unchanged, 0 errors") != std::string::npos);
        CHECK(readFile(targetPath) == targetEdited);

        Result formatted = runForge({ "format", "--changed", "target.cpp", "clean.cpp",
                                      "renamed.cpp", "namedUntracked.cpp" });
        CHECK(formatted.code == 0);
        CHECK(formatted.out == checked.out);
        CHECK(formatted.err.find("3 changed, 1 unchanged, 0 errors") != std::string::npos);

        Result second = runForge({ "format", "--changed", "target.cpp", "clean.cpp",
                                   "renamed.cpp", "namedUntracked.cpp" });
        CHECK(second.code == 0);
        CHECK(second.out.empty());
        CHECK(second.err.find("0 changed, 4 unchanged, 0 errors") != std::string::npos);
    });

    CHECK(readFile(targetPath) == "int a=1;\nint c = 3;\nint b=2;\n");
    CHECK(readFile(cleanPath) == cleanBase);
    CHECK(readFile(renamedPath) == "int r0=0;\nint r2 = 2;\nint r1=1;\n");
    CHECK(readFile(namedUntrackedPath) != misformattedCpp);
    CHECK(readFile(otherDirtyPath) == otherDirtyEdited);
    CHECK(readFile(otherUntrackedPath) == misformattedCpp);

    removeAll(dir);
    removeAll(outside);
}

// An unmerged file unrelated to the named paths does not block `forge format --changed <path>...`,
// while naming the conflicted file itself reports the merge conflict error.
void formatChangedWithPathsIgnoresUnrelatedConflictAndFailsOnNamedConflict()
{
    std::string dir = makeTempDir();
    std::string okPath = dir + "ok.cpp";
    writeFixture(dir + "conflict.cpp", "int x = 0;\n");
    writeFixture(okPath, "int y = 0;\n");
    makeRepository(dir, { "conflict.cpp", "ok.cpp" }, "base", __LINE__);
    createMergeConflict(dir, "conflict.cpp", "int x = 1;\n", "int x = 2;\n", __LINE__);

    writeFixture(okPath, "int y = 0;\nint z=1;\n");

    withCurrentDirectory(dir, [&] {
        Result rOk = runForge({ "format", "--changed", "ok.cpp" });
        CHECK(rOk.code == 0);
        CHECK(rOk.out == "ok.cpp\n");

        Result rConflict = runForge({ "format", "--changed", "conflict.cpp" });
        CHECK(rConflict.code == 1);
        CHECK(rConflict.err.find("conflict.cpp: unresolved merge conflict") != std::string::npos);
    });

    CHECK(readFile(okPath) == "int y = 0;\nint z = 1;\n");
    removeAll(dir);
}

// 1 worker never races, so its output is already in argument order: the oracle for what the
// 8-worker run over an identical copy must also produce (design "Per file": "The bytes written do
// not depend on the pool size").
void oneWorkerAndEightWorkersProduceByteIdenticalResults(std::string_view clangFormat)
{
    constexpr int fileCount = 12;
    std::string dirA = makeTempDir();
    std::string dirB = makeTempDir();
    std::vector<std::string> names;
    std::vector<std::string> pathsA;
    std::vector<std::string> pathsB;
    for (int i = 0; i < fileCount; ++i) {
        std::string name = "file" + std::to_string(i) + ".cpp";
        names.push_back(name);
        // Every third file starts already formatted; the rest are misformatted, so 8 of 12 change.
        std::string_view content = (i % 3 == 0) ? std::string_view("int x = 1;\n") : misformattedCpp;
        writeFixture(dirA + name, content);
        writeFixture(dirB + name, content);
        pathsA.push_back(dirA + name);
        pathsB.push_back(dirB + name);
    }

    auto asTargets = [](const std::vector<std::string>& paths) {
        std::vector<FormatTarget> targets;
        for (const std::string& path : paths)
            targets.push_back(FormatTarget{ path, std::string() });
        return targets;
    };
    std::string outA, errA, outB, errB;
    int codeA = formatFiles(clangFormat, asTargets(pathsA), 1, Sink{ &outA, writeString }, Sink{ &errA, writeString });
    int codeB = formatFiles(clangFormat, asTargets(pathsB), 8, Sink{ &outB, writeString }, Sink{ &errB, writeString });
    CHECK(codeA == 0);
    CHECK(codeB == 0);
    CHECK(errA == "forge format: 8 changed, 4 unchanged, 0 errors\n");
    CHECK(errB == "forge format: 8 changed, 4 unchanged, 0 errors\n");

    std::string expected;
    for (int i = 0; i < fileCount; ++i)
        if (i % 3 != 0)
            expected += names[i] + "\n";

    // Strips dir's own path from text, so the two runs' distinct directories do not defeat the
    // comparison: only the relative names and their order matter here.
    auto stripDir = [](const std::string& text, const std::string& dir) {
        const std::string& prefix = dir;
        std::string result = text;
        std::size_t at;
        while ((at = result.find(prefix)) != std::string::npos)
            result.erase(at, prefix.size());
        return result;
    };
    CHECK(stripDir(outA, dirA) == expected);
    CHECK(stripDir(outB, dirB) == expected);

    for (const std::string& name : names) {
        auto contentA = readFile(dirA + name);
        auto contentB = readFile(dirB + name);
        CHECK(contentA.has_value() && contentB.has_value());
        if (contentA && contentB)
            CHECK(*contentA == *contentB);
    }

    removeAll(dirA);
    removeAll(dirB);
}

// 1 worker: a single thread walks paths strictly in order, so a mutant that stops after the first
// error (instead of continuing to the next index) reliably drops paths[2] from outText.
void oneInvalidUtf8FileGivesItsErrorWhileOthersStillFormat(std::string_view clangFormat)
{
    std::string dir = makeTempDir();
    std::string goodA = dir + "good1.cpp";
    std::string bad = dir + "bad.cpp";
    std::string goodB = dir + "good2.cpp";
    writeFixture(goodA, misformattedCpp);
    writeFixture(bad, "int x = 1;\n" + byte(0x80) + "\n");
    writeFixture(goodB, misformattedCpp);

    std::vector<std::string> paths = { goodA, bad, goodB };
    std::vector<FormatTarget> targets;
    for (const std::string& path : paths)
        targets.push_back(FormatTarget{ path, std::string() });
    std::string outText, errText;
    int code = formatFiles(clangFormat, targets, 1, Sink{ &outText, writeString }, Sink{ &errText, writeString });

    CHECK(code == 1);
    CHECK(outText == paths[0] + "\n" + paths[2] + "\n");
    CHECK(errText.find("forge format: " + paths[1] + ": not valid UTF-8") != std::string::npos);
    CHECK(errText.ends_with("forge format: 2 changed, 0 unchanged, 1 errors\n"));

    removeAll(dir);
}
