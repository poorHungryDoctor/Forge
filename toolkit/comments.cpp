// forge's comment lexer, used by `forge format`'s comment reflow.
#include "forge.h"

#include <algorithm>
#include <optional>

namespace
{
// Whether c is a decimal digit.
bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}

// Whether c is an ASCII letter.
bool isLetter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Whether c can start an identifier.
bool isIdentStart(char c)
{
    return isLetter(c) || c == '_';
}

// Whether c can continue an identifier once started.
bool isIdentContinue(char c)
{
    return isLetter(c) || isDigit(c) || c == '_';
}

// Whether ident is exactly one of the raw-string prefixes (R, LR, u8R, uR, UR); a longer
// identifier that merely ends in R (FOOR) is not a prefix, per the grammar's maximal munch.
bool isRawStringPrefix(std::string_view ident)
{
    return ident == "R" || ident == "LR" || ident == "u8R" || ident == "uR" || ident == "UR";
}

// Adds the newlines in source[from, to) to line, so errors name the line a construct started on.
void addNewlines(std::string_view source, std::size_t from, std::size_t to, int& line)
{
    line += static_cast<int>(std::count(source.begin() + from, source.begin() + to, '\n'));
}

// Scans one identifier starting at start (already known to satisfy isIdentStart).
// Returns the index just past its last character.
std::size_t scanIdentifier(std::string_view source, std::size_t start)
{
    std::size_t i = start + 1;
    while (i < source.size() && isIdentContinue(source[i]))
        ++i;
    return i;
}

// Scans one pp-number starting at start (a digit, or '.' followed by a digit). It continues over
// digits, letters, '_', '.' and digit separators (a ' followed by a digit or letter), which keeps
// 1'000 and 0x1'F from being read as a character literal starting at the '. An exponent sign
// (1e+5) ends the scan early, which is harmless here: the digits after the sign start a new
// pp-number. Returns the index just past the pp-number.
std::size_t scanPpNumber(std::string_view source, std::size_t start)
{
    std::size_t n = source.size();
    std::size_t i = start + 1;
    while (i < n)
    {
        char c = source[i];
        if (isDigit(c) || isLetter(c) || c == '_' || c == '.')
            ++i;
        else if (c == '\'' && i + 1 < n && (isDigit(source[i + 1]) || isLetter(source[i + 1])))
            i += 2;
        else
            break;
    }
    return i;
}

// Scans an ordinary string or character literal starting at quoteAt (the index of the opening
// quote). quote: '"' or '\''. Backslash escapes and backslash-newline continuations are skipped
// over; an unescaped newline ends an unterminated literal at that line end rather than erroring,
// so one stray quote in ill-formed code cannot derail the rest of the file. Returns the index just
// past the literal: after its closing quote, at the newline that cut it short, or at the end.
std::size_t lexOrdinaryLiteral(std::string_view source, std::size_t quoteAt, char quote)
{
    std::size_t n = source.size();
    std::size_t pos = quoteAt + 1;
    while (pos < n)
    {
        char c = source[pos];
        if (c == '\\')
        {
            if (pos + 1 < n)
            {
                pos += 2;
                continue;
            }
            ++pos;
            break;
        }
        if (c == quote)
        {
            ++pos;
            break;
        }
        if (c == '\n')
            break;
        ++pos;
    }
    return pos;
}

// Scans a // line comment starting at start (the index of its first '/'). A backslash
// immediately before the newline splices the next physical line into the same comment,
// repeatedly (translation phase 2). Appends the comment to comments. Returns the index just past
// it; the terminating newline, if any, is not part of the comment.
std::size_t scanLineComment(std::string_view source, std::size_t start, std::vector<Comment>& comments)
{
    std::size_t n = source.size();
    std::size_t pos = start + 2;
    while (pos < n)
    {
        if (source[pos] == '\\' && pos + 1 < n && source[pos + 1] == '\n')
        {
            pos += 2;
            continue;
        }
        if (source[pos] == '\n')
            break;
        ++pos;
    }
    comments.push_back(Comment{start, pos, CommentKind::line});
    return pos;
}

// Scans a /* */ block comment starting at start (the index of its '/'), ending at the first
// following "*/" with no regard for anything inside: a nested /* or // has no effect.
// line: the line start is on, for the error if the comment never closes. Appends the comment to
// comments on success. Returns the index just past the closing */, or the named error.
std::expected<std::size_t, std::string> scanBlockComment(std::string_view source, std::size_t start, int line,
                                                           std::vector<Comment>& comments)
{
    std::size_t closeAt = source.find("*/", start + 2);
    if (closeAt == std::string_view::npos)
        return std::unexpected("unterminated /* comment starting at line " + std::to_string(line));
    std::size_t end = closeAt + 2;
    comments.push_back(Comment{start, end, CommentKind::block});
    return end;
}

// Scans a raw string literal R"delim(...)delim" or a prefixed variant (LR, u8R, uR, UR).
// quoteAt: the index of its opening '"', just past the prefix. startLine: the line the prefix is
// on, for errors. The delimiter is 0-16 characters and excludes space, '(', ')', backslash, tab,
// vertical tab, form feed and newline; the content may hold )", /*, // and newlines, because the
// literal ends only at the exact sequence )delim". Returns the index just past the closing quote,
// or a named error for a bad delimiter or a missing terminator.
std::expected<std::size_t, std::string> lexRawString(std::string_view source, std::size_t quoteAt, int startLine)
{
    std::size_t n = source.size();
    std::size_t delimStart = quoteAt + 1;
    std::size_t pos = delimStart;
    while (pos < n && source[pos] != '(')
    {
        char d = source[pos];
        if (d == ' ' || d == ')' || d == '\\' || d == '\t' || d == '\v' || d == '\f' || d == '\n' ||
            pos - delimStart == 16)
        {
            return std::unexpected("invalid raw string delimiter at line " + std::to_string(startLine));
        }
        ++pos;
    }
    if (pos == n)
        return std::unexpected("unterminated raw string starting at line " + std::to_string(startLine));
    std::string terminator = ")";
    terminator += source.substr(delimStart, pos - delimStart);
    terminator += '"';
    std::size_t closeAt = source.find(terminator, pos + 1);
    if (closeAt == std::string_view::npos)
        return std::unexpected("unterminated raw string starting at line " + std::to_string(startLine));
    return closeAt + terminator.size();
}
} // namespace

std::expected<std::vector<Comment>, std::string> findComments(std::string_view source)
{
    std::vector<Comment> comments;
    std::size_t n = source.size();
    std::size_t i = 0;
    int line = 1;
    while (i < n)
    {
        char c = source[i];
        std::size_t next = i + 1;
        if (c == '/' && i + 1 < n && source[i + 1] == '/')
        {
            next = scanLineComment(source, i, comments);
        }
        else if (c == '/' && i + 1 < n && source[i + 1] == '*')
        {
            auto scanned = scanBlockComment(source, i, line, comments);
            if (!scanned)
                return std::unexpected(scanned.error());
            next = *scanned;
        }
        else if (isDigit(c) || (c == '.' && i + 1 < n && isDigit(source[i + 1])))
        {
            next = scanPpNumber(source, i);
        }
        else if (isIdentStart(c))
        {
            next = scanIdentifier(source, i);
            if (next < n && source[next] == '"' && isRawStringPrefix(source.substr(i, next - i)))
            {
                auto scanned = lexRawString(source, next, line);
                if (!scanned)
                    return std::unexpected(scanned.error());
                next = *scanned;
            }
        }
        else if (c == '"' || c == '\'')
        {
            next = lexOrdinaryLiteral(source, i, c);
        }
        addNewlines(source, i, next, line);
        i = next;
    }
    return comments;
}

namespace
{
// Columns text occupies, starting at column 0. A tab advances to the next multiple of 4; every
// other UTF-8 code point (a byte that is not a continuation byte 10xxxxxx) is one column.
int columnWidth(std::string_view text)
{
    int col = 0;
    for (char ch : text)
    {
        if (ch == '\t')
            col = (col / 4 + 1) * 4;
        else if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80)
            ++col;
    }
    return col;
}

// Start of the physical line containing offset.
std::size_t lineStartOf(std::string_view source, std::size_t offset)
{
    std::size_t pos = offset == 0 ? std::string_view::npos : source.rfind('\n', offset - 1);
    return pos == std::string_view::npos ? 0 : pos + 1;
}

// The '\n' ending the physical line containing offset, or source.size() on the last line.
std::size_t lineEndOf(std::string_view source, std::size_t offset)
{
    std::size_t pos = source.find('\n', offset);
    return pos == std::string_view::npos ? source.size() : pos;
}

// Whether source[from, to) holds only spaces and tabs.
bool isOnlyBlank(std::string_view source, std::size_t from, std::size_t to)
{
    return source.substr(from, to - from).find_first_not_of(" \t") == std::string_view::npos;
}

// The first offset in [from, to) that is not a space, or to.
std::size_t skipSpaces(std::string_view source, std::size_t from, std::size_t to)
{
    while (from < to && source[from] == ' ')
        ++from;
    return from;
}

// The end of source[from, to) once trailing spaces are removed.
std::size_t trimTrailingSpaces(std::string_view source, std::size_t from, std::size_t to)
{
    while (to > from && source[to - 1] == ' ')
        --to;
    return to;
}

// A unit line. lineBegin, lineEnd: the physical line. textBegin, textEnd: its comment text.
UnitLine makeLine(std::string_view source, std::size_t lineBegin, std::size_t lineEnd, std::size_t textBegin,
                  std::size_t textEnd)
{
    return UnitLine{lineBegin, lineEnd, source.substr(textBegin, textEnd - textBegin),
                    columnWidth(source.substr(lineBegin, textBegin - lineBegin))};
}

// Whether c is whitespace, as the protection rules' "then whitespace" means.
bool isSpaceChar(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

// Whether text holds a box-drawing character, U+2500-U+257F, which in UTF-8 is E2 94 xx or E2 95 xx.
bool containsBoxDrawing(std::string_view text)
{
    for (std::size_t i = 0; i + 2 < text.size(); ++i)
    {
        unsigned char lead = static_cast<unsigned char>(text[i]);
        unsigned char second = static_cast<unsigned char>(text[i + 1]);
        if (lead == 0xE2 && (second == 0x94 || second == 0x95))
            return true;
    }
    return false;
}

// Whether text, a comment line's text without its leading and trailing spaces, has a gap of 2+
// spaces between two words that does not follow a sentence's end (. ? ! or :): the mark of aligned
// columns. One gap is enough: a two-column table ("0 .. 127     ASCII" over "128          end of input")
// has only one per row, and the reflow joined such rows into prose. The fill also collapses every gap
// to one space, so it rewrote spacing that matters, such as a quoted "  \n". Two spaces after a
// sentence are a typing habit in prose, so they leave the paragraph free to fill. On a 23-file C tree
// whose comments wrap at about 76 of 80 columns, `forge format --all` under the old rule (two gaps
// on one line) gave 16 hunks this rule leaves as written: tables, usage lists, boxed section titles,
// formula lines and a quoted string; none was ordinary prose (2026-12-08).
bool hasAlignedGap(std::string_view text)
{
    for (std::size_t i = 1; i + 1 < text.size(); ++i) {
        if (text[i] != ' ' || text[i + 1] != ' ' || text[i - 1] == ' ')
            continue;
        if (std::string_view(".?!:").find(text[i - 1]) == std::string_view::npos)
            return true;
    }
    return false;
}

// The table/diagram rule: a pipe, an ASCII table or arrow mark, box drawing, or aligned columns.
bool isTableLine(std::string_view t)
{
    static constexpr std::string_view marks[] = {"|", "+--", "-->", "<--"};
    for (std::string_view mark : marks)
        if (t.find(mark) != std::string_view::npos)
            return true;
    return containsBoxDrawing(t) || hasAlignedGap(t);
}

// The banner/ruler rule: 10 or more consecutive copies of one of =-*/#~_.
bool isBanner(std::string_view t)
{
    std::size_t i = 0;
    while (i < t.size())
    {
        std::size_t j = i + 1;
        while (j < t.size() && t[j] == t[i])
            ++j;
        if (j - i >= 10 && std::string_view("=-*/#~_").find(t[i]) != std::string_view::npos)
            return true;
        i = j;
    }
    return false;
}

// The commented-out-code rule: ends in ; { or }, or starts a preprocessor directive or a return.
bool isCodeLine(std::string_view t)
{
    if (t.ends_with(';') || t.ends_with('{') || t.ends_with('}'))
        return true;
    if (t.starts_with("#include") || t.starts_with("#if") || t.starts_with("#define"))
        return true;
    return t.starts_with("return") && t.size() > 6 && isSpaceChar(t[6]);
}

// The numbered-item rule: digits then '.' or ')' ("1." "1)"), or one letter then ')' ("a)"),
// either optionally after '(' ("(1)" "(a)"); then whitespace.
bool isNumbered(std::string_view t)
{
    std::size_t start = t.starts_with('(') ? 1 : 0;
    std::size_t end = start;
    while (end < t.size() && isDigit(t[end]))
        ++end;
    bool digitForm = end > start && end < t.size() && (t[end] == '.' || t[end] == ')');
    bool letterForm = end == start && start + 1 < t.size() && isLetter(t[start]) && t[start + 1] == ')';
    std::size_t spaceAt = digitForm ? end + 1 : start + 2;
    return (digitForm || letterForm) && spaceAt < t.size() && isSpaceChar(t[spaceAt]);
}

// The Doxygen-tag rule: @ or \ then ASCII letters, then a non-word character or the end.
bool isDoxygen(std::string_view t)
{
    if (!t.starts_with('@') && !t.starts_with('\\'))
        return false;
    std::size_t i = 1;
    while (i < t.size() && isLetter(t[i]))
        ++i;
    return i > 1 && (i == t.size() || !isIdentContinue(t[i]));
}

// The bullet rule: -, * or + then whitespace.
bool isBullet(std::string_view t)
{
    return t.size() >= 2 && (t[0] == '-' || t[0] == '*' || t[0] == '+') && isSpaceChar(t[1]);
}

// The label rule: TODO, FIXME, NOTE, WARNING, HACK or XXX, then a non-word character or the end.
bool startsWithLabel(std::string_view t)
{
    static constexpr std::string_view words[] = {"TODO", "FIXME", "NOTE", "WARNING", "HACK", "XXX"};
    for (std::string_view word : words)
        if (t.starts_with(word) && (t.size() == word.size() || !isIdentContinue(t[word.size()])))
            return true;
    return false;
}

// The URL rule.
bool isUrlLine(std::string_view t)
{
    return t.find("http://") != std::string_view::npos || t.find("https://") != std::string_view::npos ||
           t.find("www.") != std::string_view::npos;
}

// The intro rule: t ends with ':' and the next line is a list item or starts further right.
// column: t's textColumn. next, nextColumn: the paragraph's next line and its textColumn.
bool isIntroLine(std::string_view t, int column, std::string_view next, int nextColumn)
{
    return t.ends_with(':') && (isBullet(next) || isNumbered(next) || nextColumn > column);
}

// Whether t is a tool directive, which protects its whole unit.
bool isDirectiveLine(std::string_view t)
{
    return t.find("clang-format off") != std::string_view::npos || t.find("clang-format on") != std::string_view::npos ||
           t.find("NOLINT") != std::string_view::npos || t.find("IWYU pragma") != std::string_view::npos ||
           t.starts_with("pragma") || t.starts_with("#pragma");
}

// The paragraph's protection from the per-line rules: the first rule, in Protection's order from
// indented to url, that any of its lines matches. lines: the paragraph's lines. unitColumn: the
// smallest textColumn in the paragraph's unit, where the comment's body text starts. A paragraph
// whose first line starts 2+ columns right of that is an indented block, as in Markdown: commands,
// formulas and code set off from the prose, which the fill joined and split. Such a paragraph is
// indented, as is one with a later line 2+ columns right of its own first line. The owner's call
// (2026-12-08): leaving an indented prose paragraph unfilled is harmless, joining commands is not.
// On a 23-file C tree this kept two build commands and a formula intact and left five indented
// prose list items unfilled.
Protection classifyParagraph(const std::vector<UnitLine>& lines, int unitColumn)
{
    auto lineMatches = [&](Protection rule, std::size_t k)
    {
        std::string_view t = lines[k].text;
        switch (rule)
        {
        case Protection::indented: return lines[k].textColumn >= (k == 0 ? unitColumn : lines[0].textColumn) + 2;
        case Protection::table: return isTableLine(t);
        case Protection::banner: return isBanner(t);
        case Protection::code: return isCodeLine(t);
        case Protection::numbered: return isNumbered(t);
        case Protection::doxygen: return isDoxygen(t);
        case Protection::intro: return k + 1 < lines.size() && isIntroLine(t, lines[k].textColumn, lines[k + 1].text, lines[k + 1].textColumn);
        case Protection::bullet: return isBullet(t);
        case Protection::label: return k > 0 && startsWithLabel(t);
        case Protection::url: return isUrlLine(t);
        default: return false;
        }
    };
    for (int r = static_cast<int>(Protection::indented); r <= static_cast<int>(Protection::url); ++r)
        for (std::size_t k = 0; k < lines.size(); ++k)
            if (lineMatches(static_cast<Protection>(r), k))
                return static_cast<Protection>(r);
    return Protection::none;
}

// The byte offset in source where line's text begins. Valid because UnitLine::text is always a
// substring view of source, so its data pointer lands inside source's own buffer.
std::size_t textStart(std::string_view source, const UnitLine& line)
{
    return static_cast<std::size_t>(line.text.data() - source.data());
}

// Sets paragraph.breakAfter by design rule 5 (owner, 2026-09-10): a break follows line i when it
// ends a sentence (. : ? or !) and the next line's first word would have fitted within the
// paragraph's widest line. Widths stop at the end of each line's text, so a closing */ does not
// widen the widest line; counting it turned ordinary wraps into breaks (seen in a real header).
void computeHardBreaks(std::string_view source, Paragraph& paragraph)
{
    std::size_t n = paragraph.lines.size();
    std::vector<int> widths(n);
    int widest = 0;
    for (std::size_t i = 0; i < n; ++i)
    {
        const UnitLine& line = paragraph.lines[i];
        widths[i] = columnWidth(source.substr(line.begin, textStart(source, line) + line.text.size() - line.begin));
        widest = std::max(widest, widths[i]);
    }
    paragraph.breakAfter.assign(n, false);
    for (std::size_t i = 0; i + 1 < n; ++i)
    {
        std::string_view text = paragraph.lines[i].text;
        std::string_view next = paragraph.lines[i + 1].text;
        bool endsSentence = text.ends_with('.') || text.ends_with(':') || text.ends_with('?') || text.ends_with('!');
        paragraph.breakAfter[i] = endsSentence && widths[i] + 1 + columnWidth(next.substr(0, next.find(' '))) <= widest;
    }
}

// Sets every paragraph's protection and hard breaks. A directive anywhere in the unit, or a mixed
// block prefix (mixedPrefix), protects every paragraph; otherwise each is classified on its own.
void finishUnit(std::string_view source, CommentUnit& unit, bool mixedPrefix)
{
    bool directive = false;
    int unitColumn = std::numeric_limits<int>::max();
    for (const Paragraph& p : unit.paragraphs)
        for (const UnitLine& line : p.lines) {
            directive = directive || isDirectiveLine(line.text);
            unitColumn = std::min(unitColumn, line.textColumn);
        }
    for (Paragraph& p : unit.paragraphs)
    {
        p.protection = directive     ? Protection::directive
                       : mixedPrefix ? Protection::mixedPrefix
                                     : classifyParagraph(p.lines, unitColumn);
        computeHardBreaks(source, p);
    }
}

// Groups lines into paragraphs, splitting at (and dropping) lines with empty text.
std::vector<Paragraph> splitParagraphs(const std::vector<UnitLine>& lines)
{
    std::vector<Paragraph> paragraphs;
    Paragraph current;
    for (const UnitLine& line : lines)
    {
        if (!line.text.empty())
        {
            current.lines.push_back(line);
        }
        else if (!current.lines.empty())
        {
            paragraphs.push_back(std::move(current));
            current = Paragraph{};
        }
    }
    if (!current.lines.empty())
        paragraphs.push_back(std::move(current));
    return paragraphs;
}

// A line-run comment's marker: "//" plus any further "/", plus an optional "!".
std::string_view lineMarker(std::string_view source, const Comment& c)
{
    std::size_t p = c.begin + 2;
    while (p < c.end && source[p] == '/')
        ++p;
    if (p < c.end && source[p] == '!')
        ++p;
    return source.substr(c.begin, p - c.begin);
}

// Whether a // comment can be part of a line run: not backslash-continued onto another line, and
// with only whitespace before it on its line (not a trailing comment).
bool isRunLine(std::string_view source, const Comment& c)
{
    return source.substr(c.begin, c.end - c.begin).find('\n') == std::string_view::npos &&
           isOnlyBlank(source, lineStartOf(source, c.begin), c.begin);
}

// The unit for comments[first..last], a run already checked to share one marker and column.
CommentUnit buildLineRunUnit(std::string_view source, const std::vector<Comment>& comments, std::size_t first,
                             std::size_t last, std::string_view marker)
{
    std::vector<UnitLine> lines;
    for (std::size_t k = first; k <= last; ++k)
    {
        const Comment& c = comments[k];
        std::size_t textBegin = skipSpaces(source, c.begin + marker.size(), c.end);
        lines.push_back(makeLine(source, lineStartOf(source, c.begin), c.end, textBegin,
                                 trimTrailingSpaces(source, textBegin, c.end)));
    }
    CommentUnit unit;
    unit.kind = CommentKind::line;
    unit.prefix = marker;
    unit.paragraphs = splitParagraphs(lines);
    finishUnit(source, unit, false);
    return unit;
}

// The unit for a comment-only /* */ block, or nothing when code shares its first or last line
// (then it is out of scope for reflow).
std::optional<CommentUnit> tryBuildBlockUnit(std::string_view source, const Comment& c)
{
    std::size_t firstLineStart = lineStartOf(source, c.begin);
    std::size_t lastLineStart = lineStartOf(source, c.end - 1);
    std::size_t lastLineEnd = lineEndOf(source, c.end - 1);
    if (!isOnlyBlank(source, firstLineStart, c.begin) || !isOnlyBlank(source, c.end, lastLineEnd))
        return std::nullopt;

    CommentUnit unit;
    unit.kind = CommentKind::block;
    std::string_view comment = source.substr(c.begin, c.end - c.begin);
    unit.opener = comment.starts_with("/**") && !comment.starts_with("/***") ? "/**" : "/*";

    std::size_t closeAt = c.end - 2;
    bool oneLiner = firstLineStart == lastLineStart;
    std::vector<UnitLine> lines;

    // The first line's text runs from after the opener to the line's end, or to */ on a one-line block.
    std::size_t firstLineEnd = lineEndOf(source, c.begin);
    std::size_t firstBound = oneLiner ? closeAt : firstLineEnd;
    std::size_t textBegin = skipSpaces(source, c.begin + unit.opener.size(), firstBound);
    std::size_t textEnd = trimTrailingSpaces(source, textBegin, firstBound);
    if (textEnd > textBegin)
        lines.push_back(makeLine(source, firstLineStart, firstLineEnd, textBegin, textEnd));

    // Later lines. Only lines with text vote on the prefix style: a blank separator or a bare
    // closing */ says nothing about how the block marks its continuation lines.
    std::size_t voters = 0;
    std::size_t starVoters = 0;
    for (std::size_t lineStart = firstLineEnd + 1; !oneLiner && lineStart <= lastLineStart;
         lineStart = lineEndOf(source, lineStart) + 1)
    {
        bool last = lineStart == lastLineStart;
        std::size_t lineEnd = lineEndOf(source, lineStart);
        std::size_t bound = last ? closeAt : lineEnd;
        std::size_t p = skipSpaces(source, lineStart, bound);
        bool star = p < bound && source[p] == '*';
        if (star)
            p = skipSpaces(source, p + 1, bound);
        std::size_t end = trimTrailingSpaces(source, p, bound);
        if (end > p)
        {
            ++voters;
            if (star)
                ++starVoters;
        }
        // Blank interior lines are kept: they separate paragraphs. A blank last line is only the */.
        if (!last || end > p)
            lines.push_back(makeLine(source, lineStart, lineEnd, p, end));
    }
    unit.prefix = voters != 0 && starVoters == voters ? "*" : "";
    unit.paragraphs = splitParagraphs(lines);
    finishUnit(source, unit, starVoters != 0 && starVoters != voters);
    return unit;
}
} // namespace

std::expected<std::vector<CommentUnit>, std::string> findCommentUnits(std::string_view source)
{
    auto comments = findComments(source);
    if (!comments)
        return std::unexpected(comments.error());
    std::vector<CommentUnit> units;
    std::size_t n = comments->size();
    std::size_t i = 0;
    while (i < n)
    {
        const Comment& c = (*comments)[i];
        if (c.kind == CommentKind::block)
        {
            if (auto unit = tryBuildBlockUnit(source, c))
                units.push_back(std::move(*unit));
            ++i;
            continue;
        }
        if (!isRunLine(source, c))
        {
            ++i;
            continue;
        }
        std::string_view marker = lineMarker(source, c);
        std::size_t lineStart = lineStartOf(source, c.begin);
        int column = columnWidth(source.substr(lineStart, c.begin - lineStart));
        std::size_t j = i;
        while (j + 1 < n)
        {
            const Comment& next = (*comments)[j + 1];
            if (next.kind != CommentKind::line || !isRunLine(source, next))
                break;
            // The next comment's line must directly follow this one's; indentation is compared below.
            std::size_t nextLineStart = lineStartOf(source, next.begin);
            if (nextLineStart != (*comments)[j].end + 1)
                break;
            int nextColumn = columnWidth(source.substr(nextLineStart, next.begin - nextLineStart));
            if (lineMarker(source, next) != marker || nextColumn != column)
                break;
            ++j;
        }
        units.push_back(buildLineRunUnit(source, *comments, i, j, marker));
        i = j + 1;
    }
    return units;
}

namespace
{
// The bytes of line's prefix (design rule 6): from its line start to where its text begins.
std::string_view linePrefix(std::string_view source, const UnitLine& line)
{
    return source.substr(line.begin, textStart(source, line) - line.begin);
}

// Appends text's space-separated words to words (design rule 6): runs of spaces collapse to one
// separator; a tab inside text stays part of whichever word it falls in.
void appendWords(std::string_view text, std::vector<std::string_view>& words)
{
    std::size_t i = 0;
    std::size_t n = text.size();
    while (i < n)
    {
        while (i < n && text[i] == ' ')
            ++i;
        std::size_t start = i;
        while (i < n && text[i] != ' ')
            ++i;
        if (i > start)
            words.push_back(text.substr(start, i - start));
    }
}

// The continuation prefix every paragraph of a block unit shares (design rule 6): the bytes before
// the text of the unit's first text-bearing line after the block's opening line, found by skipping
// that opening line when it is the very first text-bearing line of the unit (its prefix bytes hold
// the opener, e.g. "/* "). If the block has no line after its opener, spaces up to the first line's
// textColumn. unit.paragraphs must not be empty.
std::string blockContinuationPrefix(std::string_view source, const CommentUnit& unit)
{
    const UnitLine& first = unit.paragraphs.front().lines.front();
    bool firstIsOpener = linePrefix(source, first).find(unit.opener) != std::string_view::npos;
    bool sawFirst = false;
    for (const Paragraph& paragraph : unit.paragraphs)
    {
        for (const UnitLine& line : paragraph.lines)
        {
            if (!sawFirst)
            {
                sawFirst = true;
                if (firstIsOpener)
                    continue;
            }
            return std::string(linePrefix(source, line));
        }
    }
    return std::string(static_cast<std::size_t>(first.textColumn), ' ');
}

// One output line under construction: its prefix, then the words placed on it so far.
struct FillLine
{
    std::string prefix;
    std::vector<std::string_view> words;
};

// line's text if finalized now: its prefix, then its words separated by one space.
std::string renderLine(const FillLine& line)
{
    std::string text = line.prefix;
    for (std::size_t i = 0; i < line.words.size(); ++i)
    {
        if (i != 0)
            text += ' ';
        text += line.words[i];
    }
    return text;
}

// Fills paragraph into output lines (design rules 5 and 6). A segment boundary follows every line
// with breakAfter set, and each segment starts a fresh output line; within a segment, words are
// added to the current line while it stays at most width columns, else a new line starts.
// A word that alone does not fit a fresh line is still placed there; words are never split.
// firstPrefix is used only for the paragraph's first output line, contPrefix for every other
// (design rule 6).
std::vector<FillLine> fillParagraph(const Paragraph& paragraph, std::string_view firstPrefix, std::string_view contPrefix,
                                    int width)
{
    std::vector<FillLine> filled;
    bool paragraphStarted = false;
    std::size_t segmentStart = 0;
    for (std::size_t i = 0; i < paragraph.lines.size(); ++i)
    {
        if (!paragraph.breakAfter[i] && i + 1 != paragraph.lines.size())
            continue;

        std::vector<std::string_view> words;
        for (std::size_t k = segmentStart; k <= i; ++k)
            appendWords(paragraph.lines[k].text, words);
        segmentStart = i + 1;

        FillLine current{std::string(paragraphStarted ? contPrefix : firstPrefix), {words[0]}};
        paragraphStarted = true;
        for (std::size_t w = 1; w < words.size(); ++w)
        {
            FillLine candidate = current;
            candidate.words.push_back(words[w]);
            if (columnWidth(renderLine(candidate)) <= width)
                current = candidate;
            else
            {
                filled.push_back(current);
                current = FillLine{std::string(contPrefix), {words[w]}};
            }
        }
        filled.push_back(current);
    }
    return filled;
}
} // namespace

namespace
{
// Whether [first, last] (1-based, inclusive) overlaps any of ranges (design "Changed-lines mode").
// ranges: ascending and non-overlapping, so once a range starts after last, none further can reach it.
bool overlapsAnyRange(int first, int last, std::span<const LineRange> ranges)
{
    for (const LineRange& range : ranges)
    {
        if (range.first > last)
            break;
        if (range.last >= first)
            return true;
    }
    return false;
}
} // namespace

std::expected<std::string, std::string> reflowComments(std::string_view source, std::span<const LineRange> ranges, int width)
{
    auto units = findCommentUnits(source);
    if (!units)
        return std::unexpected(units.error());

    std::string result;
    std::size_t cursor = 0;
    int lineCursor = 1;       // the source line number lineOffset has counted up to so far
    std::size_t lineOffset = 0;
    for (const CommentUnit& unit : *units)
    {
        // Shared by every paragraph of a block unit (design rule 6); unused, so left empty, for a
        // line run (whose continuation prefix is each paragraph's own first line) or a unit with
        // nothing eligible to reflow.
        std::string blockPrefix;
        if (unit.kind == CommentKind::block && !unit.paragraphs.empty())
            blockPrefix = blockContinuationPrefix(source, unit);

        for (std::size_t pi = 0; pi < unit.paragraphs.size(); ++pi)
        {
            const Paragraph& paragraph = unit.paragraphs[pi];
            // A paragraph's lines are always consecutive physical lines (splitParagraphs splits at
            // any gap), so its own first line's number plus how many lines it has gives its span.
            addNewlines(source, lineOffset, paragraph.lines.front().begin, lineCursor);
            lineOffset = paragraph.lines.front().begin;
            int paragraphFirstLine = lineCursor;
            int paragraphLastLine = lineCursor + static_cast<int>(paragraph.lines.size()) - 1;

            if (paragraph.protection != Protection::none)
                continue;
            if (!overlapsAnyRange(paragraphFirstLine, paragraphLastLine, ranges))
                continue;

            // A block paragraph's later lines copy its own second line, which the reflow keeps, so a
            // second pass reads back the prefix the first pass wrote. A one-line paragraph copies its own
            // prefix, except on the block's opener line, where the unit's continuation prefix applies.
            std::string_view firstPrefix = linePrefix(source, paragraph.lines.front());
            std::string_view contPrefix = firstPrefix;
            if (unit.kind == CommentKind::block)
            {
                if (paragraph.lines.size() > 1)
                    contPrefix = linePrefix(source, paragraph.lines[1]);
                else if (firstPrefix.find(unit.opener) != std::string_view::npos)
                    contPrefix = blockPrefix;
            }
            std::vector<FillLine> filled = fillParagraph(paragraph, firstPrefix, contPrefix, width);

            // Design rule 5: a block's closing */ sharing the paragraph's last source line counts
            // toward that output line's width; if the last word plus it does not fit, the word
            // moves to a new line and the tail follows it there instead.
            std::string_view tail;
            if (unit.kind == CommentKind::block && pi + 1 == unit.paragraphs.size())
            {
                const UnitLine& lastSourceLine = paragraph.lines.back();
                std::size_t tailStart = textStart(source, lastSourceLine) + lastSourceLine.text.size();
                tail = source.substr(tailStart, lastSourceLine.end - tailStart);
            }
            if (!tail.empty())
            {
                FillLine& last = filled.back();
                bool fits = columnWidth(renderLine(last) + std::string(tail)) <= width;
                if (!fits && last.words.size() > 1)
                {
                    std::string_view moved = last.words.back();
                    last.words.pop_back();
                    filled.push_back(FillLine{std::string(contPrefix), {moved}});
                }
            }

            std::string replacement;
            for (std::size_t i = 0; i < filled.size(); ++i)
            {
                if (i != 0)
                    replacement += '\n';
                replacement += renderLine(filled[i]);
            }
            replacement += tail;

            std::size_t rangeBegin = paragraph.lines.front().begin;
            std::size_t rangeEnd = paragraph.lines.back().end;
            result.append(source.substr(cursor, rangeBegin - cursor));
            result.append(replacement);
            cursor = rangeEnd;
        }
    }
    result.append(source.substr(cursor));
    return result;
}
