// forge grep: fast recursive text search. The pure core (a linear-time regex engine, a literal finder,
// line search, .gitignore matching, argument parsing, output) compiles and runs on every platform.
#include "forge.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstring>
#include <charconv>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

namespace {

// ---------------------------------------------------------------------------------------------
// UTF-8, case pairs and word characters
// ---------------------------------------------------------------------------------------------

// decodeAt's stand-in for an invalid byte b: strayByteBase + b, a surrogate no valid pattern can hold,
// so it matches only '.' and negated classes.
constexpr std::uint32_t strayByteBase = 0xDC00;
constexpr std::uint32_t endOfLine = 0xFFFFFFFFu;

// The code point starting at s[i] (i < s.size()); length receives its bytes. An invalid, overlong,
// surrogate or truncated sequence decodes as one stray byte.
std::uint32_t decodeAt(std::string_view s, std::size_t i, std::size_t& length)
{
    unsigned char b = static_cast<unsigned char>(s[i]);
    length = 1;
    if (b < 0x80)
        return b;
    std::size_t extra;
    std::uint32_t cp;
    std::uint32_t minimum;
    if (b >= 0xC2 && b <= 0xDF) {
        extra = 1;
        cp = b & 0x1Fu;
        minimum = 0x80;
    } else if (b >= 0xE0 && b <= 0xEF) {
        extra = 2;
        cp = b & 0x0Fu;
        minimum = 0x800;
    } else if (b >= 0xF0 && b <= 0xF4) {
        extra = 3;
        cp = b & 0x07u;
        minimum = 0x10000;
    } else {
        return strayByteBase + b;
    }
    if (i + extra >= s.size())
        return strayByteBase + b;
    for (std::size_t k = 1; k <= extra; ++k) {
        unsigned char c = static_cast<unsigned char>(s[i + k]);
        if ((c & 0xC0) != 0x80)
            return strayByteBase + b;
        cp = (cp << 6) | (c & 0x3Fu);
    }
    if (cp < minimum || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return strayByteBase + b;
    length = extra + 1;
    return cp;
}

// Appends cp to out as UTF-8.
// The other case of cp in the supported repertoire (ASCII, Latin-1, Latin Extended-A, Greek capitals
// and small letters U+0391-U+03C9, Cyrillic U+0400-U+045F), or cp itself. The mapping is its own
// inverse, so two code points are the same letter exactly when they are equal or each other's pair.
std::uint32_t otherCase(std::uint32_t cp)
{
    if (cp < 0x80)
        return ((cp | 0x20) >= 'a' && (cp | 0x20) <= 'z') ? (cp ^ 0x20) : cp;
    if (cp >= 0xC0 && cp <= 0xDE)
        return cp == 0xD7 ? cp : cp + 32;
    if (cp >= 0xE0 && cp <= 0xFE)
        return cp == 0xF7 ? cp : cp - 32;
    if (cp == 0xFF)
        return 0x178;
    if (cp == 0x178)
        return 0xFF;
    if (cp >= 0x100 && cp <= 0x137)
        return (cp == 0x130 || cp == 0x131) ? cp : (cp ^ 1);
    if (cp >= 0x139 && cp <= 0x148)
        return ((cp - 0x139) & 1) == 0 ? cp + 1 : cp - 1;
    if (cp >= 0x14A && cp <= 0x177)
        return cp ^ 1;
    if (cp >= 0x179 && cp <= 0x17E)
        return ((cp - 0x179) & 1) == 0 ? cp + 1 : cp - 1;
    if (cp >= 0x391 && cp <= 0x3A9)
        return cp == 0x3A2 ? cp : cp + 32;
    if (cp >= 0x3B1 && cp <= 0x3C9)
        return cp == 0x3C2 ? cp : cp - 32;
    if (cp >= 0x410 && cp <= 0x42F)
        return cp + 32;
    if (cp >= 0x430 && cp <= 0x44F)
        return cp - 32;
    if (cp >= 0x400 && cp <= 0x40F)
        return cp + 80;
    if (cp >= 0x450 && cp <= 0x45F)
        return cp - 80;
    return cp;
}

// A key equal for both cases of a letter: the smaller of the pair.
std::uint32_t foldKey(std::uint32_t cp)
{
    std::uint32_t other = otherCase(cp);
    return other < cp ? other : cp;
}

// The word characters: [A-Za-z0-9_] and the letters of the Latin-1, Latin Extended-A, Greek and
// Cyrillic blocks below (design "Word characters"); everything else is not one.
constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 14> wordRanges{ {
    { '0', '9' },
    { 'A', 'Z' },
    { '_', '_' },
    { 'a', 'z' },
    { 0xAA, 0xAA },
    { 0xB5, 0xB5 },
    { 0xBA, 0xBA },
    { 0xC0, 0xD6 },
    { 0xD8, 0xF6 },
    { 0xF8, 0x17F },
    { 0x386, 0x386 },
    { 0x388, 0x3CE },
    { 0x400, 0x481 },
    { 0x48A, 0x4FF },
} };

// Whether cp is a word character.
bool isWordCp(std::uint32_t cp)
{
    if (cp < 0x80)
        return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9') || cp == '_';
    for (std::size_t i = 4; i < wordRanges.size(); ++i)
        if (cp >= wordRanges[i].first && cp <= wordRanges[i].second)
            return true;
    return false;
}

// Whether the code point that ends just before offset pos in line is a word character.
bool wordBefore(std::string_view line, std::size_t pos)
{
    if (pos == 0)
        return false;
    std::size_t j = pos - 1;
    while (j > 0 && pos - j < 4 && (static_cast<unsigned char>(line[j]) & 0xC0) == 0x80)
        --j;
    std::size_t length = 0;
    std::uint32_t cp = decodeAt(line, j, length);
    return j + length == pos && isWordCp(cp);
}

// ---------------------------------------------------------------------------------------------
// Regex: parse to a tree, compile to a program, run it as a Pike VM
// ---------------------------------------------------------------------------------------------

// A bracket expression or shorthand escape: ranges of code points, an optional negation, and
// whether case pairs count as equal.
struct CharClass
{
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
    bool negate = false;
    bool ignoreCase = false;
    std::array<bool, 128> ascii{};

    // Sorts and merges ranges and precomputes the ASCII answers; call once the class is complete.
    void finish()
    {
        std::sort(ranges.begin(), ranges.end());
        std::vector<std::pair<std::uint32_t, std::uint32_t>> merged;
        for (const auto& r : ranges) {
            if (!merged.empty() && r.first <= merged.back().second + 1)
                merged.back().second = std::max(merged.back().second, r.second);
            else
                merged.push_back(r);
        }
        ranges = std::move(merged);
        for (std::uint32_t cp = 0; cp < 128; ++cp)
            ascii[cp] = matchesSlow(cp);
    }

    // Whether cp is in the class, using the precomputed table for ASCII.
    bool matches(std::uint32_t cp) const { return cp < 128 ? ascii[cp] : matchesSlow(cp); }

private:
    bool contains(std::uint32_t cp) const
    {
        auto it = std::upper_bound(ranges.begin(), ranges.end(), std::make_pair(cp, endOfLine));
        return it != ranges.begin() && std::prev(it)->second >= cp;
    }

    bool matchesSlow(std::uint32_t cp) const
    {
        bool in = contains(cp) || (ignoreCase && otherCase(cp) != cp && contains(otherCase(cp)));
        return in != negate;
    }
};

// A node of the parsed pattern.
struct Node
{
    enum class Kind : std::uint8_t { Empty,
                                     Char,
                                     Any,
                                     Class,
                                     Cat,
                                     Alt,
                                     Repeat,
                                     Assert,
                                     Save };
    Kind kind = Kind::Empty;
    std::uint32_t value = 0; // Char: code point; Class: class index; Assert: an Op; Save: capture slot
    int min = 0;             // Repeat: least copies
    int max = 0;             // Repeat: most copies, -1 for no limit
    bool lazy = false;       // Repeat: prefer fewer copies
    std::vector<int> kids;
};

// Program instructions of the Pike VM.
enum class Op : std::uint8_t {
    Char,        // x: code point (the case-fold key under ignoreCase)
    Any,
    Class,       // x: class index
    Split,       // x: preferred target, y: other target
    Jump,        // x: target
    LineStart,
    LineEnd,
    WordEdge,    // \b
    NotWordEdge, // \B
    NoWordBefore,
    NoWordAfter,
    Save,        // x: capture slot to set to the current offset (only GrepMatcher::find records it)
    Match,
};

struct Inst
{
    Op op;
    std::uint32_t x = 0;
    std::uint32_t y = 0;
};

constexpr int maxRepeatCount = 1000;
constexpr std::size_t maxProgramSize = 50000;
constexpr int maxGroupDepth = 200;

// A pattern the engine rejects: message and the byte offset it concerns.
struct PatternError
{
    std::string message;
    std::size_t offset;
};

// Recursive-descent parser: alternation > concatenation > repetition > atom. With captures, each
// '(' that is not '(?:' opens group 1, 2, ... in pattern order, bracketed by Save nodes for slots
// 2k and 2k + 1; without, groups only group.
class PatternParser
{
public:
    PatternParser(std::string_view pattern, bool ignoreCase, bool captures)
        : pattern_(pattern), ignoreCase_(ignoreCase), captures_(captures)
    {
    }

    std::size_t groups = 0; // capturing groups seen

    // Parses the whole pattern and returns the root node; throws PatternError.
    int parse()
    {
        int root = parseAlt(0);
        if (pos_ < pattern_.size())
            fail("unmatched ')'");
        return root;
    }

    std::vector<Node> nodes;
    std::vector<CharClass> classes;

    // Adds a node and returns its index.
    int add(Node node)
    {
        nodes.push_back(std::move(node));
        return static_cast<int>(nodes.size()) - 1;
    }

    // Adds a Char node for cp (stored as its fold key under ignoreCase).
    int addChar(std::uint32_t cp)
    {
        Node n;
        n.kind = Node::Kind::Char;
        n.value = ignoreCase_ ? foldKey(cp) : cp;
        return add(std::move(n));
    }

private:
    std::string_view pattern_;
    bool ignoreCase_;
    bool captures_;
    std::size_t pos_ = 0;

    [[noreturn]] void fail(std::string message) const { throw PatternError{ std::move(message), pos_ }; }

    bool atEnd() const { return pos_ >= pattern_.size(); }
    char peek() const { return pattern_[pos_]; }

    // Alternation: concatenations separated by '|'.
    int parseAlt(int depth)
    {
        if (depth > maxGroupDepth)
            fail("groups nest deeper than 200");
        std::vector<int> branches{ parseCat(depth) };
        while (!atEnd() && peek() == '|') {
            ++pos_;
            branches.push_back(parseCat(depth));
        }
        if (branches.size() == 1)
            return branches[0];
        Node n;
        n.kind = Node::Kind::Alt;
        n.kids = std::move(branches);
        return add(std::move(n));
    }

    // Concatenation: quantified atoms up to '|', ')' or the end.
    int parseCat(int depth)
    {
        std::vector<int> kids;
        while (!atEnd() && peek() != '|' && peek() != ')')
            kids.push_back(parseRepeat(depth));
        if (kids.size() == 1)
            return kids[0];
        Node n;
        n.kind = kids.empty() ? Node::Kind::Empty : Node::Kind::Cat;
        n.kids = std::move(kids);
        return add(std::move(n));
    }

    // Whether the text at pos_ ('{') starts a quantifier: '{' then a digit. A ',' straight after '{' is
    // rejected by the caller, any other '{' is a literal.
    bool braceStartsCount() const
    {
        return pos_ + 1 < pattern_.size() && pattern_[pos_ + 1] >= '0' && pattern_[pos_ + 1] <= '9';
    }

    // Reads an unsigned count at pos_ (at most maxRepeatCount).
    int parseCount()
    {
        int value = 0;
        bool any = false;
        while (!atEnd() && peek() >= '0' && peek() <= '9') {
            value = value * 10 + (peek() - '0');
            if (value > maxRepeatCount)
                fail("repeat count above 1000");
            ++pos_;
            any = true;
        }
        if (!any)
            fail("invalid repeat count");
        return value;
    }

    // An atom followed by at most one quantifier.
    int parseRepeat(int depth)
    {
        bool isAssert = false;
        int atom = parseAtom(depth, isAssert);
        if (atEnd())
            return atom;
        int min = 0;
        int max = 0;
        char c = peek();
        if (c == '*') {
            min = 0;
            max = -1;
            ++pos_;
        } else if (c == '+') {
            min = 1;
            max = -1;
            ++pos_;
        } else if (c == '?') {
            min = 0;
            max = 1;
            ++pos_;
        } else if (c == '{' && pos_ + 1 < pattern_.size() && pattern_[pos_ + 1] == ',') {
            fail("'{,n}' is not supported; write {0,n}");
        } else if (c == '{' && braceStartsCount()) {
            ++pos_;
            min = parseCount();
            max = min;
            if (!atEnd() && peek() == ',') {
                ++pos_;
                max = (!atEnd() && peek() == '}') ? -1 : parseCount();
            }
            if (atEnd() || peek() != '}')
                fail("invalid repeat count");
            ++pos_;
            if (max != -1 && max < min)
                fail("repeat count range is reversed");
        } else {
            return atom;
        }
        if (isAssert)
            fail("a quantifier cannot follow an anchor or \\b");
        // A lazy '?' picks the same lines as the greedy form; it changes only the span find
        // reports.
        bool lazy = !atEnd() && peek() == '?';
        if (lazy)
            ++pos_;
        if (!atEnd() && (peek() == '*' || peek() == '+' || peek() == '?' || (peek() == '{' && braceStartsCount())))
            fail("nested or possessive quantifiers are not supported");
        Node n;
        n.kind = Node::Kind::Repeat;
        n.min = min;
        n.max = max;
        n.lazy = lazy;
        n.kids = { atom };
        return add(std::move(n));
    }

    // One literal, '.', class, group, anchor or escape. isAssert: set when the atom is zero-width.
    int parseAtom(int depth, bool& isAssert)
    {
        char c = peek();
        if (c == '(') {
            ++pos_;
            bool capturing = captures_;
            if (!atEnd() && peek() == '?') {
                if (pos_ + 1 < pattern_.size() && pattern_[pos_ + 1] == ':')
                    pos_ += 2;
                else
                    fail("unsupported group syntax (only (?: ) is supported; no lookaround, named groups or flags)");
                capturing = false;
            }
            std::uint32_t group = capturing ? static_cast<std::uint32_t>(++groups) : 0; // numbered at its '('
            int inner = parseAlt(depth + 1);
            if (atEnd() || peek() != ')')
                fail("unclosed '('");
            ++pos_;
            if (group == 0)
                return inner;
            Node cat;
            cat.kind = Node::Kind::Cat;
            cat.kids = { addSave(2 * group), inner, addSave(2 * group + 1) };
            return add(std::move(cat));
        }
        if (c == '[')
            return parseClass();
        if (c == '.') {
            ++pos_;
            Node n;
            n.kind = Node::Kind::Any;
            return add(std::move(n));
        }
        if (c == '^' || c == '$') {
            ++pos_;
            isAssert = true;
            return addAssert(c == '^' ? Op::LineStart : Op::LineEnd);
        }
        if (c == '*' || c == '+' || c == '?')
            fail("nothing to repeat");
        if (c == '{' && braceStartsCount())
            fail("nothing to repeat");
        if (c == '\\')
            return parseEscape(isAssert);
        std::size_t length = 0;
        std::uint32_t cp = decodeAt(pattern_, pos_, length);
        pos_ += length;
        return addChar(cp);
    }

    // Adds a node that records the current offset in capture slot.
    int addSave(std::uint32_t slot)
    {
        Node n;
        n.kind = Node::Kind::Save;
        n.value = slot;
        return add(std::move(n));
    }

    // Adds a zero-width node for op.
    int addAssert(Op op)
    {
        Node n;
        n.kind = Node::Kind::Assert;
        n.value = static_cast<std::uint32_t>(op);
        return add(std::move(n));
    }

    // Adds a class node for ranges, negated or not.
    int addClassNode(std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges, bool negate)
    {
        CharClass cls;
        cls.ranges = std::move(ranges);
        cls.negate = negate;
        cls.ignoreCase = ignoreCase_;
        cls.finish();
        classes.push_back(std::move(cls));
        Node n;
        n.kind = Node::Kind::Class;
        n.value = static_cast<std::uint32_t>(classes.size() - 1);
        return add(std::move(n));
    }

    // The ranges of \d, \w or \s (letter: 'd', 'w' or 's'), or none for another letter.
    static std::vector<std::pair<std::uint32_t, std::uint32_t>> shorthandRanges(char letter)
    {
        if (letter == 'd')
            return { { '0', '9' } };
        if (letter == 's')
            return { { 9, 13 }, { ' ', ' ' } };
        if (letter == 'w')
            return std::vector<std::pair<std::uint32_t, std::uint32_t>>(wordRanges.begin(), wordRanges.end());
        return {};
    }

    // A backslash escape outside a bracket expression. isAssert: set for \b and \B.
    int parseEscape(bool& isAssert)
    {
        ++pos_;
        if (atEnd())
            fail("trailing backslash");
        std::size_t length = 0;
        std::uint32_t cp = decodeAt(pattern_, pos_, length);
        char e = static_cast<char>(cp < 0x80 ? cp : 0);
        if (cp >= 0x80 || !((e >= 'a' && e <= 'z') || (e >= 'A' && e <= 'Z') || (e >= '0' && e <= '9'))) {
            pos_ += length;
            return addChar(cp);
        }
        ++pos_;
        char lower = static_cast<char>(e | 0x20);
        if (lower == 'd' || lower == 'w' || lower == 's')
            return addClassNode(shorthandRanges(lower), e != lower);
        if (e == 'b' || e == 'B') {
            isAssert = true;
            return addAssert(e == 'b' ? Op::WordEdge : Op::NotWordEdge);
        }
        if (e == 't')
            return addChar('\t');
        if (e >= '0' && e <= '9') {
            --pos_;
            fail("backreferences are not supported");
        }
        if (e == 'n' || e == 'r') {
            --pos_;
            fail("\\n and \\r cannot match inside one line");
        }
        --pos_;
        fail(std::string("unsupported escape \\") + e);
    }

    // The POSIX class [:name:] ranges (ASCII), or false for an unknown name.
    static bool posixRanges(std::string_view name, std::vector<std::pair<std::uint32_t, std::uint32_t>>& out)
    {
        if (name == "alpha")
            out.insert(out.end(), { { 'A', 'Z' }, { 'a', 'z' } });
        else if (name == "digit")
            out.push_back({ '0', '9' });
        else if (name == "alnum")
            out.insert(out.end(), { { '0', '9' }, { 'A', 'Z' }, { 'a', 'z' } });
        else if (name == "upper")
            out.push_back({ 'A', 'Z' });
        else if (name == "lower")
            out.push_back({ 'a', 'z' });
        else if (name == "space")
            out.insert(out.end(), { { 9, 13 }, { ' ', ' ' } });
        else if (name == "punct")
            out.insert(out.end(), { { 33, 47 }, { 58, 64 }, { 91, 96 }, { 123, 126 } });
        else if (name == "xdigit")
            out.insert(out.end(), { { '0', '9' }, { 'A', 'F' }, { 'a', 'f' } });
        else
            return false;
        return true;
    }

    // One class member at pos_: a code point or a literal escape. Shorthands and POSIX names are
    // handled by the caller; this returns the code point.
    std::uint32_t classMember()
    {
        std::size_t length = 0;
        std::uint32_t cp = decodeAt(pattern_, pos_, length);
        pos_ += length;
        if (cp != '\\')
            return cp;
        if (atEnd())
            fail("trailing backslash");
        cp = decodeAt(pattern_, pos_, length);
        bool alnum = cp < 0x80 && ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9'));
        if (alnum && cp != 't')
            fail("unsupported escape inside a class");
        pos_ += length;
        return cp == 't' ? '\t' : cp;
    }

    // A bracket expression starting at '['.
    int parseClass()
    {
        ++pos_;
        bool negate = false;
        if (!atEnd() && peek() == '^') {
            negate = true;
            ++pos_;
        }
        std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
        bool first = true;
        while (true) {
            if (atEnd())
                fail("unclosed '['");
            if (peek() == ']' && !first) {
                ++pos_;
                break;
            }
            first = false;
            if (peek() == '[' && pos_ + 1 < pattern_.size() && (pattern_[pos_ + 1] == '=' || pattern_[pos_ + 1] == '.'))
                fail("collating elements and equivalence classes are not supported");
            if (peek() == '[' && pos_ + 1 < pattern_.size() && pattern_[pos_ + 1] == ':') {
                std::size_t close = pattern_.find(":]", pos_ + 2);
                if (close == std::string_view::npos)
                    fail("unclosed '[:'");
                if (!posixRanges(pattern_.substr(pos_ + 2, close - pos_ - 2), ranges))
                    fail("unknown character class name");
                pos_ = close + 2;
                continue;
            }
            if (peek() == '\\' && pos_ + 1 < pattern_.size()) {
                char e = pattern_[pos_ + 1];
                if (e == 'd' || e == 'w' || e == 's') {
                    for (auto r : shorthandRanges(e))
                        ranges.push_back(r);
                    pos_ += 2;
                    continue;
                }
                if (e == 'D' || e == 'W' || e == 'S')
                    fail("a negated shorthand inside a class is not supported");
            }
            std::uint32_t lo = classMember();
            std::uint32_t hi = lo;
            if (pos_ + 1 < pattern_.size() && peek() == '-' && pattern_[pos_ + 1] != ']') {
                ++pos_;
                hi = classMember();
                if (hi < lo)
                    fail("reversed range in a class");
            }
            ranges.push_back({ lo, hi });
        }
        return addClassNode(std::move(ranges), negate);
    }
};

// Number of instructions node compiles to, saturating at maxProgramSize + 1.
std::size_t programSize(const std::vector<Node>& nodes, int index)
{
    const Node& n = nodes[static_cast<std::size_t>(index)];
    const std::size_t cap = maxProgramSize + 1;
    std::size_t total = 0;
    switch (n.kind) {
    case Node::Kind::Empty:
        return 0;
    case Node::Kind::Char:
    case Node::Kind::Any:
    case Node::Kind::Class:
    case Node::Kind::Assert:
    case Node::Kind::Save:
        return 1;
    case Node::Kind::Cat:
        for (int k : n.kids)
            total = std::min(cap, total + programSize(nodes, k));
        return total;
    case Node::Kind::Alt:
        for (int k : n.kids)
            total = std::min(cap, total + programSize(nodes, k) + 2);
        return total;
    case Node::Kind::Repeat: {
        std::size_t child = programSize(nodes, n.kids[0]);
        std::size_t copies = static_cast<std::size_t>(n.min) + (n.max == -1 ? 0 : static_cast<std::size_t>(n.max - n.min));
        std::size_t per = child + (n.max == -1 ? 0 : 1);
        return std::min(cap, copies * per + (n.max == -1 ? child + 2 : 0));
    }
    }
    return 0;
}

// Emits the program for a parsed tree.
class ProgramBuilder
{
public:
    explicit ProgramBuilder(const std::vector<Node>& nodes) : nodes_(nodes) {}

    std::vector<Inst> prog;

    // Appends the code for node index.
    void emit(int index)
    {
        const Node& n = nodes_[static_cast<std::size_t>(index)];
        switch (n.kind) {
        case Node::Kind::Empty:
            break;
        case Node::Kind::Char:
            prog.push_back({ Op::Char, n.value, 0 });
            break;
        case Node::Kind::Any:
            prog.push_back({ Op::Any, 0, 0 });
            break;
        case Node::Kind::Class:
            prog.push_back({ Op::Class, n.value, 0 });
            break;
        case Node::Kind::Assert:
            prog.push_back({ static_cast<Op>(n.value), 0, 0 });
            break;
        case Node::Kind::Save:
            prog.push_back({ Op::Save, n.value, 0 });
            break;
        case Node::Kind::Cat:
            for (int k : n.kids)
                emit(k);
            break;
        case Node::Kind::Alt: {
            std::vector<std::size_t> jumps;
            for (std::size_t i = 0; i < n.kids.size(); ++i) {
                if (i + 1 < n.kids.size()) {
                    std::size_t split = prog.size();
                    prog.push_back({ Op::Split, static_cast<std::uint32_t>(split + 1), 0 });
                    emit(n.kids[i]);
                    jumps.push_back(prog.size());
                    prog.push_back({ Op::Jump, 0, 0 });
                    prog[split].y = static_cast<std::uint32_t>(prog.size());
                } else {
                    emit(n.kids[i]);
                }
            }
            for (std::size_t j : jumps)
                prog[j].x = static_cast<std::uint32_t>(prog.size());
            break;
        }
        case Node::Kind::Repeat: {
            int child = n.kids[0];
            for (int i = 0; i < n.min; ++i)
                emit(child);
            // Split's x is the preferred branch: another copy, unless the repeat is lazy.
            std::vector<std::size_t> splits;
            if (n.max == -1) {
                std::size_t split = prog.size();
                splits.push_back(split);
                prog.push_back({ Op::Split, static_cast<std::uint32_t>(split + 1), 0 });
                emit(child);
                prog.push_back({ Op::Jump, static_cast<std::uint32_t>(split), 0 });
                prog[split].y = static_cast<std::uint32_t>(prog.size());
            } else {
                for (int i = n.min; i < n.max; ++i) {
                    splits.push_back(prog.size());
                    prog.push_back({ Op::Split, static_cast<std::uint32_t>(prog.size() + 1), 0 });
                    emit(child);
                }
                for (std::size_t s : splits)
                    prog[s].y = static_cast<std::uint32_t>(prog.size());
            }
            if (n.lazy)
                for (std::size_t s : splits)
                    std::swap(prog[s].x, prog[s].y);
            break;
        }
        }
    }

private:
    const std::vector<Node>& nodes_;
};

// The ASCII letter c in lower case; every other byte unchanged.
inline char asciiLower(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c | 0x20) : c;
}

// Whether the needle's bytes equal the haystack's at p, ASCII letters folded when ignoreCase.
bool bytesEqualAt(const char* p, std::string_view needle, bool ignoreCase)
{
    if (!ignoreCase)
        return std::memcmp(p, needle.data(), needle.size()) == 0;
    for (std::size_t i = 0; i < needle.size(); ++i)
        if (asciiLower(p[i]) != asciiLower(needle[i]))
            return false;
    return true;
}

// Appends what a node contributes to the literal that every match must contain. cur: the run being
// built; best: the longest finished run; whole: cleared when the node is anything but literal text.
void collectLiteral(const std::vector<Node>& nodes, int index, bool ignoreCase, std::string& cur, std::string& best, bool& whole)
{
    const Node& n = nodes[static_cast<std::size_t>(index)];
    auto breakRun = [&] {
        whole = false;
        if (cur.size() > best.size())
            best = cur;
        cur.clear();
    };
    switch (n.kind) {
    case Node::Kind::Empty:
    case Node::Kind::Save:
        break;
    case Node::Kind::Char:
        if (ignoreCase && n.value >= 0x80 && otherCase(n.value) != n.value) {
            breakRun();
        } else if (ignoreCase && n.value < 0x80) {
            cur.push_back(asciiLower(static_cast<char>(n.value)));
        } else {
            appendUtf8(cur, n.value);
        }
        break;
    case Node::Kind::Cat:
        for (int k : n.kids)
            collectLiteral(nodes, k, ignoreCase, cur, best, whole);
        break;
    default:
        breakRun();
        break;
    }
}

// One live thread of the Pike VM: the instruction it waits at and where its match began.
struct PikeThread
{
    std::uint32_t pc;
    std::size_t start;
};

// Per-thread scratch for the VM, reused across lines so a search allocates nothing per line.
struct PikeScratch
{
    std::vector<PikeThread> current;
    std::vector<PikeThread> next;
    std::vector<std::uint32_t> marks;
    std::vector<std::uint32_t> stack;
    std::uint32_t generation = 0;
};

// Per-thread scratch for find's VM, whose threads carry capture slots: n slots per thread, so
// thread i's are slots[i * n, (i + 1) * n), beside pcs[i].
struct CaptureScratch {
    std::vector<std::uint32_t> currentPcs;
    std::vector<std::uint32_t> nextPcs;
    std::vector<std::size_t> currentSlots;
    std::vector<std::size_t> nextSlots;
    std::vector<std::size_t> work;                            // slot sets made by Save instructions
    std::vector<std::pair<std::uint32_t, std::size_t>> stack; // pc, offset of its slot set in work
    std::vector<std::size_t> fresh;                           // a new thread's slots
    std::vector<std::uint32_t> marks;
    std::uint32_t generation = 0;
};

// What the VM needs to run a pattern.
struct PikeProgram
{
    std::vector<Inst> prog;
    std::vector<CharClass> classes;
    bool ignoreCase = false;
};

} // namespace

struct GrepMatcher::Impl : PikeProgram
{
    std::string literal;
    bool pureLiteral = false;
    std::size_t groups = 0;
};

namespace {

// Starts a fresh visited generation, so a new thread list is deduplicated on its own.
void newGeneration(std::vector<std::uint32_t>& marks, std::uint32_t& generation, std::size_t programSize)
{
    if (marks.size() < programSize)
        marks.resize(programSize, 0);
    if (++generation == 0) {
        std::fill(marks.begin(), marks.end(), 0);
        generation = 1;
    }
}

// The zero-width tests at offset pos of line; each look at a neighbouring word character is made at
// most once.
class EdgeTest
{
public:
    EdgeTest(std::string_view line, std::size_t pos) : line_(line), pos_(pos) {}

    // Whether the zero-width instruction op (LineStart to NoWordAfter) holds here.
    bool holds(Op op)
    {
        switch (op) {
        case Op::LineStart:
            return pos_ == 0;
        case Op::LineEnd:
            return pos_ == line_.size();
        case Op::WordEdge:
            return before() != after();
        case Op::NotWordEdge:
            return before() == after();
        case Op::NoWordBefore:
            return !before();
        case Op::NoWordAfter:
            return !after();
        default:
            return false;
        }
    }

private:
    std::string_view line_;
    std::size_t pos_;
    int before_ = -1; // -1: not yet looked at
    int after_ = -1;

    bool before()
    {
        if (before_ < 0)
            before_ = wordBefore(line_, pos_) ? 1 : 0;
        return before_ == 1;
    }

    bool after()
    {
        if (after_ < 0) {
            std::size_t length = 0;
            after_ = pos_ < line_.size() && isWordCp(decodeAt(line_, pos_, length)) ? 1 : 0;
        }
        return after_ == 1;
    }
};

// Whether the consuming instruction in (Char, Any or Class) takes the code point cp.
bool consumes(const PikeProgram& m, const Inst& in, std::uint32_t cp)
{
    if (in.op == Op::Char)
        return (m.ignoreCase ? foldKey(cp) : cp) == in.x;
    if (in.op == Op::Any)
        return true;
    return m.classes[in.x].matches(cp);
}

// Adds the threads reachable from pc0 without consuming input at offset pos of line to list, in
// priority order, following jumps and testing anchors. The first thread to reach an instruction in
// a generation keeps it: it started earliest, so the leftmost match wins.
void addThreads(const PikeProgram& m, PikeScratch& s, std::vector<PikeThread>& list, std::uint32_t pc0, std::size_t start,
    std::string_view line, std::size_t pos)
{
    EdgeTest edge(line, pos);
    s.stack.push_back(pc0);
    while (!s.stack.empty()) {
        std::uint32_t pc = s.stack.back();
        s.stack.pop_back();
        if (s.marks[pc] == s.generation)
            continue;
        s.marks[pc] = s.generation;
        const Inst& in = m.prog[pc];
        switch (in.op) {
        case Op::Jump:
            s.stack.push_back(in.x);
            break;
        case Op::Split:
            s.stack.push_back(in.y);
            s.stack.push_back(in.x);
            break;
        case Op::Save:
            s.stack.push_back(pc + 1);
            break;
        case Op::Char:
        case Op::Any:
        case Op::Class:
        case Op::Match:
            list.push_back({ pc, start });
            break;
        default:
            if (edge.holds(in.op))
                s.stack.push_back(pc + 1);
            break;
        }
    }
}

// Runs the program over line. column: if not null, receives the leftmost match start (the run then
// finishes the leftmost match instead of stopping at the first thread that matches).
bool runPike(const PikeProgram& m, std::string_view line, std::size_t* column)
{
    thread_local PikeScratch s;
    s.current.clear();
    s.next.clear();
    s.stack.clear();
    newGeneration(s.marks, s.generation, m.prog.size());
    addThreads(m, s, s.current, 0, 0, line, 0);
    bool found = false;
    std::size_t best = 0;
    std::size_t pos = 0;
    for (;;) {
        std::uint32_t cp = endOfLine;
        std::size_t length = 0;
        if (pos < line.size())
            cp = decodeAt(line, pos, length);
        newGeneration(s.marks, s.generation, m.prog.size());
        s.next.clear();
        for (const PikeThread& t : s.current) {
            const Inst& in = m.prog[t.pc];
            if (in.op == Op::Match) {
                if (column == nullptr)
                    return true;
                if (!found || t.start < best)
                    best = t.start;
                found = true;
                break;
            }
            if (cp != endOfLine && consumes(m, in, cp))
                addThreads(m, s, s.next, t.pc + 1, t.start, line, pos + length);
        }
        if (pos >= line.size())
            break;
        if (!found)
            addThreads(m, s, s.next, 0, pos + length, line, pos + length);
        std::swap(s.current, s.next);
        pos += length;
        if (found && s.current.empty())
            break;
    }
    if (found && column != nullptr)
        *column = best;
    return found;
}

// addThreads for find's VM: each thread added carries n capture slots, copied from slots0 and set
// by the Save instructions on its way to the instruction it waits at.
void addCaptureThreads(const PikeProgram& m, CaptureScratch& s, std::vector<std::uint32_t>& pcs, std::vector<std::size_t>& slots,
                       std::uint32_t pc0, const std::size_t* slots0, std::size_t n, std::string_view line, std::size_t pos)
{
    EdgeTest edge(line, pos);
    s.work.assign(slots0, slots0 + n);
    s.stack.push_back({ pc0, 0 });
    while (!s.stack.empty()) {
        auto [pc, at] = s.stack.back();
        s.stack.pop_back();
        if (s.marks[pc] == s.generation)
            continue;
        s.marks[pc] = s.generation;
        const Inst& in = m.prog[pc];
        switch (in.op) {
        case Op::Jump:
            s.stack.push_back({ in.x, at });
            break;
        case Op::Split:
            s.stack.push_back({ in.y, at });
            s.stack.push_back({ in.x, at });
            break;
        case Op::Save: {
            std::size_t copy = s.work.size();
            s.work.resize(copy + n);
            std::copy_n(s.work.data() + at, n, s.work.data() + copy);
            s.work[copy + in.x] = pos;
            s.stack.push_back({ pc + 1, copy });
            break;
        }
        case Op::Char:
        case Op::Any:
        case Op::Class:
        case Op::Match:
            pcs.push_back(pc);
            slots.insert(slots.end(), s.work.data() + at, s.work.data() + at + n);
            break;
        default:
            if (edge.holds(in.op))
                s.stack.push_back({ pc + 1, at });
            break;
        }
    }
}

// find's VM: the leftmost-first match in line starting at or after from, with its n capture slots
// (slot 0 its start, 1 its end) in spans. Threads run in priority order; a thread reaching Match
// ends every thread after it, so the last match recorded is the preferred one of the leftmost
// start.
bool runPikeCaptures(const PikeProgram& m, std::size_t n, std::string_view line, std::size_t from, std::vector<std::size_t>& spans)
{
    thread_local CaptureScratch s;
    s.currentPcs.clear();
    s.currentSlots.clear();
    s.stack.clear();
    auto startThread = [&](std::vector<std::uint32_t>& pcs, std::vector<std::size_t>& slots, std::size_t at) {
        s.fresh.assign(n, std::string_view::npos);
        s.fresh[0] = at;
        addCaptureThreads(m, s, pcs, slots, 0, s.fresh.data(), n, line, at);
    };
    newGeneration(s.marks, s.generation, m.prog.size());
    startThread(s.currentPcs, s.currentSlots, from);
    bool found = false;
    std::size_t pos = from;
    for (;;) {
        std::uint32_t cp = endOfLine;
        std::size_t length = 0;
        if (pos < line.size())
            cp = decodeAt(line, pos, length);
        newGeneration(s.marks, s.generation, m.prog.size());
        s.nextPcs.clear();
        s.nextSlots.clear();
        for (std::size_t t = 0; t < s.currentPcs.size(); ++t) {
            const Inst& in = m.prog[s.currentPcs[t]];
            const std::size_t* slots = s.currentSlots.data() + t * n;
            if (in.op == Op::Match) {
                spans.assign(slots, slots + n);
                spans[1] = pos;
                found = true;
                break;
            }
            if (cp != endOfLine && consumes(m, in, cp))
                addCaptureThreads(m, s, s.nextPcs, s.nextSlots, s.currentPcs[t] + 1, slots, n, line, pos + length);
        }
        if (pos >= line.size())
            break;
        if (!found)
            startThread(s.nextPcs, s.nextSlots, pos + length);
        std::swap(s.currentPcs, s.nextPcs);
        std::swap(s.currentSlots, s.nextSlots);
        pos += length;
        if (found && s.currentPcs.empty())
            break;
    }
    return found;
}

} // namespace

std::size_t grepFindLiteral(std::string_view haystack, std::string_view needle, bool ignoreCase, bool useSimd)
{
    if (needle.empty())
        return 0;
    if (haystack.size() < needle.size())
        return std::string::npos;
    const char* base = haystack.data();
    const std::size_t lastStart = haystack.size() - needle.size();
    const std::size_t k = needle.size() - 1;
    std::size_t i = 0;
#if defined(__SSE2__)
    if (useSimd && lastStart >= 16) {
        // First and last needle bytes must both line up: far fewer false candidates than the first alone.
        const char first = needle[0];
        const char last = needle[k];
        auto upper = [](char c) { return (c >= 'a' && c <= 'z') ? static_cast<char>(c & ~0x20) : c; };
        const __m128i f1 = _mm_set1_epi8(ignoreCase ? asciiLower(first) : first);
        const __m128i ff2 = _mm_set1_epi8(ignoreCase ? upper(first) : first);
        const __m128i l1 = _mm_set1_epi8(ignoreCase ? asciiLower(last) : last);
        const __m128i ll2 = _mm_set1_epi8(ignoreCase ? upper(last) : last);
        for (; i + 16 <= lastStart + 1; i += 16) {
            __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + i));
            __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + i + k));
            __m128i ma = _mm_or_si128(_mm_cmpeq_epi8(a, f1), _mm_cmpeq_epi8(a, ff2));
            __m128i mb = _mm_or_si128(_mm_cmpeq_epi8(b, l1), _mm_cmpeq_epi8(b, ll2));
            unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_and_si128(ma, mb)));
            while (mask != 0) {
                std::size_t at = i + static_cast<std::size_t>(std::countr_zero(mask));
                if (bytesEqualAt(base + at, needle, ignoreCase))
                    return at;
                mask &= mask - 1;
            }
        }
    }
#else
    (void)useSimd;
#endif
    for (; i <= lastStart; ++i) {
        if (ignoreCase ? asciiLower(base[i]) != asciiLower(needle[0]) : base[i] != needle[0])
            continue;
        if (bytesEqualAt(base + i, needle, ignoreCase))
            return i;
    }
    return std::string::npos;
}

std::expected<GrepMatcher, std::string> compileGrepPattern(std::string_view pattern, GrepPatternOptions options)
{
    if (pattern.find_first_of("\r\n") != std::string_view::npos)
        return std::unexpected("invalid pattern: a pattern cannot contain a line break");
    if (!validateUtf8(pattern))
        return std::unexpected("invalid pattern: pattern is not valid UTF-8");
    auto impl = std::make_shared<GrepMatcher::Impl>();
    impl->ignoreCase = options.ignoreCase;
    PatternParser parser(pattern, options.ignoreCase, options.captures);
    int root;
    try {
        if (options.fixed) {
            std::vector<int> kids;
            for (std::size_t i = 0; i < pattern.size();) {
                std::size_t length = 0;
                std::uint32_t cp = decodeAt(pattern, i, length);
                kids.push_back(parser.addChar(cp));
                i += length;
            }
            Node cat;
            cat.kind = Node::Kind::Cat;
            cat.kids = std::move(kids);
            root = parser.add(std::move(cat));
        } else {
            root = parser.parse();
        }
    } catch (const PatternError& e) {
        return std::unexpected("invalid pattern: " + e.message + " (at byte " + std::to_string(e.offset) + ")");
    }
    std::string cur;
    std::string best;
    bool whole = true;
    collectLiteral(parser.nodes, root, options.ignoreCase, cur, best, whole);
    if (cur.size() > best.size())
        best = cur;
    impl->literal = std::move(best);
    impl->pureLiteral = whole && !options.wholeWord && !impl->literal.empty();
    if (options.wholeWord) {
        auto assertNode = [&](Op op) {
            Node a;
            a.kind = Node::Kind::Assert;
            a.value = static_cast<std::uint32_t>(op);
            return parser.add(std::move(a));
        };
        Node cat;
        cat.kind = Node::Kind::Cat;
        cat.kids = { assertNode(Op::NoWordBefore), root, assertNode(Op::NoWordAfter) };
        root = parser.add(std::move(cat));
    }
    if (programSize(parser.nodes, root) > maxProgramSize)
        return std::unexpected("invalid pattern: the pattern compiles to more than " + std::to_string(maxProgramSize) + " instructions");
    ProgramBuilder builder(parser.nodes);
    builder.emit(root);
    builder.prog.push_back({ Op::Match, 0, 0 });
    impl->prog = std::move(builder.prog);
    impl->classes = std::move(parser.classes);
    impl->groups = parser.groups;
    GrepMatcher matcher;
    matcher.impl_ = std::move(impl);
    return matcher;
}

bool GrepMatcher::matchLine(std::string_view line, std::size_t* column) const
{
    const Impl& m = *impl_;
    if (!m.literal.empty()) {
        std::size_t at = grepFindLiteral(line, m.literal, m.ignoreCase);
        if (at == std::string_view::npos)
            return false;
        if (m.pureLiteral) {
            if (column != nullptr)
                *column = at;
            return true;
        }
    }
    return runPike(m, line, column);
}

std::optional<GrepLineRange> GrepMatcher::nextMatchingLine(std::string_view bytes, std::size_t from, bool needColumn) const
{
    const Impl& m = *impl_;
    const std::size_t size = bytes.size();
    while (from < size) {
        std::size_t lineStart = from;
        std::size_t lineEnd;
        std::size_t found = 0;
        if (!m.literal.empty()) {
            found = grepFindLiteral(bytes.substr(from), m.literal, m.ignoreCase);
            if (found == std::string_view::npos)
                return std::nullopt;
            found += from;
            std::size_t before = bytes.rfind('\n', found);
            lineStart = (before == std::string_view::npos || before < from) ? from : before + 1;
            lineEnd = bytes.find('\n', found);
            if (lineEnd == std::string_view::npos)
                lineEnd = size;
            if (m.pureLiteral)
                return GrepLineRange{ lineStart, lineEnd, needColumn ? found - lineStart + 1 : 0 };
        } else {
            lineEnd = bytes.find('\n', from);
            if (lineEnd == std::string_view::npos)
                lineEnd = size;
        }
        std::string_view line = bytes.substr(lineStart, lineEnd - lineStart);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        std::size_t column = 0;
        if (matchLine(line, needColumn ? &column : nullptr))
            return GrepLineRange{ lineStart, lineEnd, needColumn ? column + 1 : 0 };
        from = lineEnd + 1;
    }
    return std::nullopt;
}

std::string_view GrepMatcher::requiredLiteral() const
{
    return impl_->literal;
}

bool GrepMatcher::isPureLiteral() const
{
    return impl_->pureLiteral;
}

bool GrepMatcher::find(std::string_view line, std::size_t from, std::vector<std::size_t>& spans) const
{
    const Impl& m = *impl_;
    // A match starting at or after from lies in line[from, end), so it holds the required literal.
    if (!m.literal.empty() && grepFindLiteral(line.substr(from), m.literal, m.ignoreCase) == std::string_view::npos)
        return false;
    return runPikeCaptures(m, 2 * (m.groups + 1), line, from, spans);
}

std::size_t GrepMatcher::groupCount() const
{
    return impl_->groups;
}

GrepFileHits searchGrepBuffer(std::string_view bytes, const GrepMatcher& matcher, const GrepSearchOptions& options)
{
    GrepFileHits hits;
    const std::size_t size = bytes.size();
    // Line numbers are counted forward from the last numbered offset, because lines are stored in file order.
    std::size_t cursorOffset = 0;
    std::uint64_t cursorLine = 1;
    std::size_t emittedEnd = 0; // start of the first line not yet stored
    std::size_t pendingAfter = 0;
    std::size_t stored = 0;

    auto lineEndAt = [&](std::size_t start) {
        std::size_t end = bytes.find('\n', start);
        return end == std::string_view::npos ? size : end;
    };
    auto emit = [&](std::size_t start, std::size_t end, std::size_t column, bool context, std::size_t ordinal) {
        cursorLine += static_cast<std::uint64_t>(std::count(bytes.begin() + static_cast<std::ptrdiff_t>(cursorOffset),
            bytes.begin() + static_cast<std::ptrdiff_t>(start), '\n'));
        cursorOffset = start;
        std::string_view text = bytes.substr(start, end - start);
        if (!text.empty() && text.back() == '\r')
            text.remove_suffix(1);
        hits.lines.push_back({ cursorLine, column, ordinal, context, hits.text.size(), text.size() });
        hits.text.append(text);
        emittedEnd = std::min(end + 1, size);
    };
    auto flushAfter = [&](std::size_t limit) {
        while (pendingAfter > 0 && emittedEnd < size && emittedEnd < limit) {
            std::size_t start = emittedEnd;
            emit(start, lineEndAt(start), 0, true, stored - 1);
            --pendingAfter;
        }
        pendingAfter = 0;
    };

    // The selected lines in order: matching lines, or with invert the gaps between them.
    std::optional<GrepLineRange> nextMatch;
    bool matchesExhausted = false;
    auto nextSelected = [&](std::size_t from) -> std::optional<GrepLineRange> {
        if (!options.invert)
            return matcher.nextMatchingLine(bytes, from, options.needColumn && options.collect);
        while (from < size) {
            if (!matchesExhausted && (!nextMatch || nextMatch->start < from)) {
                nextMatch = matcher.nextMatchingLine(bytes, from, false);
                matchesExhausted = !nextMatch;
            }
            std::size_t end = lineEndAt(from);
            if (nextMatch && nextMatch->start == from) {
                from = end + 1;
                continue;
            }
            return GrepLineRange{ from, end, 0 };
        }
        return std::nullopt;
    };

    std::size_t from = 0;
    while (hits.total < options.maxSelected) {
        std::optional<GrepLineRange> line = nextSelected(from);
        if (!line)
            break;
        ++hits.total;
        from = line->end + 1;
        if (!options.collect)
            continue;
        if (stored >= options.maxStored)
            continue;
        flushAfter(line->start);
        std::size_t start = line->start;
        for (std::size_t k = 0; k < options.before && start > emittedEnd; ++k) {
            if (start == 1) {
                start = 0;
            } else {
                std::size_t previous = bytes.rfind('\n', start - 2);
                start = previous == std::string_view::npos ? 0 : previous + 1;
            }
        }
        while (start < line->start) {
            emit(start, lineEndAt(start), 0, true, stored);
            start = emittedEnd;
        }
        emit(line->start, line->end, line->column, false, stored);
        ++stored;
        pendingAfter = options.after;
    }
    if (options.collect)
        flushAfter(size);
    return hits;
}

std::expected<GrepReplaceTemplate, std::string> parseGrepReplaceTemplate(std::string_view text, bool literal, std::size_t groups)
{
    if (text.find_first_of("\r\n") != std::string_view::npos)
        return std::unexpected("--replace: a replacement cannot contain a line break");
    if (auto valid = validateUtf8(text); !valid)
        return std::unexpected("--replace: the replacement is not valid UTF-8: " + valid.error());
    GrepReplaceTemplate t;
    auto addText = [&](std::string_view piece) {
        if (t.pieces.empty() || t.pieces.back().group != -1)
            t.pieces.push_back({});
        t.pieces.back().text.append(piece);
    };
    if (literal) {
        addText(text);
        return t;
    }
    for (std::size_t i = 0; i < text.size();) {
        std::size_t dollar = text.find('$', i);
        addText(text.substr(i, dollar == std::string_view::npos ? std::string_view::npos : dollar - i));
        if (dollar == std::string_view::npos)
            break;
        i = dollar + 1;
        if (i < text.size() && text[i] == '$') {
            addText("$");
            ++i;
            continue;
        }
        bool braced = i < text.size() && text[i] == '{';
        std::size_t digits = braced ? i + 1 : i;
        std::size_t end = digits;
        while (end < text.size() && text[end] >= '0' && text[end] <= '9')
            ++end;
        if (end == digits || (braced && (end >= text.size() || text[end] != '}')))
            return std::unexpected("--replace: '$' at byte " + std::to_string(dollar) +
                                   " must be followed by a group number, {number} or '$' (write $$ for a literal '$')");
        std::string_view number = text.substr(digits, end - digits);
        std::size_t group = 0;
        auto [ptr, error] = std::from_chars(number.data(), number.data() + number.size(), group);
        if (error != std::errc() || group > groups)
            return std::unexpected("--replace: $" + std::string(number) + " refers to group " + std::string(number) + ", but the pattern has " +
                                   std::to_string(groups) + (groups == 1 ? " capture group" : " capture groups"));
        t.pieces.push_back({ {}, static_cast<int>(group) });
        i = braced ? end + 1 : end;
    }
    return t;
}

GrepReplaceResult grepReplaceBuffer(std::string_view bytes, const GrepReplaceSpec& spec)
{
    GrepReplaceResult result;
    const GrepMatcher& matcher = *spec.matcher;
    const std::size_t bom = bytes.starts_with("\xEF\xBB\xBF") ? 3 : 0;
    const std::string_view body = bytes.substr(bom);
    for (const GrepMatcher& g : spec.whenFile)
        if (!g.nextMatchingLine(body, 0, false))
            return result;
    for (const GrepMatcher& g : spec.unlessFile)
        if (g.nextMatchingLine(body, 0, false))
            return result;

    std::size_t copied = 0; // body bytes before this offset are in result.text already
    std::size_t lineOffset = 0;
    std::uint64_t lineNumber = 1; // of the line starting at lineOffset
    std::vector<std::size_t> spans;
    std::string rewritten;
    for (std::size_t from = 0; from < body.size();) {
        std::optional<GrepLineRange> hit = matcher.nextMatchingLine(body, from, false);
        if (!hit)
            break;
        from = hit->end + 1;
        lineNumber += static_cast<std::uint64_t>(std::count(body.begin() + static_cast<std::ptrdiff_t>(lineOffset),
                                                            body.begin() + static_cast<std::ptrdiff_t>(hit->start), '\n'));
        lineOffset = hit->start;
        if (lineNumber > spec.lastLine)
            break;
        if (lineNumber < spec.firstLine)
            continue;
        std::string_view line = body.substr(hit->start, hit->end - hit->start);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        bool selected = std::all_of(spec.whenLine.begin(), spec.whenLine.end(), [&](const GrepMatcher& g) { return g.matchLine(line); }) &&
                        std::none_of(spec.unlessLine.begin(), spec.unlessLine.end(), [&](const GrepMatcher& g) { return g.matchLine(line); });
        if (!selected)
            continue;

        rewritten.clear();
        std::uint64_t made = 0;
        std::size_t kept = 0;                            // line bytes before this offset are in rewritten
        std::size_t previousEnd = std::string_view::npos; // where the last replaced match ended
        for (std::size_t pos = 0; pos <= line.size() && matcher.find(line, pos, spans);) {
            std::size_t start = spans[0];
            std::size_t end = spans[1];
            std::size_t step = 0;
            if (start < line.size())
                decodeAt(line, start, step);
            if (start == end && start == previousEnd) {
                if (start >= line.size())
                    break;
                pos = start + step;
                continue;
            }
            rewritten.append(line.substr(kept, start - kept));
            for (const GrepReplaceTemplate::Piece& piece : spec.replacement.pieces) {
                if (piece.group < 0) {
                    rewritten.append(piece.text);
                } else {
                    std::size_t s = spans[2 * static_cast<std::size_t>(piece.group)];
                    std::size_t e = spans[2 * static_cast<std::size_t>(piece.group) + 1];
                    if (s != std::string_view::npos && e != std::string_view::npos)
                        rewritten.append(line.substr(s, e - s));
                }
            }
            ++made;
            kept = end;
            previousEnd = end;
            if (start != end) {
                pos = end;
            } else {
                if (start >= line.size())
                    break;
                pos = start + step;
            }
        }
        if (made == 0)
            continue;
        rewritten.append(line.substr(kept));
        if (result.replacements == 0) {
            result.text.reserve(bytes.size() + bytes.size() / 8);
            result.text.append(bytes.substr(0, bom));
        }
        result.text.append(body.substr(copied, hit->start - copied));
        result.text.append(rewritten);
        copied = hit->start + line.size();
        result.replacements += made;
    }
    if (result.replacements > 0)
        result.text.append(body.substr(copied));
    return result;
}

namespace {

// Whether glob (a .gitignore segment: * ? [set] and backslash escapes) matches all of text.
bool globMatch(std::string_view glob, std::string_view text)
{
    std::size_t g = 0;
    std::size_t t = 0;
    std::size_t starGlob = std::string_view::npos;
    std::size_t starText = 0;
    while (t < text.size()) {
        bool step = false;
        std::size_t length = 1;
        if (g < glob.size()) {
            char c = glob[g];
            if (c == '*') {
                starGlob = ++g;
                starText = t;
                continue;
            }
            if (c == '?') {
                decodeAt(text, t, length);
                ++g;
                step = true;
            } else if (c == '[') {
                std::size_t close = g + 1;
                if (close < glob.size() && (glob[close] == '!' || glob[close] == '^'))
                    ++close;
                if (close < glob.size() && glob[close] == ']')
                    ++close;
                while (close < glob.size() && glob[close] != ']')
                    ++close;
                if (close < glob.size()) {
                    std::uint32_t cp = decodeAt(text, t, length);
                    std::size_t i = g + 1;
                    bool negate = glob[i] == '!' || glob[i] == '^';
                    if (negate)
                        ++i;
                    bool in = false;
                    while (i < close) {
                        std::size_t lo = 0;
                        std::uint32_t a = decodeAt(glob, i, lo);
                        i += lo;
                        std::uint32_t b = a;
                        if (i + 1 < close && glob[i] == '-') {
                            b = decodeAt(glob, i + 1, lo);
                            i += 1 + lo;
                        }
                        in = in || (cp >= a && cp <= b);
                    }
                    step = in != negate;
                    g = close + 1;
                } else {
                    step = text[t] == '[';
                    ++g;
                }
            } else {
                if (c == '\\' && g + 1 < glob.size())
                    c = glob[++g];
                step = text[t] == c;
                ++g;
            }
        }
        if (step) {
            t += length;
            continue;
        }
        if (starGlob == std::string_view::npos)
            return false;
        g = starGlob;
        starText += 1;
        while (starText < text.size() && (static_cast<unsigned char>(text[starText]) & 0xC0) == 0x80)
            ++starText;
        t = starText;
        if (starText > text.size())
            return false;
    }
    while (g < glob.size() && glob[g] == '*')
        ++g;
    return g == glob.size();
}

// Whether segments[si..] match comps[ci..] exactly; a "**" segment takes any number of components
// (at least one when it is the last segment, so "a/**" holds what is inside a, not a itself).
bool segmentsMatch(const std::vector<std::string>& segments, std::size_t si, const std::vector<std::string_view>& comps, std::size_t ci)
{
    if (si == segments.size())
        return ci == comps.size();
    if (segments[si] == "**") {
        if (si + 1 == segments.size())
            return ci < comps.size();
        for (std::size_t k = ci; k <= comps.size(); ++k)
            if (segmentsMatch(segments, si + 1, comps, k))
                return true;
        return false;
    }
    return ci < comps.size() && globMatch(segments[si], comps[ci]) && segmentsMatch(segments, si + 1, comps, ci + 1);
}

// Splits path at '/', dropping empty parts.
std::vector<std::string_view> splitPath(std::string_view path)
{
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (start <= path.size()) {
        std::size_t slash = path.find('/', start);
        if (slash == std::string_view::npos)
            slash = path.size();
        if (slash > start)
            parts.push_back(path.substr(start, slash - start));
        start = slash + 1;
    }
    return parts;
}

} // namespace

std::optional<GrepIgnoreRule> parseGrepIgnoreLine(std::string_view line)
{
    if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);
    // Trailing spaces are dropped unless a backslash escapes the last one.
    while (!line.empty() && line.back() == ' ' && (line.size() < 2 || line[line.size() - 2] != '\\'))
        line.remove_suffix(1);
    if (line.empty() || line.front() == '#')
        return std::nullopt;
    GrepIgnoreRule rule;
    if (line.front() == '!') {
        rule.negate = true;
        line.remove_prefix(1);
    }
    if (!line.empty() && line.back() == '/') {
        rule.dirOnly = true;
        line.remove_suffix(1);
    }
    rule.anchored = line.find('/') != std::string_view::npos;
    for (std::string_view part : splitPath(line))
        rule.segments.emplace_back(part);
    if (rule.segments.empty())
        return std::nullopt;
    return rule;
}

std::vector<GrepIgnoreRule> parseGrepIgnoreFile(std::string_view text)
{
    if (text.starts_with("\xEF\xBB\xBF"))
        text.remove_prefix(3);
    std::vector<GrepIgnoreRule> rules;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos)
            end = text.size();
        if (auto rule = parseGrepIgnoreLine(text.substr(start, end - start)))
            rules.push_back(std::move(*rule));
        start = end + 1;
    }
    return rules;
}

std::optional<bool> grepIgnoreDecision(std::span<const GrepIgnoreRule> rules, std::string_view relPath, bool isDirectory)
{
    std::vector<std::string_view> comps = splitPath(relPath);
    if (comps.empty())
        return std::nullopt;
    for (std::size_t i = rules.size(); i-- > 0;) {
        const GrepIgnoreRule& rule = rules[i];
        if (rule.dirOnly && !isDirectory)
            continue;
        bool hit = rule.anchored ? segmentsMatch(rule.segments, 0, comps, 0) : globMatch(rule.segments[0], comps.back());
        if (hit)
            return !rule.negate;
    }
    return std::nullopt;
}

namespace {

constexpr std::size_t defaultLimit = 1000;
constexpr std::size_t maxCountArg = 1000000000;

// Everything the command line can say.
struct GrepArgs
{
    std::string pattern;
    bool havePattern = false;
    std::vector<std::string> paths;
    GrepPatternOptions pattern_;
    bool json = false;
    bool filesOnly = false;
    bool count = false;
    bool noIgnore = false;
    bool binary = false;
    bool invert = false;
    std::size_t before = 0;
    std::size_t after = 0;
    std::size_t limit = defaultLimit; // SIZE_MAX: no limit
    std::size_t maxPerFile = SIZE_MAX;
    unsigned threads = 0;
    std::vector<std::string> globs;
    std::vector<std::string> types;
    std::optional<std::string> replace;  // --replace: the template
    bool apply = false;
    std::vector<std::string> whenLine;    // --when
    std::vector<std::string> unlessLine;  // --unless
    std::vector<std::string> whenFile;    // --when-file
    std::vector<std::string> unlessFile;  // --unless-file
    std::uint64_t firstLine = 1;          // --lines A:B
    std::uint64_t lastLine = UINT64_MAX;
    bool haveLines = false;
    bool help = false;
};

// File types for --type: a name and the extensions (lower case, with the dot) it stands for.
struct GrepType
{
    std::string_view name;
    std::vector<std::string_view> extensions;
};

const std::vector<GrepType>& grepTypes()
{
    static const std::vector<GrepType> types{
        { "c", { ".c", ".h" } },
        { "cpp", { ".cpp", ".cc", ".cxx", ".c++", ".h", ".hpp", ".hh", ".hxx", ".inl" } },
        { "cs", { ".cs" } },
        { "css", { ".css" } },
        { "go", { ".go" } },
        { "html", { ".html", ".htm" } },
        { "java", { ".java" } },
        { "js", { ".js", ".mjs", ".cjs", ".jsx" } },
        { "json", { ".json" } },
        { "md", { ".md", ".markdown" } },
        { "py", { ".py" } },
        { "rs", { ".rs" } },
        { "sh", { ".sh", ".bash" } },
        { "ts", { ".ts", ".tsx" } },
        { "txt", { ".txt" } },
        { "xml", { ".xml" } },
        { "yaml", { ".yaml", ".yml" } },
    };
    return types;
}

constexpr std::string_view grepHelpText =
    "forge grep: fast recursive text search (regex, linear time; honours .gitignore).\n"
    "\n"
    "usage: forge grep [options] PATTERN [PATH...]\n"
    "       forge grep [options] -e PATTERN [PATH...]\n"
    "       command | forge grep [options] PATTERN        (no PATH, stdin piped; '-' also means stdin)\n"
    "\n"
    "pattern:\n"
    "  -F            PATTERN is a literal string        -i  case-insensitive (ASCII, Latin-1/Ext-A, Greek, Cyrillic)\n"
    "  -w            match whole words only             -v  select the lines that do not match\n"
    "  -e PATTERN    PATTERN (use for patterns that start with '-')\n"
    "  regex: literals . [a-z] [^..] [[:alpha:]] \\d \\w \\s \\D \\W \\S \\b \\B ^ $ (..) (?:..) | * + ? {m} {m,} {m,n}\n"
    "  and lazy *? +? ?? {..}?; backreferences, lookaround, named groups and inline flags are rejected (exit 2).\n"
    "\n"
    "replace (forge grep --replace T PATTERN PATH...; nothing is written without --apply):\n"
    "  --replace T   replace every match on the selected lines with T and print a unified diff (3 lines of\n"
    "                context, labels a/PATH b/PATH). In T, $N and ${N} insert group N (groups are numbered\n"
    "                by their '(' from the left; (?:..) does not count), $0 the whole match, $$ one '$'; any\n"
    "                other '$', a group the pattern lacks, or a line break is an error. With -F, T is literal.\n"
    "                A group that took no part inserts nothing. Matches on a line do not overlap; an empty\n"
    "                match where the previous match ended is skipped (x* on abc gives -a-b-c-).\n"
    "  --apply       write the changes: each file atomically (temporary file, then rename), keeping a UTF-8\n"
    "                byte-order mark, every line ending (LF, CRLF, mixed) and every byte outside a match.\n"
    "                A file changed on disk since it was read is not written. A binary file (NUL in its\n"
    "                first 8 KiB), invalid UTF-8 or an unreadable file that would change is refused, and\n"
    "                then --apply writes nothing.\n"
    "  --when PAT    only lines that also match PAT       --unless PAT  never lines that match PAT\n"
    "  --when-file PAT, --unless-file PAT   only files that have / do not have a line matching PAT\n"
    "  --lines A:B   only lines A to B (1-based, inclusive). Guards repeat (every --when must match, any\n"
    "                --unless excludes) and read PAT with the same -F -i -w as PATTERN.\n"
    "  --json        a summary: applied, filesScanned, filesChanged, replacements, files[] {path,\n"
    "                replacements}, skipped[] {path, reason} and the skip counters; no diff.\n"
    "  exit 0: something to replace (or replaced), 1: nothing, 2: bad arguments or a file refused or\n"
    "  not written. Not with stdin, -v, -l, -c, -a, -A, -B, -C, -m or --limit.\n"
    "\n"
    "output (default: path:line:text; the exit code is 0 for a match, 1 for none, 2 for bad arguments):\n"
    "  --json        one JSON object: matches[], total (exact), returned, truncated and the skip counters\n"
    "  -l, --files   list the files that match            -c, --count  per-file match counts\n"
    "  -A N -B N -C N, --context N   context lines (shown as path-line-text, groups split by --)\n"
    "  --limit N     show at most N matches (default 1000, 0 = all); the total stays exact\n"
    "  -m, --max-per-file N   stop each file after N matching lines (the total is then a lower bound)\n"
    "  -n            accepted and ignored (line numbers are always shown)\n"
    "\n"
    "files:\n"
    "  --glob PAT    only files matching PAT (gitignore glob syntax); '!PAT' excludes; repeatable\n"
    "  --type NAME   only files of a type (c cpp cs css go html java js json md py rs sh ts txt xml yaml); repeatable\n"
    "  --no-ignore   do not read .gitignore files (.git is always skipped)\n"
    "  -a, --binary  search files with a NUL in their first 8 KiB instead of skipping them\n"
    "  --threads N   worker threads (default: hardware threads, at most 16; the output does not depend on it)\n"
    "  -h, --help    this text\n";

// Parses a non-negative decimal option value: all digits, at most maxCountArg.
std::expected<std::size_t, std::string> parseCountArg(std::string_view option, std::string_view text)
{
    std::size_t value = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc() || end != text.data() + text.size() || value > maxCountArg)
        return std::unexpected("forge grep: " + std::string(option) + " needs a whole number up to 1000000000, got '" + std::string(text) + "'");
    return value;
}

// Parses the command line into GrepArgs, or a named error (the caller exits 2).
std::expected<GrepArgs, std::string> parseGrepArgs(std::span<const std::string_view> args)
{
    GrepArgs a;
    bool optionsDone = false;
    auto setNumber = [&](std::string_view name, std::string_view text, std::size_t& target) -> std::optional<std::string> {
        auto n = parseCountArg(name, text);
        if (!n)
            return n.error();
        target = *n;
        return std::nullopt;
    };
    // Applies a value option; value is the attached or next argument.
    auto applyValue = [&](std::string_view name, std::string_view value) -> std::optional<std::string> {
        std::size_t n = 0;
        if (name == "-e") {
            if (a.havePattern)
                return "forge grep: only one pattern is supported";
            a.pattern = value;
            a.havePattern = true;
            return std::nullopt;
        }
        if (name == "--glob") {
            a.globs.emplace_back(value);
            return std::nullopt;
        }
        if (name == "--type") {
            a.types.emplace_back(value);
            return std::nullopt;
        }
        if (name == "--replace") {
            a.replace = std::string(value);
            return std::nullopt;
        }
        if (name == "--when" || name == "--unless" || name == "--when-file" || name == "--unless-file") {
            auto& list = name == "--when" ? a.whenLine : name == "--unless"  ? a.unlessLine
                                                     : name == "--when-file" ? a.whenFile
                                                                             : a.unlessFile;
            list.emplace_back(value);
            return std::nullopt;
        }
        if (name == "--lines") {
            std::size_t colon = value.find(':');
            std::uint64_t first = 0;
            std::uint64_t last = 0;
            auto number = [](std::string_view text, std::uint64_t& out) {
                auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
                return !text.empty() && error == std::errc() && end == text.data() + text.size();
            };
            if (colon == std::string_view::npos || !number(value.substr(0, colon), first) || !number(value.substr(colon + 1), last) || first == 0 ||
                last < first)
                return "forge grep: --lines needs A:B with 1 <= A <= B, got '" + std::string(value) + "'";
            a.firstLine = first;
            a.lastLine = last;
            a.haveLines = true;
            return std::nullopt;
        }
        if (auto e = setNumber(name, value, n))
            return e;
        if (name == "-A")
            a.after = n;
        else if (name == "-B")
            a.before = n;
        else if (name == "-C" || name == "--context")
            a.before = a.after = n;
        else if (name == "--limit")
            a.limit = n == 0 ? SIZE_MAX : n;
        else if (name == "-m" || name == "--max-per-file") {
            if (n == 0)
                return "forge grep: " + std::string(name) + " needs at least 1";
            a.maxPerFile = n;
        } else if (name == "--threads") {
            if (n == 0 || n > 64)
                return "forge grep: --threads needs a number from 1 to 64";
            a.threads = static_cast<unsigned>(n);
        }
        return std::nullopt;
    };
    auto isValueOption = [](std::string_view name) {
        return name == "-e" || name == "--glob" || name == "--type" || name == "-A" || name == "-B" || name == "-C" || name == "--context" || name == "--limit" || name == "-m" || name == "--max-per-file" || name == "--threads" || name == "--replace" || name == "--when" || name == "--unless" || name == "--when-file" || name == "--unless-file" || name == "--lines";
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        if (optionsDone || arg == "-" || arg.size() < 2 || arg[0] != '-') {
            if (!a.havePattern) {
                a.pattern = arg;
                a.havePattern = true;
            } else {
                a.paths.emplace_back(arg);
            }
            continue;
        }
        if (arg == "--") {
            optionsDone = true;
            continue;
        }
        if (arg.starts_with("--")) {
            std::string_view name = arg;
            std::string_view attached;
            bool hasAttached = false;
            if (std::size_t eq = arg.find('='); eq != std::string_view::npos) {
                name = arg.substr(0, eq);
                attached = arg.substr(eq + 1);
                hasAttached = true;
            }
            if (isValueOption(name)) {
                if (!hasAttached) {
                    if (i + 1 >= args.size())
                        return std::unexpected("forge grep: " + std::string(name) + " needs a value");
                    attached = args[++i];
                }
                if (auto e = applyValue(name, attached))
                    return std::unexpected(*e);
                continue;
            }
            if (hasAttached)
                return std::unexpected("forge grep: " + std::string(name) + " takes no value");
            if (name == "--help")
                a.help = true;
            else if (name == "--json")
                a.json = true;
            else if (name == "--files")
                a.filesOnly = true;
            else if (name == "--count")
                a.count = true;
            else if (name == "--no-ignore")
                a.noIgnore = true;
            else if (name == "--binary")
                a.binary = true;
            else if (name == "--ignore-case")
                a.pattern_.ignoreCase = true;
            else if (name == "--fixed-strings")
                a.pattern_.fixed = true;
            else if (name == "--word-regexp")
                a.pattern_.wholeWord = true;
            else if (name == "--invert-match")
                a.invert = true;
            else if (name == "--apply")
                a.apply = true;
            else
                return std::unexpected("forge grep: unknown option '" + std::string(name) + "'");
            continue;
        }
        // A cluster of short options; a value option ends it and takes the rest or the next argument.
        for (std::size_t j = 1; j < arg.size(); ++j) {
            std::string name = std::string("-") + arg[j];
            if (isValueOption(name)) {
                std::string_view value = arg.substr(j + 1);
                if (value.empty()) {
                    if (i + 1 >= args.size())
                        return std::unexpected("forge grep: " + name + " needs a value");
                    value = args[++i];
                }
                if (auto e = applyValue(name, value))
                    return std::unexpected(*e);
                break;
            }
            switch (arg[j]) {
            case 'h': a.help = true; break;
            case 'i': a.pattern_.ignoreCase = true; break;
            case 'F': a.pattern_.fixed = true; break;
            case 'w': a.pattern_.wholeWord = true; break;
            case 'v': a.invert = true; break;
            case 'l': a.filesOnly = true; break;
            case 'c': a.count = true; break;
            case 'a': a.binary = true; break;
            case 'n': break;
            default: return std::unexpected("forge grep: unknown option '" + name + "'");
            }
        }
    }
    if (a.help)
        return a;
    if (!a.havePattern)
        return std::unexpected("forge grep: no pattern given (usage: forge grep [options] PATTERN [PATH...])");
    if (a.filesOnly && a.count)
        return std::unexpected("forge grep: --files and --count cannot be combined");
    bool guarded = !a.whenLine.empty() || !a.unlessLine.empty() || !a.whenFile.empty() || !a.unlessFile.empty() || a.haveLines;
    if (!a.replace && (a.apply || guarded))
        return std::unexpected("forge grep: --apply, --when, --unless, --when-file, --unless-file and --lines need --replace");
    if (a.replace) {
        if (a.invert || a.filesOnly || a.count || a.binary || a.before != 0 || a.after != 0 || a.limit != defaultLimit || a.maxPerFile != SIZE_MAX)
            return std::unexpected("forge grep: --replace cannot be combined with -v, -l, -c, -a, -A, -B, -C, -m or --limit");
        if (a.paths.empty() || std::find(a.paths.begin(), a.paths.end(), "-") != a.paths.end())
            return std::unexpected("forge grep: --replace needs file or directory paths (it does not read stdin)");
    }
    for (const std::string& t : a.types) {
        bool known = std::any_of(grepTypes().begin(), grepTypes().end(), [&](const GrepType& g) { return g.name == t; });
        if (!known)
            return std::unexpected("forge grep: unknown --type '" + t + "' (see --help for the names)");
    }
    return a;
}

} // namespace

namespace {

using GrepFile = WalkedFile;

// What the walk saw besides the files it kept.
struct WalkStats
{
    std::size_t accessDenied = 0;
    std::size_t skippedIgnored = 0;
    std::size_t skippedLinks = 0;
    std::size_t skippedFiltered = 0;
    std::size_t ignoreFiles = 0;
    std::size_t ignoreRules = 0;
};

// The rules of one .gitignore and the display path (with trailing '/', or empty) of its directory.
struct IgnoreScope
{
    std::string dirDisplay;
    std::vector<GrepIgnoreRule> rules;
};

// The --glob / --type filters, compiled once. Globs are evaluated in argument order (last matching
// rule wins, like .gitignore); if any positive glob is given, a file must match one unless a later
// '!PAT' excludes it.
struct FileFilter
{
    std::vector<GrepIgnoreRule> rules;
    bool hasInclude = false;
    std::vector<std::string_view> extensions;

    // Whether rule matches path (for a dirOnly rule on a file, any ancestor directory of path matches).
    static bool ruleMatches(const GrepIgnoreRule& r, std::string_view path, bool isDirectory)
    {
        if (!r.dirOnly || isDirectory)
            return grepIgnoreDecision(std::span<const GrepIgnoreRule>(&r, 1), path, isDirectory).has_value();
        for (std::size_t pos = path.find('/'); pos != std::string_view::npos; pos = path.find('/', pos + 1)) {
            if (grepIgnoreDecision(std::span<const GrepIgnoreRule>(&r, 1), path.substr(0, pos), true).has_value())
                return true;
        }
        return false;
    }

    // Whether a directory at display path is pruned by a trailing '!PAT' rule with no later positive rule.
    bool excludesDir(std::string_view display) const
    {
        bool excluded = false;
        for (const GrepIgnoreRule& r : rules) {
            if (!r.negate) {
                if (excluded)
                    return false;
            } else if (ruleMatches(r, display, true)) {
                excluded = true;
            }
        }
        return excluded;
    }

    // Whether the file at display path passes every filter.
    bool allows(std::string_view display) const
    {
        if (!extensions.empty()) {
            bool known = false;
            for (std::string_view ext : extensions) {
                if (display.size() >= ext.size()) {
                    std::string_view tail = display.substr(display.size() - ext.size());
                    known = known || std::equal(tail.begin(), tail.end(), ext.begin(), [](char x, char y) { return asciiLower(x) == y; });
                }
            }
            if (!known)
                return false;
        }
        if (rules.empty())
            return true;
        bool allowed = !hasInclude;
        for (const GrepIgnoreRule& r : rules) {
            if (ruleMatches(r, display, false))
                allowed = !r.negate;
        }
        return allowed;
    }
};

std::string utf8Of(const std::filesystem::path& p)
{
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

// The rules in force in one directory: the innermost .gitignore's scope and the chain of the scopes above it.
struct ScopeNode
{
    IgnoreScope scope;
    std::shared_ptr<const ScopeNode> parent;
};
using ScopeChain = std::shared_ptr<const ScopeNode>;

// Collects the files under a directory in whatever order the file system lists them (the caller sorts).
// Directories are listed by up to `threads` workers sharing one queue; what a worker finds is merged
// afterwards, so the set of files and the counters never depend on the thread count.
class GrepWalker
{
public:
    GrepWalker(bool useIgnore, const FileFilter& filter, unsigned threads) : useIgnore_(useIgnore), filter_(filter), threads_(threads) {}

    std::vector<GrepFile> files;
    WalkStats stats;

    // Walks dir. display: its path as shown, '/'-terminated, or empty for the working directory.
    void walk(const std::filesystem::path& dir, const std::string& display)
    {
        pending_ = 1;
        queue_.push_back({ dir, display, rootScopes_ });
        std::vector<Found> found(threads_);
        std::vector<std::thread> pool;
        for (unsigned t = 1; t < threads_; ++t)
            pool.emplace_back([&, t] { work(found[t]); });
        work(found[0]);
        for (std::thread& t : pool)
            t.join();
        for (Found& f : found) {
            files.insert(files.end(), std::make_move_iterator(f.files.begin()), std::make_move_iterator(f.files.end()));
            stats.accessDenied += f.stats.accessDenied;
            stats.skippedIgnored += f.stats.skippedIgnored;
            stats.skippedLinks += f.stats.skippedLinks;
            stats.skippedFiltered += f.stats.skippedFiltered;
            stats.ignoreFiles += f.stats.ignoreFiles;
            stats.ignoreRules += f.stats.ignoreRules;
        }
    }

    // Prepares to walk absRoot, shown as display. Reads the .gitignore of every directory from the
    // enclosing git repository's top down to absRoot's parent, so a search below the top still honours
    // the top's rules; without an enclosing repository only absRoot's own subtree counts.
    void setRoot(const std::filesystem::path& absRoot, const std::string& display)
    {
        namespace fs = std::filesystem;
        rootDisplay_ = display;
        virtualPrefix_.clear();
        rootScopes_ = nullptr;
        if (!useIgnore_)
            return;
        fs::path normalized = absRoot.lexically_normal();
        while (normalized.has_relative_path() && (normalized.filename().empty() || normalized.filename() == "."))
            normalized = normalized.parent_path();
        std::vector<fs::path> dirs{ normalized };
        std::size_t top = SIZE_MAX;
        for (std::size_t i = 0;; ++i) {
            std::error_code ec;
            if (fs::exists(dirs[i] / ".git", ec)) {
                top = i;
                break;
            }
            fs::path parent = dirs[i].parent_path();
            if (parent.empty() || parent == dirs[i])
                break;
            dirs.push_back(parent);
        }
        if (top == SIZE_MAX || top == 0)
            return;
        std::vector<std::string> virtualDirs(top + 1);
        for (std::size_t i = top; i-- > 0;)
            virtualDirs[i] = virtualDirs[i + 1] + utf8Of(dirs[i].filename()) + "/";
        virtualPrefix_ = virtualDirs[0];
        Found setup;
        for (std::size_t i = top; i > 0; --i)
            rootScopes_ = loadIgnore(dirs[i], virtualDirs[i], rootScopes_, setup.stats);
        stats.accessDenied += setup.stats.accessDenied;
        stats.ignoreFiles += setup.stats.ignoreFiles;
        stats.ignoreRules += setup.stats.ignoreRules;
    }

private:
    // One directory still to list.
    struct Task
    {
        std::filesystem::path dir;
        std::string display;
        ScopeChain scopes;
    };

    // What one worker found.
    struct Found
    {
        std::vector<GrepFile> files;
        WalkStats stats;
    };

    std::string rootDisplay_;
    std::string virtualPrefix_;
    ScopeChain rootScopes_;
    bool useIgnore_;
    const FileFilter& filter_;
    unsigned threads_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Task> queue_;
    std::size_t pending_ = 0; // directories queued or being listed; zero ends the walk

    // The path of a displayed path from the repository's top.
    std::string virtualPath(const std::string& display) const { return virtualPrefix_ + display.substr(rootDisplay_.size()); }

    // Takes directories off the queue and lists them until none is queued or being listed.
    void work(Found& found)
    {
        for (;;) {
            Task task;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [&] { return !queue_.empty() || pending_ == 0; });
                if (queue_.empty())
                    return;
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            std::vector<Task> subdirs;
            list(task, found, subdirs);
            std::lock_guard lock(mutex_);
            pending_ += subdirs.size();
            for (Task& s : subdirs)
                queue_.push_back(std::move(s));
            --pending_;
            wake_.notify_all();
        }
    }

    // Returns parent with the rules of dir's .gitignore (dirVirtual: dir's path from the repository top)
    // added, or parent itself when there are none.
    ScopeChain loadIgnore(const std::filesystem::path& dir, const std::string& dirVirtual, const ScopeChain& parent, WalkStats& counts) const
    {
        namespace fs = std::filesystem;
        if (!useIgnore_)
            return parent;
        std::error_code ec;
        fs::path ignorePath = dir / ".gitignore";
        if (!fs::is_regular_file(ignorePath, ec))
            return parent;
        auto bytes = mapFile(utf8Of(ignorePath));
        if (!bytes) {
            ++counts.accessDenied;
            return parent;
        }
        IgnoreScope scope{ dirVirtual, parseGrepIgnoreFile(bytes->bytes()) };
        ++counts.ignoreFiles;
        counts.ignoreRules += scope.rules.size();
        if (scope.rules.empty())
            return parent;
        return std::make_shared<const ScopeNode>(ScopeNode{ std::move(scope), parent });
    }

    // Whether the innermost .gitignore with an opinion ignores the entry shown as display.
    bool ignored(const ScopeChain& scopes, const std::string& display, bool isDirectory) const
    {
        for (const ScopeNode* node = scopes.get(); node != nullptr; node = node->parent.get()) {
            if (auto d = grepIgnoreDecision(node->scope.rules, std::string_view(virtualPath(display)).substr(node->scope.dirDisplay.size()), isDirectory))
                return *d;
        }
        return false;
    }

    // Lists one directory: keeps its regular files in found, appends its subdirectories to subdirs.
    void list(const Task& task, Found& found, std::vector<Task>& subdirs) const
    {
        namespace fs = std::filesystem;
        ScopeChain scopes = loadIgnore(task.dir, virtualPath(task.display), task.scopes, found.stats);
        std::error_code ec;
        fs::directory_iterator it(task.dir, ec);
        if (ec) {
            ++found.stats.accessDenied;
            return;
        }
        for (; it != fs::directory_iterator(); it.increment(ec)) {
            if (ec) {
                ++found.stats.accessDenied;
                break;
            }
            visit(*it, task.display, scopes, found, subdirs);
        }
    }

    // Handles one directory entry: queue directories, keep regular files, count the rest.
    void visit(const std::filesystem::directory_entry& entry, const std::string& display, const ScopeChain& scopes, Found& found,
        std::vector<Task>& subdirs) const
    {
        namespace fs = std::filesystem;
        std::string name = utf8Of(entry.path().filename());
        if (name == ".git")
            return;
        std::error_code ec;
        fs::file_status status = entry.symlink_status(ec);
        if (ec) {
            ++found.stats.accessDenied;
            return;
        }
        bool isLink = status.type() == fs::file_type::symlink;
#ifdef _WIN32
        isLink = isLink || status.type() == fs::file_type::junction;
#endif
        if (isLink) {
            ++found.stats.skippedLinks;
            return;
        }
        bool isDirectory = status.type() == fs::file_type::directory;
        if (!isDirectory && status.type() != fs::file_type::regular)
            return;
        std::string shown = display + name;
        if (ignored(scopes, shown, isDirectory)) {
            ++found.stats.skippedIgnored;
            return;
        }
        if (isDirectory) {
            if (filter_.excludesDir(shown)) {
                ++found.stats.skippedFiltered;
                return;
            }
            subdirs.push_back({ entry.path(), shown + "/", scopes });
        } else if (!filter_.allows(shown)) {
            ++found.stats.skippedFiltered;
        } else {
            found.files.push_back({ shown, utf8Of(entry.path()) });
        }
    }
};

// The outcome of searching one file.
struct FileResult
{
    enum class Status : std::uint8_t { Searched, Binary, Unreadable } status = Status::Searched;
    GrepFileHits hits;
};

// Searches bytes for the command's options; skips a binary buffer unless --binary.
FileResult searchBytes(std::string_view bytes, const GrepMatcher& matcher, const GrepArgs& args, const GrepSearchOptions& options)
{
    FileResult r;
    if (!args.binary && std::memchr(bytes.data(), 0, std::min(bytes.size(), binarySniffBytes)) != nullptr) {
        r.status = FileResult::Status::Binary;
        return r;
    }
    r.hits = searchGrepBuffer(bytes, matcher, options);
    return r;
}

// Calls work(i) once for every i in [0, count) on up to threads workers, each taking the next i.
template <class Work>
void forEachIndex(std::size_t count, unsigned threads, const Work& work)
{
    std::atomic<std::size_t> next{ 0 };
    auto worker = [&] {
        for (std::size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1))
            work(i);
    };
    unsigned workers = static_cast<unsigned>(std::min<std::size_t>(threads, count));
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < workers; ++t)
        pool.emplace_back(worker);
    worker();
    for (std::thread& t : pool)
        t.join();
}

// Searches every file on up to threads workers; results[i] belongs to files[i], so the output order
// never depends on which worker got there first.
std::vector<FileResult> searchFiles(const std::vector<GrepFile>& files, const GrepMatcher& matcher, const GrepArgs& args,
                                    const GrepSearchOptions& options, unsigned threads)
{
    std::vector<FileResult> results(files.size());
    forEachIndex(files.size(), threads, [&](std::size_t i) {
        auto mapped = mapFile(files[i].osPath);
        if (!mapped) {
            results[i].status = FileResult::Status::Unreadable;
            return;
        }
        results[i] = searchBytes(mapped->bytes(), matcher, args, options);
    });
    return results;
}


// A directory argument as a display prefix: '/' separators, no leading "./", one trailing '/', empty for "." or "./".
std::string displayPrefixOf(std::string_view path)
{
    std::string p(path);
    std::replace(p.begin(), p.end(), '\\', '/');
    while (p.starts_with("./"))
        p.erase(0, 2);
    while (p.size() > 1 && p.back() == '/')
        p.pop_back();
    if (p.empty() || p == ".")
        return "";
    if (p == "/")
        return "/";
    return p + "/";
}

#ifdef _WIN32
// The \\?\-prefixed absolute form of p on Windows, so deep paths past MAX_PATH open reliably.
std::filesystem::path widenWindowsPath(const std::filesystem::path& p)
{
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::absolute(p, ec).lexically_normal();
    if (ec)
        return p;
    while (abs.has_relative_path() && (abs.filename().empty() || abs.filename() == L"."))
        abs = abs.parent_path();
    std::wstring native = abs.native();
    if (native.starts_with(L"\\\\?\\"))
        return abs;
    if (native.starts_with(L"\\\\"))
        return std::filesystem::path(L"\\\\?\\UNC\\" + native.substr(2));
    return std::filesystem::path(L"\\\\?\\" + native);
}
#endif

// Returns s unchanged if valid UTF-8, or replaces each invalid byte with U+FFFD so --json always emits valid UTF-8.
std::string sanitizeUtf8ForJson(std::string_view s)
{
    if (validateUtf8(s))
        return std::string(s);
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        std::size_t length = 0;
        std::uint32_t cp = decodeAt(s, i, length);
        if (cp >= strayByteBase && cp < strayByteBase + 0x100)
            out.append("\xEF\xBF\xBD");
        else
            out.append(s.data() + i, length);
        i += length;
    }
    return out;
}

// Appends text to buffer and hands the buffer to sink once it is big.
void emitText(Sink sink, std::string& buffer, std::string_view text)
{
    buffer.append(text);
    if (buffer.size() >= 65536) {
        say(sink, buffer);
        buffer.clear();
    }
}

// What --replace made of one file.
struct ReplaceOutcome {
    enum class Status : std::uint8_t { Unchanged,
                                       Changed,
                                       SkippedBinary,
                                       Refused } status = Status::Unchanged;
    std::string original;      // Changed: the bytes read
    GrepReplaceResult result;  // Changed: the bytes to write
    std::string reason;        // Refused: why
};

// Runs --replace over files (sorted, from the walk; walk: its counters): previews or, with --apply,
// writes. Returns the exit code.
int runGrepReplace(const GrepArgs& a, const GrepMatcher& matcher, const std::vector<GrepFile>& files, const WalkStats& walk, unsigned threads,
                   Sink out, Sink err)
{
    GrepReplaceSpec spec;
    spec.matcher = &matcher;
    auto replacement = parseGrepReplaceTemplate(*a.replace, a.pattern_.fixed, matcher.groupCount());
    if (!replacement) {
        say(err, "forge grep: " + replacement.error() + "\n");
        return 2;
    }
    spec.replacement = std::move(*replacement);
    spec.firstLine = a.firstLine;
    spec.lastLine = a.lastLine;
    for (auto [patterns, guards] : { std::pair{ &a.whenLine, &spec.whenLine }, std::pair{ &a.unlessLine, &spec.unlessLine },
                                     std::pair{ &a.whenFile, &spec.whenFile }, std::pair{ &a.unlessFile, &spec.unlessFile } }) {
        for (const std::string& p : *patterns) {
            auto guard = compileGrepPattern(p, a.pattern_);
            if (!guard) {
                say(err, "forge grep: guard " + guard.error() + "\n");
                return 2;
            }
            guards->push_back(std::move(*guard));
        }
    }

    std::vector<ReplaceOutcome> outcomes(files.size());
    forEachIndex(files.size(), threads, [&](std::size_t i) {
        ReplaceOutcome& o = outcomes[i];
        auto mapped = mapFile(files[i].osPath);
        if (!mapped) {
            o.status = ReplaceOutcome::Status::Refused;
            o.reason = "unreadable: " + mapped.error();
            return;
        }
        std::string_view bytes = mapped->bytes();
        GrepReplaceResult r = grepReplaceBuffer(bytes, spec);
        bool binary = std::memchr(bytes.data(), 0, std::min(bytes.size(), binarySniffBytes)) != nullptr;
        if (r.replacements == 0) {
            if (binary)
                o.status = ReplaceOutcome::Status::SkippedBinary;
            return;
        }
        o.status = ReplaceOutcome::Status::Refused;
        if (binary) {
            o.reason = "binary (a NUL byte in its first 8 KiB)";
            return;
        }
        if (auto valid = validateUtf8(bytes.substr(bytes.starts_with("\xEF\xBB\xBF") ? 3 : 0)); !valid) {
            o.reason = "not valid UTF-8: " + valid.error();
            return;
        }
        o.status = ReplaceOutcome::Status::Changed;
        o.original.assign(bytes);
        o.result = std::move(r);
    });

    std::uint64_t scanned = 0;
    std::uint64_t replacements = 0;
    std::uint64_t skippedBinary = 0;
    std::vector<std::size_t> changed;
    std::vector<std::pair<std::size_t, std::string>> skipped; // file index, reason
    for (std::size_t i = 0; i < outcomes.size(); ++i) {
        const ReplaceOutcome& o = outcomes[i];
        if (o.status == ReplaceOutcome::Status::SkippedBinary) {
            ++skippedBinary;
            continue;
        }
        if (o.status == ReplaceOutcome::Status::Refused) {
            skipped.push_back({ i, o.reason });
            continue;
        }
        ++scanned;
        if (o.status == ReplaceOutcome::Status::Changed)
            changed.push_back(i);
    }
    const bool refused = !skipped.empty();
    bool applied = false;
    std::vector<std::size_t> done; // the files changed (preview) or written (--apply)
    std::string diff;
    if (!a.apply) {
        done = changed;
        if (!a.json)
            for (std::size_t i : changed)
                emitText(out, diff, unifiedDiff("a/" + files[i].display, "b/" + files[i].display, outcomes[i].original, outcomes[i].result.text));
    } else if (!refused) {
        applied = true;
        for (std::size_t i : changed) {
            auto written = replaceFileContentsIfUnchanged(files[i].osPath, outcomes[i].original, outcomes[i].result.text);
            if (written)
                done.push_back(i);
            else
                skipped.push_back({ i, "not written: " + written.error() });
        }
    }
    for (std::size_t i : done)
        replacements += outcomes[i].result.replacements;
    if (!diff.empty())
        say(out, diff);

    if (a.json) {
        JsonWriter w;
        w.beginObject().key("applied").boolean(applied);
        w.key("filesScanned").integer(scanned).key("filesChanged").integer(done.size()).key("replacements").integer(replacements);
        w.key("files").beginArray();
        for (std::size_t i : done)
            w.beginObject().key("path").string(sanitizeUtf8ForJson(files[i].display)).key("replacements").integer(outcomes[i].result.replacements).endObject();
        w.endArray().key("skipped").beginArray();
        for (const auto& [i, reason] : skipped)
            w.beginObject().key("path").string(sanitizeUtf8ForJson(files[i].display)).key("reason").string(sanitizeUtf8ForJson(reason)).endObject();
        w.endArray();
        w.key("skippedBinary").integer(skippedBinary).key("skippedIgnored").integer(walk.skippedIgnored);
        w.key("skippedLinks").integer(walk.skippedLinks).key("skippedFiltered").integer(walk.skippedFiltered);
        w.key("accessDeniedCount").integer(walk.accessDenied);
        w.endObject();
        say(out, w.text() + "\n");
    } else {
        for (const auto& [i, reason] : skipped)
            say(err, "forge grep: " + files[i].display + ": " + reason + "\n");
        if (a.apply && refused)
            say(err, "forge grep: --apply wrote nothing: " + std::to_string(skipped.size()) + " files would change but cannot be rewritten\n");
        else
            say(err, "forge grep: " + std::to_string(replacements) + (a.apply ? " replacements written in " : " replacements in ") +
                         std::to_string(done.size()) + (a.apply ? " files\n" : " files (preview; --apply writes them)\n"));
        if (walk.accessDenied > 0)
            say(err, "forge grep: " + std::to_string(walk.accessDenied) + " paths could not be read\n");
    }
    if (!skipped.empty())
        return 2;
    return replacements > 0 ? 0 : 1;
}

// Walks every directory in paths with walker and keeps every other path as named, then returns the
// files sorted by display path without duplicates; walker.stats holds what the walk skipped. paths:
// UTF-8, without "-". Returns the files, or "path not found: <path>".
std::expected<std::vector<GrepFile>, std::string> collectFiles(GrepWalker& walker, std::span<const std::string> paths)
{
    namespace fs = std::filesystem;
    for (const std::string& path : paths) {
        std::error_code ec;
#ifdef _WIN32
        fs::path os = widenWindowsPath(pathFromUtf8(path));
#else
        fs::path os = pathFromUtf8(path);
#endif
        fs::file_status status = fs::status(os, ec);
        if (ec || status.type() == fs::file_type::not_found)
            return std::unexpected("path not found: " + path);
        if (status.type() == fs::file_type::directory) {
            std::string prefix = displayPrefixOf(path);
#ifdef _WIN32
            walker.setRoot(os, prefix);
#else
            walker.setRoot(fs::absolute(os, ec), prefix);
#endif
            walker.walk(os, prefix);
        } else {
            std::string shown = displayPrefixOf(path);
            if (!shown.empty() && shown != "/")
                shown.pop_back();
            walker.files.push_back({ shown.empty() ? path : shown, utf8Of(os) });
        }
    }
    std::vector<GrepFile> files = std::move(walker.files);
    std::sort(files.begin(), files.end(), [](const GrepFile& x, const GrepFile& y) { return x.display < y.display; });
    files.erase(std::unique(files.begin(), files.end(), [](const GrepFile& x, const GrepFile& y) { return x.display == y.display; }), files.end());
    return files;
}

} // namespace

std::expected<WalkedFiles, std::string> walkPaths(std::span<const std::string> paths, bool useIgnore, unsigned threads)
{
    FileFilter everything;
    GrepWalker walker(useIgnore, everything, threads);
    auto files = collectFiles(walker, paths);
    if (!files)
        return std::unexpected(files.error());
    return WalkedFiles{ std::move(*files), walker.stats.accessDenied, walker.stats.skippedIgnored, walker.stats.skippedLinks };
}

int runGrepWithIo(std::span<const std::string_view> args, Sink out, Sink err, const JsonIo& io)
{
    namespace fs = std::filesystem;
    auto parsed = parseGrepArgs(args);
    if (!parsed) {
        say(err, parsed.error() + "\n");
        return 2;
    }
    const GrepArgs& a = *parsed;
    if (a.help) {
        sayHelp(out, grepHelpText);
        return 0;
    }
    GrepPatternOptions patternOptions = a.pattern_;
    patternOptions.captures = a.replace.has_value();
    auto matcher = compileGrepPattern(a.pattern, patternOptions);
    if (!matcher) {
        say(err, "forge grep: " + matcher.error() + "\n");
        return 2;
    }

    FileFilter filter;
    for (const std::string& g : a.globs) {
        auto rule = parseGrepIgnoreLine(g);
        if (!rule) {
            say(err, "forge grep: --glob '" + g + "' is empty or a comment\n");
            return 2;
        }
        if (!rule->negate)
            filter.hasInclude = true;
        filter.rules.push_back(*rule);
    }
    for (const std::string& t : a.types)
        for (const GrepType& g : grepTypes())
            if (g.name == t)
                filter.extensions.insert(filter.extensions.end(), g.extensions.begin(), g.extensions.end());

    GrepSearchOptions options;
    options.invert = a.invert;
    options.before = a.before;
    options.after = a.after;
    options.maxStored = a.limit;
    options.collect = !a.count && !a.filesOnly;
    options.needColumn = a.json && !a.invert && options.collect;
    options.maxSelected = a.filesOnly ? 1 : a.maxPerFile;

    // Gather the work: files from the paths, or the one stdin buffer.
    unsigned threads = a.threads != 0 ? a.threads : std::min(16u, std::max(1u, std::thread::hardware_concurrency()));
    GrepWalker walker(!a.noIgnore, filter, threads);
    bool useStdin = a.paths.empty();
    if (useStdin && io.stdinIsTty && io.stdinIsTty()) {
        say(err, "forge grep: no path given and stdin is a terminal; pass a path or pipe text on stdin\n");
        return 2;
    }
    std::vector<std::string> paths;
    for (const std::string& path : a.paths) {
        if (path == "-")
            useStdin = true;
        else
            paths.push_back(path);
    }
    auto collected = collectFiles(walker, paths);
    if (!collected) {
        say(err, "forge grep: " + collected.error() + "\n");
        return 2;
    }
    std::vector<GrepFile> files = std::move(*collected);

    if (a.replace)
        return runGrepReplace(a, *matcher, files, walker.stats, threads, out, err);

    std::vector<FileResult> results = searchFiles(files, *matcher, a, options, threads);
    std::vector<std::string> names;
    for (const GrepFile& f : files)
        names.push_back(f.display);
    std::optional<std::string> stdinData;
    if (useStdin) {
        auto data = io.readStdin ? io.readStdin() : std::expected<std::string, std::string>(std::unexpected("stdin is not available"));
        if (!data) {
            say(err, "forge grep: " + data.error() + "\n");
            return 2;
        }
        stdinData = std::move(*data);
        names.push_back("(stdin)");
        results.push_back(searchBytes(*stdinData, *matcher, a, options));
    }

    // Totals and what survives --limit, in path order.
    std::uint64_t total = 0;
    std::uint64_t returned = 0;
    std::uint64_t filesSearched = 0;
    std::uint64_t filesMatched = 0;
    std::uint64_t skippedBinary = 0;
    std::uint64_t filesAtMaxPerFile = 0;
    std::uint64_t unreadable = 0;
    std::size_t remaining = a.limit;
    const bool listing = options.collect;
    struct Shown
    {
        std::size_t file;
        std::size_t selectedTaken;
    };
    std::vector<Shown> shown;
    for (std::size_t i = 0; i < results.size(); ++i) {
        const FileResult& r = results[i];
        if (r.status == FileResult::Status::Binary) {
            ++skippedBinary;
            continue;
        }
        if (r.status == FileResult::Status::Unreadable) {
            ++unreadable;
            continue;
        }
        ++filesSearched;
        if (r.hits.total == 0)
            continue;
        ++filesMatched;
        if (!a.filesOnly && a.maxPerFile != SIZE_MAX && r.hits.total >= a.maxPerFile)
            ++filesAtMaxPerFile;
        if (listing) {
            total += r.hits.total;
            std::size_t storedInFile = static_cast<std::size_t>(std::count_if(r.hits.lines.begin(), r.hits.lines.end(),
                                                                    [](const GrepLine& l) { return !l.context; }));
            std::size_t take = std::min<std::size_t>(remaining, storedInFile);
            if (take > 0) {
                // Re-search the single file split by --limit when -A is set so lines after the
                // last taken match still appear as after-context even if they were later matches.
                if (take < storedInFile && a.after > 0) {
                    GrepSearchOptions boundary = options;
                    boundary.maxStored = take;
                    if (i < files.size()) {
                        if (auto mapped = mapFile(files[i].osPath))
                            results[i] = searchBytes(mapped->bytes(), *matcher, a, boundary);
                    } else if (stdinData) {
                        results[i] = searchBytes(*stdinData, *matcher, a, boundary);
                    }
                }
                shown.push_back({ i, take });
            }
            returned += take;
            remaining -= take;
        } else if (a.filesOnly) {
            total += 1;
            if (remaining > 0) {
                shown.push_back({ i, 1 });
                ++returned;
                --remaining;
            }
        } else {
            total += r.hits.total;
            if (remaining > 0) {
                shown.push_back({ i, 1 });
                ++returned;
                --remaining;
            }
        }
    }
    const bool truncated = a.count ? (returned < filesMatched) : (returned < total);
    const WalkStats& ws = walker.stats;
    const std::uint64_t accessDenied = ws.accessDenied + unreadable;

    std::string buffer;
    if (a.json) {
        JsonWriter w;
        w.beginObject();
        w.key(a.filesOnly ? "files" : (a.count ? "counts" : "matches")).beginArray();
        for (const Shown& s : shown) {
            const FileResult& r = results[s.file];
            if (a.filesOnly) {
                w.string(sanitizeUtf8ForJson(names[s.file]));
            } else if (a.count) {
                w.beginObject().key("path").string(sanitizeUtf8ForJson(names[s.file])).key("count").integer(r.hits.total).endObject();
            } else {
                std::string safePath = sanitizeUtf8ForJson(names[s.file]);
                for (const GrepLine& l : r.hits.lines) {
                    if (l.ordinal >= s.selectedTaken)
                        break;
                    w.beginObject().key("path").string(safePath).key("line").integer(l.line);
                    if (!l.context && !a.invert)
                        w.key("col").integer(l.column);
                    w.key("text").string(sanitizeUtf8ForJson(std::string_view(r.hits.text).substr(l.textOffset, l.textLength)));
                    if (l.context)
                        w.key("context").boolean(true);
                    w.endObject();
                }
            }
        }
        w.endArray();
        w.key("total").integer(total).key("returned").integer(returned).key("truncated").boolean(truncated);
        w.key("filesSearched").integer(filesSearched).key("filesMatched").integer(filesMatched);
        w.key("skippedBinary").integer(skippedBinary).key("skippedIgnored").integer(ws.skippedIgnored);
        w.key("skippedLinks").integer(ws.skippedLinks).key("skippedFiltered").integer(ws.skippedFiltered);
        w.key("accessDeniedCount").integer(accessDenied);
        w.key("ignoreEnabled").boolean(!a.noIgnore).key("ignoreFilesUsed").integer(ws.ignoreFiles);
        w.key("ignoreRulesUsed").integer(ws.ignoreRules).key("filesAtMaxPerFile").integer(filesAtMaxPerFile);
        w.endObject();
        say(out, w.text() + "\n");
    } else {
        const bool context = a.before > 0 || a.after > 0;
        bool printedAny = false;
        std::size_t previousFile = SIZE_MAX;
        std::uint64_t previousLine = 0;
        for (const Shown& s : shown) {
            const FileResult& r = results[s.file];
            if (a.filesOnly) {
                emitText(out, buffer, names[s.file] + "\n");
            } else if (a.count) {
                emitText(out, buffer, names[s.file] + ":" + std::to_string(r.hits.total) + "\n");
            } else {
                for (const GrepLine& l : r.hits.lines) {
                    if (l.ordinal >= s.selectedTaken)
                        break;
                    if (context && printedAny && (previousFile != s.file || l.line != previousLine + 1))
                        emitText(out, buffer, "--\n");
                    char sep = l.context ? '-' : ':';
                    std::string prefix = names[s.file] + sep + std::to_string(l.line) + sep;
                    emitText(out, buffer, prefix);
                    emitText(out, buffer, std::string_view(r.hits.text).substr(l.textOffset, l.textLength));
                    emitText(out, buffer, "\n");
                    printedAny = true;
                    previousFile = s.file;
                    previousLine = l.line;
                }
            }
        }
        if (!buffer.empty())
            say(out, buffer);
        if (truncated)
            say(err, "forge grep: showing " + std::to_string(returned) + " of " + std::to_string(a.count ? filesMatched : total) +
                         (a.count ? " files" : "") + " (use --limit to see more)\n");
        if (accessDenied > 0)
            say(err, "forge grep: " + std::to_string(accessDenied) + " paths could not be read\n");
        if (skippedBinary > 0)
            say(err, "forge grep: skipped " + std::to_string(skippedBinary) + " binary files (use --binary)\n");
    }
    return total > 0 ? 0 : 1;
}

int grepCommand(std::span<const std::string_view> args, Sink out, Sink err)
{
    return runGrepWithIo(args, out, err, JsonIo{ readRealStdin, realStdinIsTty });
}
