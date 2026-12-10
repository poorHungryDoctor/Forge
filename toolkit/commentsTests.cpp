// Tests of comments.cpp, run by tests.cpp.
#include "tests.h"

namespace {
// The exact bytes of one comment. source: the lexed text. c: a comment found in it.
std::string_view commentText(std::string_view source, const Comment& c)
{
    return source.substr(c.begin, c.end - c.begin);
}

// Finds the comments in source, recording a failed check if it cannot be lexed. source: C or C++
// text. Returns its comments, or none when lexing failed.
std::vector<Comment> lex(std::string_view source)
{
    auto result = findComments(source);
    CHECK(result.has_value());
    return result ? std::move(*result) : std::vector<Comment>{};
}

// Checks that source holds exactly one comment with the given kind and text.
// source: C or C++ text. kind, text: the expected comment. line: the calling test's line.
void checkOneComment(std::string_view source, CommentKind kind, std::string_view text, int line)
{
    std::vector<Comment> comments = lex(source);
    check(comments.size() == 1, "exactly one comment", __FILE__, line);
    if (comments.size() != 1)
        return;
    check(comments[0].kind == kind, "comment kind", __FILE__, line);
    check(commentText(source, comments[0]) == text, "comment text", __FILE__, line);
}

#define CHECK_ONE_COMMENT(source, kind, text) checkOneComment(source, kind, text, __LINE__)
} // namespace

void lineCommentInsideStringLiteralIsNotAComment()
{
    CHECK(lex(R"lex(const char* s = "// not a comment";)lex").empty());
}

void lineCommentInsideCharLiteralIsNotAComment()
{
    CHECK(lex(R"lex(int x = '//';)lex").empty());
}

void blockCommentStartInsideStringLiteralIsNotAComment()
{
    CHECK(lex(R"lex(const char* s = "/* not a comment";)lex").empty());
}

void blockCommentStartInsideCharLiteralIsNotAComment()
{
    CHECK(lex(R"lex(int x = '/*';)lex").empty());
}

void quoteCharLiteralBeforeLineCommentIsRecognized()
{
    CHECK_ONE_COMMENT(R"lex(char q = '"';  // after a quote character)lex", CommentKind::line, "// after a quote character");
}

void backslashStringLiteralBeforeLineCommentIsRecognized()
{
    CHECK_ONE_COMMENT(R"lex(const char* s = "\\";  // after a backslash string)lex", CommentKind::line, "// after a backslash string");
}

void escapedQuoteInsideStringDoesNotEndLiteral()
{
    CHECK_ONE_COMMENT(R"lex("a\"b" // real comment)lex", CommentKind::line, "// real comment");
}

void encodingPrefixesDoNotChangeStringLexing()
{
    CHECK_ONE_COMMENT(R"lex(auto a = u8"//x"; auto b = u"//y"; auto c = U"//z"; auto d = L"//w"; // trailing)lex", CommentKind::line, "// trailing");
}

void encodingPrefixesDoNotChangeCharLexing()
{
    CHECK_ONE_COMMENT(R"lex(auto a = u8'x'; auto b = u'y'; auto c = U'z'; auto d = L'w'; // trailing)lex", CommentKind::line, "// trailing");
}

// One separator each: with two, the apostrophes pair into a closed character literal and the test
// passes even when separators are not handled.
void digitSeparatorBeforeDigitIsNotACharLiteral()
{
    CHECK_ONE_COMMENT(R"lex(int x = 1'000; // c)lex", CommentKind::line, "// c");
}

void digitSeparatorBeforeLetterIsNotACharLiteral()
{
    CHECK_ONE_COMMENT(R"lex(int y = 0x1'F; // hex)lex", CommentKind::line, "// hex");
}

void rawStringWithCustomDelimiterProtectsCloseParenQuoteAndCommentMarkers()
{
    CHECK_ONE_COMMENT(R"rawtest(auto s = R"tag(has )" and /* and // inside)tag"; // real comment)rawtest", CommentKind::line, "// real comment");
}

void rawStringSpanningLinesIsOneLiteral()
{
    constexpr std::string_view source = R"rawtest(auto s = R"(line one
line two // not a comment
line three)"; // real comment)rawtest";
    CHECK_ONE_COMMENT(source, CommentKind::line, "// real comment");
}

void identifierEndingInRIsNotARawStringPrefix()
{
    constexpr std::string_view source = R"lex(auto s = FOOR"x" /* real block */ // real line)lex";
    std::vector<Comment> comments = lex(source);
    CHECK(comments.size() == 2);
    if (comments.size() != 2)
        return;
    CHECK(commentText(source, comments[0]) == "/* real block */");
    CHECK(commentText(source, comments[1]) == "// real line");
}

void blockCommentSpanningLinesIgnoresLineCommentMarker()
{
    CHECK_ONE_COMMENT("/* line one\n// not a real comment\nline three */\ncode;", CommentKind::block, "/* line one\n// not a real comment\nline three */");
}

void lineCommentIgnoresBlockCommentMarkers()
{
    CHECK_ONE_COMMENT("// look, /* not a block */ comment\ncode;", CommentKind::line, "// look, /* not a block */ comment");
}

void backslashNewlineContinuesLineComment()
{
    CHECK_ONE_COMMENT("// first \\\nsecond \\\nthird\ncode;", CommentKind::line, "// first \\\nsecond \\\nthird");
}

void unterminatedBlockCommentIsANamedError()
{
    auto result = findComments("code;\n/* never closes");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "unterminated /* comment starting at line 2");
}

void unterminatedRawStringIsANamedError()
{
    auto result = findComments("code;\nauto s = R\"(never closes");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "unterminated raw string starting at line 2");
}

void rawStringDelimiterWithASpaceIsANamedError()
{
    auto result = findComments("auto s = R\"a b(x)a b\";");
    CHECK(!result.has_value());
    if (!result)
        CHECK(result.error() == "invalid raw string delimiter at line 1");
}

void emptyInputHasNoComments()
{
    CHECK(lex("").empty());
}

// Real comments, a second fixture source beside the hand-written cases. They carry apostrophes
// inside comments (can't, don't, N'_), which must not start character literals.

void realBlockComment()
{
    // Verbatim from a real C source file.
    constexpr std::string_view source = R"cv1(/* True iff [vp.x, vp.x+vp.w) x [vp.y, vp.y+vp.h) lies entirely within
 * the target image. Compares in int64_t so negative offsets and the
 * signed/unsigned mix (x/y are int32_t, w/h and img->w/h are uint32_t)
 * can't overflow or misbehave under /W4. */)cv1";
    CHECK_ONE_COMMENT(source, CommentKind::block, source);
}

void realLineComments()
{
    // Verbatim from a real C++ header.
    constexpr std::string_view source = R"mat1(// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the
// Windows min/max macros don't collide with the min()/max() free functions below.)mat1";
    std::vector<Comment> comments = lex(source);
    CHECK(comments.size() == 2);
    if (comments.size() != 2)
        return;
    CHECK(commentText(source, comments[0]) == "// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the");
    CHECK(commentText(source, comments[1]) == "// Windows min/max macros don't collide with the min()/max() free functions below.");
}

void realFormulaComment()
{
    // Verbatim from a real C++ source file.
    constexpr std::string_view source = R"geom1(/* First derivative from the degree-1 basis (NURBS Book eq. 2.9):
       N'_{i,p}(t) = p/(k_{i+p}-k_i) N_{i,p-1}(t) - p/(k_{i+p+1}-k_{i+1}) N_{i+1,p-1}(t) */)geom1";
    CHECK_ONE_COMMENT(source, CommentKind::block, source);
}

// Comment-reflow units: grouping comments into units and paragraphs, and classifying protection.

namespace {
// Finds the comment units in source, recording a failed check if it cannot be lexed.
std::vector<CommentUnit> lexUnits(std::string_view source)
{
    auto result = findCommentUnits(source);
    CHECK(result.has_value());
    return result ? std::move(*result) : std::vector<CommentUnit>{};
}

// The sole paragraph of source's sole comment unit. Records failed checks (at the calling test's
// line) if there is not exactly one unit holding exactly one paragraph; returns nothing then.
std::optional<Paragraph> soleParagraph(std::string_view source, int line)
{
    std::vector<CommentUnit> units = lexUnits(source);
    check(units.size() == 1, "exactly one comment unit", __FILE__, line);
    if (units.size() != 1)
        return std::nullopt;
    check(units[0].paragraphs.size() == 1, "exactly one paragraph", __FILE__, line);
    if (units[0].paragraphs.size() != 1)
        return std::nullopt;
    return units[0].paragraphs[0];
}

#define SOLE_PARAGRAPH(source) soleParagraph(source, __LINE__)
} // namespace

// --- Unit grouping ---

void lineRunSplitsWhenMarkerChanges()
{
    std::vector<CommentUnit> units = lexUnits("// a\n// b\n/// c\n");
    CHECK(units.size() == 2);
    if (units.size() != 2)
        return;
    CHECK(units[0].prefix == "//");
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 2);
    CHECK(units[1].prefix == "///");
    CHECK(units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1);
}

void lineRunSplitsWhenIndentationChanges()
{
    std::vector<CommentUnit> units = lexUnits("// a\n    // b\n");
    CHECK(units.size() == 2);
}

void trailingLineCommentIsExcludedFromUnits()
{
    std::vector<CommentUnit> units = lexUnits("// a\ncode(); // b\n// c\n");
    CHECK(units.size() == 2);
    if (units.size() != 2)
        return;
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1);
    if (units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1)
        CHECK(units[0].paragraphs[0].lines[0].text == "a");
    CHECK(units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1);
    if (units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1)
        CHECK(units[1].paragraphs[0].lines[0].text == "c");
}

void trailingBlockCommentIsExcludedFromUnits()
{
    std::vector<CommentUnit> units = lexUnits("code(); /* x */\n/* y */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1);
    if (units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1)
        CHECK(units[0].paragraphs[0].lines[0].text == "y");
}

void blockCommentWithCodeAfterCloseIsExcludedFromUnits()
{
    std::vector<CommentUnit> units = lexUnits("/* x */ code();\n/* y */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1);
    if (units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1)
        CHECK(units[0].paragraphs[0].lines[0].text == "y");
}

void backslashContinuedLineCommentIsExcludedAndEndsARun()
{
    std::vector<CommentUnit> units = lexUnits("// a\n// first \\\nsecond\n// b\n");
    CHECK(units.size() == 2);
    if (units.size() != 2)
        return;
    CHECK(units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1);
    if (units[0].paragraphs.size() == 1 && units[0].paragraphs[0].lines.size() == 1)
        CHECK(units[0].paragraphs[0].lines[0].text == "a");
    CHECK(units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1);
    if (units[1].paragraphs.size() == 1 && units[1].paragraphs[0].lines.size() == 1)
        CHECK(units[1].paragraphs[0].lines[0].text == "b");
}

void oneLineBlockIsASingleUnit()
{
    std::vector<CommentUnit> units = lexUnits("/* single line text */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].kind == CommentKind::block);
    CHECK(units[0].opener == "/*");
    CHECK(units[0].prefix == "");
    CHECK(units[0].paragraphs.size() == 1);
    if (units[0].paragraphs.size() == 1) {
        CHECK(units[0].paragraphs[0].lines.size() == 1);
        if (units[0].paragraphs[0].lines.size() == 1)
            CHECK(units[0].paragraphs[0].lines[0].text == "single line text");
    }
}

void blockClosingOnItsOwnLineHasNoEmptyTrailingContentLine()
{
    std::vector<CommentUnit> units = lexUnits("/* text\n */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 1);
    if (units[0].paragraphs.size() == 1) {
        CHECK(units[0].paragraphs[0].lines.size() == 1);
        if (units[0].paragraphs[0].lines.size() == 1)
            CHECK(units[0].paragraphs[0].lines[0].text == "text");
    }
}

void blockClosingOnTheLastTextLineKeepsThatLinesText()
{
    std::vector<CommentUnit> units = lexUnits("/* first\n * last text */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].prefix == "*");
    CHECK(units[0].paragraphs.size() == 1);
    if (units[0].paragraphs.size() != 1)
        return;
    CHECK(units[0].paragraphs[0].lines.size() == 2);
    if (units[0].paragraphs[0].lines.size() == 2) {
        CHECK(units[0].paragraphs[0].lines[0].text == "first");
        CHECK(units[0].paragraphs[0].lines[1].text == "last text");
    }
}

void openerIsStarStarForDoubleStarOpener()
{
    std::vector<CommentUnit> units = lexUnits("/** doc */\n");
    CHECK(units.size() == 1);
    if (units.size() == 1)
        CHECK(units[0].opener == "/**");
}

void openerIsStarForTripleStarOpener()
{
    std::vector<CommentUnit> units = lexUnits("/*** banner ***/\n");
    CHECK(units.size() == 1);
    if (units.size() == 1)
        CHECK(units[0].opener == "/*");
}

// --- Paragraph splitting ---

void lineRunParagraphsSplitAtEmptyCommentLine()
{
    std::vector<CommentUnit> units = lexUnits("// first\n// second\n//\n// third\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 2);
    if (units[0].paragraphs.size() != 2)
        return;
    CHECK(units[0].paragraphs[0].lines.size() == 2);
    CHECK(units[0].paragraphs[1].lines.size() == 1);
    if (units[0].paragraphs[1].lines.size() == 1)
        CHECK(units[0].paragraphs[1].lines[0].text == "third");
}

void blockParagraphsSplitAtEmptyContinuationLine()
{
    std::vector<CommentUnit> units = lexUnits("/* first\n * second\n *\n * third\n */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 2);
    if (units[0].paragraphs.size() != 2)
        return;
    CHECK(units[0].paragraphs[0].lines.size() == 2);
    CHECK(units[0].paragraphs[1].lines.size() == 1);
    if (units[0].paragraphs[1].lines.size() == 1)
        CHECK(units[0].paragraphs[1].lines[0].text == "third");
}

// --- Protection: one test per category, with contrastive "left none" cases where the rule is
// subtle (indented +1 vs +2, one run of two spaces vs two runs, a label on the first line vs
// later). ---

void indentedByTwoColumnsIsProtected()
{
    auto paragraph = SOLE_PARAGRAPH("// text\n//   more\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::indented);
}

void indentedByOnlyOneColumnIsNotProtected()
{
    auto paragraph = SOLE_PARAGRAPH("// text\n//  more\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
}

void twoRunsOfDoubleSpacesAreProtectedAsTable()
{
    auto paragraph = SOLE_PARAGRAPH("// alpha  beta  gamma\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::table);
}

// A paragraph set 2+ columns deeper than the comment's body text is an indented block, left as
// written; the body's own paragraphs are not.
void paragraphIndentedPastTheCommentsTextIsProtected()
{
    std::vector<CommentUnit> units = lexUnits("/* Usage\n"
                                              " *\n"
                                              " *   run --fast input output\n"
                                              " *   run --slow input output\n"
                                              " */\n");
    CHECK(units.size() == 1 && units[0].paragraphs.size() == 2);
    if (units.size() == 1 && units[0].paragraphs.size() == 2) {
        CHECK(units[0].paragraphs[0].protection == Protection::none);
        CHECK(units[0].paragraphs[1].protection == Protection::indented);
    }
}

// One gap of two spaces aligns a two-column table; two spaces after a sentence's end are prose.
void oneAlignedGapIsProtectedAsTable()
{
    auto paragraph = SOLE_PARAGRAPH("// alpha  beta gamma\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::table);
}

void doubleSpaceAfterASentenceIsNotATable()
{
    auto paragraph = SOLE_PARAGRAPH("// One sentence.  Another one?  A third!  Then: done\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
}

void bannerProtectsATenCharRuler()
{
    auto paragraph = SOLE_PARAGRAPH("// ==========\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::banner);
}

void codeProtectsALineEndingInSemicolon()
{
    auto paragraph = SOLE_PARAGRAPH("// x = compute();\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::code);
}

void numberedProtectsADigitDotItem()
{
    auto paragraph = SOLE_PARAGRAPH("// 1. first step\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::numbered);
}

void introProtectsAColonBeforeABulletList()
{
    auto paragraph = SOLE_PARAGRAPH("// Rules:\n// - one\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::intro);
}

void bulletProtectsADashItem()
{
    auto paragraph = SOLE_PARAGRAPH("// - one item\n// - two item\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::bullet);
}

void urlProtectsAnHttpLink()
{
    auto paragraph = SOLE_PARAGRAPH("// see https://example.com/docs for details\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::url);
}

void labelWordOnFirstLineDoesNotProtect()
{
    // Verbatim from a real C++ header. NOTE is both the paragraph's first word and its first line,
    // so the label rule (which excludes the first line) does not fire; the paragraph is left
    // eligible for reflow.
    auto paragraph = SOLE_PARAGRAPH(
        "// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the\n"
        "// Windows min/max macros don't collide with the min()/max() free functions below.\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
}

void labelWordOnLaterLineProtects()
{
    auto paragraph = SOLE_PARAGRAPH("// continues here\n// NOTE: watch this\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::label);
}

void directiveLineProtectsEveryParagraphInTheUnit()
{
    std::vector<CommentUnit> units =
        lexUnits("// clang-format off\n//\n// prose paragraph that would otherwise be eligible for reflow\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 2);
    for (const Paragraph& p : units[0].paragraphs)
        CHECK(p.protection == Protection::directive);
}

void mixedContinuationPrefixProtectsEveryParagraphInTheUnit()
{
    // "gamma" is a genuine unprefixed line among star-prefixed ones (not merely a bare closing
    // "*/", which the prefix-style tally ignores as carrying no style of its own).
    std::vector<CommentUnit> units = lexUnits("/* alpha\n * beta\ngamma\n *\n * delta\n*/\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 2);
    for (const Paragraph& p : units[0].paragraphs)
        CHECK(p.protection == Protection::mixedPrefix);
}

// --- Hard breaks ---

void hardBreakNeedsAnEarlyLineThatEndsASentence()
{
    // Widths 13, 8, 37 (widest). Line 0 ends a sentence and its next word ("early") would have
    // fitted: a break. Line 1's next word ("x") would also have fitted, but "early" ends no
    // sentence: no break.
    auto paragraph = SOLE_PARAGRAPH("// ends here.\n// early\n// x aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n");
    if (!paragraph)
        return;
    CHECK(paragraph->breakAfter.size() == 3);
    if (paragraph->breakAfter.size() != 3)
        return;
    CHECK(paragraph->breakAfter[0] == true);
    CHECK(paragraph->breakAfter[1] == false);
    CHECK(paragraph->breakAfter[2] == false);
}

void closingTailDoesNotWidenTheWidestLine()
{
    // Widths to the end of the text: 11 and 12. "bb." ends a sentence, but "c" would only have
    // fitted if the closing " */" counted (width 15): no break.
    auto paragraph = SOLE_PARAGRAPH("/* aaaa bb.\n   c ddddddd */\n");
    if (!paragraph)
        return;
    CHECK(paragraph->breakAfter.size() == 2);
    if (paragraph->breakAfter.size() == 2)
        CHECK(paragraph->breakAfter[0] == false);
}

void realHardBreakAfterIndependentSentence()
{
    // Verbatim from a real C++ header.
    auto paragraph = SOLE_PARAGRAPH(
        "    /* Are these `count` points (2 <= count <= dim) affinely independent -- do\n"
        "       they span a (count-1)-dimensional affine subspace? begin() needs this for\n"
        "       the seed PREFIX, before it has kSimplexSize points and can call orient()\n"
        "       at all. In 2D there is exactly one prefix case, count == 2: two points\n"
        "       are independent iff they are distinct.\n"
        "       A 3D TetTraits must additionally answer count == 3 (the third point must\n"
        "       not be collinear with the first two), which is why this is a traits hook\n"
        "       rather than coordinate arithmetic inlined into DelaunayMesh. Exact\n"
        "       comparison, consistent with the rest of the predicate layer: no epsilon. */\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
    CHECK(paragraph->lines.size() == 9);
    if (paragraph->lines.size() != 9)
        return;
    CHECK(paragraph->lines[4].text == "are independent iff they are distinct.");
    CHECK(paragraph->breakAfter.size() == 9);
    if (paragraph->breakAfter.size() == 9) {
        CHECK(paragraph->breakAfter[4] == true);
        CHECK(paragraph->breakAfter[8] == false);
    }
}

void realHardBreakAfterFormulaColon()
{
    // Verbatim from a real C++ source file.
    auto paragraph = SOLE_PARAGRAPH(
        "    /* First derivative from the degree-1 basis (NURBS Book eq. 2.9):\n"
        "       N'_{i,p}(t) = p/(k_{i+p}-k_i) N_{i,p-1}(t) - p/(k_{i+p+1}-k_{i+1}) N_{i+1,p-1}(t) */\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::none);
    CHECK(paragraph->lines.size() == 2);
    if (paragraph->lines.size() != 2)
        return;
    CHECK(paragraph->lines[0].text == "First derivative from the degree-1 basis (NURBS Book eq. 2.9):");
    CHECK(paragraph->breakAfter.size() == 2);
    if (paragraph->breakAfter.size() == 2) {
        CHECK(paragraph->breakAfter[0] == true);
        CHECK(paragraph->breakAfter[1] == false);
    }
}

// --- Real fixtures: doxygen and a table/diagram ---

void realDoxygenParamBlockIsProtected()
{
    // Verbatim from a real C header.
    std::vector<CommentUnit> units = lexUnits(
        "/** @brief Rotate q and k in place for positions pos0..pos0+T-1.\n"
        " *\n"
        " *  Exposed for `tests` only; the model calls it internally. A separate pass\n"
        " *  over q and k rather than something fused into attention, deliberately:\n"
        " *  attention is the largest hand-written kernel in the CUDA port and this\n"
        " *  does not touch it.\n"
        " *\n"
        " *  @param x    (B,T,H,HS) q with H=NH, or k with H=NKV\n"
        " *  @param pos0 absolute position of t=0. Not 0 with a KV cache\n"
        " *  @param inv  0 rotates by +angle, 1 by -angle (the backward)\n"
        " */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].opener == "/**");
    CHECK(units[0].prefix == "*");
    CHECK(units[0].paragraphs.size() == 3);
    if (units[0].paragraphs.size() != 3)
        return;
    CHECK(units[0].paragraphs[2].lines.size() == 3);
    // The gap aligning "x" with "pos0" and "inv" matches the table rule, which comes before
    // doxygen.
    CHECK(units[0].paragraphs[2].protection == Protection::table);
}

void doxygenProtectsAParamTag()
{
    auto paragraph = SOLE_PARAGRAPH("// @param x the input\n");
    if (!paragraph)
        return;
    CHECK(paragraph->protection == Protection::doxygen);
}

void realNotationTableIsProtected()
{
    // Verbatim excerpt from a real C header: the "paper (spec)/code/is" table inside a longer /* */
    // block.
    std::vector<CommentUnit> units = lexUnits(
        "/*\n"
        " *   paper (spec)   code        is\n"
        " *   ------------   ---------   -----------------------------------------\n"
        " *   n              N, or B*T   rows: every position of every sequence\n"
        " *   d              C           model width, the residual stream\n"
        " *   d_h            HS = C/NH   head width\n"
        " *   h              NH          query heads\n"
        " */\n");
    CHECK(units.size() == 1);
    if (units.size() != 1)
        return;
    CHECK(units[0].paragraphs.size() == 1);
    if (units[0].paragraphs.size() != 1)
        return;
    CHECK(units[0].paragraphs[0].lines.size() == 6);
    CHECK(units[0].paragraphs[0].protection == Protection::table);
}

namespace {
// A single range covering any file's lines (design "Changed-lines mode": whole-file callers pass a
// range covering every line), for tests of reflowComments that predate ranges and are not about
// them.
constexpr LineRange wholeFileRange[] = { LineRange{ 1, std::numeric_limits<int>::max() } };

// --- Comment reflow (design rule 6, 100 columns) ---

// Checks that reflowComments(source, wholeFileRange) succeeds and equals expected exactly.
void checkReflow(std::string_view source, std::string_view expected, int line)
{
    auto result = reflowComments(source, wholeFileRange);
    check(result.has_value(), "reflowComments succeeded", __FILE__, line);
    if (!result)
        return;
    check(*result == expected, "reflowComments result", __FILE__, line);
}

#define CHECK_REFLOW(source, expected) checkReflow(source, expected, __LINE__)
} // namespace

void lineRunJoinsIntoFewerLines()
{
    CHECK_REFLOW("// short\n// words\n", "// short words\n");
}

// A block whose opening line is bare: the paragraph's own first line already carries the "*"
// continuation style, so that same style is also the paragraph's first-output-line prefix.
void starBlockContinuationLineKeepsStarPrefix()
{
    CHECK_REFLOW("/*\n"
                 " * AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA "
                 "AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA */\n",
                 "/*\n"
                 " * AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA\n"
                 " * AAAAAAAAAA AAAAAAAAAA */\n");
}

// Same shape, but the block's continuation lines carry no "*": plain indentation is the prefix.
void unprefixedBlockContinuationLineKeepsPlainPrefix()
{
    CHECK_REFLOW("/*\n"
                 "   AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA "
                 "AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA */\n",
                 "/*\n"
                 "   AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA AAAAAAAAAA\n"
                 "   AAAAAAAAAA AAAAAAAAAA */\n");
}

// The paragraph starts on the block's own opening physical line: its first output line uses the
// opener bytes ("/* "), every later line the block's "*" continuation prefix. Also exercises a hard
// break (design rule 5): the original break after "three." survives the rewrap.
void paragraphOnBlocksFirstLineUsesOpenerThenContinuationPrefix()
{
    CHECK_REFLOW("/* one two three.\n"
                 " * BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB "
                 "BBBBBBBBBB BBBBBBBBBB */\n",
                 "/* one two three.\n"
                 " * BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB BBBBBBBBBB\n"
                 " * BBBBBBBBBB */\n");
}

// The author's early break at "short." (it ends a sentence, and its next word would have fitted) is
// kept: the fill never crosses it, so "next word here" joins the line after it, but not "short.".
void hardBreakIsKept()
{
    CHECK_REFLOW("// short.\n// next word here\n// aaaaaaaaaaaaaaaaaaaa\n",
                 "// short.\n// next word here aaaaaaaaaaaaaaaaaaaa\n");
}

// A word too long for an empty line still gets a line to itself; words are never split.
void wordLongerThanWidthIsAloneOnItsLine()
{
    CHECK_REFLOW("// short " + std::string(105, 'A') + " end\n",
                 "// short\n// " + std::string(105, 'A') + "\n// end\n");
}

// The " */" sharing the last line counts toward its 100 columns (design rule 6): here the last word
// does not fit alongside it, so the word moves to a new line and the tail follows it.
void closingTailForcesLastWordToNewLine()
{
    CHECK_REFLOW("/* " + std::string(90, 'X') + " ab cd */\n",
                 "/* " + std::string(90, 'X') + " ab\n   cd */\n");
}

// Hand-aligned tables in a block comment, each shape forge's reflow once joined into prose: a
// formula table, an id table, a definition list.
void alignedCommentTablesAreLeftAsWritten()
{
    const std::string tables = "/*\n"
                               " * The layer's backward pass:\n"
                               " *\n"
                               " *      dx = dy @ w           the forward shape\n"
                               " *      dw += dy^T @ x        the weight's shape\n"
                               " *\n"
                               " * Codes\n"
                               " *\n"
                               " *   0 .. 127     ASCII, as is\n"
                               " *   128          end of input\n"
                               " *\n"
                               " * Shapes\n"
                               " *\n"
                               " *   op(A) is M x K   (A is K x M when ta)\n"
                               " *   op(B) is K x N   (B is N x K when tb)\n"
                               " */\n";
    CHECK_REFLOW(tables, tables);
}

// Indented commands and an indented formula at an 80-column limit: the fill joined the commands
// into one another and split the formula, whose line is over the limit, mid-expression.
void indentedBlocksAreNeitherFilledNorBroken()
{
    const std::string source =
        "/* build.c: how to build the tool.\n"
        " *\n"
        " *   cl /nologo /std:c11 /O2 /openmp /DTOOL_PROFILE build.c core.c /Fe:buildtool.exe\n"
        " *   cc -O2 -std=c11 -fopenmp -DTOOL_PROFILE -o build build.c core.c -lm\n"
        " *\n"
        " * The kernel computes, for every j below n,\n"
        " *\n"
        " *      c[j] = (load ? c[j] : 0) + sum over k in [k0,k1) of A[k*ak] * B[k*bk + j]\n"
        " */\n";
    auto result = reflowComments(source, wholeFileRange, 80);
    CHECK(result && *result == source);
}

void protectedParagraphIsUntouched()
{
    CHECK_REFLOW("// - first bullet item here\n// - second bullet item here\n",
                 "// - first bullet item here\n// - second bullet item here\n");
}

void codeOutsideCommentsIsUntouched()
{
    CHECK_REFLOW("int x = 1;\n// short\n// words\nint y = 2;\n", "int x = 1;\n// short words\nint y = 2;\n");
}

void tabInPrefixIsCopiedAsTab()
{
    CHECK_REFLOW("\t// short\n\t// words\n", "\t// short words\n");
}

// reflowComments of its own output returns it unchanged, on the three real fixtures below.
void idempotenceOnRealFixtures()
{
    std::string_view sources[] = {
        // Verbatim from a real C source file.
        "/* True iff [vp.x, vp.x+vp.w) x [vp.y, vp.y+vp.h) lies entirely within\n"
        " * the target image. Compares in int64_t so negative offsets and the\n"
        " * signed/unsigned mix (x/y are int32_t, w/h and img->w/h are uint32_t)\n"
        " * can't overflow or misbehave under /W4. */\n",
        // Verbatim from a real C++ header.
        "// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the\n"
        "// Windows min/max macros don't collide with the min()/max() free functions below.\n",
        // Verbatim from a real C++ header.
        "    /* Are these `count` points (2 <= count <= dim) affinely independent -- do\n"
        "       they span a (count-1)-dimensional affine subspace? begin() needs this for\n"
        "       the seed PREFIX, before it has kSimplexSize points and can call orient()\n"
        "       at all. In 2D there is exactly one prefix case, count == 2: two points\n"
        "       are independent iff they are distinct.\n"
        "       A 3D TetTraits must additionally answer count == 3 (the third point must\n"
        "       not be collinear with the first two), which is why this is a traits hook\n"
        "       rather than coordinate arithmetic inlined into DelaunayMesh. Exact\n"
        "       comparison, consistent with the rest of the predicate layer: no epsilon. */\n",
    };
    for (std::string_view source : sources) {
        auto once = reflowComments(source, wholeFileRange);
        CHECK(once.has_value());
        if (!once)
            continue;
        auto twice = reflowComments(*once, wholeFileRange);
        CHECK(twice.has_value());
        if (twice)
            CHECK(*twice == *once);
    }
}

// --- Golden cases: the design doc's three real examples, worked out by the rules (not copied from
// the doc, whose outputs predate rule 5's hard breaks and rule 6's " */" budget). ---

void reflowsRealBlockComment()
{
    // Verbatim from a real C source file.
    CHECK_REFLOW("/* True iff [vp.x, vp.x+vp.w) x [vp.y, vp.y+vp.h) lies entirely within\n"
                 " * the target image. Compares in int64_t so negative offsets and the\n"
                 " * signed/unsigned mix (x/y are int32_t, w/h and img->w/h are uint32_t)\n"
                 " * can't overflow or misbehave under /W4. */\n",
                 "/* True iff [vp.x, vp.x+vp.w) x [vp.y, vp.y+vp.h) lies entirely within the target image. "
                 "Compares in\n"
                 " * int64_t so negative offsets and the signed/unsigned mix (x/y are int32_t, w/h and "
                 "img->w/h are\n"
                 " * uint32_t) can't overflow or misbehave under /W4. */\n");
}

void reflowsRealLineComments()
{
    // Verbatim from a real C++ header.
    CHECK_REFLOW("// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the\n"
                 "// Windows min/max macros don't collide with the min()/max() free functions below.\n",
                 "// NOTE: if you include this alongside <Windows.h>, define NOMINMAX first so the Windows "
                 "min/max\n"
                 "// macros don't collide with the min()/max() free functions below.\n");
}

void reflowsRealKeepsBreakAfterDistinctSentence()
{
    // Verbatim from a real C++ header. The break after "are independent iff they are distinct."
    // (design rule 5) must stay.
    CHECK_REFLOW("    /* Are these `count` points (2 <= count <= dim) affinely independent -- do\n"
                 "       they span a (count-1)-dimensional affine subspace? begin() needs this for\n"
                 "       the seed PREFIX, before it has kSimplexSize points and can call orient()\n"
                 "       at all. In 2D there is exactly one prefix case, count == 2: two points\n"
                 "       are independent iff they are distinct.\n"
                 "       A 3D TetTraits must additionally answer count == 3 (the third point must\n"
                 "       not be collinear with the first two), which is why this is a traits hook\n"
                 "       rather than coordinate arithmetic inlined into DelaunayMesh. Exact\n"
                 "       comparison, consistent with the rest of the predicate layer: no epsilon. */\n",
                 "    /* Are these `count` points (2 <= count <= dim) affinely independent -- do they span a\n"
                 "       (count-1)-dimensional affine subspace? begin() needs this for the seed PREFIX, before it has\n"
                 "       kSimplexSize points and can call orient() at all. In 2D there is exactly one prefix case,\n"
                 "       count == 2: two points are independent iff they are distinct.\n"
                 "       A 3D TetTraits must additionally answer count == 3 (the third point must not be collinear\n"
                 "       with the first two), which is why this is a traits hook rather than coordinate arithmetic\n"
                 "       inlined into DelaunayMesh. Exact comparison, consistent with the rest of the predicate layer:\n"
                 "       no epsilon. */\n");
}
// A block paragraph's continuation prefix comes from its own lines, not from another paragraph
// whose lines the reflow merges away; otherwise a second pass rewrites it (seen in a real C source
// file).
void continuationPrefixSurvivesASecondPass()
{
    constexpr std::string_view source = "/* one two\n"
                                        " * three\n"
                                        " *\n"
                                        " *   - a bullet item that is protected\n"
                                        " *\n"
                                        " * alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi omicron pi rho sigma tau\n"
                                        " * upsilon phi chi psi omega */\n";
    auto once = reflowComments(source, wholeFileRange);
    CHECK(once.has_value());
    if (!once)
        return;
    auto twice = reflowComments(*once, wholeFileRange);
    CHECK(twice.has_value());
    if (twice)
        CHECK(*twice == *once);
}

// --- reflowComments' ranges (design "Changed-lines mode"). ---

// Two paragraphs, each on its own line-comment run so a blank source line separates them; a range
// touching only the second paragraph's last line still reflows that whole paragraph (design
// "Changed-lines mode" reflows the paragraphs that overlap a range), and the first stays untouched.
void reflowRangeTouchingOnlyTheSecondParagraphsLastLineReflowsOnlyIt()
{
    std::string_view source = "// alpha one\n"
                              "// alpha two\n"
                              "\n"
                              "// beta one\n"
                              "// beta two\n";
    LineRange ranges[] = { { 5, 5 } };
    auto result = reflowComments(source, ranges);
    CHECK(result.has_value());
    if (result)
        CHECK(*result == "// alpha one\n// alpha two\n\n// beta one beta two\n");
}

void reflowWithEmptyRangesChangesNothing()
{
    std::string_view source = "// alpha one\n"
                              "// alpha two\n"
                              "\n"
                              "// beta one\n"
                              "// beta two\n";
    auto result = reflowComments(source, std::span<const LineRange>());
    CHECK(result.has_value());
    if (result)
        CHECK(*result == source);
}
